/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * One HTTPS request, in its own ring-3 process: connect, TLS handshake with
 * full certificate verification (Mbed TLS), send the request, pass the
 * decrypted reply to the browser (webtls.h). Everything the server sends,
 * certificates included, is parsed here and not in the kernel.
 *
 *   webtls <ipv4> <port> <host> <unix time> <request>
 *
 * There is deliberately no way to skip or weaken verification.
 */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>        /* error codes only */
#include <mbedtls/platform.h>
#include <mbedtls/platform_time.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include "src/webtls/webtls.h"

#define CA_FILE "/usr/share/webtls/ca.der"     /* concatenated DER certificates */

static time_t now_base;
static struct timespec started;

static void frame(int type, const void *data, size_t n)
{
	unsigned char head[3] = { (unsigned char)type, (unsigned char)n, (unsigned char)(n >> 8) };
	const unsigned char *p = head;
	size_t left = sizeof(head);

	for (int part = 0; part < 2; part++) {
		while (left) {
			const ssize_t w = write(1, p, left);

			if (w <= 0)
				_exit(2);       /* the browser is gone */
			p += w;
			left -= (size_t)w;
		}
		p = data;
		left = n;
	}
}

static _Noreturn void fail(const char *why)
{
	frame(WEBTLS_ERROR, why, strlen(why));
	_exit(1);
}

/* GRND_RANDOM | GRND_NONBLOCK: MergedOS answers EAGAIN without a hardware seed. */
static int random_bytes(unsigned char *out, size_t n)
{
	while (n) {
		const long got = syscall(SYS_getrandom, out, n, 3);

		if (got <= 0)
			return -1;
		out += got;
		n -= (size_t)got;
	}
	return 0;
}

int mbedtls_hardware_poll(void *ctx, unsigned char *out, size_t len, size_t *olen);
int mbedtls_hardware_poll(void *ctx, unsigned char *out, size_t len, size_t *olen)
{
	(void)ctx;
	if (random_bytes(out, len))
		return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
	*olen = len;
	return 0;
}

static mbedtls_time_t wall_clock(mbedtls_time_t *t)
{
	struct timespec ts;
	mbedtls_time_t v;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	v = now_base + (ts.tv_sec - started.tv_sec);
	if (t)
		*t = v;
	return v;
}

/* Trust anchors stay in the file's buffer (no copies). */
static void load_ca(mbedtls_x509_crt *ca)
{
	const int fd = open(CA_FILE, O_RDONLY);
	const off_t size = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
	unsigned char *buf = size > 0 && size < 1024 * 1024 ? malloc((size_t)size) : NULL;
	size_t off = 0, got = 0, count = 0;

	if (!buf || lseek(fd, 0, SEEK_SET))
		fail("there is no list of certificate authorities on this computer");
	while (got < (size_t)size) {
		const ssize_t r = read(fd, buf + got, (size_t)size - got);

		if (r <= 0)
			fail("the list of certificate authorities cannot be read");
		got += (size_t)r;
	}
	close(fd);
	while (off + 4 <= got && buf[off] == 0x30 && buf[off + 1] == 0x82) {
		const size_t n = 4 + ((size_t)buf[off + 2] << 8 | buf[off + 3]);

		if (n > got - off)
			break;
		/* A certificate with an algorithm we lack is simply not trusted. */
		if (!mbedtls_x509_crt_parse_der_nocopy(ca, buf + off, n))
			count++;
		off += n;
	}
	if (!count)
		fail("there is no list of certificate authorities on this computer");
}

static int bio_send(void *ctx, const unsigned char *p, size_t n)
{
	const ssize_t w = send(*(int *)ctx, p, n, MSG_NOSIGNAL);

	return w < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)w;
}

static int bio_recv(void *ctx, unsigned char *p, size_t n)
{
	const ssize_t r = recv(*(int *)ctx, p, n, 0);

	return r < 0 ? MBEDTLS_ERR_NET_RECV_FAILED : (int)r;
}

static const char *why_untrusted(uint32_t flags)
{
	if (flags & (MBEDTLS_X509_BADCERT_NOT_TRUSTED | MBEDTLS_X509_BADCERT_REVOKED))
		return "the site's certificate comes from an authority this computer does not trust";
	if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH)
		return "the site's certificate belongs to a different host name";
	if (flags & MBEDTLS_X509_BADCERT_EXPIRED)
		return "the site's certificate has expired (or this computer's clock is wrong)";
	if (flags & MBEDTLS_X509_BADCERT_FUTURE)
		return "the site's certificate is not valid yet (check this computer's clock)";
	return "the site's certificate is not acceptable (weak or misused key or signature)";
}

int main(int argc, char **argv)
{
	static mbedtls_ssl_context ssl;
	static mbedtls_ssl_config conf;
	static mbedtls_x509_crt ca;
	static mbedtls_entropy_context entropy;
	static mbedtls_ctr_drbg_context drbg;
	static unsigned char buf[WEBTLS_MAX];
	struct sockaddr_in sa = { .sin_family = AF_INET };
	unsigned char probe[16];
	size_t sent = 0, len;
	int fd, rc;

	if (argc != 6)
		return 2;
	now_base = (time_t)strtoll(argv[4], NULL, 10);
	clock_gettime(CLOCK_MONOTONIC, &started);
	mbedtls_platform_set_time(wall_clock);
	if (random_bytes(probe, sizeof(probe)))
		fail("this computer has no trustworthy random number source");

	mbedtls_ssl_init(&ssl);
	mbedtls_ssl_config_init(&conf);
	mbedtls_x509_crt_init(&ca);
	mbedtls_entropy_init(&entropy);
	mbedtls_ctr_drbg_init(&drbg);
	if (psa_crypto_init() != PSA_SUCCESS ||
	    mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, NULL, 0) ||
	    mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
					MBEDTLS_SSL_PRESET_DEFAULT))
		fail("encryption could not be started");
	load_ca(&ca);
	mbedtls_ssl_conf_min_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);
	mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
	mbedtls_ssl_conf_ca_chain(&conf, &ca, NULL);
	mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
	/* The host name is what the certificate must name (and SNI). */
	if (mbedtls_ssl_setup(&ssl, &conf) || mbedtls_ssl_set_hostname(&ssl, argv[3]))
		fail("out of memory for a secure connection");

	fd = socket(AF_INET, SOCK_STREAM, 0);
	sa.sin_addr.s_addr = htonl((uint32_t)strtoul(argv[1], NULL, 10));
	sa.sin_port = htons((uint16_t)atoi(argv[2]));
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)))
		fail("connection refused");
	mbedtls_ssl_set_bio(&ssl, &fd, bio_send, bio_recv, NULL);

	while ((rc = mbedtls_ssl_handshake(&ssl))) {
		if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE)
			continue;
		if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED)
			fail(why_untrusted(mbedtls_ssl_get_verify_result(&ssl)));
		if (rc == MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION)
			fail("the server does not offer TLS 1.2 or newer");
		fail("the TLS handshake with the server failed (it must offer TLS 1.2 or newer)");
	}
	/* VERIFY_REQUIRED already refused anything else; do not rely on one check. */
	if (mbedtls_ssl_get_verify_result(&ssl))
		fail("the site's certificate was not verified");

	len = strlen(argv[5]);
	while (sent < len) {
		rc = mbedtls_ssl_write(&ssl, (const unsigned char *)argv[5] + sent, len - sent);
		if (rc > 0)
			sent += (size_t)rc;
		else if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE)
			fail("could not send the request");
	}
	for (;;) {
		rc = mbedtls_ssl_read(&ssl, buf, sizeof(buf));
		if (rc > 0)
			frame(WEBTLS_DATA, buf, (size_t)rc);
		else if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
			break;
		else if (rc == 0)
			fail("the secure connection was cut off");
		else if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE &&
			 rc != MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
			fail("the secure connection broke");
	}
	frame(WEBTLS_CLOSED, "", 0);
	return 0;
}
