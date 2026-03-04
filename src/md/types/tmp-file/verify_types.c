#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

/* 模拟 Redis 关键结构体 */

/* robj */
#define LRU_BITS 24
typedef struct redisObject {
    unsigned type:4;
    unsigned encoding:4;
    unsigned lru:LRU_BITS;
    int refcount;
    void *ptr;
} robj;

/* zskiplistNode */
typedef struct zskiplistLevel {
    void *forward;
    unsigned long span;
} zskiplistLevel;

typedef struct zskiplistNode {
    void *ele;          /* sds */
    double score;
    struct zskiplistNode *backward;
    zskiplistLevel level[1]; /* 柔性数组，这里用1层模拟 */
} zskiplistNode;

/* zskiplist */
typedef struct zskiplist {
    struct zskiplistNode *header, *tail;
    unsigned long length;
    int level;
} zskiplist;

/* zset */
typedef struct zset {
    void *dict;
    zskiplist *zsl;
} zset;

/* sdshdr8 */
struct __attribute__ ((__packed__)) sdshdr8 {
    uint8_t len;
    uint8_t alloc;
    unsigned char flags;
    char buf[];
};

/* quicklist (简化) */
typedef struct quicklist {
    void *head;
    void *tail;
    unsigned long count;
    unsigned long len;
    signed int fill : 16;
    unsigned int compress : 16;
    unsigned int bookmark_count: 4;
    /* bookmarks[] 柔性数组 */
} quicklist;

/* quicklistNode (简化) */
typedef struct quicklistNode {
    struct quicklistNode *prev, *next;
    unsigned char *entry;
    size_t sz;
    unsigned int count : 16;
    unsigned int encoding : 2;
    unsigned int container : 2;
    unsigned int recompress : 1;
    unsigned int attempted_compress : 1;
    unsigned int dont_compress : 1;
    unsigned int extra : 9;
} quicklistNode;

/* intset */
typedef struct intset {
    uint32_t encoding;
    uint32_t length;
    int8_t contents[];
} intset;

int main(void) {
    printf("=== Redis 六大数据类型关键结构体大小验证 ===\n\n");

    /* 1. robj */
    printf("【robj】\n");
    printf("  sizeof(robj)           = %zu bytes\n", sizeof(robj));
    printf("  offsetof(type+enc+lru) = 0 (位域共4字节)\n");
    printf("  offsetof(refcount)     = %zu\n", __builtin_offsetof(robj, refcount));
    printf("  offsetof(ptr)          = %zu\n", __builtin_offsetof(robj, ptr));
    printf("  → type:4 + encoding:4 + lru:24 = 32 bits = 4 bytes\n");
    printf("  → refcount = 4 bytes\n");
    printf("  → ptr = 8 bytes\n");
    printf("  → 总计 = 16 bytes ✓\n\n");

    /* 2. zskiplist */
    printf("【zskiplist】\n");
    printf("  sizeof(zskiplist)      = %zu bytes\n", sizeof(zskiplist));
    printf("  offsetof(header)       = %zu\n", __builtin_offsetof(zskiplist, header));
    printf("  offsetof(tail)         = %zu\n", __builtin_offsetof(zskiplist, tail));
    printf("  offsetof(length)       = %zu\n", __builtin_offsetof(zskiplist, length));
    printf("  offsetof(level)        = %zu\n", __builtin_offsetof(zskiplist, level));
    printf("\n");

    /* 3. zset */
    printf("【zset】\n");
    printf("  sizeof(zset)           = %zu bytes\n", sizeof(zset));
    printf("\n");

    /* 4. zskiplistNode (1层) */
    printf("【zskiplistNode (1层)】\n");
    printf("  sizeof(zskiplistNode)  = %zu bytes\n", sizeof(zskiplistNode));
    printf("  sizeof(zskiplistLevel) = %zu bytes\n", sizeof(zskiplistLevel));
    printf("  → ele(8) + score(8) + backward(8) + level[1](16) = %zu bytes\n",
           8+8+8+16);
    printf("\n");

    /* 5. sdshdr8 */
    printf("【sdshdr8 (header only)】\n");
    printf("  sizeof(sdshdr8)        = %zu bytes\n", sizeof(struct sdshdr8));
    printf("\n");

    /* 6. EMBSTR 边界验证 */
    printf("【EMBSTR 44字节边界】\n");
    size_t embstr_limit = 44;
    size_t total = sizeof(robj) + sizeof(struct sdshdr8) + embstr_limit + 1;
    printf("  OBJ_ENCODING_EMBSTR_SIZE_LIMIT = %zu\n", embstr_limit);
    printf("  sizeof(robj)=%zu + sizeof(sdshdr8)=%zu + 44 + 1(\\0) = %zu bytes\n",
           sizeof(robj), sizeof(struct sdshdr8), total);
    printf("  → jemalloc 64字节 arena: %s\n", total == 64 ? "✅ 恰好64字节" : "❌ 不是64字节");
    printf("\n");

    /* 7. quicklist */
    printf("【quicklist】\n");
    printf("  sizeof(quicklist)      = %zu bytes\n", sizeof(quicklist));
    printf("\n");

    /* 8. quicklistNode */
    printf("【quicklistNode】\n");
    printf("  sizeof(quicklistNode)  = %zu bytes\n", sizeof(quicklistNode));
    printf("\n");

    /* 9. intset */
    printf("【intset (header only)】\n");
    printf("  sizeof(intset)         = %zu bytes\n", sizeof(intset));
    printf("  → encoding(4) + length(4) = 8 bytes\n");
    printf("\n");

    /* 10. zslRandomLevel 概率分布模拟 */
    printf("【zslRandomLevel 概率分布（模拟100万次）】\n");
    #define ZSKIPLIST_MAXLEVEL 32
    #define ZSKIPLIST_P 0.25
    long long level_count[ZSKIPLIST_MAXLEVEL+1] = {0};
    int total_sim = 1000000;
    srand(42);
    for (int i = 0; i < total_sim; i++) {
        int level = 1;
        while ((double)rand()/RAND_MAX < ZSKIPLIST_P && level < ZSKIPLIST_MAXLEVEL)
            level++;
        level_count[level]++;
    }
    double avg_level = 0;
    for (int i = 1; i <= 5; i++) {
        printf("  level=%d: %lld 次 (%.2f%%)\n", i, level_count[i],
               100.0*level_count[i]/total_sim);
        avg_level += i * (double)level_count[i]/total_sim;
    }
    printf("  level>5: %lld 次\n",
           total_sim - level_count[1] - level_count[2] - level_count[3] - level_count[4] - level_count[5]);
    printf("  平均层数 ≈ %.4f（理论值 1/(1-0.25) = 1.3333）\n", avg_level);
    printf("\n");

    /* 11. listpack 最小大小 */
    printf("【listpack 最小大小（空 listpack）】\n");
    printf("  LP_HDR_SIZE(6) + LP_EOF(1) = 7 bytes\n");
    printf("  → total-bytes(4) + num-elements(2) + 0xFF(1) = 7 bytes\n");

    return 0;
}
