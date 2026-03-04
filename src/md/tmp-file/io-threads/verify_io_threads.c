#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#define CACHE_LINE_SIZE 64

typedef struct __attribute__((aligned(CACHE_LINE_SIZE))) threads_pending {
    unsigned long value;
} threads_pending;

/* 模拟 bio_job union */
typedef void lazy_free_fn(void *args[]);
typedef union bio_job {
    struct {
        int fd;
        unsigned need_fsync:1;
    } fd_args;
    struct {
        lazy_free_fn *free_fn;
        void *free_args[];
    } free_args;
} bio_job;

int main() {
    printf("=== threads_pending ===\n");
    printf("sizeof(threads_pending)  = %zu (expected=%d, cache-line aligned)\n",
           sizeof(threads_pending), CACHE_LINE_SIZE);
    printf("offsetof(value)          = %zu\n", offsetof(threads_pending, value));

    printf("\n=== pthread types ===\n");
    printf("sizeof(pthread_t)        = %zu\n", sizeof(pthread_t));
    printf("sizeof(pthread_mutex_t)  = %zu\n", sizeof(pthread_mutex_t));
    printf("sizeof(pthread_cond_t)   = %zu\n", sizeof(pthread_cond_t));

    printf("\n=== bio_job (base, no flex array) ===\n");
    printf("sizeof(bio_job)          = %zu\n", sizeof(bio_job));
    printf("offsetof(fd_args.fd)         = %zu\n", offsetof(bio_job, fd_args.fd));
    printf("offsetof(free_args.free_fn)  = %zu\n", offsetof(bio_job, free_args.free_fn));

    printf("\n=== IO_THREADS_MAX_NUM array sizes ===\n");
    printf("128 * sizeof(threads_pending) = %zu bytes (%.1f KB)\n",
           128 * sizeof(threads_pending), 128 * sizeof(threads_pending) / 1024.0);
    printf("128 * sizeof(pthread_mutex_t) = %zu bytes\n",
           128 * sizeof(pthread_mutex_t));

    return 0;
}
