// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/fstest/fstest.c - end-to-end test for the userspace filesystem stack.
 *
 * Exercises both standard POSIX libc file operations routed transparently
 * through /services/fs (open, read, write, close, lseek, stat, fstat,
 * readdir, getdents64, mkdir, unlink, chdir, getcwd, dup, dup2, fcntl,
 * fork shared offset, and execve inherited cwd + redirected fd) AND the
 * low-level fs_* IPC v2 API.
 *
 * Modes:
 *   fstest                   full round-trip test on active mount path
 *   fstest --write-persist   write persistence marker <mount>/persist.txt
 *   fstest --check-persist   verify <mount>/persist.txt after reboot & remove
 *   fstest --check-ro        verify read-only mount enforces EROFS
 */
#include <errno.h>
#include <fcntl.h>
#include <fsclient.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_failures;
static char g_mount[FS_MOUNT_PATH_MAX];

static int check(int ok, const char *what)
{
    if (ok)
        printf("PASS: %s\n", what);
    else
        printf("FAIL: %s (errno=%d)\n", what, errno);
    if (!ok)
        g_failures++;
    return ok;
}

static void join_mount(char *dst, size_t cap, const char *rel)
{
    size_t mlen = strlen(g_mount);
    size_t rlen = strlen(rel);

    if (mlen + rlen + 1 > cap)
    {
        dst[0] = '\0';
        return;
    }
    memcpy(dst, g_mount, mlen);
    memcpy(dst + mlen, rel, rlen + 1);
}

static void test_root_listing_shows_mount(void)
{
    char top[FS_NAME_MAX + 1];
    const char *p = g_mount + 1;
    size_t n = 0;

    while (p[n] && p[n] != '/' && n + 1 < sizeof(top))
    {
        top[n] = p[n];
        n++;
    }
    top[n] = '\0';

    int fd = open("/", O_RDONLY);
    if (!check(fd >= 0, "open / via POSIX libc"))
        return;

    int found = 0;
    char name[256];
    while (readdir(fd, name, sizeof(name)) == 0)
    {
        if (strcmp(name, top) == 0)
            found = 1;
    }
    close(fd);
    check(found, "readdir / includes active mount point");
}

static void test_posix_ops(void)
{
    char dir_path[FS_PATH_MAX];
    char file_path[FS_PATH_MAX];
    char redir_path[FS_PATH_MAX];
    char buf[128];
    char cwd[FS_PATH_MAX];
    struct mupix_stat st;

    join_mount(dir_path, sizeof(dir_path), "/posixdir");
    join_mount(file_path, sizeof(file_path), "/posixdir/p.txt");
    join_mount(redir_path, sizeof(redir_path), "/posixdir/exec.txt");

    /* Clean any stale files from an earlier interrupted run. */
    (void)unlink(file_path);
    (void)unlink(redir_path);

    if (mkdir(dir_path) < 0 && errno != EEXIST)
    {
        check(0, "POSIX mkdir on mount");
        return;
    }
    check(1, "POSIX mkdir on mount");

    /* chdir / getcwd + relative open / write / close / read. */
    check(chdir(dir_path) == 0, "POSIX chdir into mount subdir");
    check(getcwd(cwd, sizeof(cwd)) != 0 && strcmp(cwd, dir_path) == 0,
          "POSIX getcwd returns mount subdir");

    int fd = open("p.txt", O_CREAT | O_RDWR | O_TRUNC);
    if (!check(fd >= 0, "POSIX relative open(O_CREAT|O_RDWR|O_TRUNC)"))
        goto restore_cwd;

    check(write(fd, "hello-posix", 11) == 11, "POSIX write 11 bytes");
    check(fstat(fd, &st) == 0 && st.size == 11 && st.type == MUPIX_S_IFREG,
          "POSIX fstat reports size 11");

    /* unlink while open must fail with EBUSY. */
    check(unlink("p.txt") < 0 && errno == EBUSY,
          "POSIX unlink of open file returns EBUSY");

    /* dup / dup2 / fcntl shared offset. */
    int d = dup(fd);
    check(d >= 0 && d != fd, "POSIX dup on remote fd");
    check(lseek(d, 0, SEEK_SET) == 0, "POSIX lseek(0) on dup'd fd");
    memset(buf, 0, sizeof(buf));
    check(read(fd, buf, 11) == 11 && memcmp(buf, "hello-posix", 11) == 0,
          "POSIX read on original fd observes dup'd offset");

    int dfd = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    check(dfd >= 10 && fcntl(dfd, F_GETFD, 0) == FD_CLOEXEC,
          "POSIX fcntl F_DUPFD_CLOEXEC sets FD_CLOEXEC");
    close(dfd);

    /* fork() shares offset and refcount cleanly with parent. */
    check(lseek(fd, 0, SEEK_END) == 11, "POSIX lseek(SEEK_END) before fork");
    int pid = fork();
    if (pid == 0)
    {
        const int w = write(fd, "-child", 6);
        close(fd);
        close(d);
        exit(w == 6 ? 0 : 1);
    }
    int status = -1;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0,
          "POSIX fork child wrote to inherited remote fd");
    check(lseek(fd, 0, SEEK_SET) == 0, "POSIX lseek(0) after fork");
    memset(buf, 0, sizeof(buf));
    check(read(fd, buf, 17) == 17 && memcmp(buf, "hello-posix-child", 17) == 0,
          "POSIX parent reads child write at shared offset");

    close(d);
    close(fd);

    /* execve() inherits cwd and redirected stdout/stdin remote fd (/cat)! */
    int out_fd = open("exec.txt", O_CREAT | O_RDWR | O_TRUNC);
    if (check(out_fd >= 0, "POSIX open exec.txt for redirected execve"))
    {
        int cpid = fork();
        if (cpid == 0)
        {
            dup2(out_fd, 1);
            close(out_fd);
            char *const argv[] = { "/cat", "p.txt", 0 };
            char *const envp[] = { "PATH=/", 0 };
            execve("/cat", argv, envp);
            exit(127);
        }
        close(out_fd);
        int cst = -1;
        check(cpid > 0 && waitpid(cpid, &cst, 0) == cpid && cst == 0,
              "POSIX execve /cat with inherited cwd + remote stdout fd");

        int vfd = open("exec.txt", O_RDONLY);
        memset(buf, 0, sizeof(buf));
        int vn = vfd >= 0 ? read(vfd, buf, sizeof(buf) - 1) : -1;
        if (vfd >= 0)
            close(vfd);
        check(vn == 17 && memcmp(buf, "hello-posix-child", 17) == 0,
              "POSIX redirected /cat output matches p.txt");
    }

    /* getdents64 on mount directory. */
    int dirfd = open(dir_path, O_RDONLY);
    if (check(dirfd >= 0, "POSIX open dir for getdents64"))
    {
        uint8_t dbuf[256];
        int n = getdents64(dirfd, dbuf, sizeof(dbuf));
        check(n > 0, "POSIX getdents64 returns entries");
        close(dirfd);
    }

    check(unlink("exec.txt") == 0, "POSIX unlink exec.txt");
    check(unlink("p.txt") == 0, "POSIX unlink p.txt after close");

restore_cwd:
    check(chdir("/") == 0, "POSIX chdir back to /");
}

static void test_lowlevel_fs_ops(void)
{
    static const char payload[] = "0123456789";
    char buf[64];
    fs_stat_t st;
    fs_dirent_t de;
    int fd;
    int n;

    (void)fs_unlink("/newdir/f.txt");
    if (fs_mkdir("/newdir") < 0 && errno != EEXIST)
    {
        check(0, "fs_mkdir /newdir");
        return;
    }
    check(1, "fs_mkdir /newdir");

    fd = fs_open("/newdir/f.txt", O_CREAT | O_RDWR | O_TRUNC);
    if (!check(fd >= 0, "fs_open create /newdir/f.txt"))
        return;

    check(fs_write(fd, payload, sizeof(payload) - 1) ==
              (int)(sizeof(payload) - 1),
          "fs_write 10 bytes");
    check(fs_close(fd) == 0, "fs_close after write");

    fd = fs_open("/newdir/f.txt", O_RDONLY);
    if (!check(fd >= 0, "fs_open re-open /newdir/f.txt"))
        return;

    memset(buf, 0, sizeof(buf));
    n = fs_read(fd, buf, 4);
    check(n == 4 && memcmp(buf, "0123", 4) == 0, "fs_read first 4 bytes");

    memset(buf, 0, sizeof(buf));
    n = fs_read(fd, buf, 100);
    check(n == 6 && memcmp(buf, "456789", 6) == 0, "fs_read remaining 6 bytes");
    check(fs_read(fd, buf, 100) == 0, "fs_read past EOF returns 0");
    check(fs_fstat(fd, &st) == 0 && st.size == 10 && st.type == FS_S_IFREG,
          "fs_fstat size 10");
    check(fs_close(fd) == 0, "fs_close after read");

    check(fs_stat("/newdir/f.txt", &st) == 0 && st.size == 10 &&
              st.type == FS_S_IFREG,
          "fs_stat /newdir/f.txt size 10");

    fd = fs_open("/newdir", O_RDONLY);
    if (check(fd >= 0, "fs_open /newdir for readdir"))
    {
        int found = 0;
        while (fs_readdir(fd, &de) == 0)
        {
            if (strcmp(de.name, "f.txt") == 0)
                found = 1;
        }
        check(found && errno == ENOENT, "fs_readdir /newdir sees f.txt and ends ENOENT");
        fs_close(fd);
    }

    fd = fs_open("/newdir/f.txt", O_RDWR);
    if (check(fd >= 0, "fs_open /newdir/f.txt for seek/write"))
    {
        check(fs_lseek(fd, 15, SEEK_SET) == 15, "fs_lseek to 15");
        check(fs_write(fd, "X", 1) == 1, "fs_write one byte past EOF");
        check(fs_fstat(fd, &st) == 0 && st.size == 16,
              "write past EOF extends size to 16");
        check(fs_lseek(fd, 10, SEEK_SET) == 10, "fs_lseek back to 10");
        memset(buf, 0xAA, sizeof(buf));
        n = fs_read(fd, buf, 6);
        check(n == 6 && buf[0] == 0 && buf[4] == 0 && buf[5] == 'X',
              "hole zero-filled and X sits at 15");
        fs_close(fd);
    }

    check(fs_truncate("/newdir/f.txt") == 0, "fs_truncate /newdir/f.txt");
    check(fs_stat("/newdir/f.txt", &st) == 0 && st.size == 0,
          "fs_stat after truncate: size 0");

    check(fs_mkdir("/newdir") < 0 && errno == EEXIST,
          "fs_mkdir existing name fails EEXIST");
    check(fs_mkdir("/missing/x") < 0 && errno == ENOENT,
          "fs_mkdir under missing parent fails ENOENT");
    check(fs_open("/newdir/f.txt/x", O_RDONLY) < 0 && errno == ENOTDIR,
          "fs_open below regular file fails ENOTDIR");

    check(fs_unlink("/newdir/f.txt") == 0, "fs_unlink /newdir/f.txt");
}

static int run_write_persist(void)
{
    static const char marker[] = "MUPIX-09C-PERSIST-OK\n";
    char path[FS_PATH_MAX];
    char buf[64];

    join_mount(path, sizeof(path), "/persist.txt");
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC);
    if (!check(fd >= 0, "persist: create marker file"))
        return 1;
    check(write(fd, marker, sizeof(marker) - 1) == (int)(sizeof(marker) - 1),
          "persist: write marker");
    check(close(fd) == 0, "persist: close marker");

    fd = open(path, O_RDONLY);
    memset(buf, 0, sizeof(buf));
    int n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (fd >= 0)
        close(fd);
    check(n == (int)(sizeof(marker) - 1) &&
              memcmp(buf, marker, sizeof(marker) - 1) == 0,
          "persist: immediate read-back matches");
    return g_failures;
}

static int run_check_persist(void)
{
    static const char marker[] = "MUPIX-09C-PERSIST-OK\n";
    char path[FS_PATH_MAX];
    char buf[64];

    join_mount(path, sizeof(path), "/persist.txt");
    int fd = open(path, O_RDONLY);
    if (!check(fd >= 0, "persist: open marker after reboot"))
        return 1;
    memset(buf, 0, sizeof(buf));
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    check(n == (int)(sizeof(marker) - 1) &&
              memcmp(buf, marker, sizeof(marker) - 1) == 0,
          "persist: marker bytes survived reboot");
    check(unlink(path) == 0, "persist: clean up marker");
    return g_failures;
}

static int run_check_ro(void)
{
    char path[FS_PATH_MAX];

    check(fs_is_readonly(), "ro: volume reports FS_MOUNT_FLAG_RO");
    join_mount(path, sizeof(path), "/ro_deny.txt");
    check(open(path, O_CREAT | O_WRONLY) < 0 && errno == EROFS,
          "ro: create denied with EROFS");
    join_mount(path, sizeof(path), "/ro_dir");
    check(mkdir(path) < 0 && errno == EROFS, "ro: mkdir denied with EROFS");
    return g_failures;
}

int main(int argc, char **argv)
{
    printf("fstest: userspace filesystem stack test\n");

    if (!fs_available() || !fs_is_mounted())
    {
        printf("fstest: no mounted filesystem service (/services/fs, errno %d)\n",
               errno);
        return 1;
    }

    const char *mp = fs_mount_path();
    if (!mp || mp[0] != '/')
    {
        printf("fstest: invalid mount path\n");
        return 1;
    }
    memcpy(g_mount, mp, strlen(mp) + 1);
    printf("fstest: active mount=%s%s\n", g_mount,
           fs_is_readonly() ? " (ro)" : " (rw)");

    if (argc > 1 && strcmp(argv[1], "--write-persist") == 0)
    {
        run_write_persist();
    }
    else if (argc > 1 && strcmp(argv[1], "--check-persist") == 0)
    {
        run_check_persist();
    }
    else if (argc > 1 && strcmp(argv[1], "--check-ro") == 0)
    {
        run_check_ro();
    }
    else
    {
        test_root_listing_shows_mount();
        test_posix_ops();
        test_lowlevel_fs_ops();
    }

    printf("fstest: %s (%d failure(s))\n", g_failures ? "FAIL" : "PASS",
           g_failures);
    return g_failures;
}
