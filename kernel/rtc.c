/* SPDX-License-Identifier: BSD-2-Clause */
/* The CMOS real-time clock, read on demand. Taken to be set to UTC. */
#include <mergedos/kernel.h>
#include <mergedos/entropy.h>
#include <mergedos/io.h>

static u8 cmos(u8 reg)
{
	outb(0x70, reg);                /* NMI stays enabled */
	return inb(0x71);
}

static u32 bcd(u8 v)
{
	return (u32)(v >> 4) * 10 + (v & 15);
}

static void sample(u8 r[7])
{
	static const u8 reg[7] = { 0x00, 0x02, 0x04, 0x07, 0x08, 0x09, 0x32 };

	for (int spin = 0; spin < 100000 && (cmos(0x0A) & 0x80); spin++)
		cpu_relax();            /* an update is in progress */
	for (int i = 0; i < 7; i++)
		r[i] = cmos(reg[i]);
}

u64 rtc_unix_time(void)
{
	static const u16 before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
	const u64 flags = irq_save();
	u8 r[7], again[7], mode;
	u32 sec, min, hour, day, month, year, century;
	u64 days;
	int tries = 0;

	do {
		sample(r);
		sample(again);
	} while (memcmp(r, again, sizeof(r)) && ++tries < 8);
	mode = cmos(0x0B);
	irq_restore(flags);

	const bool pm = r[2] & 0x80;

	r[2] &= 0x7F;
	sec = mode & 4 ? r[0] : bcd(r[0]);
	min = mode & 4 ? r[1] : bcd(r[1]);
	hour = mode & 4 ? r[2] : bcd(r[2]);
	day = mode & 4 ? r[3] : bcd(r[3]);
	month = mode & 4 ? r[4] : bcd(r[4]);
	year = mode & 4 ? r[5] : bcd(r[5]);
	century = bcd(r[6]);
	if (!(mode & 2))
		hour = hour % 12 + (pm ? 12 : 0);
	year += century >= 19 && century <= 29 ? century * 100 : 2000;
	if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || min > 59 || sec > 60 || year < 1970)
		return 0;
	days = (u64)(year - 1970) * 365 + (year - 1969) / 4 - (year - 1901) / 100 + (year - 1601) / 400;
	days += before[month - 1] + day - 1;
	if (month > 2 && year % 4 == 0 && (year % 100 || year % 400 == 0))
		days++;
	return days * 86400 + hour * 3600 + min * 60 + sec;
}
