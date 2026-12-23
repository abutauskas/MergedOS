/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef MERGEDOS_LXSYS_H
#define MERGEDOS_LXSYS_H

/*
 * Kernel-side Linux system calls that live outside the portable table:
 * sockets (kernel/socket.c), poll/select/epoll/eventfd (kernel/lxpoll.c),
 * dispatched through lx_ext_lookup() in kernel/lxsys.c.
 */
#include "abi_dispatch/abi.h"

#define LX_DECL(name) long name(struct abi_ctx *ctx, const struct abi_call *c)

LX_DECL(lx_socket);
LX_DECL(lx_socketpair);
LX_DECL(lx_bind);
LX_DECL(lx_listen);
LX_DECL(lx_accept);
LX_DECL(lx_accept4);
LX_DECL(lx_connect);
LX_DECL(lx_shutdown);
LX_DECL(lx_getsockname);
LX_DECL(lx_getpeername);
LX_DECL(lx_setsockopt);
LX_DECL(lx_getsockopt);
LX_DECL(lx_sendmsg);
LX_DECL(lx_sendto);
LX_DECL(lx_recvfrom);
LX_DECL(lx_recvmsg);
LX_DECL(lx_sendmmsg);

LX_DECL(lx_poll);
LX_DECL(lx_ppoll);
LX_DECL(lx_select);
LX_DECL(lx_pselect6);
LX_DECL(lx_epoll_create);
LX_DECL(lx_epoll_ctl);
LX_DECL(lx_epoll_wait);
LX_DECL(lx_eventfd);

#undef LX_DECL

/* Development tracing (kernel/lxsys.c): log the calls of one process, by name or pid. */
extern const char *lx_trace_name;
extern int lx_trace_pid;

#endif /* MERGEDOS_LXSYS_H */
