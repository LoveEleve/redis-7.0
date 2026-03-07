#include <stdio.h>
#include <stdint.h>
#include <pthread.h>

typedef union bio_job {
    struct { int type; } header;
    struct {
        int type;
        int fd;
        long long offset;
        unsigned need_fsync:1;
        unsigned need_reclaim_cache:1;
    } fd_args;
    struct {
        int type;
        void *free_fn;
        void *free_args[];
    } free_args;
    struct {
        int type;
        void *fn;
        uint64_t arg;
        void *ptr;
    } comp_rq;
} bio_job;

int main() {
    printf("=== bio_job sizeof 验证 ===\n");
    printf("sizeof(bio_job)           = %zu\n", sizeof(bio_job));
    printf("sizeof(bio_job.fd_args)   = %zu\n", sizeof(((bio_job*)0)->fd_args));
    printf("sizeof(bio_job.comp_rq)   = %zu\n", sizeof(((bio_job*)0)->comp_rq));
    printf("sizeof(bio_job.header)    = %zu\n", sizeof(((bio_job*)0)->header));
    printf("\n=== pthread 结构 sizeof 验证 ===\n");
    printf("sizeof(pthread_t)         = %zu\n", sizeof(pthread_t));
    printf("sizeof(pthread_mutex_t)   = %zu\n", sizeof(pthread_mutex_t));
    printf("sizeof(pthread_cond_t)    = %zu\n", sizeof(pthread_cond_t));
    printf("\n=== LAZYFREE_THRESHOLD 验证 ===\n");
    printf("LAZYFREE_THRESHOLD        = 64\n");
    printf("BIO_WORKER_NUM            = 3\n");
    printf("BIO_LAZY_FREE worker      = 2\n");
    printf("\n=== 动态分配大小验证 ===\n");
    printf("bioCreateLazyFreeJob(fn, 1, obj) 分配: sizeof(bio_job)+sizeof(void*)×1 = %zu+%zu = %zu\n",
           sizeof(bio_job), sizeof(void*), sizeof(bio_job)+sizeof(void*));
    printf("bioCreateLazyFreeJob(fn, 2, ht1, ht2) 分配: sizeof(bio_job)+sizeof(void*)×2 = %zu+%zu = %zu\n",
           sizeof(bio_job), sizeof(void*)*2, sizeof(bio_job)+sizeof(void*)*2);
    return 0;
}
