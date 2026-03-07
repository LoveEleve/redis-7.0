#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* 精确复制 server.h:1487 的结构体 */
typedef struct zskiplistLevel {
    void *forward;          /* zskiplistNode* */
    unsigned long span;
} zskiplistLevel;

typedef struct zskiplistNode_base {
    void *ele;              /* sds */
    double score;
    void *backward;         /* zskiplistNode* */
    /* level[] 柔性数组不计入 sizeof */
} zskiplistNode_base;

/* 精确复制 zslRandomLevel 逻辑（server.h:576-577）*/
#define ZSKIPLIST_MAXLEVEL 32
#define ZSKIPLIST_P 0.25

int zslRandomLevel_sim(void) {
    static const int threshold = (int)(ZSKIPLIST_P * RAND_MAX);
    int level = 1;
    while (random() < threshold)
        level += 1;
    return (level < ZSKIPLIST_MAXLEVEL) ? level : ZSKIPLIST_MAXLEVEL;
}

/* 验证 ZADD 标志互斥规则 */
#define ZADD_IN_INCR (1<<0)
#define ZADD_IN_NX   (1<<1)
#define ZADD_IN_XX   (1<<2)
#define ZADD_IN_GT   (1<<3)
#define ZADD_IN_LT   (1<<4)

int checkZaddFlags(int flags) {
    int nx = (flags & ZADD_IN_NX) != 0;
    int xx = (flags & ZADD_IN_XX) != 0;
    int gt = (flags & ZADD_IN_GT) != 0;
    int lt = (flags & ZADD_IN_LT) != 0;
    if (nx && xx) return -1;
    if ((gt && nx) || (lt && nx) || (gt && lt)) return -1;
    return 0;
}

int main() {
    printf("=== zskiplistNode 内存布局验证 ===\n");
    printf("sizeof(zskiplistNode_base) = %zu (期望24) %s\n",
           sizeof(zskiplistNode_base),
           sizeof(zskiplistNode_base) == 24 ? "✅" : "❌");
    printf("sizeof(zskiplistLevel) = %zu (期望16) %s\n",
           sizeof(zskiplistLevel),
           sizeof(zskiplistLevel) == 16 ? "✅" : "❌");
    printf("level=1节点总大小 = %zu (期望40) %s\n",
           sizeof(zskiplistNode_base) + 1*sizeof(zskiplistLevel),
           sizeof(zskiplistNode_base) + 1*sizeof(zskiplistLevel) == 40 ? "✅" : "❌");
    printf("level=4节点总大小 = %zu (期望88) %s\n",
           sizeof(zskiplistNode_base) + 4*sizeof(zskiplistLevel),
           sizeof(zskiplistNode_base) + 4*sizeof(zskiplistLevel) == 88 ? "✅" : "❌");

    printf("\n=== zslRandomLevel 概率分布验证（100万次）===\n");
    int counts[ZSKIPLIST_MAXLEVEL+1] = {0};
    int total = 1000000;
    srandom(42);
    for (int i = 0; i < total; i++) {
        int level = zslRandomLevel_sim();
        counts[level]++;
    }
    double expected_p = 1.0;
    double sum_level = 0;
    for (int i = 1; i <= 6; i++) {
        double actual = (double)counts[i] / total * 100;
        double expected = expected_p * (1 - ZSKIPLIST_P) * 100;
        printf("level=%d: %6d次 (%.2f%%) 期望%.2f%% %s\n",
               i, counts[i], actual, expected,
               (actual > expected - 1.0 && actual < expected + 1.0) ? "✅" : "⚠️");
        sum_level += i * (double)counts[i] / total;
        expected_p *= ZSKIPLIST_P;
    }
    printf("期望层数 = %.4f (理论值=%.4f) %s\n",
           sum_level, 1.0/(1-ZSKIPLIST_P),
           (sum_level > 1.30 && sum_level < 1.36) ? "✅" : "❌");

    printf("\n=== ZADD 标志互斥规则验证 ===\n");
    struct { int flags; const char *desc; int expect; } cases[] = {
        {ZADD_IN_NX | ZADD_IN_XX, "NX+XX", -1},
        {ZADD_IN_GT | ZADD_IN_NX, "GT+NX", -1},
        {ZADD_IN_LT | ZADD_IN_NX, "LT+NX", -1},
        {ZADD_IN_GT | ZADD_IN_LT, "GT+LT", -1},
        {ZADD_IN_XX | ZADD_IN_GT, "XX+GT", 0},
        {ZADD_IN_XX | ZADD_IN_LT, "XX+LT", 0},
        {ZADD_IN_NX,              "NX only", 0},
    };
    for (int i = 0; i < 7; i++) {
        int result = checkZaddFlags(cases[i].flags);
        printf("%s: %s %s\n", cases[i].desc,
               result == -1 ? "互斥(拒绝)" : "兼容(允许)",
               result == cases[i].expect ? "✅" : "❌");
    }

    printf("\n=== span 计算逻辑验证 ===\n");
    /* 验证 span 计算公式：
     * 新节点 span[i] = update[i].span[i] - (rank[0] - rank[i])
     * update[i] 新 span = (rank[0] - rank[i]) + 1
     */
    unsigned long rank0 = 3;  /* update[0] 到 header 的距离 */
    unsigned long rank1 = 1;  /* update[1] 到 header 的距离 */
    unsigned long old_span1 = 4; /* update[1] 原来的 span */
    
    unsigned long new_node_span1 = old_span1 - (rank0 - rank1);
    unsigned long update1_new_span = (rank0 - rank1) + 1;
    
    printf("rank[0]=%lu, rank[1]=%lu, old_span[1]=%lu\n", rank0, rank1, old_span1);
    printf("新节点 span[1] = %lu - (%lu - %lu) = %lu\n",
           old_span1, rank0, rank1, new_node_span1);
    printf("update[1] 新 span = (%lu - %lu) + 1 = %lu\n",
           rank0, rank1, update1_new_span);
    printf("验证：new_node_span + update_new_span = %lu + %lu = %lu (期望=%lu) %s\n",
           new_node_span1, update1_new_span,
           new_node_span1 + update1_new_span,
           old_span1 + 1,  /* 插入一个节点后总 span 增加1 */
           new_node_span1 + update1_new_span == old_span1 + 1 ? "✅" : "❌");

    return 0;
}
