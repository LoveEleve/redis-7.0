#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>

/* 复制 dict.h 中的结构定义 */
typedef struct dictEntry {
    void *key;
    union { void *val; uint64_t u64; int64_t s64; double d; } v;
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

#define DICT_HT_INITIAL_EXP 2
#define DICT_HT_INITIAL_SIZE (1<<DICT_HT_INITIAL_EXP)

static signed char my_dictNextExp(unsigned long size) {
    if (size <= DICT_HT_INITIAL_SIZE) return DICT_HT_INITIAL_EXP;
    if (size >= (unsigned long)LONG_MAX) return (8*sizeof(long)-1);
    return 8*sizeof(long) - __builtin_clzl(size-1);
}

static unsigned long rev(unsigned long v) {
    unsigned long s = 8 * sizeof(v);
    unsigned long mask = ~0UL;
    while ((s >>= 1) > 0) {
        mask ^= (mask << s);
        v = ((v >> s) & mask) | ((v << s) & ~mask);
    }
    return v;
}

/* 模拟 Wang's 64-bit hash（dictFingerprint 使用）*/
static unsigned long long wang_hash_step(unsigned long long hash) {
    hash = (~hash) + (hash << 21);
    hash = hash ^ (hash >> 24);
    hash = (hash + (hash << 3)) + (hash << 8);
    hash = hash ^ (hash >> 14);
    hash = (hash + (hash << 2)) + (hash << 4);
    hash = hash ^ (hash >> 28);
    hash = hash + (hash << 31);
    return hash;
}

int main() {
    printf("========== 【真实验证】dict 数据结构大小 ==========\n");
    printf("sizeof(dict_t)       = %zu bytes\n", sizeof(dict_t));
    printf("sizeof(dictEntry)    = %zu bytes  ← 注意：24非32！\n", sizeof(dictEntry));
    printf("sizeof(dictType)     = %zu bytes\n", sizeof(dictType));
    printf("sizeof(dictIterator) = %zu bytes\n", sizeof(dictIterator));
    printf("\n");

    printf("========== 【真实验证】dictType 字段大小推导 ==========\n");
    printf("hashFunction          = %zu bytes（函数指针）\n", sizeof(void*));
    printf("keyDup                = %zu bytes\n", sizeof(void*));
    printf("valDup                = %zu bytes\n", sizeof(void*));
    printf("keyCompare            = %zu bytes\n", sizeof(void*));
    printf("keyDestructor         = %zu bytes\n", sizeof(void*));
    printf("valDestructor         = %zu bytes\n", sizeof(void*));
    printf("expandAllowed         = %zu bytes\n", sizeof(void*));
    printf("dictEntryMetadataBytes= %zu bytes\n", sizeof(void*));
    printf("─────────────────────────────────────\n");
    printf("总计                  = %zu bytes（8个函数指针×8）\n", sizeof(dictType));
    printf("\n");

    printf("========== 【真实验证】dict 字段偏移量 ==========\n");
    printf("offsetof(dict_t, type)         = %zu\n", __builtin_offsetof(dict_t, type));
    printf("offsetof(dict_t, ht_table[0])  = %zu\n", __builtin_offsetof(dict_t, ht_table));
    printf("offsetof(dict_t, ht_used[0])   = %zu\n", __builtin_offsetof(dict_t, ht_used));
    printf("offsetof(dict_t, rehashidx)    = %zu\n", __builtin_offsetof(dict_t, rehashidx));
    printf("offsetof(dict_t, pauserehash)  = %zu\n", __builtin_offsetof(dict_t, pauserehash));
    printf("offsetof(dict_t, ht_size_exp)  = %zu\n", __builtin_offsetof(dict_t, ht_size_exp));
    printf("\n");

    printf("========== 【真实验证】_dictNextExp 计算 ==========\n");
    unsigned long test_sizes[] = {1, 2, 3, 4, 5, 8, 9, 100, 1000, 65536, 65537};
    for (int i = 0; i < 11; i++) {
        unsigned long sz = test_sizes[i];
        signed char exp = my_dictNextExp(sz);
        printf("size=%-8lu → exp=%-3d → actual_size=%-8lu  %s\n",
               sz, (int)exp, 1UL << exp,
               (1UL << exp) >= sz ? "✓" : "✗");
    }
    printf("\n");

    printf("========== 【真实验证】dictScan 反向游标序列 ==========\n");
    printf("--- size=4（初始大小）---\n");
    unsigned long m = 3; /* size=4, mask=0b11 */
    unsigned long v = 0;
    printf("cursor序列: ");
    int count = 0;
    do {
        printf("%lu ", v);
        v |= ~m; v = rev(v); v++; v = rev(v);
        count++;
        if (count > 10) break;
    } while (v != 0);
    printf("0 (完成，共%d步)\n", count);

    printf("--- size=8 ---\n");
    m = 7; v = 0; count = 0;
    printf("cursor序列: ");
    do {
        printf("%lu ", v);
        v |= ~m; v = rev(v); v++; v = rev(v);
        count++;
        if (count > 20) break;
    } while (v != 0);
    printf("0 (完成，共%d步)\n", count);

    printf("--- size=16 ---\n");
    m = 15; v = 0; count = 0;
    printf("cursor序列: ");
    do {
        printf("%lu ", v);
        v |= ~m; v = rev(v); v++; v = rev(v);
        count++;
        if (count > 20) break;
    } while (v != 0);
    printf("0 (完成，共%d步)\n", count);
    printf("\n");

    printf("========== 【真实验证】dictFingerprint Wang's hash 演示 ==========\n");
    /* 模拟一个 dict 的 fingerprint 计算 */
    unsigned long long integers[6] = {
        0x7f1234560000ULL,  /* ht_table[0] 地址（模拟）*/
        2,                   /* ht_size_exp[0] = 2（size=4）*/
        3,                   /* ht_used[0] = 3 */
        0,                   /* ht_table[1] = NULL */
        -1,                  /* ht_size_exp[1] = -1（未初始化）*/
        0                    /* ht_used[1] = 0 */
    };
    unsigned long long hash = 0;
    for (int j = 0; j < 6; j++) {
        hash += integers[j];
        hash = wang_hash_step(hash);
    }
    printf("模拟 dict fingerprint = 0x%016llx\n", hash);
    printf("任何修改 ht_table/ht_size_exp/ht_used 的操作都会改变此值\n");
    printf("\n");

    printf("========== 【真实验证】缩容触发条件（HASHTABLE_MIN_FILL=10%%）==========\n");
    printf("缩容条件：size > 4 && used*100/size < 10\n");
    struct { unsigned long size; unsigned long used; } cases[] = {
        {4, 0}, {8, 0}, {8, 1}, {16, 1}, {128, 12}, {128, 13}, {1024, 100}, {1024, 103}
    };
    for (int i = 0; i < 8; i++) {
        unsigned long size = cases[i].size, used = cases[i].used;
        int needs_resize = (size > 4 && (used*100/size < 10));
        printf("size=%-6lu used=%-6lu fill=%-5.1f%%  → %s\n",
               size, used, size > 0 ? (double)used*100/size : 0.0,
               needs_resize ? "需要缩容 ✓" : "不需要缩容");
    }

    return 0;
}
