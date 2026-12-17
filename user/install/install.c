// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * install - copy the MUPIX boot files onto a FAT32 volume.
 *
 * This is the user-space half of installing MUPIX: it writes the kernel,
 * the initrd and a grub.cfg into a directory of a writable filesystem
 * (typically /disk).  Installing the bootloader itself still needs
 * either a privileged GRUB install on the host or the hybrid-ISO route
 * (`make usb`, then dd the image to a USB stick), because writing an MBR
 * boot sector requires raw sector access we do not expose to userland
 * yet.  The program says so instead of pretending the target is bootable.
 *
 * Usage: install [target-dir] [source-dir]
 *   target-dir  default /disk/BOOT
 *   source-dir  default /disk   (must contain kernel.bin and mupixfs.img)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#define CHUNK 4096

static const char *const boot_files[] = { "kernel.bin", "mupixfs.img" };

static void join(char *out, int cap, const char *dir, const char *name)
{
    int n = 0;

    while (*dir && n < cap - 1)
        out[n++] = *dir++;
    if (n > 0 && out[n - 1] != '/' && n < cap - 1)
        out[n++] = '/';
    while (*name && n < cap - 1)
        out[n++] = *name++;
    out[n] = '\0';
}

/* Copy one file; returns 0 on success. */
static int copy_file(const char *src, const char *dst)
{
    static char buf[CHUNK];
    int in = open(src, O_RDONLY);
    int out;
    int n;

    if (in < 0)
    {
        printf("install: cannot open %s\n", src);
        return -1;
    }

    out = open(dst, O_CREAT | O_TRUNC | O_WRONLY);
    if (out < 0)
    {
        printf("install: cannot create %s (read-only or full?)\n", dst);
        close(in);
        return -1;
    }

    while ((n = read(in, buf, sizeof(buf))) > 0)
    {
        int off = 0;

        while (off < n)
        {
            int w = write(out, buf + off, n - off);

            if (w <= 0)
            {
                printf("install: write failed on %s\n", dst);
                close(in);
                close(out);
                return -1;
            }
            off += w;
        }
    }

    close(in);
    close(out);

    if (n < 0)
    {
        printf("install: read failed on %s\n", src);
        return -1;
    }

    printf("install: wrote %s\n", dst);
    return 0;
}

int main(int argc, char **argv)
{
    const char *target = argc > 1 ? argv[1] : "/disk/BOOT";
    const char *source = argc > 2 ? argv[2] : "/disk";
    char src[256];
    char dst[256];
    int fd;

    printf("install: %s -> %s\n", source, target);

    /* Create the target directory (an existing one is fine). */
    if (mkdir(target) < 0)
    {
        fd = open(target, O_RDONLY);
        if (fd < 0)
        {
            printf("install: cannot create %s\n", target);
            return 1;
        }
        close(fd);
    }

    for (size_t i = 0; i < sizeof(boot_files) / sizeof(boot_files[0]); i++)
    {
        join(src, sizeof(src), source, boot_files[i]);
        join(dst, sizeof(dst), target, boot_files[i]);
        if (copy_file(src, dst) < 0)
            return 1;
    }

    join(dst, sizeof(dst), target, "grub.cfg");
    fd = open(dst, O_CREAT | O_TRUNC | O_WRONLY);
    if (fd >= 0)
    {
        const char *cfg =
            "set timeout=3\nset default=0\n\n"
            "menuentry \"MUPIX\" {\n"
            "multiboot /BOOT/kernel.bin\n"
            "module /BOOT/mupixfs.img\n"
            "boot\n}\n";

        write(fd, cfg, strlen(cfg));
        close(fd);
        printf("install: wrote %s\n", dst);
    }
    else
    {
        printf("install: cannot create %s\n", dst);
        return 1;
    }

    printf("install: files are in place.\n");
    printf("install: the bootloader is NOT installed by this program.\n");
    printf("install: either install GRUB on this volume from a privileged host,\n");
    printf("install: or write the hybrid image to a USB stick instead:\n");
    printf("install:   make usb     (on the host)\n");
    printf("install:   dd if=build/mupix-usb.img of=/dev/sdX bs=4M\n");
    return 0;
}
