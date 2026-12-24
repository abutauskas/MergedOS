/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Boot self-test for Wine's own Linux stack (docs/WINE_STACK.md): the
 * unmodified wine64 loader, ntdll.so and wineserver64 from the Wine module,
 * running natively on the Linux personality. Skipped without the module.
 */
#include <mergedos/kernel.h>
#include <mergedos/compat.h>
#include <mergedos/initrd.h>
#include <mergedos/mm.h>
#include <mergedos/boot.h>
#include <mergedos/task.h>
#include <mergedos/vfs.h>
#include <mergedos/sched.h>
#include <mergedos/lxsys.h>

#define TEE_CAP (32u << 10)     /* console output of one run, Wine's messages included */

int wine_boot_check(void)
{
	static const char *const env[] = {
		"PATH=/usr/lib/wine:/bin", "HOME=/home/user", "TERM=dumb",
		"WINEPREFIX=/home/user/.wine", "WINESERVER=/usr/lib/wine/wineserver64",
		"LD_LIBRARY_PATH=/lib/x86_64-linux-gnu:/lib:/lib64",
		"WINEDEBUG=err+all,fixme-all", "WINEDLLOVERRIDES=winemenubuilder.exe=d",
		NULL,
	};
	static const struct {
		const char *argv[8];
		const char *expect;
	} runs[] = {
		{ { "wine64", "--version", NULL }, "wine-9" },
		{ { "wine64", "wineboot", "--init", NULL }, "has been updated" },     /* prefix creation */
		{ { "wine64", "cmd.exe", "/c", "echo", "hi", NULL }, "hi\r\n" },
		{ { "wine64", "c:\\win32_hello.exe", NULL }, "pointer size 4, 6*7=42" },   /* WoW64 */
		{ { "wine64", "c:\\windows\\syswow64\\cmd.exe", "/c", "echo", "hi32", NULL }, "hi32" },
	};
	const u8 *img;
	size_t len;
	int failures = 0;

	if (boot_cmdline_get("lxtrace", NULL, 0)) {     /* development: log opens and every syscall of wine64 */
		vfs_debug = true;
		lx_trace_name = "wine64";
	}
	if (boot_cmdline_get("lxtrace2", NULL, 0))
		lx_trace_name = "wineserver";
	task_set_tick_limit(0);                 /* daemons must not be stopped by the CPU budget */
	if (initrd_find("usr/lib/wine/wine64", &img, &len)) {
		kprintf("[wine] wine64 loader     skipped (no Wine module; make wine-linux)\n");
		return 0;
	}
	if (boot_cmdline_get("lxtrace", NULL, 0)) {
		static const char *const eargv[] = { "busybox", "env", NULL };
		struct exec_report er = { 0 };

		task_exec_argv("/bin/busybox", eargv, env, &er);
	}
	bool have32 = !initrd_find("bin/win32_hello.exe", &img, &len) && len &&
		      !initrd_find("usr/lib/x86_64-linux-gnu/wine/i386-windows/kernel32.dll", &img, &len);

	/*
	 * Debian's user32 (and wininet, dbghelp, ...) import zlib1.dll from
	 * libz-mingw-w64, which is not a Wine builtin: once the prefix exists the
	 * loader searches only the Windows load path, where nothing provides it, and
	 * the import fails with STATUS_DLL_NOT_FOUND (exit status 0xc0000135, seen
	 * as 53). wineboot itself loads user32 after it has populated system32, so
	 * the library goes into the new prefix before wineboot runs.
	 */
	if (vfs_install_file("/usr/lib/x86_64-linux-gnu/wine/x86_64-windows/zlib1.dll",
			     "/home/user/.wine/drive_c/windows/system32/zlib1.dll") ||
	    (have32 && vfs_install_file("/usr/lib/x86_64-linux-gnu/wine/i386-windows/zlib1.dll",
					"/home/user/.wine/drive_c/windows/syswow64/zlib1.dll"))) {
		kprintf("[wine]   cannot install zlib1.dll into the prefix  FAILED\n");
		return 1;
	}

	for (unsigned i = 0; i < ARRAY_SIZE(runs); i++) {
		struct exec_report rep = { 0 };
		char *tee = kzalloc(TEE_CAP);

		if (i == 3 && !have32) {
			kprintf("[wine] wow64                  skipped (no i386-windows DLLs or 32-bit test program)\n");
			kfree(tee);
			break;
		}
		if (i == 3 && boot_cmdline_get("lxtrace32", NULL, 0)) {
			vfs_debug = true;
			lx_trace_name = "wine64";
		}
		if (i == 3 && vfs_install_file("/bin/win32_hello.exe", "/home/user/.wine/drive_c/win32_hello.exe"))
			kprintf("[wine]   cannot copy win32_hello.exe into the prefix\n");
		int rc;
		bool ok;

		vfs_console_tee(tee, tee ? TEE_CAP : 0);
		rc = task_exec_argv("/usr/lib/wine/wine64", runs[i].argv, env, &rep);
		vfs_console_tee(NULL, 0);
		ok = !rc && rep.exit_code == 0 && !rep.faulted &&
		     (mos_memstr(rep.out, rep.out_len, runs[i].expect) ||
		      (tee && mos_memstr(tee, strlen(tee), runs[i].expect)));
		kfree(tee);

		struct pmm_stats st;

		pmm_get_stats(&st);
		kprintf("[wine] %-10s %-12s %llu syscalls (%llu unknown), %u pages, exit %d  %s\n",
			runs[i].argv[0], runs[i].argv[1], (unsigned long long)rep.syscalls,
			(unsigned long long)rep.unknown_syscalls, rep.pages, rc ? rc : rep.exit_code,
			ok ? "OK" : "FAILED");
		kprintf("[wine]   RAM in use %llu MiB, peak %llu MiB, %llu ticks\n",
			(unsigned long long)(st.usable_frames - st.free_frames) >> 8,
			(unsigned long long)st.peak_used_frames >> 8, (unsigned long long)time_ticks());
		if (!ok)
			kprintf("[wine]   output: %s\n", rep.out);
		failures += !ok;
		if (!ok)
			break;
	}
	if (failures && boot_cmdline_get("lxtrace", NULL, 0)) {      /* show what the prefix looks like */
		static const char *const ls[] = { "busybox", "ls", "-la", "/home/user/.wine/drive_c/windows/system32", NULL };
		struct exec_report er = { 0 };

		task_exec_argv("/bin/busybox", ls, env, &er);
	}
	return failures;
}

/* Kernel interfaces Wine relies on, exercised by a static musl program (src/guest/lxtest.c). */
int lxtest_boot_check(void)
{
	static const char *const env[] = { "PATH=/bin", "HOME=/home/user", NULL };
	static const char *const argv[] = { "lxtest", NULL };
	struct exec_report rep = { 0 };
	const u8 *img;
	size_t len;
	int rc;
	bool ok;

	if (initrd_find("bin/lxtest", &img, &len) || !len) {
		kprintf("[lx] lxtest              skipped (built without musl-gcc, or no sysroot)\n");
		return 0;
	}
	rc = task_exec_argv("/bin/lxtest", argv, env, &rep);
	ok = !rc && rep.exit_code == 0 && !rep.faulted && mos_memstr(rep.out, rep.out_len, "lxtest: OK");
	kprintf("[lx] lxtest              %llu syscalls, exit %d  %s\n", (unsigned long long)rep.syscalls,
		rc ? rc : rep.exit_code, ok ? "OK" : "FAILED");
	if (!ok)
		kprintf("[lx]   output: %s\n", rep.out);
	return !ok;
}
