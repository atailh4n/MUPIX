bits 32

global isr_syscall
extern syscall_handler

isr_syscall:
    push 0          ; Dummy error code
    push 0x80       ; Syscall interrupt number
    pushad
    push ds
    push es
    push fs
    push gs

    mov ax, 0x10    ; Kernel data segment
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax

    push esp        ; Pass pointer to registers to syscall_handler
    call syscall_handler
    add esp, 4

    global isr_syscall_exit
    isr_syscall_exit:
    ; Restore registers. EAX might have been changed by syscall_handler in the regs struct on stack.
    pop gs

    pop es
    pop ds
    popad
    add esp, 8      ; Clean up error code and int number
    iretd
