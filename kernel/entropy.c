/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The kernel's random numbers: HMAC_DRBG (installer/drbg.c) seeded from
 * RDSEED, RDRAND and a virtio-rng device (legacy PCI interface, polled once
 * at boot). The cycle counter is mixed into every request but never counts
 * as entropy: with no hardware source the output is marked untrusted.
 */
#include <mergedos/kernel.h>
#include <mergedos/entropy.h>
#include <mergedos/io.h>
#include <mergedos/mm.h>
#include "hardware_probe/hwprobe.h"
#include "installer/drbg.h"
#include "kernel/net/netdrv.h"

#define SEED_BYTES 48           /* per source: 256 bits and a half again */

static struct hmac_drbg drbg;
static bool trusted, have_rdrand;

static u64 rdtsc(void)
{
	u32 lo, hi;

	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((u64)hi << 32) | lo;
}

static bool hw_step(bool seed, u64 *v)
{
	u8 ok;

	if (seed)
		__asm__ volatile("rdseed %0; setc %1" : "=r"(*v), "=qm"(ok));
	else
		__asm__ volatile("rdrand %0; setc %1" : "=r"(*v), "=qm"(ok));
	return ok;
}

/* SEED_BYTES from the instruction, or false: it fails or repeats itself (broken CPUs do). */
static bool hw_fill(bool seed, u64 out[SEED_BYTES / 8])
{
	for (unsigned i = 0; i < SEED_BYTES / 8; i++) {
		unsigned tries = 0;

		while (!hw_step(seed, &out[i])) {
			if (++tries == 2000)
				return false;
			cpu_relax();
		}
		if (!out[i] || !~out[i] || (i && out[i] == out[i - 1]))
			return false;
	}
	return true;
}

/* ---- virtio-rng ---------------------------------------------------------------- */

#define VIRTIO_VENDOR     0x1AF4
#define VIRTIO_RNG_LEGACY 0x1005

#define R_Q_PFN    0x08
#define R_Q_SIZE   0x0C
#define R_Q_SEL    0x0E
#define R_Q_NOTIFY 0x10
#define R_STATUS   0x12
#define ST_ACK     1
#define ST_DRIVER  2
#define ST_OK      4

/* One request for SEED_BYTES; the device is reset again afterwards. */
static bool virtio_rng_fill(u8 out[SEED_BYTES])
{
	static const u16 ids[] = { VIRTIO_RNG_LEGACY };
	u8 bus, dev, fn, *q, *data;
	u64 qphys, dphys;
	u32 bar0, used_off, qbytes, pages;
	u16 io, size;
	bool ok = false;

	if (!net_pci_find(VIRTIO_VENDOR, ids, 1, &bus, &dev, &fn))
		return false;
	bar0 = pci_read(bus, dev, fn, 0x10);
	if (!(bar0 & 1))
		return false;
	io = (u16)(bar0 & ~3u);
	pci_write(bus, dev, fn, 0x04, pci_read(bus, dev, fn, 0x04) | 0x5);      /* I/O, bus master */
	outb(io + R_STATUS, 0);
	outb(io + R_STATUS, ST_ACK | ST_DRIVER);
	outw(io + R_Q_SEL, 0);
	size = inw(io + R_Q_SIZE);
	if (!size || size > 1024 || (size & (size - 1)))
		return false;
	used_off = (u32)ALIGN_UP(16u * size + 6u + 2u * size, 4096);
	qbytes = used_off + 6u + 8u * size;
	pages = (qbytes + 4095) / 4096;
	q = net_dma_alloc(pages, &qphys);
	data = net_dma_alloc(1, &dphys);
	if (q && data) {
		volatile u16 *avail = (volatile u16 *)(q + 16u * size);
		volatile u16 *used = (volatile u16 *)(q + used_off);
		u32 got = 0;

		memset(q, 0, pages * 4096);
		outl(io + R_Q_PFN, (u32)(qphys >> 12));
		outb(io + R_STATUS, ST_ACK | ST_DRIVER | ST_OK);
		/* One write-only descriptor; the device may fill it in pieces. */
		for (u16 n = 0; n < 4 && got < SEED_BYTES; n++) {
			u64 *desc = (u64 *)q;
			u32 len;

			desc[0] = dphys;
			desc[1] = (u64)(SEED_BYTES - got) | (2ULL << 32);       /* VRING_DESC_F_WRITE */
			avail[2 + n % size] = 0;
			__asm__ volatile("mfence" : : : "memory");
			avail[1] = (u16)(n + 1);
			__asm__ volatile("mfence" : : : "memory");
			outw(io + R_Q_NOTIFY, 0);
			for (int ms = 0; used[1] != (u16)(n + 1) && ms < 100; ms++)
				time_delay_ms(1);
			if (used[1] != (u16)(n + 1))
				break;
			len = *(volatile u32 *)(q + used_off + 8 + 8u * (n % size));
			len = MOS_MIN(len, SEED_BYTES - got);
			memcpy(out + got, data, len);
			got += len;
		}
		ok = got == SEED_BYTES;
		memset(data, 0, 4096);
	}
	outb(io + R_STATUS, 0);                                 /* stop DMA before freeing */
	if (q)
		net_dma_free(qphys, pages);
	if (data)
		net_dma_free(dphys, 1);
	return ok;
}

/* ---- the generator ------------------------------------------------------------- */

void entropy_init(void)
{
	u64 words[SEED_BYTES / 8];
	u8 bytes[SEED_BYTES];
	u32 a, b, c, d, max;
	u64 t = rdtsc();
	const char *src[3];
	unsigned n = 0;

	hmac_drbg_init(&drbg, &t, sizeof(t));
	cpuid(0, 0, &max, &b, &c, &d);
	cpuid(1, 0, &a, &b, &c, &d);
	have_rdrand = c & (1u << 30);
	if (max >= 7) {
		cpuid(7, 0, &a, &b, &c, &d);
		if ((b & (1u << 18)) && hw_fill(true, words)) {
			hmac_drbg_reseed(&drbg, words, sizeof(words));
			src[n++] = "rdseed";
		}
	}
	if (have_rdrand && hw_fill(false, words)) {
		hmac_drbg_reseed(&drbg, words, sizeof(words));
		src[n++] = "rdrand";
	}
	if (virtio_rng_fill(bytes)) {
		hmac_drbg_reseed(&drbg, bytes, sizeof(bytes));
		src[n++] = "virtio-rng";
	}
	secure_wipe(words, sizeof(words));
	secure_wipe(bytes, sizeof(bytes));
	trusted = n != 0;
	if (n)
		kprintf("[entropy] seeded from %s%s%s%s%s\n", src[0], n > 1 ? ", " : "", n > 1 ? src[1] : "",
			n > 2 ? ", " : "", n > 2 ? src[2] : "");
	else
		kprintf("[entropy] no hardware source: random numbers are weak, https is refused\n");
}

bool entropy_trusted(void)
{
	return trusted;
}

void entropy_bytes(void *buf, size_t n)
{
	const u64 flags = irq_save();
	u64 add[2] = { rdtsc(), 0 };

	if (have_rdrand && !hw_step(false, &add[1]))
		add[1] = 0;
	hmac_drbg_generate(&drbg, buf, n, add, sizeof(add));
	irq_restore(flags);
}
