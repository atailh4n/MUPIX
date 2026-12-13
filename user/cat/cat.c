/*
 * user/cat/cat.c - concatenate files.
 *
 * The shell's descriptor convention is honoured: fd 3 (when open) is the
 * output override and fd 4 (when open) is the input override.  With no
 * operands cat reads fd 4, or reports a missing operand when it is not
 * redirected.  A regular file is read up to its fstat() size so that
 * `cat f >> f` terminates instead of chasing its own appends.
 */
#include <unistd.h>
#include <fcntl.h>

#define ARG_STORE 512
#define ARG_MAX   33

static int handle_at(int slot);

/*
 * The shell passes the argument vector over fd 7 because i386 execve()
 * ignores argv.  When fd 7 is open, read the NUL-separated strings and
 * rebuild argc/argv; otherwise validate the real argv (which may be
 * garbage on i386 when the channel is absent).
 */
static void resolve_args(int argc, char **argv, int *out_argc, char ***out_argv,
                         char *store, int storecap, char **vec, int maxvec)
{
    {
        int h = handle_at(7);

        if (h >= 0) {
            int n = 0;
            int r;
            int count = 0;
            int i = 0;

            while (n < storecap - 1 &&
                   (r = read(h, store + n, storecap - 1 - n)) > 0)
                n += r;
            store[n] = '\0';
            close(h);

            while (i < n && count < maxvec - 1) {
                vec[count++] = &store[i];
                while (i < n && store[i])
                    i++;
                i++;
            }
            vec[count] = 0;
            *out_argc = count;
            *out_argv = vec;
            return;
        }
    }

    if (!argv || argc < 0 || argc > 32) {
        argc = 0;
        argv = 0;
    }
    *out_argc = argc;
    *out_argv = argv;
}

/* Handles embed a slot generation, so scan for the valid handle at a slot. */
static int handle_at(int slot)
{
    for (int gen = 1; gen < 512; gen++) {
        int h = (gen << 16) | slot;

        if (fcntl(h, F_GETFD, 0) >= 0)
            return h;
    }
    return -1;
}

static int out_fd(void)
{
    int h = handle_at(3);

    return h >= 0 ? h : 1;
}

static int in_fd(void)
{
    return handle_at(4);
}

static void put(int fd, const char *s)
{
    int n = 0;

    while (s[n])
        n++;
    while (n > 0) {
        int w = write(fd, s, n);

        if (w <= 0)
            break;
        s += w;
        n -= w;
    }
}

static void err(const char *path, const char *what)
{
    put(2, "cat: ");
    if (path) {
        put(2, path);
        put(2, ": ");
    }
    put(2, what);
    put(2, "\n");
}

/* Copy fd to out.  limit < 0 means "until EOF". */
static int copy(int fd, int out, int limit)
{
    char buf[512];
    int total = 0;

    for (;;) {
        int want = sizeof(buf);
        int n;

        if (limit >= 0 && total + want > limit)
            want = limit - total;
        if (want <= 0)
            return 0;

        n = read(fd, buf, want);
        if (n < 0) {
            err(0, "read error");
            return 1;
        }
        if (n == 0)
            return 0;

        {
            int off = 0;

            while (off < n) {
                int w = write(out, buf + off, n - off);

                if (w <= 0) {
                    err(0, "write error");
                    return 1;
                }
                off += w;
            }
        }
        total += n;
    }
}

int main(int argc, char *argv[])
{
    char store[ARG_STORE];
    char *vec[ARG_MAX];
    const int out = out_fd();
    int status = 0;

    resolve_args(argc, argv, &argc, &argv, store, sizeof(store), vec, ARG_MAX);

    if (argc < 2) {
        const int in = in_fd();

        if (in < 0) {
            err(0, "missing file operand");
            return 1;
        }
        return copy(in, out, -1);
    }

    for (int i = 1; i < argc; i++) {
        struct mupix_stat st;
        int limit = -1;
        int fd = open(argv[i], O_RDONLY);

        if (fd < 0) {
            err(argv[i], "no such file or directory");
            status = 1;
            continue;
        }
        if (fstat(fd, &st) == 0 && st.type == MUPIX_S_IFREG)
            limit = (int)st.size;
        if (copy(fd, out, limit) != 0)
            status = 1;
        close(fd);
    }
    return status;
}
