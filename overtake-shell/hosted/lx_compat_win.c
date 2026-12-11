/* Win32 implementations of the POSIX calls declared in lx_compat.h. MSVC builds only. */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "lx_compat.h"

typedef struct { void *(*fn)(void *); void *arg; } lx_tramp;
static DWORD WINAPI lx_thread_main(LPVOID p) {
    lx_tramp t = *(lx_tramp *)p; free(p);
    t.fn(t.arg);
    return 0;
}
int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg) {
    (void)attr;
    lx_tramp *tr = (lx_tramp *)malloc(sizeof *tr); if (!tr) return -1;
    tr->fn = fn; tr->arg = arg;
    HANDLE h = CreateThread(NULL, 0, lx_thread_main, tr, 0, NULL);
    if (!h) { free(tr); return -1; }
    *t = h; return 0;
}
int pthread_join(pthread_t t, void **ret) {
    (void)ret;
    WaitForSingleObject((HANDLE)t, INFINITE); CloseHandle((HANDLE)t); return 0;
}
int sem_init(sem_t *s, int shared, unsigned value) {
    (void)shared; s->h = CreateSemaphoreA(NULL, (LONG)value, 0x7fffffff, NULL); return s->h ? 0 : -1;
}
int sem_post(sem_t *s) { return ReleaseSemaphore((HANDLE)s->h, 1, NULL) ? 0 : -1; }
int sem_wait(sem_t *s) { return WaitForSingleObject((HANDLE)s->h, INFINITE) == WAIT_OBJECT_0 ? 0 : -1; }
int sem_destroy(sem_t *s) { if (s->h) CloseHandle((HANDLE)s->h); s->h = NULL; return 0; }
int usleep(unsigned usec) { Sleep(usec >= 1000 ? usec / 1000 : 1); return 0; }
int lx_sem_wait_ms(sem_t *s, unsigned ms) { return WaitForSingleObject((HANDLE)s->h, ms) == WAIT_OBJECT_0 ? 0 : -1; }
void lx_yield(void) { SwitchToThread(); }
uintptr_t lx_thread_id(void) { return (uintptr_t)GetCurrentThreadId(); }

int clock_gettime(int clk, struct timespec *ts) {
    static LARGE_INTEGER f; LARGE_INTEGER c; (void)clk;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    ts->tv_sec = (time_t)(c.QuadPart / f.QuadPart);
    ts->tv_nsec = (long)((c.QuadPart % f.QuadPart) * 1000000000LL / f.QuadPart);
    return 0;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, long off) {
    void *p; (void)addr; (void)prot; (void)flags; (void)fd; (void)off;
    p = VirtualAlloc(NULL, len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return p ? p : MAP_FAILED;
}
int munmap(void *addr, size_t len) { (void)len; return VirtualFree(addr, 0, MEM_RELEASE) ? 0 : -1; }

#undef fopen
#undef stat
#undef remove
#undef rename
#undef mkdir
#undef rmdir
#define LX_WMAX 1024
static int lx_wide(const char *u, wchar_t *w) {   /* 1 = valid UTF-8, converted */
    return u && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, u, -1, w, LX_WMAX) > 0;
}
FILE *lx_fopen(const char *p, const char *mode) {
    wchar_t w[LX_WMAX], m[16];
    if (lx_wide(p, w) && lx_wide(mode, m)) return _wfopen(w, m);
    return fopen(p, mode);
}
int lx_stat(const char *p, struct stat *st) {
    wchar_t w[LX_WMAX];
    if (lx_wide(p, w)) return _wstat64i32(w, (struct _stat64i32 *)st);   /* `struct stat` is _stat64i32 in the UCRT */
    return stat(p, st);
}
int lx_mkdir(const char *p) { wchar_t w[LX_WMAX]; return lx_wide(p, w) ? _wmkdir(w) : _mkdir(p); }
int lx_remove(const char *p) { wchar_t w[LX_WMAX]; return lx_wide(p, w) ? _wremove(w) : remove(p); }
int lx_rmdir(const char *p) { wchar_t w[LX_WMAX]; return lx_wide(p, w) ? _wrmdir(w) : _rmdir(p); }
/* Unlike POSIX, replacing a file that a reader holds open without FILE_SHARE_DELETE fails (ERROR_ACCESS_DENIED: measured,
 * a plain fopen reader is enough). Workers only (live.json, sessions): retry briefly, then give up like a failed write
 * (live_write drops that frame and removes its .tmp). */
int lx_rename(const char *from, const char *to) {
    wchar_t a[LX_WMAX], b[LX_WMAX]; int wide = lx_wide(from, a) && lx_wide(to, b);
    for (int tries = 0; tries < 4; tries++) {
        BOOL ok = wide ? MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                       : MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (ok) return 0;
        DWORD e = GetLastError(); if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) break;
        Sleep(2);
    }
    return -1;
}
