[bits 32]

%define SYSCALL_INT 0x80

global isr_syscall
extern syscall_handler
extern arch_user_return_gs

isr_syscall:
    push 0          ; Dummy error code
    push SYSCALL_INT       ; Syscall interrupt number
    pushad
    push ds
    push es
    push fs
    push gs

    mov ax, 0x10    ; Kernel data segment
    mov ds, ax
    mov es, ax
    mov ax, 0x38    ; Per-CPU data segment (user fs restored by pop fs)
    mov fs, ax
    mov ax, 0x10
    mov gs, ax

    push esp        ; Pass pointer to registers to syscall_handler
    call syscall_handler
    add esp, 4

    ; set_thread_area/clone may have changed this thread's LDT entry:
    ; activate the current process LDT and refresh the saved %gs before
    ; it is restored (the CPU caches descriptors).
    push esp
    call arch_user_return_gs
    add esp, 4

    ; Restore registers. EAX might have been changed by syscall_handler in the regs struct on stack.
    pop gs
    pop fs
    pop es
    pop ds
    popad
    add esp, 8      ; Clean up error code and int number
    iretd
