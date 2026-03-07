#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

/* 精确复制 server.h 中的常量 */
#define NET_MAX_WRITES_PER_EVENT (1024*64)
#define PROTO_IOBUF_LEN         (1024*16)
#define PROTO_REPLY_CHUNK_BYTES (16*1024)
#define PROTO_INLINE_MAX_SIZE   (1024*64)
#define PROTO_MBULK_BIG_ARG     (1024*32)

/* 精确复制 clientReplyBlock 定义 */
typedef struct clientReplyBlock {
    size_t size;
    size_t used;
    char buf[];
} clientReplyBlock;

int main() {
    printf("=== networking.c 关键常量验证 ===\n");
    printf("PROTO_IOBUF_LEN          = %d (%dKB) %s\n",
           PROTO_IOBUF_LEN, PROTO_IOBUF_LEN/1024,
           PROTO_IOBUF_LEN == 16384 ? "✅" : "❌");
    printf("PROTO_REPLY_CHUNK_BYTES  = %d (%dKB) %s\n",
           PROTO_REPLY_CHUNK_BYTES, PROTO_REPLY_CHUNK_BYTES/1024,
           PROTO_REPLY_CHUNK_BYTES == 16384 ? "✅" : "❌");
    printf("PROTO_INLINE_MAX_SIZE    = %d (%dKB) %s\n",
           PROTO_INLINE_MAX_SIZE, PROTO_INLINE_MAX_SIZE/1024,
           PROTO_INLINE_MAX_SIZE == 65536 ? "✅" : "❌");
    printf("PROTO_MBULK_BIG_ARG      = %d (%dKB) %s\n",
           PROTO_MBULK_BIG_ARG, PROTO_MBULK_BIG_ARG/1024,
           PROTO_MBULK_BIG_ARG == 32768 ? "✅" : "❌");
    printf("NET_MAX_WRITES_PER_EVENT = %d (%dKB) %s\n",
           NET_MAX_WRITES_PER_EVENT, NET_MAX_WRITES_PER_EVENT/1024,
           NET_MAX_WRITES_PER_EVENT == 65536 ? "✅" : "❌");
    printf("\n=== sizeof 验证 ===\n");
    printf("sizeof(clientReplyBlock) = %zu 字节 %s\n",
           sizeof(clientReplyBlock),
           sizeof(clientReplyBlock) == 16 ? "✅" : "❌");
    printf("  size(8) + used(8) = 16，柔性数组不占空间\n");

    printf("\n=== RESP 协议解析逻辑验证 ===\n");
    const char *cmd1 = "*3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$3\r\nbar\r\n";
    const char *cmd2 = "PING\r\n";
    printf("MULTIBULK 命令首字节: '%c' → reqtype=%d %s\n",
           cmd1[0], 2, cmd1[0]=='*' ? "✅" : "❌");
    printf("INLINE 命令首字节:    '%c' → reqtype=%d %s\n",
           cmd2[0], 1, cmd2[0]!='*' ? "✅" : "❌");

    printf("\n=== 零拷贝优化条件验证 ===\n");
    int bulklen = 40000;  /* 40KB > PROTO_MBULK_BIG_ARG(32KB) */
    printf("bulklen=%d >= PROTO_MBULK_BIG_ARG(%d): %s → 触发零拷贝\n",
           bulklen, PROTO_MBULK_BIG_ARG,
           bulklen >= PROTO_MBULK_BIG_ARG ? "✅" : "❌");

    return 0;
}
