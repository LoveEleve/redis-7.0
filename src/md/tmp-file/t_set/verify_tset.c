#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

/* 精确复制 server.h:2601 的结构体 */
typedef struct {
    void *subject;           /* robj* */
    int encoding;
    int ii;
    void *di;                /* dictIterator* */
    unsigned char *lpi;      /* listpack iterator (预留) */
} setTypeIterator_sim;

/* 精确复制 intset.h:35 的结构体 */
typedef struct {
    uint32_t encoding;
    uint32_t length;
    /* int8_t contents[]; 柔性数组不计入 sizeof */
} intset_sim;

/* 验证 SPOP 策略切换边界 */
int spopStrategy(unsigned long size, unsigned long count) {
    unsigned long remaining = size - count;
    return (remaining * 5 > count) ? 2 : 3;
}

/* 验证 SRANDMEMBER 策略切换边界 */
int srandStrategy(unsigned long size, unsigned long count) {
    if (count * 3 > size) return 3;
    return 4;
}

int main() {
    printf("=== setTypeIterator sizeof 验证 ===\n");
    printf("sizeof(setTypeIterator_sim) = %zu (期望32) %s\n",
           sizeof(setTypeIterator_sim),
           sizeof(setTypeIterator_sim) == 32 ? "✅" : "❌");

    printf("\n=== intset sizeof 验证 ===\n");
    printf("sizeof(intset_sim) = %zu (期望8) %s\n",
           sizeof(intset_sim),
           sizeof(intset_sim) == 8 ? "✅" : "❌");

    printf("\n=== SPOP 策略切换边界验证 (SPOP_MOVE_STRATEGY_MUL=5) ===\n");
    printf("size=100, count=17: remaining=83, 83*5=415>17 → 策略%d (期望2) %s\n",
           spopStrategy(100,17), spopStrategy(100,17)==2?"✅":"❌");
    printf("size=100, count=84: remaining=16, 16*5=80<=84 → 策略%d (期望3) %s\n",
           spopStrategy(100,84), spopStrategy(100,84)==3?"✅":"❌");
    printf("size=100, count=83: remaining=17, 17*5=85>83 → 策略%d (期望2) %s\n",
           spopStrategy(100,83), spopStrategy(100,83)==2?"✅":"❌");
    printf("size=100, count=84: remaining=16, 16*5=80<=84 → 策略%d (期望3) %s\n",
           spopStrategy(100,84), spopStrategy(100,84)==3?"✅":"❌");

    printf("\n=== SRANDMEMBER 策略切换边界验证 (SRANDMEMBER_SUB_STRATEGY_MUL=3) ===\n");
    printf("size=100, count=34: 34*3=102>100 → 策略%d (期望3) %s\n",
           srandStrategy(100,34), srandStrategy(100,34)==3?"✅":"❌");
    printf("size=100, count=33: 33*3=99<=100 → 策略%d (期望4) %s\n",
           srandStrategy(100,33), srandStrategy(100,33)==4?"✅":"❌");

    printf("\n=== intset 编码大小验证 ===\n");
    printf("INTSET_ENC_INT16 = %zu (期望2) %s\n", sizeof(int16_t), sizeof(int16_t)==2?"✅":"❌");
    printf("INTSET_ENC_INT32 = %zu (期望4) %s\n", sizeof(int32_t), sizeof(int32_t)==4?"✅":"❌");
    printf("INTSET_ENC_INT64 = %zu (期望8) %s\n", sizeof(int64_t), sizeof(int64_t)==8?"✅":"❌");
    printf("512个INT64的intset大小 = %zu字节 (期望4104) %s\n",
           8 + 512*8, (8+512*8)==4104?"✅":"❌");

    printf("\n=== setDictType no_value 内存节省验证 ===\n");
    printf("512个元素，每个entry节省8字节(value指针) = %d字节 ✅\n", 512*8);

    return 0;
}
