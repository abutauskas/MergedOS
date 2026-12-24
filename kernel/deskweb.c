/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Pocket Web on the desktop. About 3 MiB of frames are taken when the window
 * opens and returned when it closes; loading is a state machine pumped by the
 * desktop thread every 20 ms, so a slow server never stops the desktop.
 */
#include <mergedos/kernel.h>
#include <mergedos/entropy.h>
#include <mergedos/task.h>
#include <mergedos/console.h>
#include <mergedos/io.h>
#include <mergedos/mm.h>
#include <mergedos/sched.h>
#include <mergedos/vfs.h>
#include "deskweb.h"
#include "kernel/net/netdrv.h"

#define PAGES ((BR_ARENA_SIZE + PAGE_SIZE - 1) / PAGE_SIZE)

static struct browser *br;
static u64 arena;
static u64 irq_flags;
static char title[112];
static bool link_logged;
/* Keys typed while the window has the focus, from whoever polls the console. */
static int keys[64];
static volatile u32 key_head, key_tail;

static void net_lock(void *ctx)
{
	(void)ctx;
	irq_flags = irq_save();
	net_enter();
}

static void net_unlock(void *ctx)
{
	(void)ctx;
	irq_restore(irq_flags);
}

static void net_up(void *ctx)
{
	(void)ctx;
	net_start_async();
}

static bool read_file(void *ctx, const char *path, u8 *buf, size_t cap, size_t *len)
{
	const u8 *data;
	const u64 f = irq_save();       /* a RAM file must not move under the copy */
	const int rc = vfs_image(path, &data, len);

	(void)ctx;
	if (!rc)
		memcpy(buf, data, MOS_MIN(*len, cap));
	irq_restore(f);
	return !rc;
}

/*
 * TLS lives in ring 3: /bin/webtls does one request and writes what it
 * decrypts into a pipe whose read end is here.
 */
#define WEBTLS "/bin/webtls"

static struct file *tls_pipe;
static int tls_pid;

static const char *secure_open(void *ctx, u32 ip, u16 port, const char *host, const char *request)
{
	const u64 now = rtc_unix_time();
	char a[12], p[8], t[24];
	const char *argv[] = { "webtls", a, p, host, t, request, NULL };
	const u8 *img;
	struct file *out;
	size_t len;
	u64 flags;
	int rc;

	(void)ctx;
	if (!entropy_trusted())
		return "this computer has no trustworthy random number source (RDRAND or virtio-rng), "
		       "so it cannot make a secure connection";
	if (vfs_image(&WEBTLS[1], &img, &len))
		return "this computer has no TLS support (/bin/webtls is not installed)";
	if (!now)
		return "the clock cannot be read, so certificates cannot be checked";
	ksnprintf(a, sizeof(a), "%u", ip);
	ksnprintf(p, sizeof(p), "%u", port);
	ksnprintf(t, sizeof(t), "%llu", (unsigned long long)now);
	flags = irq_save();
	rc = vfs_kernel_pipe(&tls_pipe, &out);
	if (!rc) {
		rc = task_spawn(WEBTLS, argv, out);
		if (rc < 0) {
			file_put(tls_pipe);
			tls_pipe = NULL;
		} else {
			tls_pid = rc;
		}
	}
	irq_restore(flags);
	return rc < 0 ? "not enough memory for a secure connection" : NULL;
}

static long secure_read(void *ctx, u8 *buf, size_t cap)
{
	u64 flags;
	long n;

	(void)ctx;
	flags = irq_save();
	n = vfs_kernel_read(tls_pipe, buf, cap);
	irq_restore(flags);
	if (n == -MERR_AGAIN)
		thread_yield();         /* let the helper fill the pipe again */
	return n;
}

static void secure_close(void *ctx)
{
	const u64 flags = irq_save();
	struct task *t = task_find(tls_pid);

	(void)ctx;
	if (t)
		task_signal(t, 9);
	file_put(tls_pipe);
	tls_pipe = NULL;
	tls_pid = 0;
	irq_restore(flags);
}

static void log_line(void *ctx, const char *msg)
{
	(void)ctx;
	console_trace("\n[browser] ");
	console_trace(msg);
	console_trace("\n");
}

static const struct br_host host = {
	.net = { .ns = &net_stack, .lock = net_lock, .unlock = net_unlock, .start = net_up,
		 .secure_open = secure_open, .secure_read = secure_read, .secure_close = secure_close },
	.read_file = read_file,
	.log = log_line,
};

bool deskweb_start(int scale)
{
	if (br)
		return true;
	arena = pmm_alloc_contig(PAGES);
	if (!arena)
		return false;
	br = br_init(phys_to_virt(arena), PAGES * PAGE_SIZE, &host, scale);
	key_head = key_tail = 0;
	return br != NULL;
}

static int web_win;
static struct desk_rect web_rect;

void deskweb_attach(int win, struct desk_rect content, const char *address)
{
	web_win = win;
	web_rect = content;
	br_pump(br, time_ticks() * (1000 / SCHED_HZ));
	if (address || !br_url(br)[0])
		br_go(br, address ? address : "about:home");
}

void deskweb_close(void)
{
	if (!br)
		return;
	br_close(br);
	br = NULL;
	web_win = 0;
	pmm_free_contig(arena, PAGES);
	log_line(NULL, "closed, memory returned");
}

bool deskweb_owns(struct desktop *d, int win)
{
	const struct desk_window *w = desktop_window(d, win);

	return br && w && w->kind == DESK_WIN_BROWSER;
}

const char *deskweb_title(void)
{
	ksnprintf(title, sizeof(title), "Pocket Web%s%s", br && br_title(br) ? " - " : "",
		  br && br_title(br) ? br_title(br) : "");
	return title;
}

static void cv_fill(void *ctx, int x, int y, int w, int h, u32 rgb)
{
	(void)ctx;
	desktop_cfill(x, y, w, h, rgb);
}

static void cv_text(void *ctx, int x, int y, const char *s, u32 rgb, int scale)
{
	(void)ctx;
	desktop_ctext(x, y, s, rgb, scale);
}

static void cv_image(void *ctx, int x, int y, int w, int h, const u8 *rgb, int iw, int ih)
{
	(void)ctx;
	desktop_cimage(rgb, iw, ih, (struct desk_rect){ x, y, w, h });
}

void deskweb_paint(struct desk_rect content)
{
	static const struct br_canvas canvas = { NULL, cv_fill, cv_text, cv_image };
	int x, y;

	web_rect = content;
	br_paint(br, &canvas, content.x, content.y, content.w, content.h);
	/* Where the first link is, for test rigs that click it. */
	if (!br_loading(br) && !link_logged && br_first_link(br, &x, &y)) {
		char line[48];

		ksnprintf(line, sizeof(line), "link %d %d", content.x + x, content.y + y);
		log_line(NULL, line);
		link_logged = true;
	}
}

bool deskweb_click(int x, int y)
{
	if (!br)
		return false;
	link_logged = false;
	return br_click(br, x, y);
}

bool deskweb_key(int c)
{
	if (key_head - key_tail < ARRAY_SIZE(keys)) {
		keys[key_head % ARRAY_SIZE(keys)] = c;
		key_head++;
	}
	return true;
}

bool deskweb_service(void)
{
	bool dirty = false;

	if (!br)
		return false;
	while (key_tail != key_head) {
		const int c = keys[key_tail % ARRAY_SIZE(keys)];

		key_tail++;
		link_logged = false;
		dirty |= br_key(br, c);
	}
	return br_pump(br, time_ticks() * (1000 / SCHED_HZ)) || dirty;
}
