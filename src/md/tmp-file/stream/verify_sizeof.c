#include <stdio.h>
#include <stdint.h>
#include <time.h>

// 模拟 Redis 结构体（与源码一致）
typedef long long mstime_t;
typedef char* sds;

typedef struct { uint64_t ms; uint64_t seq; } streamID;
typedef struct { void *head; uint64_t numele; uint64_t numnodes; } rax;
typedef struct {
    rax *rax_ptr; uint64_t length;
    streamID last_id; streamID first_id;
    streamID max_deleted_entry_id; uint64_t entries_added;
    rax *cgroups;
} stream;
typedef struct { streamID last_id; long long entries_read; rax *pel; rax *consumers; } streamCG;
typedef struct { mstime_t seen_time; sds name; rax *pel; } streamConsumer;
typedef struct { mstime_t delivery_time; uint64_t delivery_count; streamConsumer *consumer; } streamNACK;

int main() {
    printf("=== Stream 数据结构 sizeof 验证 ===\n");
    printf("sizeof(streamID)       = %zu  (期望: 16)\n", sizeof(streamID));
    printf("sizeof(stream)         = %zu  (期望: 80)\n", sizeof(stream));
    printf("sizeof(rax)            = %zu  (期望: 24)\n", sizeof(rax));
    printf("sizeof(streamCG)       = %zu  (期望: 40)\n", sizeof(streamCG));
    printf("sizeof(streamConsumer) = %zu  (期望: 24)\n", sizeof(streamConsumer));
    printf("sizeof(streamNACK)     = %zu  (期望: 24)\n", sizeof(streamNACK));
    return 0;
}
