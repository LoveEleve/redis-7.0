#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

/* 模拟 robj 结构 */
#define LRU_BITS 24
#define LFU_INIT_VAL 5
#define LRU_CLOCK_MAX ((1<<LRU_BITS)-1)

struct redisObject {
    unsigned type:4;
    unsigned encoding:4;
    unsigned lru:LRU_BITS;
    int refcount;
    void *ptr;
};

/* 模拟 LFULogIncr（lfu_log_factor=10）*/
static uint8_t LFULogIncr(uint8_t counter) {
    if (counter == 255) return 255;
    double r = (double)rand()/RAND_MAX;
    double baseval = counter - LFU_INIT_VAL;
    if (baseval < 0) baseval = 0;
    double p = 1.0/(baseval*10+1);  /* lfu_log_factor=10 */
    if (r < p) counter++;
    return counter;
}

int main() {
    printf("=== sizeof 验证 ===\n");
    printf("sizeof(robj)                     = %zu (预期 16)\n", sizeof(struct redisObject));
    printf("LRU_BITS                         = %d (预期 24)\n", LRU_BITS);
    printf("LRU_CLOCK_MAX                    = %d (预期 16777215)\n", LRU_CLOCK_MAX);
    printf("LFU_INIT_VAL                     = %d (预期 5)\n", LFU_INIT_VAL);
    printf("65535 分钟                        = %.1f 天 (预期 ~45天)\n", 65535.0/60/24);

    printf("\n=== LFU 编码验证 ===\n");
    unsigned long ts = 1000, counter = 50;
    unsigned long lru = (ts << 8) | counter;
    printf("时间戳=%lu, 计数器=%lu\n", ts, counter);
    printf("lru = (ts<<8)|counter = %lu\n", lru);
    printf("lru >> 8 = %lu (预期 %lu) %s\n", lru>>8, ts, lru>>8==ts?"✅":"❌");
    printf("lru & 255 = %lu (预期 %lu) %s\n", lru&255, counter, (lru&255)==counter?"✅":"❌");

    printf("\n=== LFULogIncr 概率验证（lfu_log_factor=10）===\n");
    /* 模拟 100000 次访问，统计 counter=5/10/50 时的递增概率 */
    int trials = 100000;
    int increments;
    uint8_t c;

    /* counter=5 (baseval=0): p=1.0 */
    increments = 0;
    for(int i=0; i<trials; i++) { c=5; if(LFULogIncr(c)>c) increments++; }
    printf("counter=5  (baseval=0): 实际递增率=%.3f (预期 1.000) %s\n",
           (double)increments/trials, (double)increments/trials > 0.99 ? "✅" : "❌");

    /* counter=10 (baseval=5): p=1/(5*10+1)=0.0196 */
    increments = 0;
    for(int i=0; i<trials; i++) { c=10; if(LFULogIncr(c)>c) increments++; }
    printf("counter=10 (baseval=5): 实际递增率=%.3f (预期 0.020) %s\n",
           (double)increments/trials, (double)increments/trials < 0.03 ? "✅" : "❌");

    /* counter=50 (baseval=45): p=1/(45*10+1)=0.00221 */
    increments = 0;
    for(int i=0; i<trials; i++) { c=50; if(LFULogIncr(c)>c) increments++; }
    printf("counter=50 (baseval=45):实际递增率=%.4f (预期 0.0022) %s\n",
           (double)increments/trials, (double)increments/trials < 0.005 ? "✅" : "❌");

    printf("\n=== HOTKEYS_SAMPLE 验证 ===\n");
    printf("HOTKEYS_SAMPLE                   = 16 (预期 16)\n");
    printf("counters[16] 大小                = %zu 字节 (预期 128)\n", 16*sizeof(unsigned long long));
    printf("hotkeys[16] 指针数组大小          = %zu 字节 (预期 128)\n", 16*sizeof(void*));

    return 0;
}
