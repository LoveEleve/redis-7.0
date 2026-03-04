#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef char *sds;

struct evictionPoolEntry {
    unsigned long long idle;
    sds key;
    sds cached;
    int dbid;
};

int main() {
    printf("=== evictionPoolEntry 大小验证 ===\n");
    printf("sizeof(evictionPoolEntry)      = %zu\n", sizeof(struct evictionPoolEntry));
    printf("sizeof(unsigned long long)     = %zu\n", sizeof(unsigned long long));
    printf("sizeof(sds/pointer)            = %zu\n", sizeof(sds));
    printf("sizeof(int)                    = %zu\n", sizeof(int));
    printf("16 个槽位数组大小               = %zu\n", 16 * sizeof(struct evictionPoolEntry));
    printf("16 个 cached 缓冲区(255字节)    = %d\n", 16 * 255);
    printf("候选池总内存估算                = %zu\n",
           16 * sizeof(struct evictionPoolEntry) + 16 * 255);

    printf("\n=== LRU 时钟参数验证 ===\n");
    unsigned int LRU_CLOCK_MAX = (1<<24)-1;
    printf("LRU_BITS                       = 24\n");
    printf("LRU_CLOCK_MAX (0xFFFFFF)       = %u\n", LRU_CLOCK_MAX);
    printf("LRU_CLOCK_RESOLUTION           = 1000 ms\n");
    printf("LRU 溢出周期                   = %.1f 天\n",
           (double)LRU_CLOCK_MAX / 3600.0 / 24.0);

    printf("\n=== LFU 参数验证 ===\n");
    printf("LFU_INIT_VAL                   = 5\n");
    printf("LFU 高16位最大值(分钟)          = %u (约%.1f天)\n",
           65535, 65535.0/60.0/24.0);
    printf("LFU 低8位最大值                = 255\n");

    printf("\n=== 8种淘汰策略宏值验证 ===\n");
    printf("MAXMEMORY_FLAG_LRU             = 0x%x (1<<0)\n", 1<<0);
    printf("MAXMEMORY_FLAG_LFU             = 0x%x (1<<1)\n", 1<<1);
    printf("MAXMEMORY_FLAG_ALLKEYS         = 0x%x (1<<2)\n", 1<<2);
    printf("MAXMEMORY_VOLATILE_LRU         = 0x%x\n", (0<<8)|(1<<0));
    printf("MAXMEMORY_VOLATILE_LFU         = 0x%x\n", (1<<8)|(1<<1));
    printf("MAXMEMORY_VOLATILE_TTL         = 0x%x\n", 2<<8);
    printf("MAXMEMORY_VOLATILE_RANDOM      = 0x%x\n", 3<<8);
    printf("MAXMEMORY_ALLKEYS_LRU          = 0x%x\n", (4<<8)|(1<<0)|(1<<2));
    printf("MAXMEMORY_ALLKEYS_LFU          = 0x%x\n", (5<<8)|(1<<1)|(1<<2));
    printf("MAXMEMORY_ALLKEYS_RANDOM       = 0x%x\n", (6<<8)|(1<<2));
    printf("MAXMEMORY_NO_EVICTION          = 0x%x\n", 7<<8);

    return 0;
}
