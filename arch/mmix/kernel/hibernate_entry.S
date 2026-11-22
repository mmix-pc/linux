/* SPDX-License-Identifier: GPL-2.0-only */
#include <generated/asm-offsets.h>
#include <asm/page.h>

.text
.balign 4
/* SAVE does not include the privileged translation and trap registers. */
.globl save_processor_state
save_processor_state:
	GETA r240,%geta(.Lsregs)
	.set offset,0
	.irp reg,rV,rC,rT,rTT,rK
	GET r255,\reg
	STOU r255,r240,offset
	.set offset,offset+8
	.endr
	POP 0,0

.globl restore_processor_state
restore_processor_state:
	/* On resume these registers must already be live for UNSAVE. */
	POP 0,0

.globl swsusp_arch_suspend
swsusp_arch_suspend:
	/* SAVE leaves rO above the frame, so snapshot calls cannot reuse it. */
	SAVE r255
	GETA r240,%geta(.Lframe)
	STOU r255,r240,0
	PUSHJ r31,swsusp_save
	GETA r240,%geta(.Lresult)
	STOU r231,r240,0
	JMP .Lreturn

.globl mmix_resume_context
mmix_resume_context:
	GETA r240,%geta(.Lsregs)
	LDOU r255,r240,0
	PUT rV,r255
	LDOU r255,r240,8
	PUT rC,r255
	LDOU r255,r240,16
	PUT rT,r255
	LDOU r255,r240,24
	PUT rTT,r255
	SYNC 6
	LDOU r255,r240,32
	PUT rK,r255
	GETA r240,%geta(.Lresult)
	SETL r255,0
	STOU r255,r240,0
.Lreturn:
	GETA r240,%geta(.Lframe)
	LDOU r255,r240,0
	UNSAVE r255
	GETA r255,%geta(.Lresult)
	LDOU r231,r255,0
	POP 0,0

/*
 * Relocated to a safe direct-mapped page. Use globals only because both stacks
 * and the running kernel's page tables can be overwritten by this loop.
 */
.globl mmix_restore_pages
mmix_restore_pages:
	PUT rK,0
	BZ r231,3f
1:
	LDOU r240,r231,PBE_SOURCE
	LDOU r241,r231,PBE_DEST
	SETL r242,PAGE_SIZE
2:
	SUBU r242,r242,8
	LDOU r243,r240,r242
	STOU r243,r241,r242
	BNZB r242,2b
	LDOU r231,r231,PBE_NEXT
	BNZB r231,1b
3:
	SYNC 5
	SYNC 7
	GO r255,r232,0
.globl mmix_restore_pages_end
mmix_restore_pages_end:
	.if mmix_restore_pages_end - mmix_restore_pages > PAGE_SIZE
	.error "MMIX restore code exceeds one safe page"
	.endif

.bss
.balign 8
.Lsregs:
	.space 40
.Lframe:
	.space 8
.Lresult:
	.space 8
