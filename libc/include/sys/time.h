#ifndef _SYS_TIME_H
#define _SYS_TIME_H

/*
 * gettimeofday(2) is declared with the other clock calls in <time.h>.
 * This header exists so programs that follow the traditional
 * <sys/time.h> include keep compiling; the timeval layout is the same
 * 16-byte int64 pair on both architectures.
 */

#include <time.h>

#endif /* _SYS_TIME_H */
