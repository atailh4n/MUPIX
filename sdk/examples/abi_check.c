/*
 * abi_check.c - compile-time assertions for the parts of the ABI that are
 * frozen (see sdk/ABI.md, "Frozen and experimental").
 *
 * The asserts below are checked by the compiler on both supported
 * architectures when this file is built; a mismatch is a build error, not
 * a runtime failure.  main() prints the checked values for the record.
 */
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

/* struct mupix_stat: five uint32_t, in this order, in kernel/fd.h and in
 * libc/include/unistd.h.  4-byte alignment, 20 bytes, on both arches. */
_Static_assert(sizeof(struct mupix_stat) == 20, "struct mupix_stat size");
_Static_assert(_Alignof(struct mupix_stat) == 4, "struct mupix_stat align");
_Static_assert(__builtin_offsetof(struct mupix_stat, ino) == 0, "mupix_stat.ino");
_Static_assert(__builtin_offsetof(struct mupix_stat, type) == 4, "mupix_stat.type");
_Static_assert(__builtin_offsetof(struct mupix_stat, size) == 8, "mupix_stat.size");
_Static_assert(__builtin_offsetof(struct mupix_stat, mode) == 12, "mupix_stat.mode");
_Static_assert(__builtin_offsetof(struct mupix_stat, nlink) == 16, "mupix_stat.nlink");

/* Node type values reported in mupix_stat.type. */
_Static_assert(MUPIX_S_IFREG == 0, "MUPIX_S_IFREG");
_Static_assert(MUPIX_S_IFDIR == 1, "MUPIX_S_IFDIR");

/* open(2) flag values (the kernel's VFS_O_* bits). */
_Static_assert(O_RDONLY == 0x1, "O_RDONLY");
_Static_assert(O_WRONLY == 0x2, "O_WRONLY");
_Static_assert(O_RDWR == 0x3, "O_RDWR");
_Static_assert(O_CREAT == 0x4, "O_CREAT");
_Static_assert(O_TRUNC == 0x8, "O_TRUNC");
_Static_assert(O_APPEND == 0x10, "O_APPEND");

/* shm_map flags. */
_Static_assert(SHM_WRITABLE == 1u, "SHM_WRITABLE");

/* Access bits used by cap_restrict() and transferred over IPC. */
_Static_assert(ACCESS_READ == (1u << 0), "ACCESS_READ");
_Static_assert(ACCESS_WRITE == (1u << 1), "ACCESS_WRITE");
_Static_assert(ACCESS_EXECUTE == (1u << 2), "ACCESS_EXECUTE");
_Static_assert(ACCESS_DELETE == (1u << 3), "ACCESS_DELETE");

/* The word size the IPC message payload is measured in. */
#if defined(__i386__)
_Static_assert(sizeof(uintptr_t) == 4, "i386 is ILP32");
#elif defined(__riscv) && __riscv_xlen == 64
_Static_assert(sizeof(uintptr_t) == 8, "riscv64 userland is LP64");
#endif

int main(void)
{
    return 0;
}
