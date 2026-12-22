# Contributing to MUPIX

Thanks for your interest. MUPIX is a from-scratch OS, so a few rules keep it
buildable and reviewable.

## Before you start

- Read [AGENTS.md](AGENTS.md) - it is the short map of the tree, the build and
  the conventions.
- Check that all three architectures still build: `make ARCH=i386`,
  `make ARCH=amd64` and `make ARCH=riscv64`, and run `make test-host`.
  All host suites must pass.
- Keep the tree green: one logical change per commit, each commit building and
  booting.

## Reporting issues

Open an issue on GitHub (https://github.com/atailh4n/MUPIX/issues) with:

- **What you expected** and **what happened**.
- The **architecture** (i386 or riscv64) and whether it was QEMU or hardware.
- The exact **command line** and, for a crash, the serial log from boot to the
  panic (a `panic:` line or `PAGE FAULT at 0x...` is the key part).
- The **commit** you tested (`git rev-parse --short HEAD`).

A bug you can reproduce is worth ten you cannot. If it only happens with a
specific disk image or initrd, say so.

## Commit guidelines

- **One concern per commit.** A refactor, a feature and a fix are three
  commits, not one.
- **Subject line**: imperative mood, lowercase after the prefix, no trailing
  period, ~72 characters: `fs: reject a path longer than VFS_PATH_MAX`.
  Use a `subsystem:` prefix (`kernel:`, `mm:`, `fs:`, `ipc:`, `net:`,
  `i386:`, `amd64:`, `riscv64:`, `user:`, `libc:`, `libs:`, `drivers:`,
  `build:`, `docs:`, `tests:`).
- **Body**: explain *why*, not what the diff already shows. Mention the
  verification you ran, and any known limitation the commit introduces.
- **No generated files.** `build/`, binaries, ISOs and logs are ignored - do
  not add them.
- Do not commit unrelated formatting churn or other people's work-in-progress.
- Keep the history honest: if a commit is later found broken, fix it forward
  with a commit that says so, rather than rewriting shared history.

## Code guidelines

- No architecture-specific code in `kernel/` or `libc/`; each arch provides the
  same-named headers. Generic code must build for both.
- Never trust a length, index or pointer from user space: validate it
  (`paging_user_range_ok` / `copy_*_user`).
- Every physical address dereference goes through `phys_to_virt`.
- Return negative errno at the syscall boundary; subsystem status codes stay
  internal (`kernel/syscall/errno.c`).
- Do not reintroduce removed layers (`tty_*`, `kprint`, placement allocator,
  identity mapping).
- Host tests: compile the *real* kernel source where possible (see
  `tests/README.md`); add the compile+run line to `scripts/run_tests.sh`.

## Pull requests

- Describe the change, link the issue, and list the verification (builds, host
  tests, QEMU transcripts on both arches if relevant).
- Breaking ABI changes are allowed, but they must update `sdk/ABI.md` and bump
  `sdk/VERSION`.

## Sending patches (email workflow)

MUPIX follows the Linux-style mail workflow: people are found through the
`MAINTAINERS` file, patches are mailed, not force-pushed over each other.

1. Make a clean commit (see the guidelines above) and check it locally:

   ```bash
   make ARCH=i386 && make ARCH=amd64 && make ARCH=riscv64 && make test-host
   ```

2. Export it as a patch and run the style check:

   ```bash
   git format-patch -1 -o /tmp/patches
   ./scripts/format_check.py /tmp/patches/0001-*.patch
   ```

   It reports trailing whitespace (error), lines over 80 columns
   (warning), tab indentation in C sources (warning), an empty commit
   message (error) and a missing `Signed-off-by:` (error), and exits 1 on
   any error.

3. See who should receive it:

   ```bash
   ./scripts/get_maintainer.py --patch /tmp/patches/0001-*.patch
   ./scripts/get_maintainer.py --to --patch /tmp/patches/0001-*.patch
   ./scripts/get_maintainer.py --cc --patch /tmp/patches/0001-*.patch
   ```

   The addresses come from `MAINTAINERS` (`M:` maintainers, `R:`
   reviewers, `L:` lists), matched by the files the patch touches.

4. Send it with `git send-email` (configure `sendemail.smtpserver` first):

   ```bash
   git send-email \
     --to-cmd="./scripts/get_maintainer.py --to --patch -" \
     --cc-cmd="./scripts/get_maintainer.py --cc --patch -" \
     /tmp/patches/0001-*.patch
   ```

   `git send-email` runs the `--to-cmd`/`--cc-cmd` commands with the
   patch on standard input, which is why they pass `--patch -`.
