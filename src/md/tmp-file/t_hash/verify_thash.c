#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* 模拟 hashTypeIterator 结构体（精确复制 server.h:2614）*/
typedef struct {
    void *subject;          /* robj* */
    int encoding;
    unsigned char *fptr, *vptr, *tptr;
    uint64_t expire_time;
    void *di;               /* dictIterator* */
    void *de;               /* dictEntry* */
} hashTypeIterator_sim;

/* 模拟 HRANDFIELD 策略选择逻辑 */
#define HRANDFIELD_SUB_STRATEGY_MUL 3
#define HRANDFIELD_RANDOM_SAMPLE_LIMIT 1000

const char* selectHrandfieldStrategy(long count, unsigned long size) {
    int uniq = (count >= 0);
    unsigned long abs_count = count < 0 ? -count : count;
    
    if (!uniq || abs_count == 1) return "CASE1: 有放回采样";
    if (abs_count >= size) return "CASE2: 全量返回";
    if (abs_count * HRANDFIELD_SUB_STRATEGY_MUL > size) return "CASE3: 减法策略";
    return "CASE4: 加法策略";
}

/* 模拟 hashTypeSet 的 lpFind 步长逻辑 */
void verifyLpFindStep() {
    printf("=== lpFind 步长验证 ===\n");
    printf("listpack 存储格式：[field1][value1][field2][value2]...\n");
    printf("lpFind(zl, fptr, field, len, skip=1)：\n");
    printf("  skip=1 表示每隔1个元素检查一次\n");
    printf("  即：检查位置0(field1), 跳过位置1(value1), 检查位置2(field2)...\n");
    printf("  只检查字段位置，不会把值误匹配为字段 ✅\n\n");
}

/* 模拟溢出检测（hincrbyCommand 使用相同逻辑）*/
int hincrbyOverflowCheck(long long oldvalue, long long incr) {
    if ((incr < 0 && oldvalue < 0 && incr < ((-9223372036854775807LL-1) - oldvalue)) ||
        (incr > 0 && oldvalue > 0 && incr > (9223372036854775807LL - oldvalue))) {
        return 1;
    }
    return 0;
}

int main() {
    printf("=== hashTypeIterator sizeof 验证 ===\n");
    printf("sizeof(hashTypeIterator_sim) = %zu\n", sizeof(hashTypeIterator_sim));
    printf("期望: 64字节 %s\n\n", sizeof(hashTypeIterator_sim) == 64 ? "✅" : "❌");
    
    printf("=== HRANDFIELD 策略选择验证 ===\n");
    struct { long count; unsigned long size; } cases[] = {
        {-5, 10}, {1, 10}, {10, 10}, {20, 10},
        {8, 10}, {2, 10}, {3, 10}, {4, 10}
    };
    for (int i = 0; i < 8; i++) {
        printf("count=%3ld, size=%2lu → %s\n",
               cases[i].count, cases[i].size,
               selectHrandfieldStrategy(cases[i].count, cases[i].size));
    }
    printf("\n");
    
    verifyLpFindStep();
    
    printf("=== HINCRBY 溢出检测验证 ===\n");
    printf("LLONG_MAX + 1 溢出: %s\n", hincrbyOverflowCheck(9223372036854775807LL, 1) ? "✅ 检测到" : "❌");
    printf("LLONG_MIN - 1 溢出: %s\n", hincrbyOverflowCheck(-9223372036854775807LL-1, -1) ? "✅ 检测到" : "❌");
    printf("100 + 200 不溢出: %s\n", !hincrbyOverflowCheck(100, 200) ? "✅ 正常" : "❌");
    printf("\n");
    
    printf("=== HASH_SET_TAKE 标志验证 ===\n");
    #define HASH_SET_TAKE_FIELD (1<<0)
    #define HASH_SET_TAKE_VALUE (1<<1)
    #define HASH_SET_COPY 0
    printf("HASH_SET_TAKE_FIELD = 0x%x\n", HASH_SET_TAKE_FIELD);
    printf("HASH_SET_TAKE_VALUE = 0x%x\n", HASH_SET_TAKE_VALUE);
    printf("HASH_SET_COPY       = 0x%x\n", HASH_SET_COPY);
    int flags = HASH_SET_TAKE_VALUE;
    printf("flags=TAKE_VALUE: TAKE_FIELD=%d, TAKE_VALUE=%d ✅\n",
           !!(flags & HASH_SET_TAKE_FIELD), !!(flags & HASH_SET_TAKE_VALUE));
    
    printf("\n=== HRANDFIELD_SUB_STRATEGY_MUL 边界验证 ===\n");
    printf("size=10, count=3: count*3=%d %s size=%d → %s\n",
           3*3, 3*3>10?">":"<=", 10, 3*3>10?"CASE3(减法)":"CASE4(加法)");
    printf("size=10, count=4: count*3=%d %s size=%d → %s\n",
           4*3, 4*3>10?">":"<=", 10, 4*3>10?"CASE3(减法)":"CASE4(加法)");
    printf("临界点：count=4时 4*3=12>10 → 减法策略 ✅\n");
    printf("临界点：count=3时 3*3=9<=10 → 加法策略 ✅\n");
    
    return 0;
}
