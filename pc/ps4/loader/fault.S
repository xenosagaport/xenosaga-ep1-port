/* Where a faulting thread continues after on_exception (runtime.c), outside
 * the kernel's handler. Only rip was changed, so every register still has the
 * value it had at the fault. They are saved below the red zone, rt_fault
 * fixes them, and they are loaded again here -- so nothing depends on whether
 * the PS4 honours register changes made in an exception handler.
 * struct rt_regs in runtime.c is this frame. */
    .text
    .globl rt_fault_entry
    .hidden rt_fault_entry
rt_fault_entry:
    lea -256(%rsp), %rsp            /* (%rsp) becomes the address to continue at */
    pushfq
    push %rax
    push %rcx
    push %rdx
    push %rbx
    push %rbp
    push %rsi
    push %rdi
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15
    cld
    mov %rsp, %rdi
    mov %rsp, %rbp
    sub $512, %rsp
    and $-16, %rsp
    fxsave64 (%rsp)
    mov %rsp, %rsi
    call rt_fault
    fxrstor64 (%rsp)
    mov %rbp, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rdi
    pop %rsi
    pop %rbp
    pop %rbx
    pop %rdx
    pop %rcx
    pop %rax
    popfq
    ret $248
    .section .note.GNU-stack,"",@progbits
