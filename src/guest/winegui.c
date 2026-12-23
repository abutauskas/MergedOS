/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * winegui.linux - what the shell's `wine [program]` runs. Static, raw Linux
 * system calls. It starts the Wayland compositor (/bin/wl_comp.linux) unless
 * one is listening, creates the Wine prefix on first use, runs the program
 * with wine64 and stops the compositor it started (docs/WINE_STACK.md).
 */
#include <stddef.h>
#include <stdint.h>

#define WINE   "/usr/lib/wine/wine64"
#define WINESERVER "/usr/lib/wine/wineserver64"
#define DLLS   "/usr/lib/x86_64-linux-gnu/wine/"
#define PREFIX "/home/user/.wine"
#define SOCKET "/tmp/wayland-0"
#define FIREFOX "/usr/lib/firefox/firefox.exe"  /* make firefox */
#define FIREFOX_HOME "file:///Z:/usr/share/mergedos/start.html"

enum { SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3, SYS_socket = 41,
       SYS_connect = 42, SYS_nanosleep = 35, SYS_fork = 57, SYS_execve = 59, SYS_exit = 60,
       SYS_wait4 = 61, SYS_kill = 62, SYS_access = 21, SYS_mkdir = 83 };

#define WINE_ARGS 16

struct sockaddr_un { uint16_t family; char path[108]; };

static long sys(long n, long a, long b, long c)
{
	register long r10 __asm__("r10") = 0;
	long ret;

	__asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10)
			 : "rcx", "r11", "memory");
	return ret;
}
#define SYS(n, a, b, c) sys(n, (long)(a), (long)(b), (long)(c))

static char *wine_env[] = {
	"PATH=/usr/lib/wine:/bin", "HOME=/home/user", "TERM=dumb", "WINEPREFIX=" PREFIX,
	"WINESERVER=/usr/lib/wine/wineserver64",
	"LD_LIBRARY_PATH=/lib/x86_64-linux-gnu:/lib:/lib64", "WINEDEBUG=err+all,fixme-all",
	"WINEDLLOVERRIDES=winemenubuilder.exe=d", "XDG_RUNTIME_DIR=/tmp",
	"WAYLAND_DISPLAY=wayland-0",
	/* Firefox's Windows sandbox and crash reporter need more of Windows than
	 * Wine has; docs/WINE_STACK.md says what that costs. */
	"MOZ_DISABLE_CONTENT_SANDBOX=1", "MOZ_DISABLE_GMP_SANDBOX=1",
	"MOZ_DISABLE_GPU_SANDBOX=1", "MOZ_DISABLE_RDD_SANDBOX=1",
	"MOZ_DISABLE_SOCKET_PROCESS_SANDBOX=1", "MOZ_DISABLE_UTILITY_SANDBOX=1",
	"MOZ_CRASHREPORTER_DISABLE=1", NULL,
};

/*
 * No OpenGL or Direct3D under Firefox (there is no GPU): without these it
 * renders in software at once instead of probing them again and again.
 */
static void set_overrides(void)
{
	for (int i = 0; wine_env[i]; i++)
		if (wine_env[i][0] == 'W' && wine_env[i][4] == 'D' && wine_env[i][5] == 'L')
			wine_env[i] = "WINEDLLOVERRIDES=winemenubuilder.exe,opengl32,d3d11,dxgi,wined3d=d";
}

static void say(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	SYS(SYS_write, 1, s, n);
}

static long spawn(const char *path, char *const argv[])
{
	const long pid = SYS(SYS_fork, 0, 0, 0);

	if (pid == 0) {
		SYS(SYS_execve, path, argv, wine_env);
		SYS(SYS_exit, 127, 0, 0);
	}
	return pid;
}

/* Exit status of a child, -1 if it did not run or died on a signal. */
static int finish(long pid)
{
	int status = 0;

	if (pid < 0 || SYS(SYS_wait4, pid, &status, 0) != pid || (status & 0x7f))
		return -1;
	return (status >> 8) & 0xff;
}

static int listening(void)
{
	struct sockaddr_un sa = { 1, SOCKET };
	const long fd = SYS(SYS_socket, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
	const int up = fd >= 0 && SYS(SYS_connect, fd, &sa, sizeof(sa)) == 0;

	SYS(SYS_close, fd, 0, 0);
	return up;
}

static int copy_file(const char *from, const char *to)
{
	static char buf[64 << 10];
	const long in = SYS(SYS_open, from, 0, 0);
	const long out = in < 0 ? -1 : SYS(SYS_open, to, 0x241 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
	long n = -1;

	while (out >= 0 && (n = SYS(SYS_read, in, buf, sizeof(buf))) > 0)
		if (SYS(SYS_write, out, buf, n) != n) {
			n = -1;
			break;
		}
	SYS(SYS_close, out, 0, 0);
	SYS(SYS_close, in, 0, 0);
	return n ? -1 : 0;
}

/*
 * user32 imports zlib1.dll, which is not a Wine builtin: it has to be in the
 * prefix before wineboot loads user32 (see kernel/winetest.c).
 */
static int make_prefix(void)
{
	static const char *const dirs[] = { PREFIX, PREFIX "/drive_c", PREFIX "/drive_c/windows",
		PREFIX "/drive_c/windows/system32", PREFIX "/drive_c/windows/syswow64" };
	char *const argv[] = { "wine64", "wineboot", "--init", NULL };
	char *const wait_argv[] = { "wineserver", "-w", NULL };
	const int have32 = SYS(SYS_access, DLLS "i386-windows/zlib1.dll", 0, 0) == 0;

	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]) - !have32; i++)
		SYS(SYS_mkdir, dirs[i], 0755, 0);
	if (copy_file(DLLS "x86_64-windows/zlib1.dll", PREFIX "/drive_c/windows/system32/zlib1.dll") ||
	    (have32 && copy_file(DLLS "i386-windows/zlib1.dll",
				 PREFIX "/drive_c/windows/syswow64/zlib1.dll")))
		return -1;
	say("winegui: creating the Wine prefix (first run only, this takes a while)\n");
	/*
	 * The exit status is not the verdict: wine64 stops waiting for its own
	 * wineboot after a few minutes, which a slow (emulated) CPU exceeds,
	 * while wineboot carries on. `wineserver -w` returns once every Wine
	 * process has ended; then system32 shows whether the prefix is there.
	 */
	(void)finish(spawn(WINE, argv));
	(void)finish(spawn(WINESERVER, wait_argv));
	return SYS(SYS_access, PREFIX "/drive_c/windows/system32/kernel32.dll", 0, 0) ? -1 : 0;
}

static int same(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

/* `args` is the program and its arguments, NULL-terminated. */
static int run(char **args)
{
	char *const comp_argv[] = { "wl_comp", SOCKET, NULL };
	char *wine_argv[WINE_ARGS + 1] = { "wine64" };
	const char *prog = args[0];
	long comp = 0;
	int n;
	int rc;

	if (SYS(SYS_access, WINE, 0, 0)) {
		say("winegui: no Wine module (make wine-linux)\n");
		return 1;
	}
	if (same(prog, "firefox") || same(prog, "firefox.exe")) {
		if (SYS(SYS_access, FIREFOX, 0, 0)) {
			say("winegui: no Firefox module (make firefox)\n");
			return 1;
		}
		prog = FIREFOX;
	}
	wine_argv[1] = (char *)prog;
	n = 2;
	if (same(prog, FIREFOX)) {
		/* Its launcher process otherwise exits at once, and we would stop the compositor. */
		wine_argv[n++] = "--wait-for-browser";
		set_overrides();
		if (!args[1])
			wine_argv[n++] = FIREFOX_HOME;
	}
	for (int i = 1; args[i] && n < WINE_ARGS; i++)
		wine_argv[n++] = args[i];
	if (!listening()) {
		const struct { long sec, nsec; } tick = { 0, 100 * 1000 * 1000 };

		comp = spawn("/bin/wl_comp.linux", comp_argv);
		for (int i = 0; i < 300 && !listening(); i++)
			SYS(SYS_nanosleep, &tick, 0, 0);
		if (!listening()) {
			say("winegui: the compositor did not start (no desktop?)\n");
			return 1;
		}
	}
	if (SYS(SYS_access, PREFIX "/drive_c/windows/system32/kernel32.dll", 0, 0) && make_prefix()) {
		say("winegui: cannot create the Wine prefix\n");
		rc = 1;
	} else {
		say("winegui: starting ");
		say(prog);
		say("\n");
		rc = finish(spawn(WINE, wine_argv));
		say("winegui: the program ended\n");
	}
	if (comp > 0) {
		SYS(SYS_kill, comp, 9, 0);
		finish(comp);
	}
	return rc;
}

__attribute__((used)) static void c_main(long *sp)
{
	const int argc = (int)sp[0];
	char **argv = (char **)(sp + 1);

	static char *notepad[] = { "notepad.exe", NULL };

	SYS(SYS_exit, run(argc > 1 && argv[1][0] ? argv + 1 : notepad), 0, 0);
	for (;;)
		;
}

__asm__(".text\n.globl _start\n_start:\n\tmov %rsp, %rdi\n\tand $-16, %rsp\n\tcall c_main\n");
