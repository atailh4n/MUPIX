# MUPIX Changelog

---

## Unreleased - Ring 3 services, musl and tooling

- **Threads:** process/thread split (`struct process` + thread tasks),
  `clone` with the Linux flags, `gettid`, `exit_group`, per-thread kernel
  stacks; `futex` keyed by physical address with CLEARTID wakeups, so
  musl pthreads (mutex, condvar, join, TLS, per-thread errno) work.
- **musl:** musl 1.2.5 runs on riscv64 and i386 over a MUPIX syscall
  layer (`musl/` overlay, `make musl`), with i386 `%gs` TLS through a
  per-process LDT (`set_thread_area`).
- **Time:** `clock_gettime`/`clock_getres`/`gettimeofday`/`nanosleep`/
  `clock_nanosleep`, a monotonic 64-bit tick clock with a riscv sub-tick
  fraction and a CMOS/goldfish RTC anchor for realtime.
- **Networking:** virtio-net on both arches, Ethernet/ARP/IPv4/ICMP,
  UDP + DNS, a TCP client, `ping` and `httpget` (`ping google.com`
  works), and a ring-3 network server.
- **Ring 3:** console, block, filesystem, network and process servers
  over capability IPC; endpoint descriptors; `/services` name lookup;
  device capabilities (MMIO, port I/O, DMA); the display server;
  `kill` and process introspection.
- **Memory:** user heap (VMA list, `brk`, anonymous `mmap`/`munmap`/
  `mprotect`), partitioned disks (MBR/GPT), DMA and device mappings.
- **Hardening:** ChaCha20 CSPRNG, stack ASLR, stack canaries, W^X,
  read-only text, FPU context switching, negative-errno syscall returns.
- **i386:** virtio-gpu, PCI enumeration, virtio-net, PS/2 through the
  IOAPIC, SMP scheduler and filesystem locking.
- **riscv64:** a second complete platform - Sv39 higher half, traps,
  timers, virtio, PCI, multi-hart SMP, user mode, ELF64 and musl.
- **Tools and process:** `MAINTAINERS` with `scripts/get_maintainer.py`
  and `scripts/format_check.py` (style, SPDX and documentation checks),
  SPDX headers across the tree, the `ed` line editor, the `install`
  program and a dd-able USB image target.

---

## Memory Work - Memory ownership hardening

- **kmalloc:** `max_align_t`-aligned payloads, overflow-safe sizing, and
  `NULL` on OOM; added `kmalloc_fatal()` for boot-critical callers.
  `kfree()` now validates block headers and links, rejects invalid and
  double frees, and coalesces neighbouring free blocks in O(1).
- **PMM:** cursor- and word-aware first-fit scanning, OOM returns frame 0,
  and `pmm_free()` refuses unaligned, out-of-range and double frees without
  touching the bitmap. Boot self-check is enabled by default on both
  architectures.
- **Tests:** real-source host suites for `pmm.c` and `kmalloc.c` (including
  an allocation benchmark), with clean-build QEMU smoke verified on i386
  and riscv64.
- **Docs:** added Memory Ownership & Failure Contracts and updated the
  Kernel Memory Management guide, including the known gap between
  reserved and allocated frames in the single bitmap.

---

## v0.6.0 "Beryl" - 2026-12-15

94 commits since `29adbdb` (the start of this development cycle), ending at
`75185a6`. Summarised by area, with the full commit list at the end.

### Kernel and memory
- Honest PMM accounting, mmap-gap and bootloader reservations, then a
  base-relative bitmap so RAM above 4 GiB-class bases (riscv at 0x80000000)
  fits the static bitmap.
- The higher half and a real direct map on i386 (linked at 0xC0100000,
  loaded at 0x100000), then the same on riscv64 with Sv39.
- Per-process page directories with a shared kernel half; user-pointer
  validation and safe ring-3 faults.
- A process/thread split (`struct process` + thread tasks), `clone`,
  `exit_group`; a VMA-based user heap with `brk`, anonymous `mmap`,
  `munmap` and `mprotect`.
- Kernel stacks sized for the deepest path, FPU context switching, and a
  32 KiB bootstrap stack on i386.

### SMP and interrupts
- ACPI (RSDP/XSDT, FADT, \_S5) with real shutdown/reboot; LAPIC/IOAPIC
  bring-up and a device MMIO window; AP bring-up with per-CPU state, a
  per-CPU scheduler with spinlocks, and per-CPU LAPIC timers.
- riscv64 multi-hart bring-up through SBI HSM.

### Object manager and IPC
- NT-style object manager (weak names, generation handles, parse/destroy,
  owner+mode), per-process handle tables, then endpoints with
  register-passed messages, call/reply, capability transfer, shared memory
  and rights restriction.
- `futex` + CLEARTID wakeups, and later `clone`-based threads.

### Storage and filesystems
- Block layer + ATA PIO, virtio-blk, a read-only FAT32 driver (type by
  cluster count, FAT[1] clean bit, FSInfo hints, LFN), write support,
  a Unix VFS mounting MUPIXFS at `/` and FAT32 at `/disk`, and a POSIX fd
  table with console stdio.
- MBR/GPT partition discovery, and a sequential-write fix (O(n²) -> linear).

### Userland and ABI
- Credentials (uid/gid) and Unix permission checks; negative-errno syscall
  returns with per-subsystem mapping; `argv`/`envp` and the auxiliary
  vector; per-process cwd; `lseek`/`fstat`/`dup`/`pipe2`/`getdents64`/
  `fcntl`/cloexec; `openat`, `uname`, time syscalls.
- A real shell (parser, pipes, redirection, `$()`, `&&`/`||`, PATH, history
  and cursor editing), `ls`/`cat`/`ed`/`ping`/`httpget`/`id`/`install`.
- The SDK/ABI contract (`sdk/ABI.md`, now 0.17).

### Networking
- virtio-net and an IPv4/ICMP stack on riscv64, then i386 PCI + virtio-net,
  UDP, a DNS resolver, `ping google.com`, a TCP client and `httpget`.

### Security
- ChaCha20 CSPRNG from boot entropy, stack ASLR, stack canaries, read-only
  text, and a framebuffer-console race fix.

### ring 3 services
- Console, block, filesystem and network servers running in user space over
  IPC, backed by device capabilities (MMIO, port I/O, DMA) - plus the
  display server.

### riscv64 port
- From a boot skeleton (OpenSBI, FDT, SBI console) to a full second
  architecture: Sv39 higher half, traps, timers, virtio-mmio/blk/net/input/gpu,
  PCI ECAM, a generic-kernel port, user mode, ELF64, and musl 1.2.5 running
  with pthreads.

### Tooling and docs
- Shared PCI and virtio cores between arches; TinyCC as an optional i386
  userland compiler; the DAG-aware scheduler; an in-repo SDK with examples;
  README/AGENTS rewrites; root kept source-only; docs site moved to
  Astro/Starlight and republished.

### All commits in the range

- riscv64: multi-hart bring-up
- docs: follow the docs site to its Astro/Starlight checkout
- console: lock the framebuffer console state
- console: flush a partial line before waiting for input
- gpu: virtio-gpu on i386 through the shared driver
- services: readable ps, atomic console lines, correct prompt order
- arch: share the PCI scan and the virtio-net core
- build: keep the repository root source-only
- ipc: a user-space network server
- ipc: a user-space filesystem server over the block server
- ipc: a user-space block server (the first ring-3 driver)
- mm: device capabilities - MMIO mapping, port I/O and DMA buffers
- ipc: endpoint descriptors and the first console server
- kernel: one version and codename, MUPIX 0.6.0 "Beryl"
- block: find and mount FAT32 inside MBR/GPT partitioned disks
- i386: PCI enumeration and virtio-net
- riscv64: virtio-input keyboard
- docs: bring README and AGENTS up to date, drop stale wrappers
- vga: handle carriage return and tab
- user: installer program and bootable USB image target
- fat32: continue sequential writes from the cursor
- user: ed, a line editor
- time: anchor the monotonic sub-tick fraction to the tick
- libc: a real user-space malloc on brk()
- net: report ping RTT in nanoseconds
- net: a TCP client and httpget
- net: UDP, a DNS stub resolver and a ping program
- net: virtio-net driver and a minimal IPv4/ICMP stack
- time: clock_gettime/getres, gettimeofday and nanosleep
- kernel: provide the 64-bit division builtins for i386
- ipc: futex, CLEARTID wakeups and musl pthreads on riscv64
- kernel: gate the boot demos and quiet the display server
- shell: line editing with cursor movement and command history
- mm: split processes from threads and add clone
- dag: dependency-aware task scheduling
- display: a user-space display server driven by IPC
- gpu: virtio-pci transport and a virtio-gpu framebuffer on riscv64
- pci: ECAM enumeration and BAR assignment on riscv64
- kernel: quiet exec/exit traces, honest errno text, an id program
- fb: linear framebuffer console on i386
- musl: run musl 1.2.5 on riscv64 over a MUPIX syscall layer
- exec: build the auxiliary vector on the initial stack
- exec: pass argv and envp to the new program
- fs: a POSIX descriptor table with console stdio
- user: a real shell - parser, pipes, redirection and disk apps
- fs: per-process working directory and relative paths
- fs: lseek, fstat, dup, pipe2, getdents64, fcntl and cloexec
- fpu: preserve user floating-point state across context switches
- mm: user heap and anonymous mappings behind a VMA list
- libc: negative-errno syscall convention with per-subsystem mapping
- sdk: ABI 0.1 contract, examples and staging target
- kernel: put the pure parsers and the ELF loaders in their homes
- kernel: tidy dead code, duplicate printers and header leaks
- build: optional TinyCC path for the i386 userland
- hardening: stack ASLR, stack canaries and read-only text
- random: ChaCha20 CSPRNG from boot entropy and getrandom
- ipc: shared-memory objects and capability restriction
- kernel: one generic boot flow for both architectures
- ipc: call/reply and one transferred capability per message
- ipc: synchronous endpoint objects with register-passed messages
- riscv64: stop printing every timer tick
- riscv64: real userland - ELF64 loading, fork/exec and the shell
- syscall: one generic dispatcher with per-arch trap glue
- riscv64: enter user mode with a real user address space
- riscv64: object manager, VFS and FAT32 with an embedded initrd
- riscv64: virtio-mmio transport and virtio-blk driver
- build: add disk and run-disk targets
- arch: 64-bit types, base-relative PMM, generic kernel on riscv64
- riscv64: Sv39 higher half, a real trap frame and the SBI timer
- riscv64: boot skeleton under OpenSBI with FDT parsing and SBI console
- vfs: lock the filesystem stack for SMP and stress it
- sched: SMP scheduler, spinlocks and per-CPU LAPIC timers
- arch: SMP AP bring-up with per-CPU state
- arch: APIC/IOAPIC bring-up and a device MMIO window
- acpi: RSDP/XSDT discovery, FADT parsing and real shutdown/reboot
- vfs: process credentials and Unix permission checks
- vfs: writable namespace and shell file commands
- fat32: write support - create, mkdir, write, truncate, unlink
- fs: descriptors on the VFS, readdir/stat, shell ls and cat
- vfs: Unix-style VFS with MUPIXFS and FAT32 mounted at boot
- fs: read-only FAT32 core over the block layer
- block: generic block-device layer and an ATA PIO driver
- object: per-process handle tables and object-backed descriptors
- object: NT-style object manager core
- arch: validate every user pointer before the kernel touches it
- build: track linker scripts and stage the ISO tree under build/
- boot: put the virtual entry point in the ELF header
- mm: give every user process its own page directory
- ci: verify the userspace binaries at their build output paths
- mm: run the kernel in the higher half with a real direct map
- mm: reserve mmap gaps and the remaining bootloader ranges
- mm: honest physical memory accounting in the PMM
- ci: invoke ld.lld instead of the generic lld driver
- sys_read: read input from serial as well as PS/2 keyboard

---

# Earlier entries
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
