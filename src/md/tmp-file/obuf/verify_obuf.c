#include <stdio.h>
#include <stdint.h>
#include <time.h>

typedef struct clientReplyBlock {
    size_t size, used;
    char buf[];
} clientReplyBlock;

typedef struct replBufBlock {
    int refcount;
    long long id;
    long long repl_offset;
    size_t size, used;
    char buf[];
} replBufBlock;

typedef struct clientBufferLimitsConfig {
    unsigned long long hard_limit_bytes;
    unsigned long long soft_limit_bytes;
    time_t soft_limit_seconds;
} clientBufferLimitsConfig;

int main() {
    printf("=== sizeof 验证 ===\n");
    printf("sizeof(clientReplyBlock)         = %zu (预期 16)\n", sizeof(clientReplyBlock));
    printf("sizeof(replBufBlock)             = %zu (预期 40)\n", sizeof(replBufBlock));
    printf("sizeof(clientBufferLimitsConfig) = %zu (预期 24)\n", sizeof(clientBufferLimitsConfig));
    printf("\n=== 字段偏移验证 ===\n");
    printf("offsetof(replBufBlock, refcount)   = %zu\n", __builtin_offsetof(replBufBlock, refcount));
    printf("offsetof(replBufBlock, id)         = %zu\n", __builtin_offsetof(replBufBlock, id));
    printf("offsetof(replBufBlock, repl_offset)= %zu\n", __builtin_offsetof(replBufBlock, repl_offset));
    printf("offsetof(replBufBlock, size)       = %zu\n", __builtin_offsetof(replBufBlock, size));
    printf("offsetof(replBufBlock, used)       = %zu\n", __builtin_offsetof(replBufBlock, used));
    printf("offsetof(replBufBlock, buf)        = %zu\n", __builtin_offsetof(replBufBlock, buf));
    printf("\n=== 默认限制值验证 ===\n");
    unsigned long long slave_hard  = 1024ULL*1024*256;
    unsigned long long slave_soft  = 1024ULL*1024*64;
    unsigned long long pubsub_hard = 1024ULL*1024*32;
    unsigned long long pubsub_soft = 1024ULL*1024*8;
    printf("slave  hard_limit = %llu bytes = %llu MB (预期 256MB)\n", slave_hard,  slave_hard/1024/1024);
    printf("slave  soft_limit = %llu bytes = %llu MB (预期 64MB)\n",  slave_soft,  slave_soft/1024/1024);
    printf("pubsub hard_limit = %llu bytes = %llu MB (预期 32MB)\n",  pubsub_hard, pubsub_hard/1024/1024);
    printf("pubsub soft_limit = %llu bytes = %llu MB (预期 8MB)\n",   pubsub_soft, pubsub_soft/1024/1024);
    printf("normal hard_limit = 0 (unlimited)\n");
    printf("\n=== PROTO_REPLY_CHUNK_BYTES 验证 ===\n");
    printf("PROTO_REPLY_CHUNK_BYTES = 16384 (16KB)\n");
    printf("每个 clientReplyBlock 实际分配 = 16 + 16384 = %d bytes\n", 16 + 16384);
    return 0;
}
