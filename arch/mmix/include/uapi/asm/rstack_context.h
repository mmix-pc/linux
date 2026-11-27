/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_MMIX_RSTACK_CONTEXT_H
#define _UAPI_ASM_MMIX_RSTACK_CONTEXT_H

/* QUERY returns the implemented revision. */
#define MMIX_RSTACK_CONTEXT_VERSION 1
#define MMIX_RSTACK_CTX_QUERY 0
#define MMIX_RSTACK_CTX_CREATE 1
#define MMIX_RSTACK_CTX_SWAP 2
#define MMIX_RSTACK_CTX_DESTROY 3
#define MMIX_RSTACK_CTX_TRANSFER 6
#define MMIX_RSTACK_CTX_GATE_DONE 8
#define MMIX_RSTACK_CTX_ACTIVATE 9
#define MMIX_RSTACK_CTX_CAPTURE 10
#define MMIX_RSTACK_CTX_RESUME_LIVE 11
#define MMIX_RSTACK_CTX_SWAP_GATED 12
#define MMIX_CONTEXT_CAPTURE_SPACE 512

#ifndef __ASSEMBLY__
#include <linux/types.h>

struct mmix_context_create {
	__u32 version, size;
	__u64 stack, length, sp, pc, argument, mask;
};

/* The input length is zero for a fresh entry. Output capacity is in bytes. */
struct mmix_context_transfer {
	__u64 output, capacity, input, length;
	__u64 gateway, argument, capture;
	struct mmix_context_create fresh;
};

struct mmix_context_image_header {
	__u64 bytes, mask;
};

/* Optional third argument to RESUME_LIVE, used by a libc restore bridge. */
struct mmix_context_gate {
	__u64 pc, argument;
};

#endif /* !__ASSEMBLY__ */
#endif /* _UAPI_ASM_MMIX_RSTACK_CONTEXT_H */
