# MUPIX Changelog

---

## v0.4 - Memory & Paging Stabilization

This release focused entirely on making the kernel memory subsystem
correct and reliable. The core problem was a fundamental initialization
order bug: the heap was being set up before paging was established,
leading to silent memory corruption that manifested in unpredictable
ways across boots.

---

### What Changed and Why

#### Physical Memory Manager (PMM)

The kernel now has a proper frame allocator built on top of Multiboot
memory map data. 64 frames are pre-reserved before the slab heap is
constructed; this prevents the heap from ever handing out frames that
are already in use by kernel structures.

Renamed from `memorymgr.c` to `malloc.c` to align with UNIX conventions.
All internal identifiers (`pmm_*`, `regions`, `free_list`) were updated
accordingly.

#### Heap Allocator

First-fit allocator with coalescing free blocks. Lives in `kernel/mm/`.
Exposed as `kmalloc` / `kfree` at the kernel level, and `malloc` / `free`
in `libc/` for user-space processes.

#### Virtual Memory Manager

Added `vm.c` as a proper VMM layer sitting above raw paging. Handles
page fault dispatch and integrates with the PMM for on-demand frame
allocation.

#### Round-Robin Scheduler

Timer-driven preemptive scheduler implemented on top of the PIT.
Each task gets a fixed time slice; the scheduler fires on IRQ0 and
switches context via the task state saved on the interrupt stack.

---

### Critical Bug: Memory Corruption at Boot

**Root cause:** `memory_init()` was called before `paging_init()`,
meaning `kernel_end_final`; the address past all kernel structures
including page tables; was not yet known when the heap was being
initialized. The heap would then allocate into memory already claimed
by the page directory or Multiboot info structures.

**Fix:**

- Moved `paging_init()` before `memory_init()` in `arch_init.c`
- Introduced `kernel_end_final` as the definitive post-paging kernel
  boundary, replacing the bare `&end` linker symbol
- Replaced the old "reserve 64KB past MBI" hack with precise exclusions:
  the MBI struct itself, the command line string (`strlen`-measured),
  and the memory map entries are each reserved individually

---

### Critical Bug: Page Faults in User Mode

**Root cause:** `map_page()` was not propagating the `PAGE_USER` flag
to the Page Directory entry, only to the Page Table entry. The CPU
checks both levels; a missing flag at the PDE level is enough to
trigger a fault regardless of the PTE.

**Fix:**

- `PAGE_USER` now set on both PDE and PTE in `map_page()`
- Identity mapping extended to cover the full range of usable physical
  memory reported by Multiboot MMAP (previously capped at 4MB / 16MB)

---

### MUPIXFS Header Standardization

The filesystem header was inconsistent between the kernel driver and
the host-side `mkmupixfs` tool. Standardized to 12 bytes:

```c
struct mupixfs_header {
    char     magic[4];   /* "MFF1", stands for MUPIX File Format 1 */
    uint32_t file_count;
    uint32_t data_offset;
};
```

Entry offset calculations now use `sizeof(struct mupixfs_header)`
rather than a hardcoded constant.

---

### Diagnostics

Page fault handler now logs to serial before panicking:

- Faulting linear address (CR2)
- Instruction pointer at fault (EIP from interrupt frame)
- Error code (protection violation / not-present / write)

The panic handler itself also writes to serial, so post-mortem output
is preserved even if the VGA state is corrupted.

---

### Initialization Order (Important)

The correct boot sequence for this release is:

```
gdt_init()
└─ tss_install()
idt_init()
paging_init()  - must come first; sets kernel_end_final
memory_init()  - heap built on top of finalized kernel boundary
mupixfs_init() - reads multiboot modules; must see valid memory map
scheduler_init()
task_init()
```

Deviating from this order will silently corrupt kernel memory.

---

### Known Issues

- No as now.

---
