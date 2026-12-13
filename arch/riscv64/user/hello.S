/*
 * First riscv64 userland artifact (R6a).
 *
 * Runs at USER_CODE_VA (0x10000) in U-mode and uses the generic syscall
 * ABI (number in a7, arguments in a0..a2, result in a0):
 *   a7 = 15  write(fd, buf, len)
 *   a7 =  7  getpid()
 *   a7 =  5  exit(status)
 *
 * The spin loop keeps the task running long enough for the 100 Hz timer
 * to tick (and eventually preempt) it in U-mode; the kernel prints the
 * tick counts before entry and at exit.
 */

    .section .text
    .globl _start
_start:
    /* write(1, msg, len) */
    li      a0, 1
    la      a1, msg
    li      a2, msg_end - msg
    li      a7, 15
    ecall

    /* s0 = getpid() */
    li      a7, 7
    ecall
    mv      s0, a0

    /* Spin in U-mode: the timer must interrupt and preempt us here. */
    li      t0, 0
    li      t1, 60000000
1:
    addi    t0, t0, 1
    blt     t0, t1, 1b

    /* exit(pid) */
    mv      a0, s0
    li      a7, 5
    ecall
2:
    j       2b

msg:
    .ascii  "hello from U-mode\n"
msg_end:
