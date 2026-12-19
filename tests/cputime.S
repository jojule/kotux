// SPDX-License-Identifier: GPL-2.0-only
// Static AArch64 guest. With no arguments, only exit enters the kernel.
.global _start
.text
_start:
    ldr x1, [sp]
    cmp x1, #1
    b.ne 2f
    mov x0, #0x80000000
1:
    subs x0, x0, #1
    b.ne 1b
    b 4f
2:
    mov x19, #0x80000
    mov x8, #172             // getpid
3:
    svc #0
    subs x19, x19, #1
    b.ne 3b
    mov x0, #0
4:
    mov x8, #93              // exit
    svc #0
.section .note.GNU-stack,"",%progbits
