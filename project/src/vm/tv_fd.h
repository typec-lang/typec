
#ifndef TV_FD_H
#define TV_FD_H

/* The OS I/O token, and the POSIX scalar types the I/O layer is written in.
 *
 * tv_fd_t is intptr_t with -1 as the sentinel, which costs nothing on either
 * side: POSIX file descriptors are already -1 on failure, and Winsock's
 * INVALID_SOCKET is (SOCKET)~0, which read as a signed intptr_t is also -1. So
 * every `fd < 0` test in the tree keeps working untouched.
 *
 * The Type-C int is already 64-bit (tc_codegen.c maps TCS_INT to TC_IRS_I64),
 * so the language, the stdlib and the bytecode need no change for this; the
 * truncation the port has to care about is introduced purely by C code reading
 * the 32-bit half of a register. */

#include <stdint.h>
#include <stddef.h>

#if defined(_WIN32)

#include <io.h>
/* Pulled in first on purpose: the UCRT defines off_t here, and these have to be
 * additions to what it already declares, never redefinitions of it. */
#include <sys/types.h>

/* ssize_t is the one the I/O layer needs most — every read and write result is
 * one — and the UCRT does not have it. _SSIZE_T_DEFINED is the guard the CRT
 * itself uses, so this stays a single definition however it is reached.
 *
 * These are typedefs, not #defines. A `#define off_t ...` rewrites the UCRT's
 * own `typedef long off_t;` when <sys/types.h> is reached later through some
 * other header, and the result is a redefinition error a long way from here. */
#if !defined(_SSIZE_T_DEFINED)
#define _SSIZE_T_DEFINED
typedef int64_t ssize_t;
#endif

/* The UCRT's off_t is 32-bit. Nothing here casts a file offset through it —
 * tv_pread and tv_pwrite take uint64_t directly — so it is left exactly as the
 * CRT declares it rather than widened underneath other code.
 *
 * mode_t has no UCRT definition at all, and Windows keeps one permission bit
 * rather than nine; tv_open reduces a POSIX mode to it. */
#if !defined(_MODE_T_DEFINED_TV)
#define _MODE_T_DEFINED_TV
typedef int mode_t;
#endif

/* The UCRT has the _S_IF* bits but not the POSIX test macros built from them. */
#include <sys/stat.h>
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif

typedef intptr_t tv_fd_t;
#define TV_FD_INVALID ((tv_fd_t)-1)

#else

#include <unistd.h>
#include <sys/types.h>

typedef intptr_t tv_fd_t;
#define TV_FD_INVALID ((tv_fd_t)-1)

#endif /* _WIN32 */

#endif /* TV_FD_H */
