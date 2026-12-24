/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef MERGEDOS_DRBG_H
#define MERGEDOS_DRBG_H

/*
 * HMAC_DRBG with SHA-256, NIST SP 800-90A section 10.1.2 (without the
 * reseed counter: the kernel adds fresh input on every request). Portable:
 * kernel and tests. The caller supplies the entropy.
 */
#include <mergedos/compat.h>
#include "installer/sha256.h"

struct hmac_drbg {
	u8 k[SHA256_LEN], v[SHA256_LEN];
};

void hmac_drbg_init(struct hmac_drbg *d, const void *seed, size_t n);
void hmac_drbg_reseed(struct hmac_drbg *d, const void *seed, size_t n);
/* `add` is optional additional input. */
void hmac_drbg_generate(struct hmac_drbg *d, void *out, size_t n, const void *add, size_t add_len);

#endif /* MERGEDOS_DRBG_H */
