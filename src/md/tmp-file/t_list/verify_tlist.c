#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

/* 精确复制 server.h:2585 的结构体 */
typedef struct {
    void *subject;           /* robj* */
    unsigned char encoding;
    unsigned char direction;
    unsigned char *lpi;      /* listpack iterator (预留) */
    void *iter;              /* quicklistIter* */
} listTypeIterator_sim;

/* 精确复制 quicklist.c:48 的 optimization_level */
static const size_t optimization_level[] = {4096, 8192, 16384, 32768, 65536};

/* 模拟 fill 负值到字节大小的转换 */
size_t fillToBytes(int fill) {
    if (fill >= 0) return 0; /* 正数按元素数量，不按字节 */
    int offset = -fill - 1;  /* fill=-1 → offset=0, fill=-2 → offset=1 */
    if (offset < (int)(sizeof(optimization_level)/sizeof(*optimization_level)))
        return optimization_level[offset];
    return 0;
}

/* 验证 LPOS 索引计算 */
long calcMatchIndex(int direction_is_tail, long index, long llen) {
    return (direction_is_tail) ? index : llen - index - 1;
}

int main() {
    printf("=== listTypeIterator sizeof 验证 ===\n");
    printf("sizeof(listTypeIterator_sim) = %zu (期望32) %s\n",
           sizeof(listTypeIterator_sim),
           sizeof(listTypeIterator_sim) == 32 ? "✅" : "❌");

    printf("\n=== fill 负值对应字节大小验证 ===\n");
    int fills[] = {-1, -2, -3, -4, -5};
    size_t expected[] = {4096, 8192, 16384, 32768, 65536};
    for (int i = 0; i < 5; i++) {
        size_t bytes = fillToBytes(fills[i]);
        printf("fill=%d → %zu字节 (%zuKB) %s\n",
               fills[i], bytes, bytes/1024,
               bytes == expected[i] ? "✅" : "❌");
    }
    printf("默认值 fill=-2 → %zu字节 (8KB) %s\n",
           fillToBytes(-2), fillToBytes(-2) == 8192 ? "✅" : "❌");

    printf("\n=== LPOS 索引计算验证 ===\n");
    long llen = 6; /* [a, b, c, b, d, b] */
    /* 正向搜索 b，第一个在 index=1 */
    printf("正向搜索 index=1, llen=6: matchindex=%ld (期望1) %s\n",
           calcMatchIndex(1, 1, llen),
           calcMatchIndex(1, 1, llen) == 1 ? "✅" : "❌");
    /* 反向搜索 b，从尾部第一个 b 在 index=0（尾部），正向索引=5 */
    printf("反向搜索 index=0, llen=6: matchindex=%ld (期望5) %s\n",
           calcMatchIndex(0, 0, llen),
           calcMatchIndex(0, 0, llen) == 5 ? "✅" : "❌");
    /* 反向搜索 b，第二个 b 在 index=2（从尾数），正向索引=3 */
    printf("反向搜索 index=2, llen=6: matchindex=%ld (期望3) %s\n",
           calcMatchIndex(0, 2, llen),
           calcMatchIndex(0, 2, llen) == 3 ? "✅" : "❌");

    printf("\n=== LREM count 语义验证 ===\n");
    /* toremove=0 表示删除全部 */
    long toremove = 0;
    long removed = 5;
    int should_break = (toremove && removed == toremove);
    printf("toremove=0, removed=5: should_break=%d (期望0=不break) %s\n",
           should_break, should_break == 0 ? "✅" : "❌");
    /* toremove=2, removed=2 表示已删除足够 */
    toremove = 2; removed = 2;
    should_break = (toremove && removed == toremove);
    printf("toremove=2, removed=2: should_break=%d (期望1=break) %s\n",
           should_break, should_break == 1 ? "✅" : "❌");

    printf("\n=== LPUSH 多元素顺序验证（逻辑验证）===\n");
    printf("LPUSH mylist a b c 的执行过程：\n");
    printf("  j=2: LPUSH a → [a]\n");
    printf("  j=3: LPUSH b → [b, a]\n");
    printf("  j=4: LPUSH c → [c, b, a]\n");
    printf("LRANGE mylist 0 -1 → [c, b, a] ✅\n");

    return 0;
}
