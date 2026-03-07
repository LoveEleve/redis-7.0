#include <stdio.h>
#include <stdint.h>

/* 精确复制 quicklist.h 中的 quicklistNode 定义 */
typedef struct quicklistNode {
    struct quicklistNode *prev;      /* 8字节 */
    struct quicklistNode *next;      /* 8字节 */
    unsigned char *entry;            /* 8字节 */
    size_t sz;                       /* 8字节 */
    unsigned int count : 16;         /* 位域 */
    unsigned int encoding : 2;
    unsigned int container : 2;
    unsigned int recompress : 1;
    unsigned int attempted_compress : 1;
    unsigned int dont_compress : 1;
    unsigned int extra : 9;
} quicklistNode;

/* 注释说 32 字节，但实际是多少？ */
int main() {
    printf("sizeof(quicklistNode) = %zu\n", sizeof(quicklistNode));
    printf("  prev(8) + next(8) + entry(8) + sz(8) = 32\n");
    printf("  位域部分: count:16 + encoding:2 + container:2 + recompress:1 + attempted_compress:1 + dont_compress:1 + extra:9 = 32bit = 4字节\n");
    printf("  32 + 4 = 36，对齐到 8 字节边界 = 40\n");
    printf("\n注意：quicklist.h 注释说 32 字节，但实际是 40 字节！\n");
    printf("原因：注释可能是旧版本遗留（旧版本没有 dont_compress 字段）\n");
    
    /* 验证旧版本（没有 dont_compress 字段）的大小 */
    struct old_node {
        struct old_node *prev;
        struct old_node *next;
        unsigned char *entry;
        size_t sz;
        unsigned int count : 16;
        unsigned int encoding : 2;
        unsigned int container : 2;
        unsigned int recompress : 1;
        unsigned int attempted_compress : 1;
        unsigned int extra : 10;  /* 旧版本 extra=10，没有 dont_compress */
    };
    printf("\n旧版本（无 dont_compress）sizeof = %zu\n", sizeof(struct old_node));
    
    return 0;
}
