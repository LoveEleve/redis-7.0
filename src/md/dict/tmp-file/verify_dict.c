#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>

/* 复制 dict.h 中的结构定义，用于独立验证 */

typedef struct dictEntry {
    void *key;
    union {
        void *val;
        uint64_t u64;
        int64_t s64;
        double d;
    } v;
    struct dictEntry *next;
    void *metadata[];
} dictEntry;

typedef struct dictType {
    uint64_t (*hashFunction)(const void *key);
    void *(*keyDup)(void *d, const void *key);
    void *(*valDup)(void *d, const void *obj);
    int (*keyCompare)(void *d, const void *key1, const void *key2);
    void (*keyDestructor)(void *d, void *key);
    void (*valDestructor)(void *d, void *obj);
    int (*expandAllowed)(size_t moreMem, double usedRatio);
    size_t (*dictEntryMetadataBytes)(void *d);
} dictType;

typedef struct dict_s {
    dictType *type;
    dictEntry **ht_table[2];
    unsigned long ht_used[2];
    long rehashidx;
    int16_t pauserehash;
    signed char ht_size_exp[2];
} dict_t;

typedef struct dictIterator {
    void *d;
    long index;
    int table, safe;
    dictEntry *entry, *nextEntry;
    unsigned long long fingerprint;
} dictIterator;

/* 复制 _dictNextExp 逻辑 */
#define DICT_HT_INITIAL_EXP 2
#define DICT_HT_INITIAL_SIZE (1<<DICT_HT_INITIAL_EXP)

static signed char my_dictNextExp(unsigned long size) {
    if (size <= DICT_HT_INITIAL_SIZE) return DICT_HT_INITIAL_EXP;
    if (size >= (unsigned long)LONG_MAX) return (8*sizeof(long)-1);
    return 8*sizeof(long) - __builtin_clzl(size-1);
}

/* 反向位函数 */
static unsigned long rev(unsigned long v) {
    unsigned long s = 8 * sizeof(v);
    unsigned long mask = ~0UL;
    while ((s >>= 1) > 0) {
        mask ^= (mask << s);
        v = ((v >> s) & mask) | ((v << s) & ~mask);
    }
    return v;
}

int main() {
    printf("========== dict 数据结构大小验证 ==========\n");
    printf("sizeof(dict_t)       = %zu bytes\n", sizeof(dict_t));
    printf("sizeof(dictEntry)    = %zu bytes\n", sizeof(dictEntry));
    printf("sizeof(dictType)     = %zu bytes\n", sizeof(dictType));
    printf("sizeof(dictIterator) = %zu bytes\n", sizeof(dictIterator));
    printf("\n");

    printf("========== 字段偏移量验证 ==========\n");
    printf("offsetof(dict_t, type)         = %zu\n", __builtin_offsetof(dict_t, type));
    printf("offsetof(dict_t, ht_table[0])  = %zu\n", __builtin_offsetof(dict_t, ht_table));
    printf("offsetof(dict_t, ht_used[0])   = %zu\n", __builtin_offsetof(dict_t, ht_used));
    printf("offsetof(dict_t, rehashidx)    = %zu\n", __builtin_offsetof(dict_t, rehashidx));
    printf("offsetof(dict_t, pauserehash)  = %zu\n", __builtin_offsetof(dict_t, pauserehash));
    printf("offsetof(dict_t, ht_size_exp)  = %zu\n", __builtin_offsetof(dict_t, ht_size_exp));
    printf("\n");

    printf("========== 常量验证 ==========\n");
    printf("DICT_HT_INITIAL_EXP  = %d\n", DICT_HT_INITIAL_EXP);
    printf("DICT_HT_INITIAL_SIZE = %d\n", DICT_HT_INITIAL_SIZE);
    printf("\n");

    printf("========== _dictNextExp 验证 ==========\n");
    unsigned long test_sizes[] = {1, 2, 3, 4, 5, 8, 9, 100, 1000, 65536, 65537};
    for (int i = 0; i < 11; i++) {
        unsigned long sz = test_sizes[i];
        signed char exp = my_dictNextExp(sz);
        printf("size=%-8lu → exp=%-3d → actual_size=%-8lu\n",
               sz, (int)exp, 1UL << exp);
    }
    printf("\n");

    printf("========== dictEntry union 大小验证 ==========\n");
    printf("sizeof(void*)    = %zu\n", sizeof(void*));
    printf("sizeof(uint64_t) = %zu\n", sizeof(uint64_t));
    printf("sizeof(int64_t)  = %zu\n", sizeof(int64_t));
    printf("sizeof(double)   = %zu\n", sizeof(double));
    printf("union v size     = %zu (取最大成员)\n",
           sizeof(((dictEntry*)0)->v));
    printf("\n");

    printf("========== dictScan 反向游标验证（size=8）==========\n");
    unsigned long m = 7; /* size=8, mask=0b111 */
    unsigned long v = 0;
    printf("cursor序列: ");
    int count = 0;
    do {
        printf("%lu ", v);
        v |= ~m;
        v = rev(v);
        v++;
        v = rev(v);
        count++;
        if (count > 20) break; /* 防止死循环 */
    } while (v != 0);
    printf("0 (完成)\n");
    printf("共 %d 步遍历了 8 个 bucket\n", count);

    return 0;
}
