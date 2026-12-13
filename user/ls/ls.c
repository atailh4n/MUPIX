/*
 * user/ls/ls.c - list directories.
 *
 * Honours the shell's output-override convention: fd 3, when open, is the
 * stdout of a pipeline stage or redirection (the kernel treats fd 1 as the
 * console, so it cannot be redirected).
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

static void err(const char *cmd, const char *path, const char *what)
{
    put(2, cmd);
    put(2, ": ");
    put(2, path);
    put(2, ": ");
    put(2, what);
    put(2, "\n");
}

static int list(const char *path, int out)
{
    struct mupix_stat st;
    char name[256];
    int fd;

    if (stat(path, &st) < 0) {
        err("ls", path, "no such file or directory");
        return 1;
    }
    if (st.type != MUPIX_S_IFDIR) {
        put(out, path);
        put(out, "\n");
        return 0;
    }

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        err("ls", path, "cannot open");
        return 1;
    }
    while (readdir(fd, name, sizeof(name)) == 0) {
        put(out, name);
        put(out, "\n");
    }
    close(fd);
    return 0;
}

int main(int argc, char *argv[])
{
    char store[ARG_STORE];
    char *vec[ARG_MAX];
    const int out = out_fd();
    int status = 0;

    resolve_args(argc, argv, &argc, &argv, store, sizeof(store), vec, ARG_MAX);

    if (argc < 2)
        return list(".", out);
    for (int i = 1; i < argc; i++) {
        if (list(argv[i], out) != 0)
            status = 1;
    }
    return status;
}
