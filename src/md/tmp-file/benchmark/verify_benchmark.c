#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>

/* 模拟 benchmarkThread 结构 */
typedef struct benchmarkThread {
    int index;
    pthread_t thread;
    void *el;  /* aeEventLoop* */
} benchmarkThread;

/* 模拟 redisConfig 结构 */
typedef struct redisConfig {
    char *save;       /* sds */
    char *appendonly; /* sds */
} redisConfig;

/* 关键宏值 */
#define SHOW_THROUGHPUT_INTERVAL 250
#define CONFIG_LATENCY_HISTOGRAM_MIN_VALUE 10L
#define CONFIG_LATENCY_HISTOGRAM_MAX_VALUE 3000000L
#define CONFIG_LATENCY_HISTOGRAM_INSTANT_MAX_VALUE 3000000L
#define MAX_THREADS 500
#define RANDPTR_INITIAL_SIZE 8
#define DEFAULT_LATENCY_PRECISION 3
#define MAX_LATENCY_PRECISION 4

int main() {
    printf("=== sizeof 验证 ===\n");
    printf("sizeof(benchmarkThread)          = %zu (预期 24)\n", sizeof(benchmarkThread));
    printf("sizeof(redisConfig)              = %zu (预期 16)\n", sizeof(redisConfig));
    printf("sizeof(pthread_t)                = %zu\n", sizeof(pthread_t));
    printf("sizeof(pthread_mutex_t)          = %zu\n", sizeof(pthread_mutex_t));

    printf("\n=== 关键宏值验证 ===\n");
    printf("SHOW_THROUGHPUT_INTERVAL         = %d ms (预期 250)\n", SHOW_THROUGHPUT_INTERVAL);
    printf("CONFIG_LATENCY_HISTOGRAM_MIN_VALUE = %ld us (预期 10)\n", CONFIG_LATENCY_HISTOGRAM_MIN_VALUE);
    printf("CONFIG_LATENCY_HISTOGRAM_MAX_VALUE = %ld us (预期 3000000)\n", CONFIG_LATENCY_HISTOGRAM_MAX_VALUE);
    printf("MAX_THREADS                      = %d (预期 500)\n", MAX_THREADS);
    printf("RANDPTR_INITIAL_SIZE             = %d (预期 8)\n", RANDPTR_INITIAL_SIZE);
    printf("DEFAULT_LATENCY_PRECISION        = %d (预期 3)\n", DEFAULT_LATENCY_PRECISION);
    printf("MAX_LATENCY_PRECISION            = %d (预期 4)\n", MAX_LATENCY_PRECISION);

    printf("\n=== 默认参数验证 ===\n");
    printf("numclients (默认)                = 50\n");
    printf("requests   (默认)                = 100000\n");
    printf("datasize   (默认)                = 3 字节\n");
    printf("pipeline   (默认)                = 1\n");
    printf("keepalive  (默认)                = 1\n");
    printf("precision  (默认)                = %d\n", DEFAULT_LATENCY_PRECISION);

    printf("\n=== __rand_int__ 长度验证 ===\n");
    printf("strlen(\"__rand_int__\")           = %zu (预期 12)\n", __builtin_strlen("__rand_int__"));

    return 0;
}
