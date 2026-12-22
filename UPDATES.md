# MUPIX Changelog

---

## Unreleased

- Task 03 "boot arguments, root selection and mount policy" completed
  (B0-B9, B6b-B6e).  The kernel parses the bootloader command line once
  (Multiboot on i386, Multiboot2 on amd64, FDT `/chosen/bootargs` on
  riscv64) into a validated `key=value` table and delivers it only as
  PID 1's `argv`; there is no `/proc/cmdline`, `kenv` or boot-parameter
  object.  `init` selects `root=`/`usr=` from `ramfs`, `UUID=`,
  `PARTUUID=` or `/dev/<name>`, applies `rootflags`/`usrflags` defaults
  (`ro,nosuid` for disk roots, FAT32 synthetic `uid/gid/fmask/dmask`),
  retries only time-dependent errors until `rootdelay`, reports explicit
  `E_*` diagnostics and switches root with `root_switch`.  `blksrv`
  scans GPT/MBR and serves `BLK_LIST`; `fssrv` probes and opens FAT32
  volumes with refcounted volume ids.  The old kernel FAT32 mount path is
  gone: `fat32.c` is the shared `libs/libfat32` library, built only into
  userspace servers, so no FAT32 symbol exists in the kernel image.
  Boot order is `logd` first, with `LOG_ATTACH_STORAGE` when `fssrv` is
  ready.  Shutdown is coordinated by PID 1: `powerctl` only sends
  `SVC_OP_POWER`; `init` freezes service management, stops sessions,
  detaches log storage, runs `FS_OP_SYNC`/`FS_OP_UNMOUNT` per volume,
  stops `fs`, flushes and stops `block`, unbinds drivers, verifies DMA
  quiescence and then calls the architecture power hook (ACPI S5/reset
  on i386/amd64, SBI SRST on riscv64).  A failed sync or flush refuses
  power-off unless `--force` is given.  Service, driver and power control
  are split into `CAP_SERVICE_CONTROL`, `CAP_DRIVER_CONTROL` and
  `CAP_SYSTEM_SHUTDOWN`; `init` no longer accepts uid 0 as authority.
  New `scripts/mkdisk.sh` generates FAT32 test images (MBR, GPT, bad BPB,
  duplicate UUID).  Documentation: `docs/boot/contract.md`,
  `docs/boot/shutdown.md`, `docs/boot/service-authz.md` and `sdk/ABI.md`.
  ABI 0.25.

- Task 02 "advanced VFS and information classes" completed (V0-V10,
  VD1-VD3).  The kernel now has one mount table and a provider-backed VFS
  (mount/umount/root_switch, `MS_*` flags, bind inheritance, `MNT_DETACH`,
  `userfs`, sticky-bit ownership), `/dev` is a devfs provider with
  built-ins and dynamic nodes, `/usr` is a read-only bind of the initrd,
  and `sys_query` (138) replaces the old process/memory listing calls.
  The device access model is now three independent authorities:
  discovery (`device_list`, `/devices` lookup), inspection (namespace
  handle: `device_info`, `device_pci_read` with generation and quarantine
  validation, never MMIO/port/IRQ/DMA) and ownership (`device_claim`,
  handle-refcounted, `owner_gen`-stamped, revoking MMIO VMAs with TLB
  shootdown, silencing IRQs and quarantining unquiesced DMA).  Driver
  lifecycle stays with PID 1 and `drvmgr`; drivers receive only a
  restricted claim capability, and `drvmgr` administrative operations now
  check `CAP_DRIVER_CONTROL`.  New guest tests `drvtest` and an extended
  `devtest` cover the access matrix; the host suites add the same matrix
  simulation.  Documentation: `docs/vfs/model.md`,
  `docs/query/abi.md`, `docs/device/model.md`, `sdk/ABI.md`.  ABI 0.25.

- V6 `sys_query` (0.10 foundation task 02): syscall 138 now serves every
  information class -- `PROC_BASIC`, `PROC_CRED`, `PROC_VM`,
  `PROC_HANDLES`, `THREAD_BASIC`, `ENDPOINT_LIST`, `MOUNT_LIST`, `SYS_MEM`
  and `SYS_UPTIME` -- as fixed-width, pointer-free records with an
  Auth-A authority check (own process, same euid, or
  `CAP_DAC_READ_SEARCH`; `ENDPOINT_LIST` needs the capability) and a
  visibility filter that runs before `SYS_QUERY_ALL` counts.  New core
  pieces: `process_t.start_seq`, endpoint ids/owners in the global IPC
  table, `paging_user_rss()` on all three architectures,
  `time_boot_realtime_ns()`, and `VFS_PATH_MAX` (256) as the shared path
  ABI constant.  `ps`, `mem` and `id` use the new records, `proctest`
  became `querytest`, and syscalls 17 (`ps`), 18 (`meminfo`) and 84
  (`proc_list`) are retired (`-ENOSYS`); `dmesg` keeps its two APIs.
  `procsrv` now only serves `kill`.  ABI 0.24.

- Auth-A (0.10 foundation task 01): one immutable refcounted `cred_t`
  (real/effective/saved ids, groups, permitted/effective/inheritable
  capabilities) replaces every numeric uid check; `object_security_t`
  with ACLs and the single `security_check` decide access, and there is no
  uid-0 authority left (`scripts/no-uid0.sh`).  New syscalls 131..134:
  credential `token_create`/`token_apply`, `ipc_peer_cred` (the immutable
  sender snapshot attached to every IPC v2 message) and
  `device_set_security`.  Init starts each service from its own one-shot
  token using `/etc/mupix/services.policy`, applies
  `/etc/mupix/devices.policy`, and authorizes service/driver control with
  `CAP_SERVICE_CONTROL`/`CAP_DRIVER_CONTROL`.  fssrv and logd authorize
  clients with the kernel-certified peer credential.  The initrd now
  resolves nested entry names, so policy files live below `/etc/mupix`.
  `sdk/VERSION` stays 0.21; `sdk/ABI.md` documents the additions.

- Task 00 "terminal foundation and central logging". `libs/libtty` is now
  the single terminal state machine (termios, line discipline, ANSI/VT100
  screen model, key decoding, window size) behind `consrv` and the display
  terminal in `dispsrv`; the shell gained line editing and persistent
  history. The kernel ring is record-based and `SYS_DMESG` takes a sequence
  cursor; `logd` and `liblog` provide `LOG_WRITE`/`LOG_QUERY`/`LOG_STATS`/
  `LOG_ATTACH_STORAGE`/`LOG_DETACH_STORAGE` with 4 x 1 MiB rotation and a
  durable cursor. Signals gained `sigaction`/`sigprocmask`/`sigreturn` with
  user frames on i386, amd64 and riscv64, plus process groups
  (`setpgid`/`getpgid`). The ABI additions are syscalls 109..114 (probe,
  signals, process groups); `sdk/VERSION` stays 0.20 and `sdk/ABI.md`
  documents them together with the console and log protocols.

- Main-line tooling kept alongside the import: SPDX/copyright headers
  across the tree, MAINTAINERS with get_maintainer.py and format_check.py,
  and the amd64 Fedora OVMF layout detection.

- Stabilized console recovery and service startup. The default init refreshes
  sessions after a console change. Console workers share one process and
  the same libc thread launcher as the IPC, TLS, futex and thread tests.
  Oversized profile fields and conflicting publications are rejected.
- Driver supervision checks IPC sender PIDs. Oversized shared-memory list
  requests fail before mapping. Libc rejects partial remote close-on-exec
  lists with `E2BIG`. The syscall table and SDK ABI version are unchanged.
- Standalone kernel tests now omit userspace library sources and build rules.
  CI runs clang-tidy with separate include paths for kernel and library code.

- 0.9-E moves service discovery into the default init. Kernel slots 85–87
  now return `-ENOSYS`. ABI 0.20 adds optional sender credentials to IPC v2
  receive and a non-consuming endpoint status query through `fcntl`. Rebuild
  libc, programs, drivers and the kernel together. Dynamic publishers use
  `service_publish` and retain the returned generation for `service_unpublish`.
  `service_open` uses IPC, and the process server now uses call/reply.
  `test-init` boots four user images against an identical kernel on each
  architecture. `proctest` checks that logouts preserve unrelated service PIDs.
- 0.9-C and 0.9-D move FAT32 mount selection and network protocols into
  userspace. Kernel calls 70–75 are retired. Call 108 permits scoped PCI
  configuration reads. The standalone kernel links no storage or network
  library archives.

- 0.9-B splits the 2,579-line `kernel/syscall/syscall.c` into an
  architecture-independent 164-line dispatcher and explicit `SYS_*`-indexed
  dispatch table (`syscall.c`), a dedicated `usercopy.c` (`copy_from_user`,
  `copy_to_user`, `strncpy_from_user`), a private `kernel/syscall/internal.h`,
  and nine subsystem handler modules (`process.c`, `memory.c`, `ipc.c`,
  `filesystem.c`, `device.c`, `network.c`, `time.c`, `console.c`, `system.c`).
  Added the permanent `test_syscall_dispatch` host regression suite (923 checks,
  ASan/UBSan clean; **51/51** host suites passing) locking all 108 ABI slots
  (0..107, 106 bound, 0 and 82 unbound), `-ENOSYS` out-of-range handling,
  `need_resched` scheduling, and `usercopy.c` bounds. Verified across `i386`,
  `amd64`, and `riscv64` (`test-profiles`, `test-kernel-only`, `test-user-only`,
  `test-init`, `test-boot`, `test-drivers`, `proctest`, `sdk-examples`,
  `amd64 test-hardware`, and sequential `i386`/`riscv64 nettest`). ABI 0.19 and
  version 0.8.0 are unchanged.

- 0.9-A separates the block, FAT32 and network libraries. `fssrv` and
  `netsrv` now build without private kernel headers or sources. The new
  `test-user-only` target verifies bare, default and full user images.
  The syscall and service ABIs are unchanged.

- Each architecture builds a private `libkern.a`. The kernel can be built
  without userspace sources, headers or profiles. The i386 kernel no longer
  links the user syscall stubs. Run `make ARCH=amd64 test-kernel-only`
  to check the separation. i386 and riscv64 support the same target.

## v0.8.0 “Hang VCN” — 2026-12-17

- CPU-local idle tasks stay outside process enumeration. PID 1 is reserved
  for the selected `/init` on i386, AMD64 and RISC-V. Dynamic IDs start at 2.
- The bare profile supports a standalone rescue session or a supplied ELF.
  RISC-V accepts an external boot image and retains bundled ELF support.
- A clean logout no longer consumes the session crash budget. The service
  manager delays a clean restart by at least 200 ms. Driver management
  drains queued bind reports before evaluating timeouts again.
- The C library now consumes zero-padded numeric arguments correctly in
  driver and USB diagnostics. The xHCI controller state lives on the heap.
  Intel HDA acknowledges each response to keep codec discovery running.
- QEMU tests cover repeated logout, both init profiles and simultaneous
  driver binding on AMD64 Q35. SDK ABI remains 0.19.

---

## v0.8-D — AHCI/SATA, Intel e1000/e1000e Ethernet, Intel HDA Audio & ACPI Power Management (MUPIX 0.8 Complete) - 2026-12-17

- **PCI AHCI BAR5 & ACPI 2.0+ Power Management (`kernel/pci/pci.c`, `arch/amd64/acpi/acpi.c`, `libc/include/unistd.h`, `libc/src/unistd.c`, `user/powerctl/powerctl.c`, `mk/user.mk`):**
  extended `pci_register_devices()` to explicitly select BAR5 (ABAR) for AHCI
  controllers (`01:06:01`); extended `arch/amd64/acpi/acpi.c` to parse ACPI 2.0+
  12-byte GAS `X_PM1a_CNT_BLK` / `X_PM1b_CNT_BLK` across both I/O and MMIO
  address spaces; added `reboot(2)` libc wrapper and the `powerctl` CLI tool
  (`poweroff`, `reboot`, `quiesce`) which stops `fs`/`block` via `/services/svc`
  and gracefully unbinds every active driver via `/services/drvmgr` before
  invoking ACPI S5 poweroff or reset.
- **Standalone Modular AHCI 1.3.1 / SATA Driver (`drivers/ahci/` -> `drv_ahci`, `user/blksrv/blksrv.c`):**
  auto-discovered package (zero kernel headers, zero global state, zero 64-bit
  divisions) matching PCI `01:06:01`. Implements BIOS/OS handoff (`BOHC`),
  `GHC.AE`, port scan skipping ATAPI and binding SATA ATA drives, `IDENTIFY`
  decoding, LBA48/LBA28 multi-PRD 64 KiB `READ/WRITE DMA EXT`, `FLUSH CACHE EXT`,
  zero-copy DMA + bounce SHM, `TFES` & timeout fault isolation, and failed
  port-stop DMA quarantine. Publishes `/services/block.<dev>` (`block.v2`) and
  integrates seamlessly into `blksrv`.
- **Standalone Modular Intel e1000 / e1000e Ethernet Driver (`drivers/e1000/` -> `drv_e1000`, `libc/include/net_v2_ipc.h`):**
  auto-discovered package matching Intel Ethernet (`8086`, `02:00:00`). Supports
  `RAL0/RAH0` + fallback `EERD` MAC discovery for both classic 8254x and newer
  8257x/I217/I219 e1000e shift layouts, 32-entry RX + 16-entry TX DMA rings,
  non-blocking RX polling, promiscuous control, TX timeout fault isolation,
  failed-reset DMA quarantine, and `NET_V2_IPC_PROTO` (`/services/net.<dev>`).
- **Standalone Modular Intel HD Audio Driver (`drivers/hda/` -> `drv_hda`, `libc/include/audio_ipc.h`):**
  auto-discovered package matching PCI `04:03:*` (classic Intel HDA `04:03:00`
  and modern laptop cAVS/HDA `04:03:80`). Implements `GCTL.CRST` reset,
  `STATESTS` codec probing, CORB/RIRB verb rings, Root -> AFG -> DAC + Pin
  Complex topology walk (connection-list routing, D0 power-on, 48 kHz 16-bit
  stereo format `0x0011`, laptop `EAPD` speaker amp enable, amplifier gain/mute),
  4 x 4 KiB cyclic BDL DMA ring, failed-reset DMA quarantine, and
  `AUDIO_V2_IPC_PROTO` (`/services/audio.<dev>`).
- **Host Integration Tests & 3-Arch Verification (`tests/test_hw_08d.c`, `tests/test_drvmgr.c`, `scripts/run_tests.sh`, `scripts/test_profiles.sh`):**
  added `test_hw_08d` (113 checks compiling real `ahci_core.c` + `e1000_core.c`
  + `hda_core.c` + `driver_sdk.c` + `drvmgr_core.c` + kernel `device.c`/`shmem.c`,
  ASan+UBSan clean). Full 3-arch profile matrix (`i386`, `amd64`, `riscv64`),
  UEFI GPT+FAT32 image, 3-arch SDK examples, and **48/48** host test suites pass
  with zero warnings.

---

## v0.8-C — Standalone USB HID (Keyboard/Mouse) & USB Mass Storage (BBB/SCSI) - 2026-12-17

- **Non-blocking xHCI Interrupt IN Poll & `consrv` USB Input Injection (`drivers/xhci/`, `libc/include/input.h`, `libc/include/usb_core.h`, `libc/src/usb_core.c`, `user/consrv/consrv.c`):**
  added `xhci_ep_xfer_poll()` and `usb_client_ep_xfer_poll()` using xHCI
  `Stop Endpoint` (`TRB 15`) + `Set TR Dequeue Pointer` (`TRB 16`) so idle
  USB HID Interrupt IN polls detach bounce DMA cleanly and return `-EAGAIN`
  without faulting the xHCI controller. Added `INPUT_OP_INJECT_EVENT` (`4`) and
  `INPUT_OP_POLL_POINTER` (`5`) to `/services/input` (`consrv`) so userspace
  USB HID drivers feed keyboard events through the existing `mupix_keymap_translate()`
  pipeline (US, Turkish Q `trq` UTF-8+AltGr, German `de`) and queue mouse
  motion/buttons with zero kernel changes or new syscalls.
- **Standalone USB HID Driver (`drivers/usb_hid/` -> `drv_usb_hid`):**
  auto-discovered package (zero kernel headers, zero global state) implementing
  HID Boot Keyboard (`03:01:01`) and Boot Mouse (`03:01:02`), `SET_PROTOCOL(Boot)`
  + `SET_IDLE(0)`, full Usage Page `0x07` → canonical `MUPIX_KEY_*` table
  (including ISO `0x64` → `MUPIX_KEY_102ND` and `RightAlt`/AltGr), phantom
  `ErrorRollOver` suppression, CapsLock state tracking, and 3/4-byte relative
  mouse + wheel decoding.
- **Standalone USB Mass Storage BBB/SCSI Driver (`drivers/usb_msc/` -> `drv_usb_msc`):**
  auto-discovered package (zero kernel headers, zero 64-bit divisions)
  implementing Bulk-Only Transport (`08:06:50`: 31B CBW, 13B CSW, `GET_MAX_LUN`,
  `BULK_ONLY_MASS_STORAGE_RESET` `0xFF`, BBB Section 6.7 STALL & Phase Error
  recovery) and SCSI block commands (`INQUIRY`, `TEST UNIT READY` + `REQUEST SENSE`
  `UNIT ATTENTION` handling, `READ CAPACITY (10/16)` >2 TiB support,
  `MODE SENSE (6)` write-protect `-EROFS`, 16 KiB chunked `READ/WRITE (10/16)`,
  and `SYNCHRONIZE CACHE (10)`). Publishes `/services/block.usb.<slot>` over
  `BLOCK_V2_IPC_PROTO`.
- **Host Integration Tests (`tests/test_usb_classes.c`, `scripts/run_tests.sh`, `scripts/test_profiles.sh`):**
  added `test_usb_classes` (66 checks linking real `usb_hid_core.c` +
  `usb_msc_core.c` + `xhci_core.c` + `usb_core.c` + `keymap.c` + `driver_sdk.c`
  + kernel `device.c`/`shmem.c`; ASan+UBSan clean), bringing the host suite to
  **47/47** passing suites.

---

## v0.8-B — Standalone xHCI 1.1/1.2 Host Controller & USB Core - 2026-12-17

- **USB Core & IPC v2 Protocol (`libc/include/usb_ipc.h`, `libc/include/usb_core.h`, `libc/src/usb_core.c`, `mk/user.mk`):**
  defined the cross-arch `USB_V2_IPC_PROTO` (`usb.v2`, `/services/usb.<dev>`)
  protocol with fixed 192-byte `mupix_usb_dev_info_t` and 8-byte
  `mupix_usb_ep_info_t` ABI records supporting controller discovery, device
  enumeration, root-hub rescan, Control/Bulk/Interrupt transfers, and endpoint
  stall recovery. Added portable bounds-checked Configuration Descriptor and
  UTF-16LE String Descriptor parsers plus reusable `usb_client_*` wrappers in
  userspace `libc`.
- **Standalone Modular xHCI Driver (`drivers/xhci/`, `user/lsusb/lsusb.c`, `scripts/test_profiles.sh`):**
  created auto-discovered `drivers/xhci` (`drv_xhci`, zero kernel headers, zero
  global state, no 64-bit divisions) matching PCI class `0x0C:0x03:0x30`
  (upgrading the disabled `xhci` placeholder in `profiles/drivers.conf`).
  Implements xHCI 1.1/1.2 with BIOS/UEFI `USBLEGSUP` handoff, dynamic 32B/64B
  (`CSZ`) context layouts, Scratchpad Buffer Arrays (`DCBAA[0]`), Link TRB
  producer/consumer rings, MSI/polling Event Ring delivery with async
  `Port Status Change` drain, USB 2.0 Port Reset + USB 3.0 auto-enable, FS
  `Evaluate Context` (`bMaxPacketSize0`), `Configure Endpoint`, Control/Bulk/
  Interrupt transfers, short-packet handling, `STALL` recovery (`Reset Endpoint`
  + `Set TR Dequeue`), hotplug/unplug `Disable Slot`, and failed-reset DMA
  quarantine + timeout/`HSE` fault isolation. Added `lsusb [-r]` CLI utility.
- **Host Integration Tests (`tests/test_xhci_drv.c`, `scripts/run_tests.sh`):**
  added `test_xhci_drv` (118 checks compiling real `xhci_core.c` + `usb_core.c`
  + `driver_sdk.c` + `drvmgr_core.c` + `device.c` + `shmem.c`; ASan/UBSan and
  TSan clean), bringing the host suite to **46/46** passing suites.

---

## v0.8-A — PCIe/ECAM, 64-bit BARs, AMD64 MSI & Standalone NVMe Driver - 2026-12-17

- **ACPI MCFG & AMD64 PCIe ECAM (`kernel/include/kernel/acpi_mcfg.h`, `kernel/acpi/acpi_mcfg.c`, `arch/amd64/drivers/pci.c`, `mk/kernel.mk`):**
  added a pure portable ACPI `MCFG` parser supporting multi-segment 64-bit ECAM
  tables, and enabled full 4 KiB extended PCIe configuration space on `amd64`
  via a single 4 KiB spinlock-serialized remapped slot in `MMIO_WINDOW_BASE`
  (preserving the 256 MiB MMIO window for device BARs/framebuffers), with
  seamless fallback to legacy x86 mechanism #1 (`0xCF8`/`0xCFC`).
- **64-bit Firmware BARs & PCIe MSI (`kernel/include/kernel/pci.h`, `kernel/pci/pci.c`, `kernel/device/device.c`, `arch/amd64/boot/vectors.S`, `arch/amd64/kernel/idt.c`, `arch/amd64/include/arch/lapic.h`):**
  removed the hardcoded 4 GiB ceiling in `take_firmware_bar()` on 64-bit
  architectures (fixing `mem_top` so >4 GiB BARs never starve the 32-bit
  fallback allocator), raised `PCI_MAX_DEVICES` to 64, added `pci_find_capability()`
  and `pci_enable_msi()` (32/64-bit address + per-vector masking + `INTx Disable`),
  and wired 32 exclusive LAPIC MSI vectors (`0x40..0x5F` -> logical IRQs `32..63`)
  on `amd64` with `device_exists()` guarding early kernel-owned PCI devices.
- **Standalone Modular NVMe 1.4/2.0 Driver (`drivers/nvme/`, `user/blksrv/blksrv.c`, `scripts/test_profiles.sh`):**
  created auto-discovered `drivers/nvme` (`drv_nvme`, zero kernel headers, zero
  global state, no 64-bit divisions) matching PCI class `0x01:0x08:0x02`
  (upgrading the disabled `nvme` placeholder in `profiles/drivers.conf`).
  Implements BAR0 probing (`CAP`/`VS`/`CC`/`CSTS`/`AQA`/`ASQ`/`ACQ`/doorbells),
  Admin + I/O queue pairs, `Identify Controller`/`Active NS List`/`Namespace`
  (512B and 4Kn), `PRP1`+`PRP2`/PRP-list multi-page transfers (including
  unaligned offsets and `MDTS` chunking), `READ`/`WRITE`/`FLUSH`, `CC.SHN`
  graceful shutdown, failed-disable DMA quarantine, and timeout/CFS/CID fault
  isolation. Publishes `/services/block.<dev>` (`block.v2`) and integrates into
  `blksrv`.
- **Host Integration Tests (`tests/test_acpi_mcfg.c`, `tests/test_nvme_drv.c`, `tests/test_pci.c`, `scripts/run_tests.sh`):**
  added `test_acpi_mcfg` (21 checks) and `test_nvme_drv` (109 checks; real
  `nvme_core.c` + `driver_sdk.c` + `drvmgr_core.c` + `device.c` + `shmem.c`
  against a full simulated NVMe 1.4 controller; ASan/UBSan and TSan clean),
  bringing the suite to **45/45** passing host test suites.

---

## v0.7.0 “Beryl” — 2026-12-17

- The full profile includes a persistent service manager, IPC v2, driver
  discovery, a public driver SDK, unified input and isolated VirtIO block drivers.
- The block service keeps the original disk identity and geometry across
  driver restarts. While the disk is absent it returns `ENODEV` even if
  a sibling disk is online.
- `blktest` defaults to read-only mode. Explicit `--rw` exercises restoration
  on disposable disks. QEMU tests cover both legacy and modern VirtIO PCI,
  driver crashes and recovery, and wait for each shell command to finish.
- The kernel reports 0.7.0. The SDK ABI remains 0.19.

## v0.7-I — Hotplug & Driver Recovery Hardening (MUPIX 0.7 Modular Foundation Complete) - 2026-12-17

- **Post-0.7-I real-QEMU & fault-injection audit fixes:**
  - *DMA early-free / failed-reset quarantine (`drivers/virtio_blk/virtio_blk_core.c`, `libc/src/driver_sdk.c`, `drivers/virtio_blk/main.c`):*
    `vblk_shutdown()` now tracks whether DMA ring addresses were programmed and
    checks `transport_reset()`'s return value; on reset failure it refuses to
    call `mupix_drv_dma_quiesce()`, instead invoking
    `mupix_drv_release_unquiesced()` BEFORE closing local DMA handles so the
    kernel immediately quarantines the device slot and pins all 12 DMA pages out
    of the PMM free list.
  - *Disk I/O timeout descriptor corruption (`drivers/virtio_blk/virtio_blk_core.c`, `drivers/virtio_blk/main.c`):*
    on poll timeout (`-ETIMEDOUT`), notify failure, or mismatched `used_id`,
    `vblk_abort_faulted()` marks `dev->faulted = 1` / `initialized = 0` and
    immediately resets the device so no subsequent request (e.g. sector `52`)
    can ever overwrite an in-flight request header/descriptor (sector `51`).
  - *`blksrv` automatic reconnect on driver rebind (`libc/src/blockclient.c`, `user/blksrv/blksrv.c`):*
    added `block_client_probe_v2()` and `v2proxy_refresh()` preferring the
    previous device name so `blksrv` transparently reconnects on `QUERY` (and
    idempotent `READ`) after `drvctl unbind`/`rebind`, while still never
    silently retrying ambiguous failed `WRITE`s.
  - *`drvmgr` live-driver adoption across restarts (`libc/include/svc_ipc.h`, `user/init/init.c`, `user/drvmgr/drvmgr_core.c`, `user/drvmgr/drvmgr.c`):*
    added `SVC_OP_LIST_DRVS` (`11`, 64-byte `mupix_svc_drv_info_t`) in PID 1
    and `try_adopt_driver()` in `drvmgr_resync()`, so restarting `drvmgr`
    adopts all running PID 1-supervised drivers as `BOUND` with full
    `drvctl unbind`/`rebind` control while leaving true external servers
    (`blksrv`/`netsrv`) as `EXTERNAL`.
  - *Reliable `test_boot.py` & non-destructive `blktest` (`scripts/test_boot.py`, `user/blktest/blktest.c`):*
    `test_boot.py` now drains/filters asynchronous service logs and matches
    zero-padded uppercase PCI hex IDs (`00001AF4:00001001` / `00001AF4:00001042`);
    `blktest` now saves, verifies, and restores original sector contents on all
    write tests (and supports `--ro` strictly read-only probing).
- **Cross-process MMIO VMA revocation & TOCTOU closure (`kernel/device/device.c`, `kernel/mm/shmem.c`, `kernel/include/kernel/object.h`, `kernel/include/kernel/process.h`):**
  added cycle-free non-owning MMIO mapper tracking (`mmio_procs[]`) plus
  lock-free `object_try_reference()` and `process_try_reference()`, ensuring
  `device_revoke()`, `device_unregister()`, `device_release()`, and
  close-without-unmap (`device_handle_remove()`) immediately tear down all live
  `VMA_KIND_DEVICE` mappings across owning processes with SMP TLB shootdown on
  each target `page_dir`. Closed the concurrent `device_mmio_map()` vs
  revocation TOCTOU window by re-verifying ownership under `device_lock` before
  releasing `mm_lock` (rolling back atomically on race), and serialized
  `process_release_mappings()` with `proc->mm_lock` +
  `device_mmio_on_vma_release()`.
- **Handle-slot-order-independent DMA crash quarantine (`kernel/device/device.c`):**
  updated `device_dma_alloc()` to track the actual driver `owner_pid` after
  capability transfer, and hardened `device_dma_on_buffer_release()` to check
  live-owner liveness (`cur->pid == slot->owner_pid && !cur->has_exited`) so
  abruptly crashing drivers with unquiesced DMA trigger quarantine and pin
  physical frames out of the PMM even if a DMA handle closes before the claim
  handle during process reap.
- **Driver Manager quarantine state & safe SDK teardown (`libc/include/drv_ipc.h`, `user/drvmgr/drvmgr_core.c`, `user/drvctl/drvctl.c`, `libc/include/mupix_driver.h`, `libc/src/driver_sdk.c`, `drivers/virtio_blk/`):**
  added `DRV_BIND_QUARANTINED` / `DRV_ERR_QUARANTINED` so `drvmgr` immediately
  recognizes kernel-quarantined devices on `RELEASED`/`REVOKED`/crash without
  re-claim loops, refuses `drvctl unbind`/`rebind` with `-ENODEV` until
  re-plugged at a fresh `dev_gen`, and added `mupix_drv_is_alive()` so
  `vblk_shutdown()` skips touching kernel-unmapped MMIO after hot-unplug/revoke.
- **End-to-end tests (`tests/test_hotplug_recovery.c`, `user/devtest/devtest.c`, `scripts/test_boot.py`, `scripts/run_tests.sh`):**
  added real-code multi-threaded integration suite `test_hotplug_recovery`
  (129 checks linking real `ipc.c`, `object.c`, `service.c`, `device.c`,
  `shmem.c`, `vma.c`, `drvmgr_core.c`, `driver_sdk.c`, and `virtio_blk_core.c`;
  ASan/UBSan and TSan clean) proving cross-process MMIO revocation + 200x
  TOCTOU stress, immediate `-EPIPE` wakeup for in-flight IPC v2 writes on
  driver death with zero silent write retries, 40-round concurrent sibling disk
  isolation, reversed handle-slot quarantine, slot reuse at `dev_gen + 1` with
  permanent stale endpoint/owner_gen rejection, shared-IRQ mid-storm drain, and
  exact zero-leak PMM/kmalloc accounting. Extended `devtest` with
  close-without-unmap VA reuse and `test_boot.py` with live `kill -9` driver
  crash quarantine + sibling disk survival checks.

---

## v0.7-H — Standalone Modular VirtIO Block Driver (in progress toward v0.7) - 2026-12-17

- **Generic PCI bus registration (`kernel/pci/pci.c`, `kernel/main.c`):**
  added `pci_register_devices()` invoked from `kernel_main()` before
  `device_init()` so every enumerated normal PCI endpoint (including
  secondary `virtio-blk-pci` disks and future 0.8 NVMe/xHCI controllers) is
  registered into the Dynamic Device Manager without touching any
  architecture `arch_init.c` or adding syscalls. For VirtIO-PCI (`0x1AF4`),
  vendor capability `0x09` selects the `COMMON_CFG` MMIO BAR instead of the
  MSI-X BAR.
- **Graceful driver stop & DMA quiesce lifecycle (`user/init/init.c`, `libc/include/mupix_driver.h`, `libc/src/driver_sdk.c`, `drivers/null/main.c`):**
  added an optional non-blocking stop pipe (`argv[5]`) from PID 1 on
  `SVC_OP_STOP_DRV(force=0)` and `mupix_drv_should_stop()` in the Driver SDK
  so DMA drivers reset hardware and call `mupix_drv_dma_quiesce()` cleanly on
  `drvctl unbind` instead of triggering IOMMU-less quarantine (`SIGKILL`
  escalation on timeout remains intact).
- **Standalone VirtIO Block driver package (`drivers/virtio_blk/`):**
  auto-discovered via `mk/drivers.mk` strictly against `libc/include` (zero
  kernel headers), supporting VirtIO-MMIO v1/v2, VirtIO-PCI legacy PIO
  (BAR0), and VirtIO-PCI modern MMIO (BAR4) with isolated per-instance
  queues/DMA buffers, zero-copy DMA and plain-SHM bounce paths, and
  `VIRTIO_BLK_T_FLUSH`. Publishes `/services/block.<dev_name>` over IPC v2
  (`BLOCK_V2_IPC_PROTO`, `libc/include/block_ipc.h`). Active manifests in
  `drivers/virtio_blk/manifest.conf` upgrade disabled placeholders in
  `profiles/drivers.conf` cleanly when building `PROFILE=full`.
- **Class service & test tooling (`libc/src/blockclient.c`, `user/blksrv/blksrv.c`, `user/blktest/blktest.c`, `scripts/test_boot.py`, `scripts/test_profiles.sh`):**
  added `block_client_init_v2()` / `block_client_flush()`, IPC v2 proxy
  delegation in `blksrv` when `/drv_virtio_blk` is installed (eliminating
  boot ownership races with `drvmgr`), `blktest <service-name>` IPC v2
  round-trip checks, and dual-disk `test-drivers` coverage.
- **Tests:** added real-code end-to-end integration test
  `tests/test_virtio_blk_drv.c` (117 checks compiling real `virtio_blk_core.c`,
  `driver_sdk.c`, `drvmgr_core.c`, `device.c`, and `shmem.c` across all 4
  VirtIO transports, concurrent dual-disk `pthread` I/O, graceful
  unbind/rebind persistence, RO/partial-init rollback, and crash-quarantine
  isolation; ASan/UBSan/TSan clean) and extended `test_drvmgr` and
  `test_driver_sdk`.

---

## Post-0.7-G integration fixes - 2026-12-17

- Boot drivers reserve their devices. Disk and network servers claim a
  matching generation. Overlapping ATA command ports exclude other owners.
  `drvctl list` reports the actual PID for externally claimed devices.
- Fixed unsigned formatting in `printf`, including mixed driver manifest
  fields. DMA tests obtain a normal user address and check mapping success.
- The VFS self-test creates the boot task's handle table, checks the root
  listing for `init`, and skips only absent optional fixtures.
- Profile changes now track the resolved payload, including removed programs.
- Added `test-drivers` to the QEMU CI matrix. It exercises the SDK test
  driver, disk ownership across service restarts and the common input path.

## v0.7-G — Unified Input Event Subsystem (in progress toward v0.7) - 2026-12-17

- **Unified 32-byte Input Event ABI (`kernel/include/kernel/input.h`, `libc/include/input.h`, `SYS_INPUT_READ = 107`):**
  standardized all hardware input sources on a fixed-width 32-byte
  `mupix_input_event_t` carrying monotonic timestamps, sequence numbers,
  source IDs, canonical Linux evdev `MUPIX_KEY_*`/`REL_*`/`BTN_*` codes, and
  live modifier bitmasks (`Shift`, `Ctrl`, `Alt`, `AltGr`, `Caps`, `Meta`).
- **Single kernel input pipeline (`kernel/input/input.c`, `ps2_scancode.c`):**
  replaced all duplicated hardcoded ASCII tables in `arch/i386/drivers/keyboard.c`,
  `arch/amd64/drivers/keyboard.c`, and the private byte ring in
  `arch/riscv64/drivers/virtio_input.c` with one canonical event queue, a
  full PS/2 Set-1 (`0xE0`/`0xE1`) decoder, poll-hook support for VirtIO-Input,
  and a non-stealing emergency console fallback (`input_console_getc()`).
- **Userspace keyboard layout engine (`libc/include/keymap.h`, `libc/src/keymap.c`, `consrv`, `kbdctl`):**
  moved keyboard layout selection to userspace with full UTF-8 and AltGr
  support for `us` (US QWERTY), `trq` (Turkish Q with `ı`/`İ`/`ğ`/`Ğ`/`ü`/`Ü`/`ş`/`Ş`/`ö`/`Ö`/`ç`/`Ç` + AltGr), and `de` (German QWERTZ). `consrv` consumes
  raw `input_read()` events and exposes `/services/input` IPC v2 live layout
  switching via `user/kbdctl` (`get`, `list`, `set <layout>`).
- **Tests:** added real-code host test `tests/test_input_unified.c` proving
  100% PS/2 vs VirtIO-Input event parity, userspace layout switching, blocking
  `pthread` wake/timeout, poll hooks, and fallback handoff (ASan/UBSan/TSan
  clean).

---

## v0.7-F — Modular Build System (in progress toward v0.7) - 2026-12-17

- **Modular build fragments (`arch/*/make.config`, `mk/kernel.mk`, `mk/user.mk`, `mk/drivers.mk`):**
  moved architecture kernel object lists and CRT/linker metadata into each
  architecture's own `make.config`, deduplicated shared kernel objects into
  `mk/kernel.mk`, replaced ~250 lines of copy-pasted userspace compile/link
  rules with modular templates in `mk/user.mk`, and shrank the top-level
  `Makefile` from 1,253 to ~360 lines while preserving every existing target.
- **Declarative build profiles (`PROFILE=minimal|headless|default|full`):**
  added `profiles/{minimal,headless,default,full}.mk` and
  `profiles/minimal.conf` so minimal, headless, developer-default, and extended
  images build from the same source tree without manual edits or `make clean`
  (tracked automatically via `$(BARCH)/.profile_stamp` and inspectable via
  `make profile-info`).
- **Plug-in driver discovery (`mk/drivers.mk`, `drivers/null/`):**
  any `drivers/<pkg>/driver.mk` is automatically compiled strictly against
  public SDK headers (no `-Ikernel/include`), packaged into `PROFILE=full`
  initrds, and its `manifest.conf` merged into `/drivers.conf` without touching
  the top-level `Makefile` or kernel `arch_init.c`.
- **Verification:** added `scripts/test_profiles.sh` (`make test-profiles`)
  verifying `minimal`, `headless`, `default`, and `full` MUPIXFS contents and
  sizes across `i386`, `amd64`, and `riscv64`, and extended `test_svcmgr` and
  `test_drvmgr` to validate `profiles/minimal.conf` and
  `drivers/null/manifest.conf`.

---

## v0.7-E — Driver SDK, IRQ, DMA & MMIO (in progress toward v0.7) - 2026-12-17

- **Shared-IRQ delivery, masking & draining (`syscalls 101..102`, `kernel/device/device.c`, `arch/i386/kernel/idt.c`, `arch/amd64/kernel/idt.c`):**
  added `device_irq_dispatch()`, `device_irq_wait(dev_fd, timeout_ms, count_out)`,
  `device_irq_ack(dev_fd)`, and per-arch `arch_device_irq_enable`/`disable`
  hooks (IOAPIC and 8259 PIC on x86, weak no-op on riscv64). Shared IRQ lines
  are refcounted so releasing or revoking one device never masks a shared
  neighbor; per-device storm-masking holds further deliveries until ack;
  revocation wakes blocked waiters immediately with `-ENODEV` and drains
  in-flight dispatchers before returning.
- **Device-scoped DMA quotas & IOMMU-less quarantine (`syscalls 103..104`, `kernel/device/device.c`, `kernel/mm/shmem.c`):**
  added `device_dma_alloc(dev_fd, size, flags)`, `device_dma_quiesce(dev_fd)`,
  and `dma_create_for_device()` enforcing exclusive claim ownership,
  `DEVICE_FLAG_NO_DMA`, and per-device byte limits (`dma_limit`, default
  2 MiB). Drivers that quiesce DMA before release return all physical frames
  cleanly to the PMM; drivers that crash or lose ownership with live
  unquiesced DMA trigger `DEVICE_STATE_QUARANTINED` (out of service) and keep
  those frames out of the PMM free list so an active bus master without an
  IOMMU cannot corrupt newly allocated memory.
- **Explicit MMIO unmap & handle info (`syscalls 105..106`):** added
  `device_mmio_unmap(dev_fd, vaddr)` (VMA teardown + SMP TLB shootdown) and
  `device_info(dev_fd, out)` so drivers inspect only their own delegated
  resources.
- **Standalone Driver SDK (`libc/include/mupix_driver.h`, `libc/src/driver_sdk.c`, `sdk/examples/sample-driver.c`):**
  added a portable, bounds-checked C Driver SDK (`mupix_drv_init`,
  `mmio_map`/`read`/`write`/`unmap`, `pio_in`/`out`, `dma_alloc`/`free`/`quiesce`,
  `irq_wait`/`ack`, `report_ready`/`failed`, `shutdown`) staged in `make sdk`
  and compiled standalone via `make sdk-examples`.
- **Tests:** added real-code host test `tests/test_driver_sdk.c` compiling
  `libc/src/driver_sdk.c` against `kernel/device/device.c` and
  `kernel/mm/shmem.c` (114 checks, ASan/UBSan/TSan clean) and expanded
  `user/devtest/devtest.c`.

---

## v0.7-D — Driver Manager & Device Matching (in progress toward v0.7) - 2026-12-17

- **Driver Manager IPC v2 protocol (`libc/include/drv_ipc.h`) & PID 1 driver launch ops (`libc/include/svc_ipc.h`, `user/init/init.c`):**
  added fixed-width 128-byte `mupix_drv_manifest_info_t` and
  `mupix_drv_binding_info_t`, `/services/drvmgr` control opcodes (`PING`,
  `LIST_DRIVERS`, `LIST_BINDINGS`, `BIND_REPORT`, `RESCAN`, `UNBIND`,
  `REBIND`), and PID 1 driver-process supervision (`SVC_OP_SPAWN_DRV`,
  `SVC_OP_STOP_DRV`, `SVC_OP_DRV_STATUS`) that restricts transferred device
  claim capabilities to `READ|WRITE` (dropping `TRANSFER`) and tracks driver
  PIDs without zombie leaks.
- **Portable Driver Manager core (`user/drvmgr/drvmgr_core.c`, `user/drvmgr/drvmgr.c`):**
  implemented `[driver]`/`[match]`/`[resources]` manifest parsing
  (`profiles/drivers.conf` packed as `/drivers.conf`), deterministic matching
  precedence (`exact-id > vendor > class > kind`, priority tie-breaker,
  `DRV_BIND_AMBIGUOUS` on remaining ties, SDK version & transport/resource
  filtering), monotonic device event consumption with automatic `-ERANGE`
  full resync, exclusive `device_claim()` + PID 1 spawn + partial-init
  rollback, `owner_gen`-verified `DRV_OP_BIND_REPORT`, bind timeout
  `SIGTERM -> SIGKILL` escalation, and sliding-window restart budgets.
- **CLI & profiles:** added `user/drvctl` (`list`, `drivers`, `rescan`,
  `unbind`, `rebind`), registered `drvmgr` as a native `proto=ipc2` service
  in `profiles/default.conf`, `profiles/headless.conf`, and `init` fallback.
- **Tests:** added real-code multi-threaded host test `tests/test_drvmgr.c`
  compiling `drvmgr_core.c` directly against `kernel/device/device.c` (93
  checks including a 100-round `pthread` concurrent `device_claim` race,
  dual identical disks, crash/rollback recovery, `-ERANGE` resync, and exact
  zero kernel leaks; ASan/UBSan/TSan clean) and wired into `scripts/run_tests.sh`.

---

## v0.7-C — Dynamic Device Manager (in progress toward v0.7) - 2026-12-17

- **Dynamic registry & generation identity (`kernel/include/kernel/device.h`, `kernel/device/device.c`):**
  replaced the fixed 16-slot boot-only table with a dynamic 64-slot registry
  (`DEVICE_MAX = 64`) supporting runtime hotplug (`device_register_ex`,
  `device_unregister`, `device_unregister_by_name`) with unique `(dev_id, dev_gen)`
  slot generations, active `(bus_type, bus_addr)` collision detection (`-EEXIST`),
  and monotonic `owner_gen` tracking per claim.
- **Single-owner rule & revocation:** unified kernel (`device_kernel_claim` /
  `device_kernel_release`) and userland (`device_claim` / `device_release`)
  exclusive ownership under `device_lock` (`-EBUSY` on duplicate claims,
  `-ENODEV` on stale generation or revoked handles). User claims receive a
  dedicated capability object whose last-handle drop automatically releases the
  device on driver crash/exit; `device_release` unmaps `VMA_KIND_DEVICE`
  mappings with SMP TLB shootdown.
- **Device discovery & events (`syscalls 97..100`):** added fixed-width
  128-byte `mupix_device_info_t` and 64-byte `mupix_device_event_t`, monotonic
  64-entry event ring (`-EAGAIN` when caught up, `-ERANGE` on overflow resync),
  and syscalls `SYS_DEVICE_LIST`, `SYS_DEVICE_CLAIM`, `SYS_DEVICE_RELEASE`, and
  `SYS_DEVICE_POLL_EVENT` with `libc` wrappers (`libc/include/device.h`,
  `libc/src/device.c`).
- **Bus metadata & tests:** populated bus/address/vendor/device/class metadata
  across all `i386`, `amd64`, and `riscv64` drivers (and zero-initialized
  `arch/riscv64/drivers/virtio_net.c`), expanded `user/devtest/devtest.c`, and
  added real-code host test `tests/test_device_mgr.c` (141 checks, ASan/UBSan
  clean) wired into `scripts/run_tests.sh`.

---

## v0.7-B — Persistent PID 1 & Service Manager (in progress toward v0.7) - 2026-12-17

- **Non-blocking reaping (`SYS_WAITPID = 96`):** added `sched_wait_child_opts()`
  and `waitpid(pid, status, WNOHANG)` across kernel and `libc` so PID 1 reaps
  exited children and reparented orphans without blocking its IPC v2 loop.
- **Persistent PID 1 & Service Manager (`user/init/init.c`, `svcmgr.c`):**
  moved `consrv`, `blksrv`, `fssrv`, `netsrv`, and `procsrv` supervision out
  of `user/shell/shell.c` into persistent PID 1; servers now hold the sole
  `IPC_RECV` handle on their endpoints so crashes immediately trigger `-EPIPE`
  and `/services` unpublish. Added declarative profiles (`profiles/default.conf`,
  `profiles/headless.conf` via `INIT_PROFILE`), cycle/missing-dependency
  isolation, generation-checked `SVC_OP_READY` handshakes, reverse-order stop
  with `SIGTERM -> SIGKILL` escalation, crash propagation to dependents,
  sliding-window restart budgets with exponential backoff, and isolated
  session supervision (`shell` crash/exit leaves all service PIDs untouched).
- **Control protocol & CLI:** added `/services/svc` IPC v2 control interface
  (`libc/include/svc_ipc.h`) and `user/svcctl` (`list`, `status`, `start`,
  `stop`, `restart`).
- **Tests:** added real-code host test `tests/test_svcmgr.c` wired into
  `scripts/run_tests.sh` and updated `user/proctest` to expect persistent `init`.

---

## v0.7-A — IPC v2 & Capability Transfer (in progress toward v0.7) - 2026-12-17

- **Granular capability rights:** added `OBJECT_ACCESS_IPC_CALL`,
  `OBJECT_ACCESS_IPC_SEND`, `OBJECT_ACCESS_IPC_RECV`, and
  `OBJECT_ACCESS_TRANSFER` (`kernel/include/kernel/object.h`,
  `libc/include/unistd.h`), granted `OBJECT_ACCESS_TRANSFER` on newly created
  transferable handles, and blocked `OBJECT_ACCESS_IPC_RECV` in
  `service_open()` so clients can never hijack server receive queues.
- **IPC v2 core & ABI (`syscalls 91..95`):** fixed-width 64-byte
  `mupix_ipc_msg_t` across `i386`, `amd64`, and `riscv64` (`libc/include/ipc.h`,
  `kernel/include/kernel/ipc.h`), capability-carrying `ipc_call_v2`/`send_v2`/
  `reply_v2` with pre-queue object pinning (`fd_resolve_for_transfer`),
  rights-subset enforcement, `-EMFILE` & `-EFAULT` descriptor rollback,
  monotonic relative/`ABSTIME` deadlines (`-ETIMEDOUT`), explicit thread
  cancellation (`ipc_cancel` -> `-ECANCELED`), single-winner atomic wait
  state machine (`IPC_WAIT_DELIVERING` handoff outside `ep->lock`), and
  automatic server-death `-EPIPE` wake + `/services` unlink when the last
  `RECV`-capable handle closes (preserving in-flight `RECV` capability
  transfers and safe cooperative thread retirement).
- **Tests:** added real-code multi-threaded host test `tests/test_ipc_v2.c`
  (132 assertions, zero leaks, ASan/UBSan/TSan clean) and expanded
  `user/eptest/eptest.c` to cover all `IPC_V2.md` userland acceptance scenarios.

---

## v0.6.1 "Beryl" - 2026-12-17

Stabilization release closing the Round-2 audit findings across `i386`,
`amd64`, and `riscv64` ahead of the 0.7 Modular Foundation series:

- **AMD64 hardware & UEFI bring-up:** i8042 PS/2 port-1/IRQ1 initialization;
  ACPI 2.0+ 64-bit `X_PM_TMR_BLK` (I/O and MMIO) support and `mmio_unmap()`
  LIFO reclaim for temporary high-address ACPI mappings; exact 10 ms LAPIC
  calibration (`0xFFFFFFFF` countdown with PM-timer stuck fallback and PIT
  Channel 2 `0x61` OUT2 gate); MADT Type 9 (`Local x2APIC`), Type 10
  (`Local x2APIC NMI`), and 64-bit Type 5 (`Local APIC Address Override`);
  hardware `CR4.SMAP` with `stac`/`clac` usercopy bracketing and `AC` cleared
  on `SYSCALL`/IDT entries; scaled AMD64 kernel heap (up to 16 MiB) with
  fragmentation fallback.
- **SMP, paging & PMM:** lockless per-CPU generation-ACK TLB shootdown on
  both `amd64` and `i386`; `fork()`+SHM and `PROT_NONE` invariants enforced
  across all three arches; multi-region dynamic PMM bitmap placement below
  `BOOT_DIRECT_MAP_LIMIT` (tested up to 24 GiB sparse maps); NMI/`#DF`/`#MC`
  IST separation on `amd64`.
- **VFS, FD, IPC, Syscall & Network:** `cwd_lock` in `vfs_path_from_cwd()`;
  object-referenced `ipc_endpoint_read_obj`/`write_obj` eliminating endpoint
  fd TOCTOU; POSIX-atomic `fd_dup2`/`fd_dup3`; directory cursor rollback on
  `copy_to_user` fault in `sys_readdir`/`sys_getdents64`; strict 64-bit
  argument truncation checks across all fd/int syscalls and IPC capability
  transfers; `sys_net_connect` ownership lock and SMP locking + yield hooks
  across `net`/`arp`/`udp`/`tcp`.
- **`libc` & tests:** per-thread `errno` via lock-free TID table across all
  arches; 16-bin O(1) segregated free-list `libc/src/heap.c` with magic/bounds
  checks and in-place `realloc`; `gets()` error/bounds guard; 35/35 host test
  suites passing (`test_libc_heap`, expanded `test_acpi_madt` and `test_pmm`),
  plus expanded `vmtest` and `thtest` concurrency/errno/64-bit-ABI checks.

---

## Unreleased — Memory ownership hardening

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
