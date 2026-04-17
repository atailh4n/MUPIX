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

    ; Return value is in eax, and we want it to be restored by popad
    ; Actually, popad restores eax from the stack. So we need to overwrite 
    ; the saved eax on the stack.
    mov [esp + 44], eax ; eax is at esp + 44 (gs, fs, es, ds, edi, esi, ebp, esp_old, ebx, edx, ecx, eax)
    ; wait, pushad order: EAX, ECX, EDX, EBX, original ESP, EBP, ESI, EDI
    ; so [esp] = gs, [esp+4] = fs, [esp+8] = es, [esp+12] = ds
    ; [esp+16] = edi, [esp+20] = esi, [esp+24] = ebp, [esp+28] = esp, [esp+32] = ebx, [esp+36] = edx, [esp+40] = ecx, [esp+44] = eax
    ; Correct.

    pop gs
    pop fs
    pop es
    pop ds
    popad
    add esp, 8      ; Clean up error code and int number
    iretd
