#include "memorymgr.h"
#include "drivers/vga.h"
#include "drivers/keyboard.h"
#include "lib/itoa.h"
#include "idt.h"

void _start(unsigned int magic, multiboot_info_t* mb_info)
{
    if (magic != 0x2BADB002) {
        print_string("Hata: Gecersiz Multiboot Magic!", RED);
        return;
    }
    clear_screen();
        unsigned int total_mem_mb = (mb_info->mem_upper / 1024) + 1;
    kprint("TMEM: ", WHITE_COLOR, 0);
    char memory_buf[16]; // Stack üzerinde güvenli bir alan ayır
    itoa(total_mem_mb, memory_buf);
    kprint(memory_buf, WHITE_COLOR, 0); 
    kprint(" MB", WHITE_COLOR, 1);
    idt_init();
    kprint("IDT OK.", WHITE_COLOR, 1);
    memory_init(mb_info);
    main();
}

void main()
{
    kprint("Kernel loaded.", GREEN, 1);
    kprint("[KokKernel Version 0.2]", YELLOW, 1);
    kprint("Ata Ilhan Kokturk - 2023-2026", YELLOW, 1);
}