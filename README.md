# <img src="https://avatars.githubusercontent.com/u/87649216?v=4" width="32" height="32" /> MUPIX (Micro, Unified, PosIX)
<p align="center">
    <img src="https://mupix-docs.vercel.app/trademarks/type-dark.png" width="128" height="128" />
    <br/>
    <img src="https://mupix-docs.vercel.app/images/mupix_screenshoot.png" width="640" height="360" />
<p/>
<p align="center">
  <img src="https://img.shields.io/github/license/atailh4n/mupix-kernel?style=flat-square" alt="GitHub License">
  <img src="https://img.shields.io/github/last-commit/atailh4n/mupix-kernel?display_timestamp=author&style=flat-square" alt="GitHub last commit">
</p>

*You can read notes update by update [here](UPDATES.md)*

Basic kernel project written in C and some Assembly. It features a custom memory manager, paging, multitasking, and a simple filesystem.

---

## Documentation
https://mupix-docs.vercel.app

---

## Requirements

- qemu or any VM
- nasm or any assembler
- gcc or any C compiler
- A linker software on Windows builds (like MSYS2) or default `ld` linker on Linux.

> [!NOTE]
> Optionally use a Linux distro like Ubuntu, because easier and already has linker in it. Windows doesn't have in-built linker, you should use MSYS2.

---

## Setup

`build_i386.sh` or `make ARCH=...`

You can build it via [build_i386.sh](build_i386.sh) and you can pass `--fullcln` parameter for clean build and `--dist` for only **kernel.bin**.

Also you can use `clean_all.sh` to clean all the *dist* and *build* directories.

> [!IMPORTANT]
> It doesn't start OS automatically. You can use `./clean_all.sh && ./build_i386.sh && qemu-system-i386 -kernel kernel.bin -initrd mupixfs.img -serial stdio`. Just be sure you added correct files on [src](src) in the `OBJS` value at the [src/Makefile](src/Makefile) and `LINKER_FILES` at the [build_i386.sh](build_i386.sh)

---

## License
This project is licensed under the [GNUv2 License](LICENSE.txt).
Made with 💙 by Ata İlhan Köktürk.

---

## Contribution

Feel free to open issues or contribute to the project!

---

## Contact

You can find me and my socials here: [Click here to visit my profile](https://github.com/atailh4n)
Copyright 2026, Ata İlhan Köktürk

