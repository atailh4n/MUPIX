#ifndef MEMORY_H
#define MEMORY_H

#include <stddef.h>

#define PAGE_SIZE 4096
#define RESERVED_SIZE 1024

struct multiboot_info {
    unsigned int flags;
    unsigned int mem_lower;    // 0-640KB arası bellek
    unsigned int mem_upper;    // 1MB sonrası bellek (KB cinsinden)
    unsigned int boot_device;
    unsigned int cmdline;
    unsigned int mods_count;
    unsigned int mods_addr;
    unsigned int syms[4];
    unsigned int mmap_length;  // Bellek haritası uzunluğu
    unsigned int mmap_addr;    // Bellek haritasının adresi (Kritik yer!)
}__attribute__((packed));
typedef struct multiboot_info multiboot_info_t;

typedef struct {
    unsigned int size;
    unsigned int base_addr_low;
    unsigned int base_addr_high;
    unsigned int length_low;
    unsigned int length_high;
    unsigned int type; // 1: Kullanılabilir RAM, 2: Rezerve
} __attribute__((packed)) mmap_entry_t;

typedef enum
{
    PAGE_FREE = 0x00,   // Page is completely free
    PAGE_ALLOCD = 0x01, // Page is fully allocated
    PAGE_FRG = 0x02     // Page is fragmented
} PageStatus;

typedef struct MemoryBlock
{
    unsigned int pid;  // Process ID
    unsigned int size; // Size of block
    unsigned char isFree;

    struct MemoryBlock *next; // LinkedList
} MemoryBlock;

typedef struct PageEntry
{
    PageStatus status;
    unsigned int total_size;
    unsigned int used_size;
    unsigned int block_count;
    MemoryBlock *head;
} PageEntry;

typedef struct PageTable
{
    PageEntry pages[RESERVED_SIZE];
} PageTable;

extern PageTable page_table;
extern unsigned char memory_pool[PAGE_SIZE];

void memory_init(multiboot_info_t* mbi);
void *memory_alloc(size_t size, unsigned int pid);
void memory_free(void *ptr, unsigned int pid);
void memory_defragment();
void print_memory_map();
void print_address(void *ptr);
void print_allc_memory_map();
void print_free_list();

#endif /* MEMORY_H */