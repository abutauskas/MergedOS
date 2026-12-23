/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * One GET over the network stack as a state machine: br_fetch_pump() does what
 * can be done now and returns, so a slow server never stops the desktop.
 */
#include "browser/browser.h"

#define DNS_RETRY_MS   1500
#define DNS_MS         6000
#define CONNECT_MS     10000
#define IDLE_MS        15000
#define TOTAL_MS       60000

static void lock(const struct br_fetch *f)
{
	if (f->net->lock)
		f->net->lock(f->net->ctx);
}

static void unlock(const struct br_fetch *f)
{
	if (f->net->unlock)
		f->net->unlock(f->net->ctx);
}

static void drop(struct br_fetch *f)
{
	if (!f->sock)
		return;
	lock(f);
	ns_sock_close(f->sock);
	unlock(f);
	f->sock = NULL;
}

void br_fetch_cancel(struct br_fetch *f)
{
	drop(f);
	f->state = BF_IDLE;
}

static void stop(struct br_fetch *f, const char *error)
{
	drop(f);
	f->error = error;
	f->state = error ? BF_ERROR : BF_DONE;
}

static void begin(struct br_fetch *f, u64 now)
{
	br_resp_init(&f->resp, f->resp.body, f->resp.cap);
	f->error = NULL;
	f->req_sent = 0;
	f->req_len = 0;
	if (f->url.scheme != BR_HTTP) {
		stop(f, f->url.scheme == BR_HTTPS ? "https" : "not a web address");
		return;
	}
	if (!f->net->ns) {
		stop(f, "there is no network");
		return;
	}
	if (f->net->start)
		f->net->start(f->net->ctx);
	f->state = BF_NET;
	f->deadline = now + 12000;
}

void br_fetch_start(struct br_fetch *f, const struct br_net *net, const struct br_url *u,
		    u8 *buf, u32 cap, u64 now)
{
	br_fetch_cancel(f);
	f->net = net;
	f->url = *u;
	f->start = now;
	f->redirects = 0;
	f->resp.body = buf;
	f->resp.cap = cap;
	begin(f, now);
}

static void dns_send(struct br_fetch *f, u64 now)
{
	u8 q[300];
	const int n = br_dns_query(q, sizeof(q), f->dns_id, f->url.host);

	if (n < 0) {
		stop(f, "bad host name");
		return;
	}
	lock(f);
	(void)ns_sendto(f->sock, q, (u32)n, f->net->ns->dns[0], 53);
	unlock(f);
	f->retry = now + DNS_RETRY_MS;
}

static void connect_to(struct br_fetch *f, u64 now)
{
	int rc = -MERR_NOBUFS;

	drop(f);
	lock(f);
	f->sock = ns_sock_new(f->net->ns, NS_STREAM);
	if (f->sock)
		rc = ns_connect(f->sock, f->ip, f->url.port);
	unlock(f);
	if (rc && rc != -MERR_INPROGRESS) {
		stop(f, "cannot connect");
		return;
	}
	f->state = BF_CONNECT;
	f->deadline = now + CONNECT_MS;
}

/* The network is up (or not needed): resolve the name. */
static void resolve(struct br_fetch *f, u64 now)
{
	if (br_parse_ip(f->url.host, &f->ip)) {
		connect_to(f, now);
		return;
	}
	if (!strcmp(f->url.host, "localhost")) {
		f->ip = IP4(127, 0, 0, 1);
		connect_to(f, now);
		return;
	}
	if (!f->net->ns->dns[0]) {
		stop(f, "no name server (is the network connected?)");
		return;
	}
	lock(f);
	f->sock = ns_sock_new(f->net->ns, NS_DGRAM);
	if (f->sock && ns_bind(f->sock, 0, 0)) {
		ns_sock_close(f->sock);
		f->sock = NULL;
	}
	f->dns_id = (u16)ns_rand(f->net->ns);
	unlock(f);
	if (!f->sock) {
		stop(f, "out of sockets");
		return;
	}
	f->state = BF_DNS;
	f->deadline = now + DNS_MS;
	dns_send(f, now);
}

static void redirect(struct br_fetch *f, u64 now)
{
	struct br_url next;

	if (++f->redirects > BR_REDIRECTS) {
		stop(f, "too many redirects");
		return;
	}
	if (br_url_parse(&next, &f->url, f->resp.location) ||
	    (next.scheme != BR_HTTP && next.scheme != BR_HTTPS)) {
		stop(f, "bad redirect");
		return;
	}
	drop(f);
	f->url = next;
	begin(f, now);
}

static void receive(struct br_fetch *f, u64 now)
{
	for (int i = 0; i < 24 && !f->resp.done; i++) {
		long n;

		lock(f);
		n = ns_recv(f->sock, f->in, sizeof(f->in), false);
		unlock(f);
		if (n > 0) {
			br_resp_feed(&f->resp, f->in, (size_t)n);
			f->deadline = now + IDLE_MS;
		} else if (n == -MERR_AGAIN) {
			break;
		} else if (!n) {
			br_resp_eof(&f->resp);
		} else {
			stop(f, "the connection was reset");
			return;
		}
	}
	/* A redirect needs only its headers. */
	if ((f->resp.status == 301 || f->resp.status == 302 || f->resp.status == 303 ||
	     f->resp.status == 307 || f->resp.status == 308) && f->resp.location[0])
		redirect(f, now);
	else if (f->resp.done)
		stop(f, f->resp.error);
}

enum br_fetch_state br_fetch_pump(struct br_fetch *f, u64 now)
{
	u32 ev;

	if (f->state == BF_IDLE || f->state >= BF_DONE)
		return f->state;
	if (now - f->start > TOTAL_MS) {
		stop(f, "the server is too slow");
		return f->state;
	}
	switch (f->state) {
	case BF_NET:
		/* Loopback needs no adapter; everything else needs an address. */
		if (f->net->ns->ip || !strcmp(f->url.host, "localhost") ||
		    !mos_strncasecmp(f->url.host, "127.", 4))
			resolve(f, now);
		else if (now >= f->deadline || !f->net->ns->dev)
			stop(f, "the network is not connected");
		break;
	case BF_DNS: {
		u8 r[512];
		u32 from = 0, ip = 0;
		u16 port = 0;
		long n;

		lock(f);
		n = ns_recvfrom(f->sock, r, sizeof(r), false, &from, &port);
		unlock(f);
		if (n > 0 && from == f->net->ns->dns[0] && port == 53 &&
		    !br_dns_reply(r, (size_t)n, f->dns_id, &ip)) {
			f->ip = ip;
			connect_to(f, now);
		} else if (n > 0 && from == f->net->ns->dns[0] && n >= 12 && net_get16(r) == f->dns_id) {
			stop(f, "the host name was not found");
		} else if (now >= f->deadline) {
			stop(f, "the name server does not answer");
		} else if (now >= f->retry) {
			dns_send(f, now);
		}
		break;
	}
	case BF_CONNECT:
		lock(f);
		ev = ns_poll(f->sock);
		unlock(f);
		if (ev & (NS_POLLERR | NS_POLLHUP)) {
			stop(f, "connection refused");
		} else if (ev & NS_POLLOUT) {
			const int n = br_http_request(&f->url, f->req, sizeof(f->req));

			if (n < 0) {
				stop(f, "address too long");
				break;
			}
			f->req_len = (u32)n;
			f->state = BF_SEND;
			f->deadline = now + IDLE_MS;
		} else if (now >= f->deadline) {
			stop(f, "the server does not answer");
		}
		break;
	case BF_SEND: {
		long n;

		lock(f);
		n = ns_send(f->sock, f->req + f->req_sent, f->req_len - f->req_sent);
		unlock(f);
		if (n > 0)
			f->req_sent += (u32)n;
		else if (n != -MERR_AGAIN || now >= f->deadline)
			stop(f, "could not send the request");
		if (f->state == BF_SEND && f->req_sent == f->req_len)
			f->state = BF_RECV;
		break;
	}
	case BF_RECV:
		receive(f, now);
		if (f->state == BF_RECV && now >= f->deadline)
			stop(f, "the server stopped answering");
		break;
	default:
		break;
	}
	return f->state;
}
