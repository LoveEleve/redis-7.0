#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* 直接复制 quicklist.h 中的结构体定义，用于验证 sizeof */

#if UINTPTR_MAX == 0xffffffffffffffff
#   define QL_FILL_BITS 16
#   define QL_COMP_BITS 16
#   define QL_BM_BITS 4
#endif

typedef struct quicklistNode {
    struct quicklistNode *prev;
    struct quicklistNode *next;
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

typedef struct quicklistLZF {
    size_t sz;
    char compressed[];
} quicklistLZF;

typedef struct quicklistBookmark {
    quicklistNode *node;
    char *name;
} quicklistBookmark;

typedef struct quicklist {
    quicklistNode *head;
    quicklistNode *tail;
    unsigned long count;
    unsigned long len;
    signed int fill : QL_FILL_BITS;
    unsigned int compress : QL_COMP_BITS;
    unsigned int bookmark_count: QL_BM_BITS;
    quicklistBookmark bookmarks[];
} quicklist;

typedef struct quicklistIter {
    quicklist *quicklist;
    quicklistNode *current;
    unsigned char *zi;
    long offset;
    int direction;
} quicklistIter;

typedef struct quicklistEntry {
    const quicklist *quicklist;
    quicklistNode *node;
    unsigned char *zi;
    unsigned char *value;
    long long longval;
    size_t sz;
    int offset;
} quicklistEntry;

int main() {
    printf("=== quicklist 结构体 sizeof 验证 ===\n");
    printf("sizeof(quicklistNode)  = %zu\n", sizeof(quicklistNode));
    printf("sizeof(quicklistLZF)   = %zu\n", sizeof(quicklistLZF));
    printf("sizeof(quicklist)      = %zu\n", sizeof(quicklist));
    printf("sizeof(quicklistIter)  = %zu\n", sizeof(quicklistIter));
    printf("sizeof(quicklistEntry) = %zu\n", sizeof(quicklistEntry));
    printf("sizeof(quicklistBookmark) = %zu\n", sizeof(quicklistBookmark));

    printf("\n=== 字段偏移验证 ===\n");
    printf("offsetof(quicklistNode, prev)     = %zu\n", __builtin_offsetof(quicklistNode, prev));
    printf("offsetof(quicklistNode, next)     = %zu\n", __builtin_offsetof(quicklistNode, next));
    printf("offsetof(quicklistNode, entry)    = %zu\n", __builtin_offsetof(quicklistNode, entry));
    printf("offsetof(quicklistNode, sz)       = %zu\n", __builtin_offsetof(quicklistNode, sz));
    /* count 是位域，不支持 offsetof */

    printf("\n=== quicklist 字段偏移 ===\n");
    printf("offsetof(quicklist, head)         = %zu\n", __builtin_offsetof(quicklist, head));
    printf("offsetof(quicklist, tail)         = %zu\n", __builtin_offsetof(quicklist, tail));
    printf("offsetof(quicklist, count)        = %zu\n", __builtin_offsetof(quicklist, count));
    printf("offsetof(quicklist, len)          = %zu\n", __builtin_offsetof(quicklist, len));
    /* fill 是位域，不支持 offsetof */

    printf("\n=== optimization_level 验证 ===\n");
    static const size_t optimization_level[] = {4096, 8192, 16384, 32768, 65536};
    for (int i = 0; i < 5; i++) {
        printf("fill=-%d → optimization_level[%d] = %zu 字节\n", i+1, i, optimization_level[i]);
    }

    return 0;
}
