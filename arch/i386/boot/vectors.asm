bits 32
extern interrupt_handler
global vectors

%macro vector_no_error 1
global vector%1
vector%1:
    push dword 0      ; Dummy error code
    push dword %1     ; Interrupt number
    jmp common_interrupt_handler
%endmacro

%macro vector_error 1
global vector%1
vector%1:
    ; Error code is already pushed by CPU
    push dword %1     ; Interrupt number
    jmp common_interrupt_handler
%endmacro

section .text
common_interrupt_handler:
    pusha               ; 32 bytes
    push ds             ; 4 bytes
    push es             ; 4 bytes
    push fs             ; 4 bytes
    push gs             ; 4 bytes

    mov ax, 0x10        ; Kernel data segment
    mov ds, ax
    mov es, ax

    push esp            ; Push current stack pointer (struct regs* r) as parameter
    extern interrupt_handler
    call interrupt_handler
    
    pop eax             ; Clear the pushed esp
    
    pop gs
    pop fs
    pop es
    pop ds
    popa
    add esp, 8          ; Clean up Error code and Int No
    iret

; Generate 256 vector functions
%assign i 0
%rep 256
    %if i == 8 || (i >= 10 && i <= 14) || i == 17 || i == 21
        vector_error i
    %else
        vector_no_error i
    %endif
%assign i i+1
%endrep

section .data
vectors:
%assign i 0
%rep 256
    dd vector %+ i
%assign i i+1
%endrep
