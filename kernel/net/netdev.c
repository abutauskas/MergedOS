/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Runs the network stack in the kernel: finds a NIC, owns the one stack
 * instance, polls the NIC and the stack's timers from the `netd` kernel
 * thread, writes /etc/resolv.conf when DHCP finishes, and carries the boot
 * self-test (DHCP lease, ping, DNS, guest HTTP fetch).
 *
 * Locking: one CPU, so "interrupts off" is the lock. netd takes it around
 * every pass; system calls already run with interrupts off.
 */
#include <mergedos/compat.h>
#include <mergedos/entropy.h>
#include <mergedos/io.h>
#include <mergedos/mm.h>
#include <mergedos/sched.h>
#include <mergedos/vfs.h>
#include <mergedos/boot.h>
#include <mergedos/initrd.h>
#include <mergedos/task.h>
#include "hardware_probe/hwprobe.h"
#include "kernel/net/netdrv.h"

struct nstack net_stack;
bool net_present;
static struct netdev *nic;

u64 net_ms(void)
{
	return time_ticks() * (1000 / SCHED_HZ);
}

void net_enter(void)
{
	net_stack.now = net_ms();
}

const char *net_nic_name(void)
{
	return nic ? nic->name : "none";
}

void *net_dma_alloc(u32 pages, u64 *phys)
{
	u64 p = pages == 1 ? pmm_alloc() : pmm_alloc_contig(pages);

	if (!p)
		return NULL;
	*phys = p;
	return phys_to_virt(p);
}

bool net_pci_find(u16 vendor, const u16 *devices, int ndev, u8 *bus, u8 *dev, u8 *fn)
{
	for (unsigned b = 0; b < 256; b++)
		for (u8 d = 0; d < 32; d++)
			for (u8 f = 0; f < 8; f++) {
				u32 id = pci_read((u8)b, d, f, 0);

				if ((id & 0xFFFF) == 0xFFFF) {
					if (f == 0)
						break;
					continue;
				}
				if ((id & 0xFFFF) != vendor)
					continue;
				for (int i = 0; i < ndev; i++)
					if ((id >> 16) == devices[i]) {
						*bus = (u8)b;
						*dev = d;
						*fn = f;
						return true;
					}
			}
	return false;
}

static void put_ip(char *out, size_t cap, u32 ip)
{
	mos_snprintf(out, cap, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

/* DHCP finished: publish the resolver and a minimal hosts file. */
static void net_configured(struct nstack *ns)
{
	char conf[160], a[20], b[20];
	size_t n = 0;

	conf[0] = 0;
	for (int i = 0; i < 2; i++) {
		if (!ns->dns[i])
			continue;
		put_ip(a, sizeof(a), ns->dns[i]);
		n += (size_t)mos_snprintf(conf + n, sizeof(conf) - n, "nameserver %s\n", a);
	}
	vfs_write_file("etc/resolv.conf", conf, strlen(conf));
	put_ip(a, sizeof(a), ns->ip);
	put_ip(b, sizeof(b), ns->gw);
	mos_snprintf(conf, sizeof(conf), "127.0.0.1 localhost\n%s mergedos\n", a);
	vfs_write_file("etc/hosts", conf, strlen(conf));
	kprintf("[net] %s: DHCP lease %s, gateway %s, dns %u.%u.%u.%u\n", nic->name, a, b,
		ns->dns[0] >> 24, (ns->dns[0] >> 16) & 255, (ns->dns[0] >> 8) & 255, ns->dns[0] & 255);
}

static void net_wake(struct nstack *ns, struct nsock *s)
{
	(void)ns;
	thread_wake(s, 0, SCHED_MAX_THREADS);
	poll_wake();                            /* poll/select/epoll waiters */
}

/*
 * The poller: one pass per timer tick. (Spinning with thread_yield() starves the
 * emulator's timer on a busy host, so the cost is up to 10 ms of latency.)
 */
static void netd(void *arg)
{
	(void)arg;
	for (;;) {
		u64 f = irq_save();
		int n = nic ? nic->poll(nic, &net_stack) : 0;

		net_enter();
		ns_pump(&net_stack, net_stack.now);
		irq_restore(f);
		(void)n;
		thread_sleep_ms(1);
	}
}

static int netd_id = -1;
static bool nic_up;
static int nic_kind;                            /* 0 none, 1 virtio-net, 2 e1000 */

void net_dma_free(u64 phys, u32 pages)
{
	if (pages == 1)
		pmm_free(phys);
	else
		pmm_free_contig(phys, pages);
}

static void netd_start(void)
{
	if (netd_id >= 0)
		return;
	netd_id = thread_create(netd, NULL, "netd");
	if (netd_id < 0)
		panic("net: cannot start netd");
}

/* Bring the adapter up (rings, buffers, netd, DHCP) the first time it is needed. */
static void nic_bringup(bool wait)
{
	if (nic_up || !nic_kind)
		return;
	nic = nic_kind == 1 ? virtio_net_probe() : e1000_probe();
	if (!nic)
		return;
	nic_up = true;
	net_stack.dev = nic;
	memset(net_stack.arp, 0, sizeof(net_stack.arp));
	{
		u64 f = irq_save();

		net_enter();
		ns_dhcp_start(&net_stack);
		irq_restore(f);
	}
	netd_start();
	kprintf("[net] %s up, mac %02x:%02x:%02x:%02x:%02x:%02x, polled; DHCP started\n", nic->name,
		nic->mac[0], nic->mac[1], nic->mac[2], nic->mac[3], nic->mac[4], nic->mac[5]);
	/* A program that opens a socket expects a configured network: wait for the lease. */
	for (int t = 0; wait && t < 500 && net_stack.dhcp_state != DHCP_BOUND; t++)
		thread_sleep_ms(10);
}

void net_start_poller(void)
{
	nic_bringup(true);
	netd_start();                           /* TCP timers run on loopback too */
}

/* For callers that must not sleep on DHCP: they watch net_stack.ip themselves. */
void net_start_async(void)
{
	nic_bringup(false);
	netd_start();
}

void net_shutdown(void)
{
	u64 f = irq_save();

	if (netd_id >= 0) {
		thread_kill(thread_slot(netd_id));
		netd_id = -1;
	}
	if (nic_up) {
		nic->close(nic);
		nic = NULL;
		nic_up = false;
		net_stack.dev = NULL;
		net_stack.ip = net_stack.mask = net_stack.gw = 0;
		net_stack.dhcp_state = DHCP_OFF;
	}
	irq_restore(f);
}

/* The stack always exists (loopback works without an adapter). A NIC costs nothing until used. */
void net_init(void)
{
	ns_init(&net_stack, NULL);
	entropy_bytes(&net_stack.seed, sizeof(net_stack.seed));   /* ports, ISNs, DNS ids */
	net_stack.wake = net_wake;
	net_stack.configured = net_configured;
	nic_kind = virtio_net_present() ? 1 : e1000_present() ? 2 : 0;
	net_present = nic_kind != 0;
	if (!nic_kind) {
		kprintf("[net] no supported network adapter (virtio-net, e1000); loopback only\n");
		return;
	}
	vfs_write_file("etc/hosts", "127.0.0.1 localhost\n", 20);
	kprintf("[net] %s adapter found; it is brought up when the first socket opens\n",
		nic_kind == 1 ? "virtio-net" : "e1000");
}

/* ---- boot self-test ----------------------------------------------------------------- */

static bool wait_for(bool (*cond)(void), u32 ms)
{
	for (u32 t = 0; t < ms; t += 10) {
		if (cond())
			return true;
		thread_sleep_ms(10);
	}
	return cond();
}

static bool is_bound(void)
{
	return net_stack.dhcp_state == DHCP_BOUND;
}

static u32 ping_target_replies;
static bool got_ping(void)
{
	return net_stack.ping_replies > ping_target_replies;
}

/* A DNS query for `name` (type A) to `server`; true when a matching reply came back. */
static bool dns_query(u32 server, const char *name, u32 *rcode, u32 *answers)
{
	u8 q[64], r[512];
	size_t n = 12;
	struct nsock *s;
	bool ok = false;
	u64 f;

	memset(q, 0, sizeof(q));
	net_put16(q, 0xBEEF);
	q[2] = 1;                               /* recursion desired */
	net_put16(q + 4, 1);
	for (const char *p = name; *p;) {
		const char *dot = strchr(p, '.');
		size_t l = dot ? (size_t)(dot - p) : strlen(p);

		q[n++] = (u8)l;
		memcpy(q + n, p, l);
		n += l;
		p += l + (dot ? 1 : 0);
	}
	q[n++] = 0;
	net_put16(q + n, 1);                    /* A */
	net_put16(q + n + 2, 1);                /* IN */
	n += 4;

	f = irq_save();
	net_enter();
	s = ns_sock_new(&net_stack, NS_DGRAM);
	if (s && ns_bind(s, 0, 0) == 0)
		ns_sendto(s, q, (u32)n, server, 53);
	irq_restore(f);
	for (int t = 0; s && t < 300 && !ok; t++) {      /* up to 3 s, retry once at 1 s */
		long len;

		thread_sleep_ms(10);
		f = irq_save();
		len = ns_recvfrom(s, r, sizeof(r), false, NULL, NULL);
		if (t == 100 && len < 0) {
			net_enter();
			ns_sendto(s, q, (u32)n, server, 53);
		}
		irq_restore(f);
		if (len >= 12 && net_get16(r) == 0xBEEF && (r[2] & 0x80)) {
			*rcode = r[3] & 15;
			*answers = net_get16(r + 6);
			ok = true;
		}
	}
	if (s) {
		f = irq_save();
		ns_sock_close(s);
		irq_restore(f);
	}
	return ok;
}

static int net_selftest_run(void)
{
	int bad = 0;
	u32 rcode = 0, answers = 0;
	u64 f;

	if (!net_present) {
		kprintf("[net] self-test skipped: no adapter\n");
		return 0;
	}
	nic_bringup(true);
	if (!wait_for(is_bound, 8000)) {
		kprintf("[net] DHCP: no lease within 8 s (no DHCP server on this network?)\n");
		return 0;                       /* an adapter on an unconnected network is not a failure */
	}
	kprintf("[net] DHCP: lease ok, address %u.%u.%u.%u/%u.%u.%u.%u\n", net_stack.ip >> 24,
		(net_stack.ip >> 16) & 255, (net_stack.ip >> 8) & 255, net_stack.ip & 255,
		net_stack.mask >> 24, (net_stack.mask >> 16) & 255, (net_stack.mask >> 8) & 255,
		net_stack.mask & 255);
	/* ping the gateway */
	ping_target_replies = net_stack.ping_replies;
	for (int attempt = 0; attempt < 3 && !got_ping(); attempt++) {
		f = irq_save();
		net_enter();
		ns_ping(&net_stack, net_stack.gw, 0x4D4F, (u16)attempt);
		irq_restore(f);
		wait_for(got_ping, 1000);
	}
	if (got_ping())
		kprintf("[net] ping %u.%u.%u.%u: reply in %llu ms\n", net_stack.gw >> 24,
			(net_stack.gw >> 16) & 255, (net_stack.gw >> 8) & 255, net_stack.gw & 255,
			(unsigned long long)net_stack.ping_rtt);
	else {
		kprintf("[net] ping gateway: FAILED\n");
		bad++;
	}
	/* DNS through the DHCP-provided server */
	if (dns_query(net_stack.dns[0], "localhost", &rcode, &answers))
		kprintf("[net] dns %u.%u.%u.%u: reply rcode %u, %u answer(s): ok\n", net_stack.dns[0] >> 24,
			(net_stack.dns[0] >> 16) & 255, (net_stack.dns[0] >> 8) & 255,
			net_stack.dns[0] & 255, rcode, answers);
	else {
		kprintf("[net] dns: FAILED (no reply)\n");
		bad++;
	}
	/* A guest program: loopback TCP/UDP, HTTP GET from the test host, DNS. */
	{
		char port[12], host[20], dns[20];
		const char *argv[4] = { host, port, dns, NULL };
		struct exec_report rep = { 0 };
		const u8 *img;
		size_t len;
		int rc = -1;
		bool ok;

		if (!boot_cmdline_get("nettest", port, sizeof(port)))
			mos_strlcpy(port, "0", sizeof(port));
		put_ip(host, sizeof(host), net_stack.gw);
		put_ip(dns, sizeof(dns), net_stack.dns[0]);
		if (!strcmp(port, "0") || initrd_find("bin/nettest.linux", &img, &len)) {
			kprintf("[net] guest socket test skipped (no nettest=PORT or image)\n");
			return bad;
		}
		rc = task_exec_args("bin/nettest.linux", img, len, argv, &rep);
		ok = !rc && rep.exit_code == 0 && !rep.faulted && mos_memstr(rep.out, rep.out_len, "nettest: OK");
		if (rep.out_len < sizeof(rep.out))
			rep.out[rep.out_len] = 0;
		kprintf("%s", rep.out);
		kprintf("[net] bin/nettest.linux: exit %d  %s\n", rc ? rc : rep.exit_code, ok ? "OK" : "FAILED");
		bad += !ok;
	}
	return bad;
}

static u64 net_free_frames(void)
{
	struct pmm_stats st;

	pmm_get_stats(&st);
	return st.free_frames;
}

/* Runs the checks, reports what the network costs while in use, then releases it all. */
int net_selftest(void)
{
	u64 before = net_free_frames();
	int bad = net_selftest_run();

	if (net_present) {
		/* Machine-wide counts: other work freeing frames meanwhile can make them negative. */
		kprintf("[net] in use: %lld KiB of frames (NIC rings and buffers, netd stack, socket buffers)\n",
			((long long)before - (long long)net_free_frames()) * 4);
		net_shutdown();
		kprintf("[net] adapter released after the self-test: %lld KiB in use\n",
			((long long)before - (long long)net_free_frames()) * 4);
	}
	return bad;
}
