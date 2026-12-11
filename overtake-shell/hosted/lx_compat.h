/* lx_compat.h - what the Loopex engine (written for Linux/gcc on the Move) needs to also build as a hosted
 * library: with gcc/clang on a POSIX system it just pulls in the POSIX headers; with MSVC (C11,
 * /experimental:c11atomics) it supplies the handful of POSIX calls the engine uses and the two gcc
 * __atomic builtins. Included by loopex.c only under LOOPEX_HOSTED. */
#ifndef LX_COMPAT_H
#define LX_COMPAT_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <math.h>

#if defined(_MSC_VER)
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <intrin.h>

/* ---- threads and semaphores (Win32 behind pthread / semaphore.h spellings; lx_compat_win.c) ---- */
typedef void *pthread_t;
typedef struct { void *h; } sem_t;
int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg);
int pthread_join(pthread_t t, void **ret);
int sem_init(sem_t *s, int shared, unsigned value);
int sem_post(sem_t *s);
int sem_wait(sem_t *s);
int sem_destroy(sem_t *s);
int usleep(unsigned usec);
/* for the hosted wrapper's command queue (loopex_hosted.c), never called by the engine */
int lx_sem_wait_ms(sem_t *s, unsigned ms);   /* 0 = taken, -1 = timed out */
void lx_yield(void);
uintptr_t lx_thread_id(void);

/* ---- time ---- */
#define CLOCK_MONOTONIC 1
int clock_gettime(int clk, struct timespec *ts);

/* ---- anonymous memory (VirtualAlloc: committed, zero, physical pages only when touched) ---- */
#define PROT_READ  1
#define PROT_WRITE 2
#define MAP_PRIVATE   1
#define MAP_ANONYMOUS 2
#define MAP_FAILED ((void *)(intptr_t)-1)
void *mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
int munmap(void *addr, size_t len);

/* ---- files (macros come AFTER the CRT headers above, so they cannot clash with their declarations) ---- */
/* Paths are UTF-8, as everywhere else (Spatif, the web page, Linux): the CRT's narrow calls would read them in the ANSI
 * code page, so "C:/Users/Hélène/..." became a folder named "HÃ©lÃ¨ne" (lx_stress paths). These go through the wide
 * API; a string that is not valid UTF-8 falls back to the narrow call. */
FILE *lx_fopen(const char *p, const char *mode);
int lx_stat(const char *p, struct stat *st);
int lx_mkdir(const char *p);
int lx_remove(const char *p);
int lx_rmdir(const char *p);
int lx_rename(const char *from, const char *to);   /* replaces an existing target, like POSIX rename */
#define fopen(p, m)  lx_fopen((p), (m))
#define stat(p, st)  lx_stat((p), (st))         /* function-like: `struct stat` itself is untouched */
#define remove(p)    lx_remove(p)
#define rename(a, b) lx_rename((a), (b))
#define mkdir(p, m)  lx_mkdir(p)
#define rmdir(p)     lx_rmdir(p)
#define fsync(fd)    _commit(fd)
#define fileno(f)    _fileno(f)
#define lstat(p, st) stat((p), (st))
#define localtime_r(t, r) (localtime_s((r), (t)) ? NULL : (r))
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif

/* ---- the two gcc builtins the engine uses (int and uint32_t only). x86/x64 loads are acquire and stores are
 * release in hardware: a compiler barrier is all that is needed; elsewhere use interlocked ops. ---- */
#define __ATOMIC_ACQUIRE 2
#define __ATOMIC_RELEASE 3
#if defined(_M_X64) || defined(_M_IX86)
static inline int32_t lx_ld32(const volatile void *p) { int32_t v = *(const volatile int32_t *)p; _ReadWriteBarrier(); return v; }
static inline void lx_st32(volatile void *p, int32_t v) { _ReadWriteBarrier(); *(volatile int32_t *)p = v; }
#else
static inline int32_t lx_ld32(const volatile void *p) { return _InterlockedOr((volatile long *)p, 0); }
static inline void lx_st32(volatile void *p, int32_t v) { _InterlockedExchange((volatile long *)p, v); }
#endif
#define __atomic_load_n(p, mo)      ((__typeof__(*(p)))lx_ld32(p))
#define __atomic_store_n(p, v, mo)  lx_st32((p), (int32_t)(v))
#else  /* gcc / clang on a POSIX system */
#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <errno.h>
static inline int lx_sem_wait_ms(sem_t *s, unsigned ms) {   /* 0 = taken, -1 = timed out */
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += ms / 1000; t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    int r; while ((r = sem_timedwait(s, &t)) != 0 && errno == EINTR) {}
    return r == 0 ? 0 : -1;
}
static inline void lx_yield(void) { sched_yield(); }
static inline uintptr_t lx_thread_id(void) { return (uintptr_t)pthread_self(); }
#endif

/* flush-to-zero + denormals-are-zero on this thread (x86 MXCSR); the engine calls it every block and in its workers */
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <xmmintrin.h>
static inline unsigned lx_fp_save(void) { return _mm_getcsr(); }
static inline void lx_fp_restore(unsigned c) { _mm_setcsr(c); }
static inline void lx_enable_ftz(void) { _mm_setcsr(_mm_getcsr() | 0x8040u); }
#else
static inline unsigned lx_fp_save(void) { return 0; }
static inline void lx_fp_restore(unsigned c) { (void)c; }
static inline void lx_enable_ftz(void) {}
#endif
#endif
