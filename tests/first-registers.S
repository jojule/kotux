/* SPDX-License-Identifier: GPL-2.0-only */
/* A new program starts with empty vector registers. The status is 0 if it did. */
.globl _start
_start:
	mov x0, #0
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	umov x1, v\r\().d[0]
	umov x2, v\r\().d[1]
	orr x0, x0, x1
	orr x0, x0, x2
	.endr
	cmp x0, #0
	cset x0, ne
	mov x8, #93
	svc #0
	.section .note.GNU-stack, "", %progbits
