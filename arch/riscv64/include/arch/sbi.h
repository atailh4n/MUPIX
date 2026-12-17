/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_SBI_H
#define __ARCH_RISCV64_SBI_H

/*
 * Minimal Supervisor Binary Interface (SBI) support for the RV64 S-mode
 * payload running under OpenSBI.
 */

/* Legacy (v0.1) extension IDs. */
#define SBI_EXT_LEGACY_SET_TIMER 0x00
#define SBI_EXT_LEGACY_PUTCHAR   0x01
#define SBI_EXT_LEGACY_GETCHAR   0x02
#define SBI_EXT_LEGACY_SHUTDOWN  0x08

/* Modern extension IDs. */
#define SBI_EXT_BASE   0x10
#define SBI_EXT_TIME   0x54494D45
#define SBI_EXT_RFENCE 0x52464E43
#define SBI_EXT_SRST   0x53525354
#define SBI_EXT_HSM    0x48534D
#define SBI_EXT_DBCN   0x4442434E

/* RFENCE functions. */
#define SBI_RFENCE_REMOTE_SFENCE_VMA 1

/* Base extension functions. */
#define SBI_BASE_PROBE_EXT 2

/* Debug console functions. */
#define SBI_DBCN_WRITE_BYTE 2

/* Hart State Management (HSM) functions and states. */
#define SBI_HSM_HART_START      0
#define SBI_HSM_HART_GET_STATUS 2

#define SBI_HSM_STATE_STARTED         0
#define SBI_HSM_STATE_STOPPED         1
#define SBI_HSM_STATE_START_PENDING   2
#define SBI_HSM_STATE_STOP_PENDING    3
#define SBI_HSM_STATE_SUSPENDED       4
#define SBI_HSM_STATE_SUSPEND_PENDING 5
#define SBI_HSM_STATE_RESUME_PENDING  6

/* System reset types. */
#define SBI_SRST_TYPE_SHUTDOWN    0
#define SBI_SRST_TYPE_COLD_REBOOT 1
#define SBI_SRST_TYPE_WARM_REBOOT 2

struct sbi_ret
{
    long error;
    long value;
};

/*
 * Raw ecall.  RISC-V passes the extension in a7, the function in a6 and
 * the arguments in a0..a5; a0/a1 carry the result.
 */
static inline struct sbi_ret sbi_call(unsigned long eid, unsigned long fid,
                                     unsigned long arg0, unsigned long arg1,
                                     unsigned long arg2, unsigned long arg3,
                                     unsigned long arg4, unsigned long arg5)
{
    register unsigned long a0 asm("a0") = arg0;
    register unsigned long a1 asm("a1") = arg1;
    register unsigned long a2 asm("a2") = arg2;
    register unsigned long a3 asm("a3") = arg3;
    register unsigned long a4 asm("a4") = arg4;
    register unsigned long a5 asm("a5") = arg5;
    register unsigned long a6 asm("a6") = fid;
    register unsigned long a7 asm("a7") = eid;

    asm volatile("ecall"
                 : "+r"(a0), "+r"(a1), "+r"(a2), "+r"(a3), "+r"(a4), "+r"(a5)
                 : "r"(a6), "r"(a7)
                 : "memory");

    struct sbi_ret ret = {(long)a0, (long)a1};
    return ret;
}

/* Console */
void sbi_console_init(void);
void sbi_console_putc(char c);
void sbi_console_puts(const char *s);
/* Legacy console input: waits for a character (returns its byte) or -1
 * when the platform has no console input. */
int sbi_console_getchar(void);

/* System control */
void sbi_shutdown(void);

/* Timer, hart bring-up and extension probing. */
int sbi_set_timer(uint64_t stime_value);
int sbi_hart_start(unsigned long hartid, unsigned long start_addr,
                   unsigned long opaque);
int sbi_remote_sfence_vma(unsigned long hart_mask, unsigned long hart_mask_base,
                          unsigned long start_addr, unsigned long size);

/*
 * sbi_probe_extension - Value of an extension, 0 when it is not available.
 *
 * The SBI base extension returns the extension id (or a version) in a1.
 */
long sbi_probe_extension(long ext);

/*
 * sbi_hart_get_status - HSM state of @hartid (SBI_HSM_STATE_*), or a
 * negative error code (-2 = invalid hart id, -3 = invalid state...).
 */
long sbi_hart_get_status(unsigned long hartid);

#endif /* __ARCH_RISCV64_SBI_H */
