[bits 32]

section .multiboot               ;according to multiboot spec
    MULTIBOOT_PAGE_ALIGN   equ  1 << 0
    MULTIBOOT_MEMORY_INFO  equ  1 << 1
    MULTIBOOT_HEADER_FLAGS equ  MULTIBOOT_PAGE_ALIGN | MULTIBOOT_MEMORY_INFO
    MULTIBOOT_MAGIC        equ  0x1BADB002
    MULTIBOOT_CHECKSUM     equ -(MULTIBOOT_MAGIC + MULTIBOOT_HEADER_FLAGS)

    dd MULTIBOOT_MAGIC
    dd MULTIBOOT_HEADER_FLAGS
    dd MULTIBOOT_CHECKSUM

section .text
global start

start:
        cli
        mov esp, stack_space
        
        ; Align stack to 16 bytes as required by some BIOS/Bootloaders
        and esp, -16 

        push ebx         ; Second parameter (mb_info struct address)
        push eax         ; First parameter (0x2BADB002)

        extern arch_init
        call arch_init
        
        ; Infinite loop if arch_init returns (it shouldn't)
        jmp $

global gdt_flush
gdt_flush:
    mov eax, [esp+4]
    lgdt [eax]
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    jmp 0x08:.flush
.flush:
    ret

global tss_flush
tss_flush:
    mov ax, 0x2B      ; TSS selector (Index 5, RPL 3)
    ltr ax
    ret

section .bss
resb 8192                        ; 8KB for stack
stack_space:
