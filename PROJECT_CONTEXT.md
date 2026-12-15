# MUPIX Project Knowledge Base & Architecture Reference

> **Document Status**: Authoritative technical reference for AI coding agents and developers.  
> **Source of Truth**: Verified directly against repository source code, build manifests, project metadata, and upstream MDX documentation as of October 2026.

---

## 1. Project Overview and Goals

**MUPIX** (Micro, Unified, PosIX) is an educational, monolithic/microkernel-hybrid operating system developed from scratch in C and x86 Assembly (NASM).

### Primary Goals
- **Educational Clarity**: Designed to be small, readable, and comprehensible from boot to userspace shell without unnecessary enterprise complexity.
- **Layered Portability**: Strict conceptual separation between architecture-specific code (`arch/`) and generic kernel core logic (`kernel/`), laying architectural ground for future ports (e.g., ARM, RISC-V).
- **Core OS Primitives**: Implements protected-mode initialization (GDT, IDT, PIC, PIT), two-level paging with identity mapping, a bitmap physical memory manager (PMM), a first-fit heap allocator (`kmalloc`), a preemptive round-robin scheduler, a flat read-only initial ramdisk filesystem (MUPIXFS), an ELF32 loader, a minimal C library (`libc`), and ring-3 userspace programs (`init` and `shell`).

---

## 2. Repository Layout and Architecture Subsystem Map

### 2.1 File Tree & Responsibilities

```
MUPIX/
├── arch/                          # Architecture-dependent implementations
│   ├── i386/                      # Intel 80386 (x86 32-bit protected mode) target
│   │   ├── boot/
│   │   │   ├── boot.asm           # Multiboot 1 header, early 32-bit entry ('start'), 16-byte stack align, GDT/TSS flush helpers
│   │   │   ├── grub.cfg           # GRUB configuration template
│   │   │   ├── switch.asm         # Low-level task context switch ('switch_to_task')
│   │   │   ├── syscall_entry.asm  # Ring 3 -> Ring 0 syscall interrupt gate ('isr_syscall', int 0x80)
│   │   │   └── vectors.asm        # 256 IDT ISR stubs and common interrupt dispatcher
│   │   ├── drivers/
│   │   │   ├── keyboard.c         # PS/2 keyboard IRQ1 driver, scancode-to-ASCII map, ring buffer
│   │   │   └── vga.c              # 80x25 text-mode VGA video buffer (0xB8000), cursor, scrolling
│   │   ├── include/arch/          # Architecture headers (GDT, IDT, IO ports, Multiboot, Paging, Serial, VGA, Keyboard)
│   │   ├── kernel/
│   │   │   ├── arch_init.c        # i386 hardware boot orchestration, memory mapping, subsystem initialization
│   │   │   ├── gdt.c              # Global Descriptor Table, TSS, and LDT setup
│   │   │   ├── idt.c              # Interrupt Descriptor Table, 8259 PIC remapping, 8254 PIT timer (100 Hz), ISR routing
│   │   │   ├── paging.c           # Placement allocator, 2-level page directory/table setup, identity mapping, 'map_page'
│   │   │   ├── syscall.c          # Syscall dispatcher, user-pointer bounds checking, syscall implementations
│   │   │   └── task.c             # Architecture task bootstrap, 'enter_user_mode', 'task_fork', 'task_execve'
│   │   ├── multiboot/
│   │   │   └── multiboot.c        # Multiboot memory map parser ('multiboot_build_memmap')
│   │   ├── linker.ld              # Kernel ELF32 linker script (loads at 1MB, sets '__kernel_start' and '__kernel_end')
│   │   └── make.config            # Architecture build variables (CFLAGS, ASFLAGS, LDFLAGS, ARCH_OBJS)
│   ├── arm/
│   │   └── make.config            # Empty skeleton config for ARM (stub, no implementation)
│   └── riscv/
│       └── make.config            # Empty skeleton config for RISC-V (stub, no implementation)
├── kernel/                        # Generic / Architecture-independent kernel core
│   ├── fs/
│   │   └── mupixfs.c              # Read-only initrd driver ('mupixfs_init', 'mupixfs_load_file')
│   ├── include/kernel/            # Core headers (elf.h, fs.h, kernel.h, kmalloc.h, malloc.h, panic.h, pmm.h, sched.h, task.h, tty.h, types.h, vm.h, kmsg.h)
│   ├── mm/
│   │   ├── kmalloc.c              # Kernel heap allocator: first-fit with coalescing, backed by contiguous PMM frames
│   │   ├── pmm.c                  # Physical Memory Manager: bitmap frame allocator (4KB), 64-frame pool, double-free checks
│   │   ├── sched.c                # Preemptive round-robin scheduler, circular task queue, quantum tracking
│   │   └── vm.c                   # Virtual Memory Manager: page mapping/unmapping abstraction and page fault handler
│   ├── process/
│   │   └── elf.c                  # ELF32 binary loader: parses program headers, maps PT_LOAD segments, zeroes BSS
│   ├── utility/
│   │   └── kmsg.c                 # Incomplete/experimental logging buffer (excluded from Makefile)
│   ├── main.c                     # Kernel main ('kmain'): banner, spawns 'init_wrapper' task, idle loop
│   ├── panic.c                    # Unrecoverable panic handler (clears VGA with red screen, logs to serial, halts)
│   └── tty.c                      # Generic TTY output routed to COM1 serial (0x3F8)
├── libc/                          # Minimal freestanding C standard library
│   ├── include/                   # stdarg.h, stdbool.h, stddef.h, stdint.h, stdio.h, stdlib.h, string.h, unistd.h
│   └── src/
│       ├── crt0.asm               # Userspace entry point: calls 'main', then 'exit'
│       ├── stdio.c                # 'printf', 'puts', 'putchar', buffered string output via syscall 1
│       ├── stdlib.c               # 'itoa', stub 'malloc' (returns NULL), stub 'free'
│       ├── string.c               # 'memcpy', 'memcmp', 'memset', 'memset_explicit', 'strlen', 'strcpy', 'strcmp'
│       ├── syscall.c              # Generic 'syscall(num, a, b, c)' wrapper via inline assembly 'int $0x80'
│       └── unistd.c               # Userspace POSIX wrappers ('fork', 'execve', 'exit', 'getpid', 'wait', 'gets')
├── user/                          # Userspace programs
│   ├── init/
│   │   └── init.c                 # First user program ('definit'): forks/execs shell
│   ├── shell/
│   │   └── shell.c                # Interactive text shell (help, version, clear, reboot, exit)
│   └── user.ld                    # Userspace ELF32 linker script (base address 0x400000 / 4MB)
├── tools/
│   └── mkmupixfs.c                # Host build utility to pack user binaries into 'mupixfs.img'
├── docs/                          # Symlink to external documentation repo ('../mupix-docs/mupix-docs/src/content/')
├── iso/
│   └── boot/grub/grub.cfg         # GRUB boot configuration for ISO images
├── CMakeLists.txt                 # IDE / CLion project configuration
├── Makefile                       # Primary build manifest
├── build_i386.sh                  # Shell wrapper calling 'make ARCH=i386'
├── clean_all.sh                   # Shell wrapper calling 'make clean'
├── README.md                      # High-level project README
├── UPDATES.md                     # Changelog and development notes
└── LICENSE.txt                    # GNU GPL v2 license
```

---

## 3. Boot and Execution Flow

### 3.1 Hardware & Bootloader Handoff
1. **GRUB Boot**: GRUB detects the Multiboot 1 header defined in [`arch/i386/boot/boot.asm`](file:///home/ataik/Projects/MUPIX/arch/i386/boot/boot.asm) (magic `0x1BADB002`, flags `PAGE_ALIGN | MEMORY_INFO`).
2. **CPU State at Entry**: CPU is in 32-bit protected mode, interrupts disabled (`cli`), A20 gate enabled.
3. **Early Stack**: `boot.asm` establishes a temporary 8 KB stack in `.bss` (`stack_space`), aligns `esp` to 16 bytes (`and esp, -16`), pushes Multiboot info pointer (`ebx`) and magic (`eax`), then calls `arch_init`.

### 3.2 Actual Initialization Sequence in `arch_init`
Verified directly in [`arch/i386/kernel/arch_init.c`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/arch_init.c):
1. **Magic Verification**: Confirms magic is `0x2BADB002` (`MULTIBOOT_MAGIC`); calls `panic()` on mismatch.
2. **VGA Screen Clear**: [`vga_clear_screen()`](file:///home/ataik/Projects/MUPIX/arch/i386/drivers/vga.c#L12) resets 80x25 screen to black and resets cursor.
3. **GDT Setup**: [`gdt_init()`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/gdt.c#L65) configures GDT entries:
   - Index 0: Null descriptor
   - Index 1 (0x08): Kernel Code (Ring 0, executable, readable)
   - Index 2 (0x10): Kernel Data (Ring 0, writable)
   - Index 3 (0x1B): User Code (Ring 3, executable, readable)
   - Index 4 (0x23): User Data (Ring 3, writable)
   - Index 5 (0x2B): TSS (Task State Segment, DPL 3)
   - Index 6 (0x33): LDT (Local Descriptor Table, 3 gates: Null, User Code, User Data)
   - Flushes GDT via `gdt_flush()`, loads TSS via `tss_flush()` (`ltr 0x2B`), and initializes LDT via `lldt 0x30`.
4. **IDT & Interrupt Controller Setup**: [`idt_init()`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/idt.c#L46):
   - Remaps 8259 master PIC to 0x20–0x27 and slave PIC to 0x28–0x2F (`pic_remap()`).
   - Configures 8254 PIT channel 0 at 100 Hz (`timer_init(100)`).
   - Installs 256 interrupt gates with DPL 0 (`0x8E`) pointing to stubs in `vectors.asm`.
   - Overrides gate `0x80` with DPL 3 (`0xEE`) pointing to `isr_syscall` in `syscall_entry.asm`.
   - Loads IDTR via `lidt`.
5. **Early Interrupt Enable**: Executes `asm volatile("sti")`. *(Note: Interrupts are enabled before paging and memory managers are constructed).*
6. **Multiboot Memory Map Extraction**: Calls [`multiboot_build_memmap()`](file:///home/ataik/Projects/MUPIX/arch/i386/multiboot/multiboot.c#L8).
   - **Crucial Invariant**: Panics if `mb_info->mods_count <= 0`. MUPIX requires an initrd module loaded by the bootloader.
7. **PMM Initialization**: Calls [`pmm_init(&memmap)`](file:///home/ataik/Projects/MUPIX/kernel/mm/pmm.c#L81):
   - Computes total RAM size up to `max_phys_addr`.
   - Marks kernel (`k_start` to `k_end`) and bottom 1 MB as reserved in `bootstrap_bitmap`.
   - Reserves memory for future bitmap relocation.
   - Pre-allocates 64 frames into `pool[]` for early page allocations.
8. **Paging Setup**: Calls [`paging_init(mb_info)`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/paging.c#L32):
   - Scans Multiboot modules, command line, and info structs to advance `placement_address`.
   - Uses low-level bump placement allocator (`kmalloc_low_level`) to allocate Page Directory and needed Page Tables.
   - Identity-maps physical RAM (minimum 128 MB or physical memory extent).
   - Loads CR3 with page directory physical address, sets bit 31 of CR0 (PG flag).
   - Records `placement_end = placement_address`.
9. **VMM Initialization**: Calls [`vm_init()`](file:///home/ataik/Projects/MUPIX/kernel/mm/vm.c#L19), verifying `kernel_page_dir` is not NULL.
10. **Heap Initialization**: Calls [`kmalloc_init(1024 * 1024 * 18)`](file:///home/ataik/Projects/MUPIX/kernel/mm/kmalloc.c#L23) with a fixed 18 MB heap allocation via `pmm_alloc_contiguous()`.
11. **Scheduler Initialization**: Calls [`sched_init()`](file:///home/ataik/Projects/MUPIX/kernel/mm/sched.c#L31):
    - Allocates `sched_task_t` for the kernel bootstrap task (PID 1).
    - Sets initial state to `TASK_RUNNING`, slice to 10 ticks.
12. **Filesystem Mounting**: Calls [`mupixfs_init()`](file:///home/ataik/Projects/MUPIX/kernel/fs/mupixfs.c#L12) using `mod->mod_start` from the first Multiboot module.
13. **Handoff to Kernel Main**: Calls `kmain()`.

### 3.3 Handoff to Userspace
1. In [`kernel/main.c`](file:///home/ataik/Projects/MUPIX/kernel/main.c):
   - Initializes serial TTY (`tty_init()`).
   - Spawns a new kernel thread `task_create(init_wrapper)`.
   - Enters kernel idle loop (`arch_idle()` -> `hlt`).
2. When `init_wrapper` runs:
   - Loads `"init"` from MUPIXFS via `mupixfs_load_file()`.
   - Parses ELF headers via `elf_load()`, which maps PT_LOAD segments and returns entry point.
   - Transitions to ring 3 via [`enter_user_mode(entry_point)`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/task.c#L107).
3. `enter_user_mode`:
   - Allocates 4 KB kernel stack for TSS ring 0 transitions, sets `tss.esp0`.
   - Maps 4 user stack pages (16 KB) at virtual range `0xBFFFC000`–`0xBFFFFFFF` with `PAGING_PAGE_USER`.
   - Sets user data segments (`ds`, `es`, `fs`, `gs` = `0x23`), creates fake interrupt return frame on stack:
     - User SS = `0x23`
     - User ESP = `0xBFFFFFF8`
     - EFLAGS = with IF bit set (`0x200`)
     - User CS = `0x1B`
     - User EIP = entry point
   - Executes `iret` to enter Ring 3.

---

## 4. Subsystem Details

### 4.1 Memory Management

```
Virtual Memory (Identity Mapped / 32-bit Flat)
0x00000000 - 0x000FFFFF : Legacy BIOS / VGA (0xB8000) / Reserved
0x00100000 - __kernel_end : Kernel Image (.text, .rodata, .data, .bss)
__kernel_end - placement_end : Multiboot modules (initrd), Page Directory, Page Tables
placement_end - ...       : Managed by PMM Bitmap & Heap
0x00400000                : Userspace executable load base (user.ld)
0xBFFFC000 - 0xBFFFFFFF   : Userspace stack (16 KB)
0xC0000000                : USER_SPACE_LIMIT (3 GB boundary for user pointers)
```

#### Physical Memory Manager (PMM) ([`kernel/mm/pmm.c`](file:///home/ataik/Projects/MUPIX/kernel/mm/pmm.c))
- Frame size: 4096 bytes (`PMM_FRAME_SIZE`).
- Allocation strategy: Bitmap allocator backed initially by a static array `bootstrap_bitmap[32768]` (supports up to 1 GB RAM).
- Dedicated Pool: 64 pre-reserved frames (`pool[64]`) allocated during `pmm_init()` to guarantee immediate availability for early page table allocations.
- Dynamic Relocation: `pmm_bitmap_move()` allocates contiguous physical frames to hold the full bitmap, copies data, and frees the bootstrap static memory.
- Contiguous Allocation: `pmm_alloc_contiguous(num_frames, &out_addr)` searches for contiguous runs of free bits.
- Deallocation: `pmm_free()` clears the bitmap bit and panics if a double-free is detected.

#### Virtual Memory & Paging ([`arch/i386/kernel/paging.c`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/paging.c), [`kernel/mm/vm.c`](file:///home/ataik/Projects/MUPIX/kernel/mm/vm.c))
- 2-level x86 paging: 1 Page Directory (1024 PDEs) pointing to Page Tables (1024 PTEs).
- Flags: `PAGING_PAGE_PRESENT` (`0x1`), `PAGING_PAGE_RW` (`0x2`), `PAGING_PAGE_USER` (`0x4`).
- All tasks currently share `kernel_page_dir` (no per-process virtual address spaces).
- `map_page()` dynamically allocates new page tables using `pmm_alloc()`, and automatically upgrades PDE flags when mapping user pages (`page_dir[pd_idx] |= (flags & (PAGING_PAGE_USER | PAGING_PAGE_RW))`).
- TLB invalidation is performed per-page via `invlpg (%0)`.
- Page Fault Handler: Exception 14 triggers `vm_handle_fault()`. Logs CR2, EIP, and error flags to serial TTY, then panics (`panic("PAGE FAULT NOT IMPLEMENTED")`).

#### Kernel Heap (`kmalloc`) ([`kernel/mm/kmalloc.c`](file:///home/ataik/Projects/MUPIX/kernel/mm/kmalloc.c))
- Initialized with a contiguous 18 MB physical memory chunk (`kmalloc_init(1024 * 1024 * 18)`).
- Block structure: `kmalloc_block_t` (size: 4-byte aligned, `is_free`, `next` pointer).
- Search policy: First-fit linked-list traversal.
- Splitting: Blocks larger than requested by at least `sizeof(kmalloc_block_t) + 8` bytes are split.
- Coalescing: `kfree()` marks blocks free and runs a single-pass loop merging physically contiguous adjacent free blocks (`curr + sizeof(header) + size == curr->next`).

### 4.2 Interrupts and Exceptions ([`arch/i386/kernel/idt.c`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/idt.c), [`arch/i386/boot/vectors.asm`](file:///home/ataik/Projects/MUPIX/arch/i386/boot/vectors.asm))
- Vectors 0–31: CPU exceptions. Exceptions 8, 10–14, 17, 21, 29, 30 receive CPU-generated error codes; all other vectors push a dummy error code `0` to keep a uniform stack frame.
- Exception 14: Routed to `vm_handle_fault(r)`.
- Other exceptions (< 32): Cause an unrecoverable kernel panic with the exception name.
- Vectors 32–47 (IRQs):
  - IRQ0 (Vector 32): PIT timer tick (100 Hz), calls `sched_tick()`.
  - IRQ1 (Vector 33): PS/2 keyboard interrupt, calls `keyboard_handler(r)`.
  - Slave PIC (IRQs 8–15 / vectors 40–47): Sends EOI (`0x20`) to both PIC2 (`0xA0`) and PIC1 (`0x20`). Master IRQs send EOI to PIC1 only.
- Vector 0x80: Dedicated software syscall interrupt gate with DPL 3 (`0xEE`).

### 4.3 Tasking and Scheduling ([`kernel/mm/sched.c`](file:///home/ataik/Projects/MUPIX/kernel/mm/sched.c), [`arch/i386/kernel/task.c`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/task.c))
- Data Structures:
  - `sched_task_t`: Internal scheduler descriptor containing PID, state (`RUNNING`, `READY`, `BLOCKED`, `ZOMBIE`), priority, time slice, `esp` context, stack pointers, and circular queue link `next`.
  - `task_t`: High-level struct definition in `kernel/include/kernel/task.h` (in practice, `task_get_current()` casts `sched_task_t` to `task_t`).
- Queue Structure: Single circular linked list (`ready_queue`).
- Context Switching:
  - Implemented in [`arch/i386/boot/switch.asm`](file:///home/ataik/Projects/MUPIX/arch/i386/boot/switch.asm) (`switch_to_task(uint32_t *old_esp, uint32_t new_esp)`).
  - Pushes callee-saved registers (`ebp`, `ebx`, `esi`, `edi`), saves current stack pointer to `[old_esp]`, updates `esp` with `new_esp`, pops callee-saved registers, and returns (`ret`).
- Preemption:
  - IRQ0 fires every 10 ms (100 Hz). `sched_tick()` decrements `current->time_slice`.
  - Quantum: 10 ticks (100 ms). When slice reaches 0, `sched_schedule()` switches to the next `TASK_READY` process.
- Ring Transitions: On context switch to a task with a `kernel_stack_top`, the scheduler calls `tss_set_stack(next->kernel_stack_top)` to update `tss.esp0`.

### 4.4 Filesystem: MUPIXFS ([`kernel/fs/mupixfs.c`](file:///home/ataik/Projects/MUPIX/kernel/fs/mupixfs.c), [`tools/mkmupixfs.c`](file:///home/ataik/Projects/MUPIX/tools/mkmupixfs.c))
- Read-only, flat archive format loaded directly into memory as a Multiboot module.
- Binary Layout:
  1. Header (12 bytes, packed):
     - `char magic[4]`: `"MFF1"`
     - `uint32_t num_files`: Total file count
     - `uint32_t image_size`: Total byte size of image
  2. Entry Table (`num_files` × 72 bytes, packed):
     - `char name[64]`: Null-terminated filename (base name, directory prefixes stripped)
     - `uint32_t offset`: Byte offset from image start to file contents
     - `uint32_t size`: Byte size of file
  3. File Data: Raw concatenated binary payloads.
- In-memory Operation: `mupixfs_load_file(name, &size)` performs linear lookup and returns a direct pointer into the in-memory archive.

### 4.5 System Call ABI ([`arch/i386/kernel/syscall.c`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/syscall.c), [`libc/src/syscall.c`](file:///home/ataik/Projects/MUPIX/libc/src/syscall.c))
- Trap Gate: `int $0x80`.
- Register Convention:
  - `eax`: Syscall number (input) / Return value (output)
  - `ebx`: Argument 1
  - `ecx`: Argument 2
  - `edx`: Argument 3
- Dispatch Table:

| Syscall # | Name | Arguments | Description / Implementation Reality |
|---|---|---|---|
| 0 | *Invalid* | - | Trapped, returns -1 |
| 1 | `sys_print` | `ebx`=string, `ecx`=color, `edx`=newline | Bounds-checked copy from userspace, prints to VGA |
| 2 | `sys_clear` | - | Clears VGA text screen, returns 0 |
| 3 | `sys_yield` | - | Calls `task_yield()`, triggers reschedule, returns 0 |
| 4 | `sys_fork` | - | Calls `task_fork()`, returns child PID to parent |
| 5 | `sys_exit` | `ebx`=status | Marks task `TASK_ZOMBIE`, reschedules; never returns |
| 6 | `sys_execve` | `ebx`=path, `ecx`=argv, `edx`=envp | Loads ELF from MUPIXFS, replaces execution context |
| 7 | `sys_getpid` | - | Returns current task PID |
| 8 | `sys_sleep` | `ebx`=ticks | **Stub**: Loop calling `task_yield()` N times |
| 9 | `sys_reboot` | - | Sends `0xFE` to keyboard controller port `0x64`, halts |
| 10 | `sys_wait` | `ebx`=status_ptr | **Stub**: Yields once and always returns -1 |
| 11 | `sys_read` | `ebx`=buf, `ecx`=len | Yields until keyboard buffer has character; writes 1 byte |

- Memory Safety: Kernel validates user pointers using `copy_from_user` and `strncpy_from_user`. Pointers at or above `USER_SPACE_LIMIT` (`0xC0000000`) or causing address arithmetic wrap-around are rejected with `-1`.

### 4.6 Userspace Execution & Initialization Reality
- PID Numbering Discrepancy:
  - In `sched.c`: `next_pid` starts at 1 (Kernel task gets PID 1).
  - In `task.c`: `next_pid` starts at 100 (`static uint32_t next_pid = 100`).
  - Result: `task_create(init_wrapper)` gets PID 100.
  - When `init` calls `fork()`, the child task gets PID 101, and `fork()` returns 101 to the **parent**.
- Fork & Execve Interaction in `user/init/init.c`:
  - `init.c` contains:
    ```c
    const int pid = fork();
    if (pid == 101) { // Everything starts after 100
        char *argv[] = {"shell", NULL};
        execve("shell", argv, NULL);
    }
    ```
  - Because `fork()` returns the child's PID (101) to the **parent**, the parent process enters the `if (pid == 101)` branch and executes `execve("shell")`, converting `init` into `shell`.
  - The child task created by `task_fork()` has `child->entry = NULL`. When the child is scheduled, `switch_to_task` enters `task_bootstrap()`, which sees `curr->entry == NULL` and immediately calls `task_exit(0)`. Thus, the child never runs user code.

---

## 5. Build, Clean, and Run Workflow

### 5.1 Toolchain Requirements
- Host: Linux / x86_64 environment.
- C Compiler: `clang` with `--target=i386-elf` and `-m32`.
- Assembler: `nasm` (ELF32 output `-f elf32`).
- Linker: `ld.lld` (ELF i386 emulation `-m elf_i386`).
- Host C Compiler: `clang` or `gcc` (to build `tools/mkmupixfs`).
- Virtual Machine: `qemu-system-i386`.

### 5.2 Build Commands
```bash
# Clean previous build artifacts
make clean
# Or legacy script:
./clean_all.sh

# Build kernel binary and initrd image
make ARCH=i386
# Or legacy wrapper script:
./build_i386.sh
```

### 5.3 Targets Produced
1. `kernel.bin`: Multiboot-compliant kernel binary (ELF32).
2. `tools/mkmupixfs`: Host executable for building the filesystem image.
3. `user/init/init`: Freestanding userspace ELF32 binary (entry `_start` at `0x400000`).
4. `user/shell/shell`: Freestanding userspace ELF32 binary (entry `_start` at `0x400000`).
5. `mupixfs.img`: Initial ramdisk image containing `init` and `shell`.

### 5.4 Execution in QEMU
```bash
qemu-system-i386 \
  -kernel kernel.bin \
  -initrd mupixfs.img \
  -serial stdio \
  -display curses   # Or -display gtk / default window
```

### 5.5 Test Suite
- **Automated Tests**: **None**. There are no unit test frameworks, integration test suites, or test targets in `Makefile` or the codebase. Verification is purely interactive/manual via QEMU.

---

## 6. Coding and Architectural Invariants

1. **Freestanding Environment**: Kernel and userspace code compile with `-nostdinc -fno-builtin -fno-stack-protector -fno-pie -ffreestanding`. Never include host C library headers (e.g., `<stdlib.h>` from `/usr/include`).
2. **Include Paths**:
   - Kernel code includes `kernel/include` and `arch/$(ARCH)/include`.
   - Userspace code includes `libc/include`.
3. **Linker Symbols**:
   - Kernel boundaries in [`arch/i386/linker.ld`](file:///home/ataik/Projects/MUPIX/arch/i386/linker.ld) are `__kernel_start` and `__kernel_end` (NOT `&end`).
   - Post-boot placement boundary is tracked in C by `placement_end` in [`arch/i386/kernel/paging.c`](file:///home/ataik/Projects/MUPIX/arch/i386/kernel/paging.c).
4. **Packed Structs**: Hardware, filesystem, and register structures must use `__attribute__((packed))` to avoid compiler-introduced padding (`struct idt_entry`, `struct gdt_entry`, `struct regs`, `struct mupixfs_header`, `struct mupixfs_entry`).
5. **No Per-Process Page Tables**: Currently, all execution (kernel and user) runs within the identity-mapped `kernel_page_dir`. User code protection depends on memory address checks (`USER_SPACE_LIMIT`) and page flag settings.
6. **Documentation Symlink Preservation**: The `docs/` folder is a symlink to an independent Git repository (`../mupix-docs/mupix-docs/src/content/`). Do not initialize git in it, rewrite its structure, or commit changes through the MUPIX tree.

---

## 7. Current Implementation Status and Known Gaps

### 7.1 Verified Working Features
- Multiboot 1 boot and stack setup.
- 80x25 VGA text output with scrolling and cursor positioning.
- Dual-output logging (VGA + COM1 serial port).
- GDT, TSS, and LDT setup for Ring 0 / Ring 3 privilege transitions.
- PIC remapping and PIT timer interrupt generation at 100 Hz.
- PS/2 keyboard scancode decoding with Shift handling and ring buffer.
- Physical memory management via dynamic bitmap, 64-frame pool, and double-free detection.
- 2-level paging with identity mapping.
- First-fit heap allocator (`kmalloc` / `kfree`) with one-pass coalescing.
- Round-robin preemptive scheduler with 100 ms quantum.
- Flat initial ramdisk filesystem (`MUPIXFS`) and host packing tool (`mkmupixfs`).
- Basic ELF32 parsing and loading for statically linked freestanding executables.
- Software interrupt (`int $0x80`) syscall gate and user pointer bounds checking.
- Interactive shell (`help`, `version`, `clear`, `reboot`, `exit`).

### 7.2 Known Gaps and Deficiencies
1. **Compilation Failure in Clean Build**:
   - [`libc/src/unistd.c:38`](file:///home/ataik/Projects/MUPIX/libc/src/unistd.c#L38) calls `syscall(11, &c, 1, 0);` without casting `&c` to `uint32_t`. Under modern Clang (`-Wall -Wextra`), this produces `-Wint-conversion` error, blocking `user/init/init`, `user/shell/shell`, and `mupixfs.img` from building.
2. **Fork Implementation Semantics**:
   - `task_fork()` does not set up a user-mode return path for the child. The child task starts at `task_bootstrap()`, finds `curr->entry == NULL`, and terminates immediately via `task_exit(0)`.
   - `init.c` relies on checking `pid == 101` in the parent process to launch `shell`.
3. **Missing Process Isolation**:
   - Tasks do not have independent Page Directories. User processes share kernel memory mappings.
   - Fork does not implement copy-on-write (COW).
4. **Syscall Stubs**:
   - `sys_wait`: Yields and returns -1. Zombie tasks are never reaped and leak scheduler slots.
   - `sys_sleep`: Busy-yield loop (`task_yield()` N times), not a true timer-based wait.
   - Userspace `malloc` and `free` in `libc/src/stdlib.c`: Stubs (`malloc` returns NULL, `free` is a no-op). No `brk` / `sbrk` syscall exists.
5. **Multi-Architecture Support**:
   - `arch/arm` and `arch/riscv` are empty stubs consisting only of `make.config`. No source files, headers, or linker scripts exist.
6. **Dead / Unused Files**:
   - `kernel/utility/kmsg.c` and `kernel/include/kernel/kmsg.h` are incomplete, broken (`printk` lacks parameters), and excluded from `Makefile`.
   - `kernel/mm/memorymgr.o` is an obsolete pre-compiled object file with no corresponding source file in the repository.
   - `mupix.iso` exists in the repository root, but there is no build target or script in the tree to generate it.

---

## 8. Source-of-Truth and Discrepancy Matrix

| Feature / Topic | Source Code Reality | Documentation / Changelog Claim | Source of Truth |
|---|---|---|---|
| **Build Toolchain** | `Makefile`: `clang`, `nasm`, `ld.lld`, `--target=i386-elf` | `README.md`, `get-started.mdx`: claims GCC (`gcc-multilib`, `i686-elf-gcc`, `ld`) | Source Code (`Makefile`) |
| **Build Scripts** | `build_i386.sh` is 16 lines wrapping `make ARCH=i386`. No `src/` directory. | `README.md`: claims `build_i386.sh` takes `--fullcln` and `--dist`, refers to `src/Makefile` | Source Code (`build_i386.sh`) |
| **Boot Sequence Order** | `arch_init.c`: GDT -> IDT -> STI -> MemMap -> PMM -> Paging -> VM -> kmalloc(18MB) -> Sched -> FS -> kmain | `UPDATES.md`: Paging before memory_init; `arch-i386.mdx`: FS -> Paging -> PMM -> kmalloc -> VM -> GDT -> IDT -> Sched -> kmain | Source Code (`arch_init.c`) |
| **PMM Allocator** | `pmm.c`: Bitmap allocator with dynamic relocation, 64-frame pool, double-free checks | `kernel-mm.mdx`: Claims PMM is a bump allocator where `pmm_free()` is a no-op | Source Code (`pmm.c`) |
| **Heap Initialization** | `kmalloc_init(size_t heap_size)`: allocates 18 MB contiguous chunk from PMM | `kernel-mm.mdx`: Claims `kmalloc_init` takes `pmm_region_t *regions, int count` | Source Code (`kmalloc.c`) |
| **MUPIXFS Header** | `fs.h`: `magic[4]`, `num_files`, `image_size` (12 bytes) | `UPDATES.md`: claims `magic[4]`, `file_count`, `data_offset` | Source Code (`fs.h`, `mkmupixfs.c`) |
| **Linker Boundary Symbol** | `linker.ld`: `__kernel_start` and `__kernel_end` | `UPDATES.md`: claims `kernel_end_final`; `arch-i386.mdx`: claims `end = .;` | Source Code (`linker.ld`) |
| **Userspace Malloc** | `libc/src/stdlib.c`: `malloc()` returns `NULL` | `UPDATES.md`: claims `malloc / free` exposed in libc for userspace | Source Code (`libc/src/stdlib.c`) |
| **Init PID Check** | `init.c`: `if (pid == 101)` executes in the parent process | `init-and-shell.mdx`: claims child process runs the branch and checks for PID 101 | Source Code (`init.c`, `task.c`) |

---

## 9. Unresolved Questions Requiring Human Clarification

1. **Intended Compiler Standard**: Is Clang/LLD intended to be the sole official toolchain going forward, or should `Makefile` support GCC cross-compilers as described in the public documentation?
2. **Fix for `libc/src/unistd.c` Type Mismatch**: When fixing the build failure on `libc/src/unistd.c:38`, should `syscall(11, (uint32_t)&c, 1, 0)` be applied, or should `syscall`'s argument signatures in `libc/include/unistd.h` and `libc/src/syscall.c` be updated to `uintptr_t` / `void *`?
3. **Fork & Process Execution Architecture**: Is the current fork behavior (parent execing shell, child dying immediately) an acknowledged temporary workaround, or is the intention to complete true fork semantics (`child_regs` restoration via `iretd` and per-process memory spaces)?
4. **ISO Image Generation Workflow**: What script or tool was used to generate `mupix.iso`, and should a `make iso` target using `grub-mkrescue` or `xorriso` be added to `Makefile`?
5. **Fate of Experimental Files**: Should incomplete or obsolete files (`kernel/utility/kmsg.c`, `kernel/include/kernel/kmsg.h`, `kernel/mm/memorymgr.o`) be formally completed, or cleaned from the repository?
