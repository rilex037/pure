/* compat_sys.h - minimal cross-platform threads, mutex, time, and file I/O
 * Single C API across Windows (Win32) and POSIX (Linux). */
#ifndef COMPAT_SYS_H
#define COMPAT_SYS_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef struct {
    CRITICAL_SECTION cs;
} SysMutex;

typedef struct {
    HANDLE h;
    int (*fn)(void *);
    void *arg;
} SysThread;

static inline SysMutex *sys_mutex_create(void) {
    SysMutex *m = (SysMutex *)malloc(sizeof(*m));
    if (m) InitializeCriticalSection(&m->cs);
    return m;
}
static inline void sys_mutex_destroy(SysMutex *m) {
    if (m) { DeleteCriticalSection(&m->cs); free(m); }
}
static inline void sys_mutex_lock(SysMutex *m)   { if (m) EnterCriticalSection(&m->cs); }
static inline void sys_mutex_unlock(SysMutex *m) { if (m) LeaveCriticalSection(&m->cs); }

static DWORD WINAPI sys_win_trampoline(LPVOID p) {
    SysThread *t = (SysThread *)p;
    int rc = t->fn(t->arg);
    return (DWORD)rc;
}
static inline SysThread *sys_thread_create(int (*fn)(void *), void *arg) {
    SysThread *t = (SysThread *)malloc(sizeof(*t));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    t->h = CreateThread(NULL, 0, sys_win_trampoline, t, 0, NULL);
    if (!t->h) { free(t); return NULL; }
    return t;
}
static inline void sys_thread_join(SysThread *t) {
    if (!t) return;
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    free(t);
}

static inline void sys_sleep_ms(unsigned ms) { Sleep(ms); }

static inline uint64_t sys_perf_freq(void) {
    static uint64_t f = 0;
    if (!f) {
        LARGE_INTEGER li;
        QueryPerformanceFrequency(&li);
        f = (uint64_t)li.QuadPart;
    }
    return f ? f : 1000000ULL;
}
static inline uint64_t sys_perf_counter(void) {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return (uint64_t)li.QuadPart;
}
static inline uint64_t sys_ticks_ms(void) {
    return (uint64_t)GetTickCount64();
}

#else /* POSIX / Linux */
#include <pthread.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    pthread_mutex_t m;
} SysMutex;

typedef struct {
    pthread_t th;
    int (*fn)(void *);
    void *arg;
} SysThread;

static inline SysMutex *sys_mutex_create(void) {
    SysMutex *m = (SysMutex *)malloc(sizeof(*m));
    if (m) pthread_mutex_init(&m->m, NULL);
    return m;
}
static inline void sys_mutex_destroy(SysMutex *m) {
    if (m) { pthread_mutex_destroy(&m->m); free(m); }
}
static inline void sys_mutex_lock(SysMutex *m)   { if (m) pthread_mutex_lock(&m->m); }
static inline void sys_mutex_unlock(SysMutex *m) { if (m) pthread_mutex_unlock(&m->m); }

static void *sys_posix_trampoline(void *p) {
    SysThread *t = (SysThread *)p;
    t->fn(t->arg);
    return NULL;
}
static inline SysThread *sys_thread_create(int (*fn)(void *), void *arg) {
    SysThread *t = (SysThread *)malloc(sizeof(*t));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(&t->th, NULL, sys_posix_trampoline, t) != 0) {
        free(t);
        return NULL;
    }
    return t;
}
static inline void sys_thread_join(SysThread *t) {
    if (!t) return;
    pthread_join(t->th, NULL);
    free(t);
}

static inline void sys_sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&ts, NULL);
}

static inline uint64_t sys_perf_freq(void) { return 1000000000ULL; }
static inline uint64_t sys_perf_counter(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static inline uint64_t sys_ticks_ms(void) {
    return sys_perf_counter() / 1000000ULL;
}
#endif

static inline void *sys_load_file(const char *path, size_t *out_sz) {
    FILE *f = fopen(path, "rb");
    long len;
    void *buf;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0) { fclose(f); return NULL; }
    rewind(f);
    buf = malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    if (len > 0 && fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf); fclose(f); return NULL;
    }
    ((char *)buf)[len] = 0;
    fclose(f);
    if (out_sz) *out_sz = (size_t)len;
    return buf;
}

static inline int sys_save_file(const char *path, const void *data, size_t sz) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = (sz == 0 || fwrite(data, 1, sz, f) == sz);
    fclose(f);
    return ok;
}


static inline size_t sys_strlcpy(char *dst, const char *src, size_t cap) {
    size_t n = 0;
    if (!src) src = "";
    while (src[n]) n++;
    if (cap > 0) {
        size_t c = n < cap - 1 ? n : cap - 1;
        for (size_t i = 0; i < c; i++) dst[i] = src[i];
        dst[c] = 0;
    }
    return n;
}

static inline int sys_strcasecmp(const char *a, const char *b) {
    for (;;) {
        unsigned char ca = (unsigned char)*a++, cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == 0) return 0;
    }
}

#endif /* COMPAT_SYS_H */
