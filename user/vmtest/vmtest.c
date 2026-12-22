// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/* Exercise protected pages through the real syscall and fault paths. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE 4096
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
#define RW (PROT_READ | PROT_WRITE)

#define CHECK(expr) do {                                                    \
    if (!(expr)) {                                                          \
        printf("vmtest line %d (%s), errno=%d FAIL\n", __LINE__, #expr, errno); \
        return 1;                                                           \
    }                                                                       \
} while (0)

int main(void)
{
    int fds[2];
    struct mupix_stat st;
    CHECK(pipe2(fds, 0) == 0);
    char *p = mmap(NULL, 2 * PAGE, RW, ANON, -1, 0);
    CHECK(p != MAP_FAILED);
    char *guard = p + PAGE;
    guard[-2] = '/';
    guard[-1] = '\0';
    guard[0] = '/';
    guard[1] = '\0';
    guard[8] = 37;
    CHECK(mprotect(guard, PAGE, PROT_NONE) == 0);

    /* A string may end at the page boundary, but cannot cross it. */
    CHECK(stat(guard - 2, &st) == 0);
    CHECK(write(fds[1], guard, 1) == -1 && errno == EFAULT);
    CHECK(write(fds[1], guard - 4, 8) == -1 && errno == EFAULT);
    CHECK(stat(guard, &st) == -1 && errno == EFAULT);
    guard[-1] = '/';
    CHECK(stat(guard - 1, &st) == -1 && errno == EFAULT);
    CHECK(getrandom(guard, 1) == -1 && errno == EFAULT);
    CHECK(mmap(guard, PAGE, RW, ANON | MAP_FIXED, -1, 0) == MAP_FAILED);

    int pid = fork();
    CHECK(pid >= 0);
    if (pid == 0)
    {
        CHECK(write(fds[1], guard, 1) == -1 && errno == EFAULT);
        CHECK(mprotect(guard, PAGE, RW) == 0 && guard[8] == 37);
        guard[8] = 42;
        CHECK(mprotect(guard, PAGE, PROT_NONE) == 0);
        exit(0);
    }
    int status = -1;
    CHECK(wait(&status) == pid && status == 0);
    CHECK(munmap(p, PAGE) == 0);
    CHECK(mprotect(guard, PAGE, PROT_READ) == 0 && guard[8] == 37);
    CHECK(getrandom(guard, 1) == -1 && errno == EFAULT);
    CHECK(write(fds[1], guard, 1) == 1);
    CHECK(mprotect(guard, PAGE, PROT_NONE) == 0);
    CHECK(munmap(guard, PAGE) == 0);

    CHECK(mmap(guard, PAGE, PROT_NONE, ANON | MAP_FIXED, -1, 0) == guard);
    CHECK(write(fds[1], guard, 1) == -1 && errno == EFAULT);
    CHECK(mprotect(guard, PAGE, RW) == 0 && guard[8] == 0);
    CHECK(munmap(guard, PAGE) == 0);
    CHECK(write(fds[1], guard, 1) == -1 && errno == EFAULT);

    /* Removing a protected SHM mapping drops the mapping reference only.
     * A read-only remap must retain the data and cannot gain write access. */
    int shm = shm_create(PAGE);
    CHECK(shm >= 0 && shm_map(shm, guard, SHM_WRITABLE) == 0);
    guard[8] = 91;
    CHECK(mprotect(guard, PAGE, PROT_NONE) == 0);
    CHECK(write(fds[1], guard, 1) == -1 && errno == EFAULT);
    CHECK(shm_unmap(guard) == 0);
    CHECK(shm_map(shm, guard, 0) == 0 && guard[8] == 91);
    CHECK(mprotect(guard, PAGE, PROT_NONE) == 0);
    CHECK(mprotect(guard, PAGE, RW) == -1 && errno == EACCES);
    CHECK(mprotect(guard, PAGE, PROT_READ) == 0 && guard[8] == 91);
    CHECK(shm_unmap(guard) == 0);
    close(shm);

#if UINTPTR_MAX > 0xFFFFFFFFu
    /* 64-bit syscall fd truncation guard: high bits must not alias stdout (1). */
    CHECK((intptr_t)syscall(17, (uintptr_t)0x100000001ULL, 0, 0) == -1 &&
          errno == EBADF);
    CHECK(write(1, "", 0) == 0);
#endif

    /* dup2 onto an open descriptor preserves oldfd and works atomically. */
    int d = dup2(fds[0], fds[1]);
    CHECK(d == fds[1]);
    close(fds[0]);
    close(fds[1]);
    printf("vmtest: PASS\n");
    return 0;
}
