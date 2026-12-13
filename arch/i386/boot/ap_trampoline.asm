; ---------------------------------------------------------------------
; AP trampoline (i386, real mode -> protected mode -> higher half)
;
; The BSP copies this blob to physical 0x8000 (SIPI vector 0x08) and
; patches the parameter block at the bottom of the page.  The AP starts
; with CS:IP = 0x0800:0x0000, i.e. linear 0x8000.
;
; Everything here is position-dependent at 0x8000, but no absolute
; address is hard-coded as a relocation: addresses are written as
;   0x8000 + (label - ap_trampoline_start)
; which NASM resolves to a constant because both labels live in this
; section.
;
; Layout inside the 4 KiB page:
;   0x000  real-mode entry
;   0x0??  32-bit stub
;   0x???  temporary flat GDT + descriptor
;   0xEF0  real-mode stack top (grows down, never used after the stub)
;   0xF00  parameter block (patched by the BSP)
; ---------------------------------------------------------------------

bits 16

%define TRAMP_ADDR 0x8000
%define PARAM_OFF  0x0F00
%define RM_STACK   0x0EF0

%define OFF(label) (label - ap_trampoline_start)
%define ABS(label) (TRAMP_ADDR + OFF(label))

section .text

global ap_trampoline_start
global ap_trampoline_end
global ap_trampoline_cr3
global ap_trampoline_esp
global ap_trampoline_entry
global ap_trampoline_index

ap_trampoline_start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, RM_STACK

    ; Temporary flat GDT living in this page.
    lgdt [ABS(gdt_desc)]

    mov eax, cr0
    or eax, 1
    mov cr0, eax

    ; 16-bit -> 32-bit far jump: selector 0x08, 32-bit offset.
    jmp dword 0x08:ABS(pm32)

bits 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    ; Temporary page directory: identity-maps this page and shares the
    ; kernel's upper half, so the jump to the higher half is mapped.
    mov eax, [ABS(ap_trampoline_cr3)]
    mov cr3, eax

    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    ; Paging is on.  This very page is identity-mapped by the temporary
    ; directory, so execution continues; the stack and entry point are
    ; higher-half addresses shared from the kernel directory.
    mov esp, [ABS(ap_trampoline_esp)]
    ; cdecl frame for ap_entry(index): [esp] = return address,
    ; [esp+4] = index.  retf consumes only EIP/CS, so the dummy return
    ; address has to be pushed explicitly.
    push dword [ABS(ap_trampoline_index)]
    push dword 0
    push dword 0x08
    push dword [ABS(ap_trampoline_entry)]
    retf

align 8
gdt:
    dq 0
    ; 0x08: 32-bit flat code
    dw 0xFFFF, 0x0000
    db 0x00, 0x9A, 0xCF, 0x00
    ; 0x10: 32-bit flat data
    dw 0xFFFF, 0x0000
    db 0x00, 0x92, 0xCF, 0x00
gdt_end:
gdt_desc:
    dw gdt_end - gdt - 1
    dd ABS(gdt)

times (PARAM_OFF - ($ - ap_trampoline_start)) db 0

ap_trampoline_cr3:   dd 0
ap_trampoline_esp:   dd 0
ap_trampoline_entry: dd 0
ap_trampoline_index: dd 0

ap_trampoline_end:
