/*
 * glue_pool.c - Minimal portable parallel-for
 *
 * Line budget constraint: < 150 lines
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif
#include "glue_pool.h"

typedef struct {
    size_t count;
    volatile long next; /* index of the next task to hand out */
    GlueTaskFn fn;
    void *ctx;
} PoolState;

static long take_next(PoolState *s) {
#ifdef _WIN32
    return (long)InterlockedIncrement((volatile LONG *)&s->next) - 1;
#else
    return __sync_fetch_and_add(&s->next, 1L);
#endif
}

static void run_worker(PoolState *s) {
    for (;;) {
        long i = take_next(s);
        if (i < 0 || (size_t)i >= s->count) break;
        s->fn(s->ctx, (size_t)i);
    }
}

#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID arg) {
    run_worker((PoolState *)arg);
    return 0;
}
#else
static void *thread_main(void *arg) {
    run_worker((PoolState *)arg);
    return NULL;
}
#endif

void glue_parallel_for(size_t count, int workers, GlueTaskFn fn, void *ctx) {
    PoolState st;
    int extra, started = 0, k;
    if (count == 0 || !fn) return;
    st.count = count;
    st.next = 0;
    st.fn = fn;
    st.ctx = ctx;
    if (workers < 1) workers = 1;
    if (workers > GLUE_POOL_MAX_WORKERS) workers = GLUE_POOL_MAX_WORKERS;
    if ((size_t)workers > count) workers = (int)count;
    extra = workers - 1; /* the calling thread is the remaining worker */
#ifdef _WIN32
    {
        HANDLE th[GLUE_POOL_MAX_WORKERS];
        for (k = 0; k < extra; k++) {
            HANDLE h = CreateThread(NULL, 0, thread_main, &st, 0, NULL);
            if (!h) break;
            th[started++] = h;
        }
        run_worker(&st);
        if (started) WaitForMultipleObjects((DWORD)started, th, TRUE, INFINITE);
        for (k = 0; k < started; k++)
            CloseHandle(th[k]);
    }
#else
    {
        pthread_t th[GLUE_POOL_MAX_WORKERS];
        for (k = 0; k < extra; k++) {
            if (pthread_create(&th[started], NULL, thread_main, &st) != 0) break;
            started++;
        }
        run_worker(&st);
        for (k = 0; k < started; k++)
            pthread_join(th[k], NULL);
    }
#endif
}
