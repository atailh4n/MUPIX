# <img src="https://avatars.githubusercontent.com/u/87649216?v=4" width="32" height="32" /> MUPIX (KokKernel descender)

![Screenshot](screenshot/image.png)

<p align="center">
  <img src="https://img.shields.io/github/license/atailh4n/KokKernel?style=flat-square" alt="GitHub License">
  <img src="https://img.shields.io/github/last-commit/atailh4n/KokKernel?display_timestamp=author&style=flat-square" alt="GitHub last commit">
</p>

_You can read notes update by update [here](UPDATES.md)_

**EN:** Basic kernel project written in C and some Assembly. It features a custom memory manager, paging, multitasking, and a simple filesystem.

**TR:** C ve bir miktar Assembly ile yazılmış temel çekirdek projesi. Özel bir bellek yöneticisi, sayfalama, çoklu görev ve basit bir dosya sistemi içerir.

---

## Documentation / Dokümantasyon

**EN:** Comprehensive technical documentation is available in the `docsmdx` directory:

- [English Documentation](docsmdx/en/intro.mdx)
- [Turkish Documentation](docsmdx/tr/intro.mdx)

**TR:** Kapsamlı teknik dokümantasyona `docsmdx` dizininden ulaşabilirsiniz:

- [İngilizce Dokümantasyon](docsmdx/en/intro.mdx)
- [Türkçe Dokümantasyon](docsmdx/tr/intro.mdx)

---

## Requirements / Gereksinimler

- qemu or any VM / qemu veya herhangi bir Sanal Makine
- nasm or any assembler / nasm veya herhangi bir assembler
- gcc or any C compiler / gcc veya herhangi bir C derleyicisi
- A linker software on Windows builds (like MSYS2) or default `ld` linker on Linux. / Windows yapılarında bir bağlayıcı yazılımı (MSYS2 gibi) veya Linux'ta varsayılan `ld` bağlayıcısı.

> [!NOTE]
> **EN:** Optionally use a Linux distro like Ubuntu, because easier and already has linker in it. Windows doesn't have in-built linker, you should use MSYS2.
>
> **TR:** Tercihen Ubuntu gibi bir Linux dağıtımı kullanın, çünkü daha kolaydır ve içinde zaten bağlayıcı bulunur. Windows'ta yerleşik bağlayıcı yoktur, MSYS2 kullanmalısınız.

---

## Setup / Kurulum

`build_i386.sh`

**EN:** You can build it via [build_i386.sh](build_i386.sh) and you can pass `--fullcln` parameter for clean build and `--dist` for only **kernel.bin**.

**TR:** [build_i386.sh](build_i386.sh) üzerinden derleyebilirsiniz; temiz kurulum için `--fullcln` ve sadece **kernel.bin** için `--dist` parametresini geçebilirsiniz.

**TR:** [build_i386.sh](build_i386.sh) üzerinden derleyebilirsiniz; temiz kurulum için `--fullcln` ve sadece **kernel.bin** için `--dist` parametresini geçebilirsiniz.

Also you can use `clean_all.sh` to clean all the _dist_ and _build_ directories.

> [!IMPORTANT]
> It automatically starts it. so just be sure you added correct files on [src](src) in the `OBJS` value at the [src/Makefile](src/Makefile) and `LINKER_FILES` at the [build_i386.sh](build_i386.sh)

---

## License / Lisans

This project is licensed under the [MIT License](LICENSE.txt).
Made with 💙 by Ata İlhan Köktürk.

---

## Contribution / Katkıda Bulunma

Feel free to open issues or contribute to the project! / Sorun bildirmekten veya projeye katkıda bulunmaktan çekinmeyin!

---

## Contact / İletişim

You can find me and my socials here: [Click here to visit my profile](https://github.com/atailh4n)

Copyright 2023-2026, Ata İlhan Köktürk
