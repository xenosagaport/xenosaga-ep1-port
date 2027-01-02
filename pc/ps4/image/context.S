/* PS4 build: switching between the game's user-level threads (ucontext.h).
 * Offsets in ucontext_t: uc_link 0, uc_stack.ss_sp 8, ss_size 16,
 * uc_mcontext.gregs 32, so REG_RSP (15) is at 152. Checked in start.c. */
    .text
    .globl ps4_swapcontext
ps4_swapcontext:
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    sub $8, %rsp
    stmxcsr (%rsp)
    fnstcw 4(%rsp)
    mov %rsp, 152(%rdi)
    mov 152(%rsi), %rsp
    ldmxcsr (%rsp)
    fldcw 4(%rsp)
    add $8, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    xor %eax, %eax
    ret
/* first code of a new context: rbx = function, r12 = its ucontext_t */
    .globl ps4_ctx_enter
ps4_ctx_enter:
    call *%rbx
    mov (%r12), %rsi                /* uc_link */
    mov %r12, %rdi
    test %rsi, %rsi
    jz 1f
    call ps4_swapcontext
1:  ud2
    .section .note.GNU-stack,"",@progbits
