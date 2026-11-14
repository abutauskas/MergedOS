/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The i386 system-call gate (int $0x80) and the pieces of 32-bit support the OS
 * keeps in the kernel for Wine's WoW64: 32-bit code runs natively in long
 * mode's compatibility submode (code segment 0x23); it reaches the kernel only
 * through Wine's own 64-bit code (a far jump back to 0x33), so the gate only
 * needs set_thread_area / get_thread_area (a GDT TLS entry per thread) and
 * modify_ldt as an error. docs/WINE_STACK.md, WoW64.
 */
#include <mergedos/kernel.h>
#include <mergedos/cpu.h>
#include <mergedos/sched.h>
#include <mergedos/task.h>

int abi_errno_linux(int merr);

#define I386_NR_MODIFY_LDT   123
#define I386_NR_SET_THREAD_AREA 243
#define I386_NR_GET_THREAD_AREA 244

struct user_desc {                      /* Linux's i386 struct user_desc */
	u32 entry_number, base_addr, limit, flags;
};
#define UD_SEG32      (1u << 0)
#define UD_CONTENTS   (3u << 1)
#define UD_RO         (1u << 3)
#define UD_PAGES      (1u << 4)
#define UD_NOTPRESENT (1u << 5)
#define UD_USEABLE    (1u << 6)
#define UD_LM         (1u << 7)

static u64 desc_make(const struct user_desc *u)
{
	u64 type = ((u->flags & UD_CONTENTS) >> 1 << 2) | ((u64)!(u->flags & UD_RO) << 1) | 1;
	u64 access = (u->flags & UD_NOTPRESENT ? 0 : 0x80) | 0x60 | 0x10 | type;
	u64 fl = (u->flags & UD_USEABLE ? 1 : 0) | (u->flags & UD_LM ? 2 : 0) | (u->flags & UD_SEG32 ? 4 : 0) |
		 (u->flags & UD_PAGES ? 8 : 0);

	return (u->limit & 0xFFFFULL) | ((u64)(u->base_addr & 0xFFFFFF) << 16) | (access << 40) |
	       ((u64)((u->limit >> 16) & 0xF) << 48) | (fl << 52) | ((u64)(u->base_addr >> 24) << 56);
}

static long set_thread_area(struct task *t, struct thread *th, u64 uaddr)
{
	struct user_desc u;
	unsigned i;

	if (uaccess_copy_in(t, &u, uaddr, sizeof(u)))
		return -MERR_FAULT;
	if (u.entry_number == 0xFFFFFFFFu) {
		for (i = 0; i < TLS_ENTRIES && th->tls[i]; i++)
			;
		if (i == TLS_ENTRIES)
			return -MERR_SRCH;       /* ESRCH: no free slot */
	} else if (u.entry_number >= TLS_FIRST && u.entry_number < TLS_FIRST + TLS_ENTRIES) {
		i = u.entry_number - TLS_FIRST;
	} else {
		return -MERR_INVAL;
	}
	u.entry_number = TLS_FIRST + i;
	th->tls[i] = (u.base_addr == 0 && u.limit == 0 && (u.flags & (UD_SEG32 | UD_CONTENTS | UD_PAGES | UD_NOTPRESENT |
				UD_USEABLE | UD_LM)) == UD_NOTPRESENT) || (!u.base_addr && !u.limit && !u.flags) ?
		     0 : desc_make(&u);
	cpu_set_tls(th->tls);
	if (uaccess_copy_out(t, uaddr, &u, sizeof(u)))
		return -MERR_FAULT;
	return 0;
}

static long get_thread_area(struct task *t, struct thread *th, u64 uaddr)
{
	struct user_desc u;
	unsigned i;
	u64 d;

	if (uaccess_copy_in(t, &u, uaddr, sizeof(u)))
		return -MERR_FAULT;
	if (u.entry_number < TLS_FIRST || u.entry_number >= TLS_FIRST + TLS_ENTRIES)
		return -MERR_INVAL;
	i = u.entry_number - TLS_FIRST;
	d = th->tls[i];
	u.base_addr = (u32)(((d >> 16) & 0xFFFFFF) | ((d >> 56) << 24));
	u.limit = (u32)((d & 0xFFFF) | (((d >> 48) & 0xF) << 16));
	u.flags = (u32)(((d >> 54) & 1 ? UD_SEG32 : 0) | ((d >> 55) & 1 ? UD_PAGES : 0) |
			((d >> 52) & 1 ? UD_USEABLE : 0) | ((d >> 53) & 1 ? UD_LM : 0) |
			(((d >> 42) & 3) << 1 & UD_CONTENTS) | (((d >> 41) & 1) ? 0 : UD_RO) |
			(((d >> 47) & 1) ? 0 : UD_NOTPRESENT));
	return uaccess_copy_out(t, uaddr, &u, sizeof(u)) ? -MERR_FAULT : 0;
}

/* eax = number, ebx/ecx/edx/esi/edi/ebp = arguments; the result goes back in eax (negative errno). */
void ia32_syscall(struct trap_frame *tf)
{
	struct thread *th = thread_current();
	struct task *t = th ? th->proc : NULL;
	long rc;

	if (!t) {
		tf->rax = (u64)-38;
		return;
	}
	switch ((u32)tf->rax) {
	case I386_NR_SET_THREAD_AREA:
		rc = set_thread_area(t, th, tf->rbx & 0xFFFFFFFFu);
		break;
	case I386_NR_GET_THREAD_AREA:
		rc = get_thread_area(t, th, tf->rbx & 0xFFFFFFFFu);
		break;
	default:
		kprintf("[ia32] unsupported int 0x80 call %u\n", (unsigned)tf->rax);
		rc = -MERR_NOSYS;
	}
	tf->rax = (u64)(s64)(rc < 0 ? -(long)abi_errno_linux((int)-rc) : rc);
}
