/*
 * glue_pool.h - Minimal portable parallel-for (Win32 threads / POSIX threads)
 *
 * Line budget constraint: < 150 lines
 */

#ifndef GLUE_POOL_H
#define GLUE_POOL_H

#include <stddef.h>

typedef void (*GlueTaskFn)(void *ctx, size_t index);

#define GLUE_POOL_MAX_WORKERS 32

/*
 * Run fn(ctx, i) for every i in [0, count), spread over up to `workers` threads.
 * The calling thread is one of the workers, so a failed thread start only reduces
 * parallelism. Tasks are handed out one at a time, which balances uneven job
 * sizes. Returns once every task has finished.
 */
void glue_parallel_for(size_t count, int workers, GlueTaskFn fn, void *ctx);

#endif /* GLUE_POOL_H */
