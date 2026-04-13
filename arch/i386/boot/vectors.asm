bits 32
extern interrupt_handler
global vectors

%macro vector 1
global vector%1
vector%1:
    push dword 0      ; Hata kodu olmayanlar için dummy 0
    push dword %1     ; Interrupt numarası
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

    push esp            ; Mevcut stack pointer'ı (struct regs* r) parametre olarak itiyoruz
    extern interrupt_handler
    call interrupt_handler
    
    pop eax             ; İttiğimiz esp'yi geri al (temizlik)
    
    pop gs
    pop fs
    pop es
    pop ds
    popa
    add esp, 8          ; Error code ve Int No temizle
    iret

; 256 tane fonksiyonu tek tek yaratıyoruz
%assign i 0
%rep 256
vector i
%assign i i+1
%endrep

section .data
vectors:
%assign i 0
%rep 256
    dd vector %+ i
%assign i i+1
%endrep