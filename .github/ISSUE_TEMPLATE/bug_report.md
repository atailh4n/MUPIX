---
name: Bug report
about: Something builds, boots or behaves incorrectly
title: ''
labels: bug
assignees: ''
---

**Architecture**
- [ ] i386
- [ ] amd64
- [ ] riscv64
- [ ] build/host tests only

**Environment**
- QEMU or hardware (and which machine):
- Command line you used:
- Commit: `git rev-parse --short HEAD`

**What happened**
A clear description. For a crash, paste the serial log from boot up to the
`panic:` / `PAGE FAULT` line.

**What you expected**

**How to reproduce**
1.
2.
3.

**Anything else**
Disk images, initrd, `make` flags, or other context that matters.
