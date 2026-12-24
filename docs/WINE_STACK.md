# Wine's complete stack on the Linux personality

Short spec written before the code; the code follows it. Owner decision: GUI
and console Windows programs run through Wine's own ELF side (`wine64`
loader, `ntdll.so`, `win32u.so`, `wineserver64`) plus its PE DLLs, natively
on the CPU, on top of the Linux personality. No emulator, no code copied from
other projects. MergedOS's own ntdll (`src/ntrt`) stays for the console tests.

## Delivery

- `make wine-linux` runs `apt-get download wine64 libwine libunwind8
  liblzma5`, unpacks each with `dpkg-deb -x` into its own empty directory
  under `build/wine/lx/` and packs a fixed subset (ELF loader, server,
  `ntdll.so`, `win32u.so`, the PE DLLs and NLS files a console program
  needs, `wine.inf`) into `build/wine/lx.tar`, a ustar boot module. Nothing is
  committed, nothing runs on the host. glibc comes from the sysroot.
- The module is searched like the sysroot (read-only, merged under `/`); the
  Wine prefix is `/home/user/.wine` on ramfs. Tests skip without the module.

## Kernel interfaces (tracked by logging the number of every ENOSYS)

- Files: long paths, cwd/`chdir`/`fchdir`/`getcwd`, `*at` calls with real
  dirfds, symlinks (ramfs + tar), `/dev/null`, `/dev/urandom`, `/proc/self/*`
  (maps, exe, fd), `pwrite`, `fsync`, `flock`, `utimensat`, fd table of 1024.
- Memory: refcounted frames, copy-on-write `fork`, real `MAP_SHARED` and
  `memfd_create` (shared pages, `ftruncate`), `mprotect` that splits VMAs,
  `PROT_NONE` enforced, `mremap`, `madvise`, `MAP_NORESERVE`, VMAs in a
  growable array, 128 TiB of lazily backed address space.
- Sockets: generic socket file in `kernel/socket.c` with a per-family ops
  table; `kernel/unix.c` is AF_UNIX stream/dgram, `socketpair`, bind/listen/
  accept/connect on ramfs paths, `sendmsg`/`recvmsg` with `SCM_RIGHTS`.
  AF_INET registers its own ops table later (not here).
- Readiness: `poll`/`ppoll`/`select`/`pselect6`, `epoll`, `eventfd2`.
- Signals: `SA_SIGINFO` with the full x86-64 `siginfo`/`ucontext`/`fpstate`,
  `sigaltstack`, `SA_RESTART`, CPU faults as SIGSEGV/SIGBUS/SIGFPE/SIGILL/
  SIGTRAP, `tgkill`, `rt_sigtimedwait`.
- Threads: futex `REQUEUE`/`CMP_REQUEUE`/`WAIT_BITSET`, robust lists,
  `prctl`, `sched_yield`, `setrlimit`.

## Goal and status

Goal: `wine64 cmd.exe /c echo hi` with `wineserver64` as a separate process,
run from the boot self-test (`kernel/winetest.c`, needs the Wine module and
384 MiB of RAM; `qemu -append "winetest [lxtrace] [nowine]"` runs it alone).

Done and covered by `bin/lxtest` (src/guest/lxtest.c, in the boot self-test):
copy-on-write fork, VMA memory manager (mprotect splits, PROT_NONE, mremap,
madvise, 128 TiB lazy reservations, hints honoured), memfd + MAP_SHARED,
AF_UNIX stream/dgram/socketpair/named sockets with SCM_RIGHTS, poll/ppoll/
select/pselect6/epoll/eventfd, SA_SIGINFO signals with ucontext/fpstate,
sigaltstack, faults as signals, SA_RESTART, tgkill, rt_sigtimedwait, cwd,
dirfds, symlinks, /dev and /proc/self files, 1024 descriptors.

Result: `wine64 cmd.exe /c echo hi` runs and prints `hi` in the boot self-test
(512 MiB run; counted as a real pass when the module is present). Sequence:
`zlib1.dll` placed in the new prefix's system32 (and syswow64) by the kernel
(`vfs_install_file`), `wine64 --version`, `wine64 wineboot --init` (creates the
prefix: `wineserver64` as a separate process, `services.exe`, `rundll32`
running wine.inf; must exit 0 and report the configuration as updated), then
`wine64 cmd.exe /c echo hi`.

Exit status 53 from a Wine process is 0xc0000135, STATUS_DLL_NOT_FOUND,
truncated to 8 bits by `exit_group` (the trace shows `exit_group(0xc0000135)`).
Debian's user32, wininet and dbghelp import `zlib1.dll` from libz-mingw-w64,
which is not a Wine builtin: Wine looks for it in its builtin directory only
while it bootstraps a prefix; afterwards only the Windows load path (system32,
system, windows, cwd, PATH) is searched, and wine.inf's fake-DLL list does not
copy it there. wineboot loads user32 after it has populated system32, so
without the file in place first, wineboot and then every program importing
user32 (cmd.exe) end with that status and print nothing. An earlier version of
the test copied the file with the host's `/bin/busybox` after wineboot; on a
build host without busybox the copy silently did nothing.
What the earlier `user32.dll.CreateDialogParamW` failure was: not the kernel.
user32 imports `zlib1.dll` (Debian's libz-mingw-w64), which was missing from
the module, so user32 failed to load and Wine bound a stub. `wine_pack.py` now
adds that DLL and the transitive import closure (including delay-load imports).
wine.inf's registration steps load most of Wine's DLLs, so the module carries
all of x86_64-windows (stripped, 200 MB) and the prefix holds full copies as
fake DLLs; that needs about 1 GiB of RAM.

Notes: Wine's WINEDEBUG output never appears (this Debian build has it
compiled out); `lxtrace` / `lxtrace2` on the kernel command line log opens,
execs and every syscall of wine64 / wineserver. Wine's children get /dev/null
on fds 0-1; `vfs_console_tee()` collects all console output for the check.
Not done: timerfd, robust-list handling, a real /proc beyond maps/meminfo/
cpuinfo, the 32-bit (syswow64) side.

## Optimisation round (measured on the boot self-test, 64 MiB footprint / Wine run)

- Archive index: one 64-bit path hash per regular file and directory built at
  `initrd_init`; open/stat/readlink no longer walk every tar (they were 76% of
  wineboot's CPU). Directory cursors in `struct file` make `getdents` linear
  (ramfs and archive directories).
- ramfs: exact-length names, `namelen` for lookups; the 1 KiB output capture
  buffer exists only for `task_exec` runs; `ps` history keeps no output.
- Copy-on-write ramfs files: a write of 4 KiB or more at offset 0 into an
  empty file that byte-for-byte equals the start of an archive file (module)
  file is not stored; the node references the module's bytes (`rnode.ro`).
  Appends that keep matching extend the reference. Reads, exec and private
  mmap use the module pages directly (immutable demand-paged VMA); any other
  write, truncate-up or shared mmap calls `ramfs_unshare` (full copy).
- Results: 64 MiB footprint 876 -> 872 KiB (860 before the COW code); Wine run peak 606 -> 313 MiB
  (module frames are 220 of that, the run itself 386 -> 93 MiB), boots at
  384 MiB, so the self-test runs at 512 MiB; wineboot 83 s -> 56 s here.

## 32-bit Windows programs: Wine's new WoW64 (the OS stays 64-bit)

Chosen path: Wine 9.0's WoW64 mode, not the classic wine32. The Ubuntu `wine64`
package already carries the 64-bit unix side with WoW64 support and
`wow64.dll`/`wow64win.dll`/`wow64cpu.dll`; only the 32-bit PE half is missing
from it, and `libwine:i386` (same version, same archive) has it in
`i386-windows/` (we take only those PE files, never its i386 ELF side, and
never run anything on the host). So no i386 glibc, no ia32 syscall table, no
32-bit ELF loader are needed: 32-bit code runs natively in the CPU's
compatibility submode and reaches the kernel only through Wine's 64-bit code.

Spec (what the kernel provides):
- GDT in Linux's layout: `0x23` 32-bit user code, `0x2b` user data, `0x33`
  64-bit user code (STAR user base 0x20), TSS at `0x38`, three TLS slots
  (GDT 12..14, selectors 0x63/0x6b/0x73). Wine's wow64cpu far-jumps/returns
  between `0x23` and `0x33` itself.
- `int $0x80` (DPL 3 gate): i386 `set_thread_area` / `get_thread_area` (Wine
  keeps glibc's low TCB and the 32-bit TEB in GDT TLS entries). Anything else
  is logged and answered with ENOSYS.
- Per-thread user segment state: ds/es/fs/gs selectors and the three TLS
  descriptors are saved/loaded on every switch (selector > 3: base from the
  GDT, else from the MSR), inherited by clone/fork, reset by execve;
  `arch_prctl(SET_FS/SET_GS)` zeroes the selector like Linux.
- Signals: ucontext `CSGSFS` holds the real cs/gs/fs/ss (an exception in
  32-bit code reports cs = 0x23), handlers always start in 64-bit code (cs
  0x33, ss 0x2b), `rt_sigreturn` restores cs/fs/gs and can resume in 32-bit mode.
- `MAP_32BIT`: an unhinted mapping placed below 4 GiB (hinted ones already were).

Delivery: `make wine-linux` also fetches `libwine:i386` (enables the i386 dpkg
architecture if needed; skipped with a note when unavailable) and packs the
closure of the 32-bit programs' imports into `i386-windows/` of the Wine
module (+42 MB). `wineboot` then creates `syswow64` with the 32-bit fake DLLs.

Checks: `bin/lxtest` runs 32-bit machine code (far return to 0x23, a fault in
it delivered as a signal with cs 0x23, resumed, far jump back to 0x33); the
Wine boot self-test runs `src/guest/win32_hello.exe` (built with
`i686-w64-mingw32-gcc`; prints pointer size 4 and 6*7=42) and Wine's own
32-bit `syswow64\cmd.exe /c echo hi32`.

Not done: `modify_ldt`, 32-bit ELF processes, `sysenter`/`syscall` from 32-bit
code (Wine never issues them), the prefix still needs the 32-bit `zlib1.dll`
placed in `syswow64` before wineboot (not in wine.inf's list).

## Windows on the screen: `wine [program.exe]`

In the booted OS, the shell command `wine` (default `notepad.exe`; `wine
winver.exe` works too) runs `bin/winegui.linux` (src/guest/winegui.c, in the
boot module): it starts the compositor (docs/WAYLAND.md), creates the prefix on
first use (`wineboot`, then `wineserver -w`: wine64 itself gives up waiting for
wineboot after a few minutes, which slow emulation can exceed), runs the
program with `winewayland.drv` and stops the compositor when it ends. The
window is a window of the MergedOS desktop; mouse and keyboard work.

- Module (`make wine-linux`): `winewayland.so`, libwayland-client, libffi,
  libxkbcommon, libxkbregistry (with libxml2, ICU, libstdc++) and
  `xkb/rules/evdev.xml`, FreeType (libpng, bzip2, brotli), fontconfig (expat)
  with a three-line `fonts.conf`, and Wine's own fonts. One line added to
  `wine.inf` selects the Wayland driver in new prefixes. About 290 MB.
- fontconfig is mandatory in practice: with FreeType but without fontconfig,
  Wine 9.0's win32u calls through a NULL pointer inside a `pthread_once`, the
  fault is swallowed, and every later process deadlocks on that lock.
- Kernel: `link`/`linkat` answer EPERM (no hard links in ramfs; fontconfig
  falls back). An ordinary boot no longer runs the Wine self-test (minutes);
  `selftest` and `winetest` still do.
- Check: `make test-wine-gui` (tools/wine-gui-test.py; not part of `make test`,
  about 2.5 minutes without KVM): boots with 512 MiB, types `wine`, clicks into
  Notepad, types a line and checks on screenshots that the dark glyphs appear in
  the white edit control. `WINE_SHOT=file.png` keeps the last one.
- Limits: the desktop frame is titled "Window" (Wine 9.0's driver sends no
  title) and Wine draws its own title bar inside it; Wine windows cannot be
  resized or moved by their own title bar; at most 4 windows (`MWM_MAX_WIN`);
  keys are the console's ASCII plus arrows; `modify_ldt` still missing.

## Windows Firefox: `wine firefox [url]` (partial)

**Status: the window and toolbar appear; no page is ever drawn.** The area below
the toolbar stays blank, for a local file and for `about:config` alike, so
typing a URL and loading over the network have not been tried.

What `MOZ_LOG=DocumentChannel:5` shows: the parent process loads the file and
logs `DocumentLoadListener RedirectToRealChannel`; the content process logs
`DocumentChannelChild ctor uri=file:///...start.html` but never
`RecvRedirectToRealChannel`, which follows on a Linux host with the same build
and Wine 9.0 (where the page renders). The cause is not known.

- Build: `make firefox` fetches Firefox 153.9.0 ESR win-64 from conda-forge (a
  **community build**, not Mozilla's; ftp.mozilla.org was not reachable), checks
  its SHA-256 and packs `build/firefox/firefox.tar` (43 files, about 290 MB).
  Updater, crash reporter, installer and ML libraries are left out
  (tools/firefox_pack.py). Normal builds and tests do not need it.
- `cryptbase.dll` (src/winshim/) supplies the one export Wine 9.0 lacks.
- **The Firefox sandboxes are disabled** (`MOZ_DISABLE_*_SANDBOX`, winegui.c):
  do not point it at untrusted pages. src/firefox/mergedos.js selects software
  rendering, one content process, no first-run pages and no background traffic.
- Memory: peak 1.8 GiB in use on a 3 GiB machine, 590 MiB of it the boot
  modules (Wine, sysroot, Firefox). Smaller machines were not tried.
- Check: `make test-firefox` (tools/firefox-test.py, not part of `make test`)
  boots with 3 GiB and checks only that the browser window and its toolbar are
  painted; `FIREFOX_SHOT=file.png` keeps a screenshot.
