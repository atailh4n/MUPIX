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
#define SBI_EXT_BASE 0x10
#define SBI_EXT_TIME 0x54494D45
#define SBI_EXT_SRST 0x53525354
#define SBI_EXT_HSM  0x48534D
#define SBI_EXT_DBCN 0x4442434E

/* Base extension functions. */
#define SBI_BASE_PROBE_EXT 2

/* Debug console functions. */
#define SBI_DBCN_WRITE_BYTE 2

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

/* Helpers for later bring-up stages (unused today). */
int sbi_set_timer(uint64_t stime_value);
int sbi_hart_start(unsigned long hartid, unsigned long start_addr,
                   unsigned long opaque);

#endif /* __ARCH_RISCV64_SBI_H */
