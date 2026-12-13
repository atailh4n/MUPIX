[bits 32]

%define KERNEL_VIRT_BASE 0xC0000000

; Bootstrap window: identity + direct map for the first 64 MiB.
; That covers the kernel image, the Multiboot data and the stacks, plus
; enough low RAM for the page tables paging_init() allocates before the
; final page directory is installed.  16 page tables are shared between
; the identity map and the direct map: the page-table index of a virtual
; address and of its direct-map alias is the same, only the page
; directory index differs by 768.
%define BOOTSTRAP_MAP_MB   64
%define BOOTSTRAP_PT_COUNT (BOOTSTRAP_MAP_MB / 4)

section .multiboot               ;according to multiboot spec
    MULTIBOOT_PAGE_ALIGN   equ  1 << 0
    MULTIBOOT_MEMORY_INFO  equ  1 << 1
    MULTIBOOT_VIDEO_MODE   equ  1 << 2
    MULTIBOOT_HEADER_FLAGS equ  MULTIBOOT_PAGE_ALIGN | MULTIBOOT_MEMORY_INFO | MULTIBOOT_VIDEO_MODE
    MULTIBOOT_MAGIC        equ  0x1BADB002
    MULTIBOOT_CHECKSUM     equ -(MULTIBOOT_MAGIC + MULTIBOOT_HEADER_FLAGS)

    ; The video mode we ask for: a linear graphics mode.  GRUB picks the
    ; closest supported VBE mode (the request is a preference, not a
    ; guarantee), and fills the framebuffer fields of the Multiboot info
    ; structure.  QEMU's -kernel multiboot loader cannot set a video mode,
    ; so there the fields stay absent and the kernel falls back to VGA
    ; text (see arch/i386/kernel/fb.c).
    MULTIBOOT_VIDEO_TYPE   equ  0        ; 0 = linear graphics
    MULTIBOOT_VIDEO_WIDTH  equ  1024
    MULTIBOOT_VIDEO_HEIGHT equ  768
    MULTIBOOT_VIDEO_DEPTH  equ  32       ; bits per pixel

    dd MULTIBOOT_MAGIC
    dd MULTIBOOT_HEADER_FLAGS
    dd MULTIBOOT_CHECKSUM
    ; a.out kludge fields (header offsets 12..28): only valid when flags
    ; bit 16 is set, which it is not.  They must still be present so the
    ; video fields land at offsets 32..44.
    dd 0                                ; header_addr
    dd 0                                ; load_addr
    dd 0                                ; load_end_addr
    dd 0                                ; bss_end_addr
    dd 0                                ; entry_addr
    ; Video mode request (header offsets 32..44).
    dd MULTIBOOT_VIDEO_TYPE
    dd MULTIBOOT_VIDEO_WIDTH
    dd MULTIBOOT_VIDEO_HEIGHT
    dd MULTIBOOT_VIDEO_DEPTH

section .text
global _start

_start:
        cli
        cld
        ; The stack is linked in the higher half; before paging is on it
        ; is only reachable through its physical alias.
        mov esp, boot_stack_top - KERNEL_VIRT_BASE
        and esp, -16

        push ebx         ; Multiboot info structure (physical address)
        push eax         ; Multiboot magic

        ; ------------------------------------------------------------
        ; Bootstrap page directory: identity-map [0, 64 MiB) and
        ; direct-map the same range at 0xC0000000.
        ; ------------------------------------------------------------
        mov edi, boot_page_directory - KERNEL_VIRT_BASE
        xor eax, eax
        mov ecx, 1024
        rep stosd

        mov esi, boot_page_tables - KERNEL_VIRT_BASE   ; current table (physical)
        mov edi, boot_page_directory - KERNEL_VIRT_BASE
        lea ebp, [edi + 768 * 4]                       ; direct-map PD slot
        xor ebx, ebx                                  ; physical base of this 4 MiB chunk
        mov ecx, BOOTSTRAP_PT_COUNT

.build_tables:
        ; Fill one page table: entry j maps (ebx + j * 4K).
        push ecx
        push edi
        mov edi, esi
        mov eax, ebx
        mov ecx, 1024
.fill_table:
        mov [edi], eax
        or dword [edi], 3                             ; present + rw
        add eax, 0x1000
        add edi, 4
        dec ecx
        jnz .fill_table
        pop edi

        mov eax, esi
        or eax, 3
        mov [edi], eax                                ; identity PD slot
        mov [ebp], eax                                ; direct-map PD slot

        add esi, 4096
        add ebx, 0x400000
        add edi, 4
        add ebp, 4
        pop ecx
        dec ecx
        jnz .build_tables

        ; Load the bootstrap directory and enable paging.
        mov eax, boot_page_directory - KERNEL_VIRT_BASE
        mov cr3, eax
        mov eax, cr0
        or eax, 0x80000000
        mov cr0, eax

        ; Paging is live: continue in the higher half.  The direct map
        ; covers the kernel image, so this jump lands on the same
        ; physical code.
        mov eax, higher_half_entry
        jmp eax

higher_half_entry:
        ; Move the stack to its direct-map alias so the identity map can
        ; be dropped later.
        add esp, KERNEL_VIRT_BASE
        pop eax          ; Multiboot magic
        pop ebx          ; Multiboot info (physical)
        push ebx
        push eax

        extern arch_init
        call arch_init

        ; Infinite loop if arch_init returns (it shouldn't)
.hang:
        hlt
        jmp .hang

global gdt_flush
gdt_flush:
    mov eax, [esp+4]
    lgdt [eax]
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov gs, ax
    mov ss, ax
    ; %fs carries the per-CPU data selector (GDT entry 7).  Each CPU's
    ; GDT maps it to its own struct cpu, so 0x38 is the same everywhere.
    mov ax, 0x38
    mov fs, ax
    jmp 0x08:.flush
.flush:
    ret

global tss_flush
tss_flush:
    mov ax, 0x2B      ; TSS selector (Index 5, RPL 3)
    ltr ax
    ret

section .bss
align 16
boot_stack:
    resb 16384                       ; 16 KiB bootstrap stack
boot_stack_top:

align 4096
boot_page_directory:
    resb 4096
align 4096
boot_page_tables:
    resb BOOTSTRAP_PT_COUNT * 4096
