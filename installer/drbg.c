/* SPDX-License-Identifier: BSD-2-Clause */
/* HMAC_DRBG (SP 800-90A) over HMAC-SHA-256 (RFC 2104). */
#include "installer/drbg.h"

/* HMAC with a 32-byte key over up to three pieces; out may alias a or key. */
static void hmac(const u8 key[SHA256_LEN], const void *a, size_t an, const void *b, size_t bn,
		 const void *c, size_t cn, u8 out[SHA256_LEN])
{
	struct sha256 s;
	u8 pad[64], inner[SHA256_LEN];

	memset(pad, 0x36, sizeof(pad));
	for (int i = 0; i < SHA256_LEN; i++)
		pad[i] ^= key[i];
	sha256_init(&s);
	sha256_update(&s, pad, sizeof(pad));
	sha256_update(&s, a, an);
	sha256_update(&s, b, bn);
	sha256_update(&s, c, cn);
	sha256_final(&s, inner);
	for (size_t i = 0; i < sizeof(pad); i++)
		pad[i] ^= 0x36 ^ 0x5C;
	sha256_init(&s);
	sha256_update(&s, pad, sizeof(pad));
	sha256_update(&s, inner, sizeof(inner));
	sha256_final(&s, out);
	secure_wipe(pad, sizeof(pad));
	secure_wipe(inner, sizeof(inner));
	secure_wipe(&s, sizeof(s));
}

/* HMAC_DRBG_Update. */
static void update(struct hmac_drbg *d, const void *data, size_t n)
{
	for (u8 round = 0; round < (n ? 2 : 1); round++) {
		u8 head[SHA256_LEN + 1];

		memcpy(head, d->v, SHA256_LEN);
		head[SHA256_LEN] = round;
		hmac(d->k, head, sizeof(head), data, n, "", 0, d->k);
		hmac(d->k, d->v, SHA256_LEN, "", 0, "", 0, d->v);
	}
}

void hmac_drbg_init(struct hmac_drbg *d, const void *seed, size_t n)
{
	memset(d->k, 0x00, sizeof(d->k));
	memset(d->v, 0x01, sizeof(d->v));
	update(d, seed, n);
}

void hmac_drbg_reseed(struct hmac_drbg *d, const void *seed, size_t n)
{
	update(d, seed, n);
}

void hmac_drbg_generate(struct hmac_drbg *d, void *out, size_t n, const void *add, size_t add_len)
{
	u8 *p = out;

	if (add_len)
		update(d, add, add_len);
	while (n) {
		const size_t take = MOS_MIN(n, (size_t)SHA256_LEN);

		hmac(d->k, d->v, SHA256_LEN, "", 0, "", 0, d->v);
		memcpy(p, d->v, take);
		p += take;
		n -= take;
	}
	update(d, add, add_len);
}
