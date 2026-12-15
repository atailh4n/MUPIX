bits 32
extern interrupt_handler
global vectors

%macro vector_no_err 1
global vector%1
vector%1:
    push dword 0      ; Dummy error code
    push dword %1     ; Interrupt number
    jmp common_interrupt_handler
%endmacro

%macro vector_err 1
global vector%1
vector%1:
    ; Error code already pushed by CPU
    push dword %1     ; Interrupt number
    jmp common_interrupt_handler
%endmacro

section .text
common_interrupt_handler:
    pusha               ; 32 byte
    push ds             ; 4 byte
    push es             ; 4 byte
    push fs             ; 4 byte
    push gs             ; 4 byte

    mov ax, 0x10        ; Kernel data segment
    mov ds, ax
    mov es, ax
    mov ax, 0x38        ; Per-CPU data segment (restored by pop fs)
    mov fs, ax

    push esp            ; Pass struct regs* r as parameter
    extern interrupt_handler
    call interrupt_handler
    
    pop eax             ; Clean up esp

    ; Re-activate the process LDT and reload %gs for the selector this
    ; thread must return with (TLS).  The CPU caches descriptors, so the
    ; saved %gs is refreshed here, right before it is popped.
    push esp
    extern arch_user_return_gs
    call arch_user_return_gs
    pop eax

    pop gs
    pop fs
    pop es
    pop ds
    popa
    add esp, 8          ; Clean up error code and int number
    iret

; Define vectors 0-31 (Exceptions)
vector_no_err 0
vector_no_err 1
vector_no_err 2
vector_no_err 3
vector_no_err 4
vector_no_err 5
vector_no_err 6
vector_no_err 7
vector_err    8
vector_no_err 9
vector_err    10
vector_err    11
vector_err    12
vector_err    13
vector_err    14
vector_no_err 15
vector_no_err 16
vector_err    17
vector_no_err 18
vector_no_err 19
vector_no_err 20
vector_err    21
vector_no_err 22
vector_no_err 23
vector_no_err 24
vector_no_err 25
vector_no_err 26
vector_no_err 27
vector_no_err 28
vector_err    29
vector_err    30
vector_no_err 31

; Define vectors 32-255 (IRQs and others)
%assign i 32
%rep 224
    vector_no_err i
%assign i i+1
%endrep

section .data
vectors:
%assign i 0
%rep 256
    dd vector %+ i
%assign i i+1
%endrep
