// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <arch/console.h>
#include <arch/sbi.h>

static int dbcn_available;

void sbi_console_init(void)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_BASE, SBI_BASE_PROBE_EXT, SBI_EXT_DBCN, 0, 0, 0, 0, 0);
    dbcn_available = (ret.error == 0 && ret.value > 0);
}

void sbi_console_putc(char c)
{
    if (dbcn_available)
    {
        struct sbi_ret ret = sbi_call(SBI_EXT_DBCN, SBI_DBCN_WRITE_BYTE,
                                     (unsigned char)c, 0, 0, 0, 0, 0);
        if (ret.error == 0)
            return;
        /* DBCN stopped working: fall back to the legacy console. */
        dbcn_available = 0;
    }

    sbi_call(SBI_EXT_LEGACY_PUTCHAR, 0, (unsigned char)c, 0, 0, 0, 0, 0);
}

void sbi_console_puts(const char *s)
{
    while (*s)
        sbi_console_putc(*s++);
}

/*
 * Legacy console input (SBI v0.1 EID 0x02).  OpenSBI implements it on top
 * of the console device, so it blocks until a byte arrives; -1 means the
 * platform has no input source.  There is no modern equivalent (DBCN has
 * no read function).
 */
int sbi_console_getchar(void)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_LEGACY_GETCHAR, 0, 0, 0, 0, 0, 0, 0);

    return (int)ret.error;
}

void sbi_shutdown(void)
{
    /* SRST: type 0 = shutdown, reason 0 = none. */
    sbi_call(SBI_EXT_SRST, 0, SBI_SRST_TYPE_SHUTDOWN, 0, 0, 0, 0, 0);
    /* Legacy shutdown. */
    sbi_call(SBI_EXT_LEGACY_SHUTDOWN, 0, 0, 0, 0, 0, 0, 0);

    for (;;)
        asm volatile("wfi");
}

int sbi_set_timer(uint64_t stime_value)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_TIME, 0, (unsigned long)stime_value, 0, 0, 0, 0, 0);
    return ret.error == 0 ? 0 : -1;
}

int sbi_hart_start(unsigned long hartid, unsigned long start_addr,
                   unsigned long opaque)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_HSM, SBI_HSM_HART_START, hartid, start_addr, opaque,
                 0, 0, 0);
    return ret.error == 0 ? 0 : -1;
}

int sbi_remote_sfence_vma(unsigned long hart_mask, unsigned long hart_mask_base,
                          unsigned long start_addr, unsigned long size)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_RFENCE, SBI_RFENCE_REMOTE_SFENCE_VMA,
                 hart_mask, hart_mask_base, start_addr, size, 0, 0);
    return ret.error == 0 ? 0 : -1;
}

long sbi_probe_extension(long ext)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_BASE, SBI_BASE_PROBE_EXT, (unsigned long)ext, 0, 0, 0,
                 0, 0);
    return (long)ret.value;
}

long sbi_hart_get_status(unsigned long hartid)
{
    struct sbi_ret ret =
        sbi_call(SBI_EXT_HSM, SBI_HSM_HART_GET_STATUS, hartid, 0, 0, 0, 0, 0);
    return ret.error == 0 ? (long)ret.value : (long)ret.error;
}
