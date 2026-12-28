/* SPDX-License-Identifier: LGPL-2.1-or-later */

.section .text.start
.global _start
_start:                                 /* rsp -> argc, argv */
    xorl %ebp, %ebp
    movq (%rsp), %rdi
    movq 8(%rsp), %rsi
    andq $-16, %rsp
    call main
    movl %eax, %edi
    call sys_exit

/* int run_on(function, stack top): call a Windows function on another stack */
.global run_on
run_on:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, %rbx                     /* Windows code gives rbx back as it was */
    movq %rsi, %rsp
    andq $-16, %rsp
    subq $32, %rsp                      /* room for its register arguments */
    xorl %ecx, %ecx
    xorl %edx, %edx
    call *%rdi
    movq %rbx, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

/* The buffer is laid out like Windows' _JUMP_BUFFER. */
.global win_setjmp
win_setjmp:                             /* rcx = buffer, rdx = frame */
    movq %rdx, 0(%rcx)
    movq %rbx, 8(%rcx)
    leaq 8(%rsp), %rax
    movq %rax, 16(%rcx)
    movq %rbp, 24(%rcx)
    movq %rsi, 32(%rcx)
    movq %rdi, 40(%rcx)
    movq %r12, 48(%rcx)
    movq %r13, 56(%rcx)
    movq %r14, 64(%rcx)
    movq %r15, 72(%rcx)
    movq (%rsp), %rax
    movq %rax, 80(%rcx)
    stmxcsr 88(%rcx)
    fnstcw 92(%rcx)
    movdqu %xmm6, 96(%rcx)
    movdqu %xmm7, 112(%rcx)
    movdqu %xmm8, 128(%rcx)
    movdqu %xmm9, 144(%rcx)
    movdqu %xmm10, 160(%rcx)
    movdqu %xmm11, 176(%rcx)
    movdqu %xmm12, 192(%rcx)
    movdqu %xmm13, 208(%rcx)
    movdqu %xmm14, 224(%rcx)
    movdqu %xmm15, 240(%rcx)
    xorl %eax, %eax
    ret

.global win_longjmp
win_longjmp:                            /* rcx = buffer, edx = value */
    movl $1, %eax
    testl %edx, %edx
    cmovnel %edx, %eax
    movq 8(%rcx), %rbx
    movq 24(%rcx), %rbp
    movq 32(%rcx), %rsi
    movq 40(%rcx), %rdi
    movq 48(%rcx), %r12
    movq 56(%rcx), %r13
    movq 64(%rcx), %r14
    movq 72(%rcx), %r15
    ldmxcsr 88(%rcx)
    fldcw 92(%rcx)
    movdqu 96(%rcx), %xmm6
    movdqu 112(%rcx), %xmm7
    movdqu 128(%rcx), %xmm8
    movdqu 144(%rcx), %xmm9
    movdqu 160(%rcx), %xmm10
    movdqu 176(%rcx), %xmm11
    movdqu 192(%rcx), %xmm12
    movdqu 208(%rcx), %xmm13
    movdqu 224(%rcx), %xmm14
    movdqu 240(%rcx), %xmm15
    movq 16(%rcx), %rsp
    jmp *80(%rcx)

.section .note.GNU-stack, "", @progbits
