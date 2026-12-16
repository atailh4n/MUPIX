# Host-side test suites

`make test-host` runs `scripts/run_tests.sh`, which builds and runs each
suite with the host compiler (clang) and the host C library.

There are two kinds of suite, and the distinction matters when a kernel
change breaks a test:

- **Real code** - the suite compiles the actual kernel source and drives
  it with fakes. A failure here is a kernel bug.
- **Mirror / format test** - the suite reimplements the logic on the host
  (or exercises the host libc) to pin down an on-disk format or an
  invariant. A failure here means the expected contract changed, but the
  suite does not run the kernel implementation itself.

| Suite | Source | Kind |
|-------|--------|------|
| `test_mupixfs` | `tests/test_mupixfs.c` | Mirror: parses a MUPIXFS image by reimplementing the layout; does not compile `kernel/fs/mupixfs.c`. |
| `test_elf` | `tests/test_elf.c` | Mirror: validates ELF32 headers/phdrs with its own structs; does not compile `arch/i386/kernel/elf32.c`. |
| `test_libc_string` | `tests/test_libc_string.c` | Mirror: exercises the **host** libc's `string.h`, not `libc/src/string.c`; it pins down expected semantics only. |
| `test_pmm` | `tests/test_pmm.c` + `kernel/mm/pmm.c` | Real code (arch memory layout, console and panic stubbed; includes an allocation/free benchmark). |
| `test_kmalloc` | `tests/test_kmalloc.c` + `kernel/mm/kmalloc.c` | Real code (fake identity direct map, fake PMM contiguous allocator, captured console/panic): alignment, overflow, split/coalesce, OOM contract, invalid/double free. |
| `test_object` | `tests/test_object.c` + `kernel/object/object.c` | Real code (kmalloc/kfree and panic stubbed). |
| `test_block` | `tests/test_block.c` + `kernel/block/block.c` | Real code (in-memory fake devices). |
| `test_fat32` | `tests/test_fat32.c` + `kernel/fs/fat32.c`, `kernel/block/block.c` | Real code (in-memory fake block devices, programmatically built FAT32 images). |
| `test_vfs` | `tests/test_vfs.c` + `kernel/fs/vfs.c` | Real code (RAM filesystem defined by the test). |
| `test_acpi_aml` | `tests/test_acpi_aml.c` + `kernel/acpi/acpi_aml.c` | Real code (pure parser, synthetic AML blobs). |
| `test_acpi_madt` | `tests/test_acpi_madt.c` + `kernel/acpi/acpi_madt.c` | Real code (pure parser, synthetic tables). |
| `test_fdt` | `tests/test_fdt.c` + `kernel/fdt/fdt.c` | Real code (pure parser, hand-built device-tree blobs). |
| `test_random` | `tests/test_random.c` + `kernel/random/random.c` | Real code (arch entropy hook and kernel symbols stubbed). |
| `test_errno` | `tests/test_errno.c` + `kernel/syscall/errno.c` | Real code (pure subsystem-status to errno mappings; no arch code linked). |
| `test_vma` | `tests/test_vma.c` + `kernel/mm/vma.c` | Real code (kmalloc/kfree mapped onto the host allocator). |
| `test_pipe` | `tests/test_pipe.c` + `kernel/include/kernel/pipe.h` | Real code: the inline ring helpers. The blocking/end-accounting half of `kernel/ipc/pipe.c` is covered by the in-kernel A1 test. |
| `test_shell_parse` | `tests/test_shell_parse.c` + `user/shell/parse.c` | Real code (expansion callbacks stubbed). |
| `test_utsname` | `tests/test_utsname.c` + `kernel/include/kernel/utsname.h` | Real code: the uname payload layout helpers. |
| `test_fb` | `tests/test_fb.c` + `kernel/drivers/fb.c` | Real code: the pure framebuffer helpers (`fb_pixel_offset`, `fb_convert_color`, `fb_valid`); no video memory is touched. |
| `test_pci` | `tests/test_pci.c` + `arch/riscv64/include/arch/pci.h` | Real code: the header-only pure PCI helpers (ECAM offset with bounds, BAR size decoding, MMIO window allocation). |
| `test_dag` | `tests/test_dag.c` + `kernel/dag/dag.c` | Real code: the pure fixed-size DAG core (readiness, pending counts, duplicate/self/cycle rejection, ready bitmask). |
| `test_net` | `tests/test_net.c` + `kernel/net/*.c` | Real code: the IPv4 stack driven by a fake netdev with synthetic frames (checksums, header validation, ARP cache/replies, ICMP echo, ping RTT/timeout). |
| `test_input` | `tests/test_input.c` + `kernel/input/keymap.c` | Real code: the pure evdev keycode -> console byte mapping (US layout, control keys, multi-byte arrow sequences, ignored releases). |
| `test_partition` | `tests/test_partition.c` + `kernel/block/partition.c`, `kernel/block/block.c` | Real code: MBR (primaries, extended chain, loop protection), GPT (header/entries CRC, GUIDs), superfloppy and zeroed disks over in-memory images. |
| `test_device` | `tests/test_device.c` + `kernel/include/kernel/device.h` | Real code: the header-only pure helpers (user/device MMIO area check, I/O port range check). The object and mapping half of `kernel/device/device.c` needs the scheduler, fd layer and page tables; `user/devtest` covers it in QEMU. |
| `test_block_ipc` | `tests/test_block_ipc.c` + `kernel/block/block_ipc.c`, `kernel/block/block.c` | Real code: the kernel-side block-server client driven by a fake transport that plays the server over an in-memory disk (request packing, reply validation, error mapping, counters). The IPC transport itself needs the scheduler; `user/blktest` covers the server in QEMU. |
| `test_comm` | `tests/test_comm.c` + `kernel/include/kernel/process.h` | Real code: the pure comm-name helper (basename, truncation to 15 bytes, NUL termination) that ps prints. |
| `test_stdio` | `tests/test_stdio.c` + `libc/src/stdio.c` | Real code: the line-buffered writer with `write(2)` captured by the test (newline included in the line's single write, partial lines only at exit). |
| `test_memmap` | `tests/test_memmap.c` + `kernel/mm/memmap.c` | Real code: the boot memory-map range merge (sort, coalesce overlaps and adjacency, drop empty ranges). |

## Adding a suite

`run_tests.sh` does not auto-discover tests: add the compile line *and* the
`run_test` line by hand. Put the include path that matches the code under
test (`-Ikernel/include`, and `-Iarch/<arch>/include` only when an arch
header is genuinely needed).
