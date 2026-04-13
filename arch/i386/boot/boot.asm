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
        
        ; In some BIOS/Bootloader situations, stack should be 16-byte aligned
        and esp, -16 

        push ebx         ; Second parameter (mb_info struct address)
        push eax         ; First parameter (0x2BADB002 magic)

        extern arch_init
        call arch_init
        
        ; If arch_init returns (it shouldn't), infinite loop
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
    mov ax, 0x2B      ; Index 5 * 8 = 40 (0x28) | RPL 3 = 0x2B
    ltr ax
    ret

section .bss
resb 8192                        ; 8KB for stack
stack_space:
