/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef MERGEDOS_ENTROPY_H
#define MERGEDOS_ENTROPY_H

#include <mergedos/types.h>

/* Seed the generator from RDSEED, RDRAND and virtio-rng. */
void entropy_init(void);
/*
 * True when the generator was seeded by a hardware source. Without one,
 * entropy_bytes() still returns data (stack canaries), but it is guessable
 * and must not be used for keys.
 */
bool entropy_trusted(void);
void entropy_bytes(void *buf, size_t n);

/* Seconds since 1970 from the CMOS clock (read as UTC); 0 if it is unreadable. */
u64 rtc_unix_time(void);

#endif /* MERGEDOS_ENTROPY_H */
