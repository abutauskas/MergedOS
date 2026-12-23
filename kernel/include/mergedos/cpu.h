/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef MERGEDOS_CPU_H
#define MERGEDOS_CPU_H

#include <mergedos/types.h>

#define KERNEL_CS 0x08
#define KERNEL_DS 0x10
/* Linux's x86-64 layout: 32-bit code 0x23, data 0x2b, 64-bit code 0x33 (Wine's WoW64 hard-codes them). */
#define USER32_CS 0x23
#define USER_DS   0x2B
#define USER_CS   0x33
#define TSS_SEL   0x38
#define TLS_ENTRIES   3                 /* set_thread_area: GDT slots 12..14 */
#define TLS_FIRST     12
#define TLS_SEL(i)    ((((i) + TLS_FIRST) << 3) | 3)

void cpu_set_tls(const u64 desc[TLS_ENTRIES]);

/* Register frame built by isr_common in entry.S (lowest address first). */
struct trap_frame {
	u64 r15, r14, r13, r12, r11, r10, r9, r8;
	u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
	u64 vector, error;
	u64 rip, cs, rflags, rsp, ss;
};

/* Initial user-mode register state consumed by user_enter(). */
struct user_start {
	u64 rip, rsp;
	u64 rdi, rsi, rdx, rcx;
};

void cpu_init(void);
bool cpu_nx_enabled(void);

void cpu_set_rsp0(u64 top);             /* TSS: kernel stack for ring-3 interrupts */

void trap_handler(struct trap_frame *tf);
void ia32_syscall(struct trap_frame *tf);        /* INT 0x80 from 32-bit code (kernel/ia32.c) */

#endif /* MERGEDOS_CPU_H */
