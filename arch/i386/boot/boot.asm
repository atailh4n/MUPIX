bits 32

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
        
        ; Bazı BIOS/Bootloader durumlarında stack 16 byte hizalı olmalı
        and esp, -16 

        push ebx         ; İkinci parametre (mb_info struct adresi)
        push eax         ; Birinci parametre (0x2BADB002)

        extern arch_init
        call arch_init
        
        ; Eğer _start dönerse (ki dönmemeli) sonsuz döngü
        jmp $

section .bss
resb 8192                        ;8KB for stack
stack_space: