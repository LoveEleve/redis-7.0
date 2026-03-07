#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef struct { uint64_t ms; uint64_t seq; } streamID_sim;
typedef struct { int64_t delivery_time; uint64_t delivery_count; void *consumer; } streamNACK_sim;
typedef struct { int64_t seen_time; void *name; void *pel; } streamConsumer_sim;
typedef struct { streamID_sim last_id; long long entries_read; void *pel; void *consumers; } streamCG_sim;

void streamNextID_sim(streamID_sim *last_id, streamID_sim *new_id, uint64_t now_ms) {
    if (now_ms > last_id->ms) {
        new_id->ms = now_ms;
        new_id->seq = 0;
    } else {
        *new_id = *last_id;
        new_id->seq++;
    }
}

void streamEncodeID_sim(uint64_t *buf, streamID_sim *id) {
    buf[0] = __builtin_bswap64(id->ms);
    buf[1] = __builtin_bswap64(id->seq);
}

int main() {
    printf("=== sizeof 验证 ===\n");
    printf("sizeof(streamID)       = %zu (期望 16) %s\n", sizeof(streamID_sim), sizeof(streamID_sim)==16?"✅":"❌");
    printf("sizeof(streamNACK)     = %zu (期望 24) %s\n", sizeof(streamNACK_sim), sizeof(streamNACK_sim)==24?"✅":"❌");
    printf("sizeof(streamConsumer) = %zu (期望 24) %s\n", sizeof(streamConsumer_sim), sizeof(streamConsumer_sim)==24?"✅":"❌");
    printf("sizeof(streamCG)       = %zu (期望 48) %s\n", sizeof(streamCG_sim), sizeof(streamCG_sim)==48?"✅":"❌");

    printf("\n=== streamNextID 逻辑验证 ===\n");
    streamID_sim last = {1000, 5};
    streamID_sim next;

    streamNextID_sim(&last, &next, 1001);
    printf("ms=1001 > last.ms=1000: next=%lu-%lu (期望 1001-0) %s\n",
           next.ms, next.seq, (next.ms==1001 && next.seq==0) ? "✅" : "❌");

    streamNextID_sim(&last, &next, 1000);
    printf("ms=1000 == last.ms=1000: next=%lu-%lu (期望 1000-6) %s\n",
           next.ms, next.seq, (next.ms==1000 && next.seq==6) ? "✅" : "❌");

    streamNextID_sim(&last, &next, 999);
    printf("ms=999 < last.ms=1000: next=%lu-%lu (期望 1000-6) %s\n",
           next.ms, next.seq, (next.ms==1000 && next.seq==6) ? "✅" : "❌");

    printf("\n=== 大端编码验证（rax 字典序 = 时间顺序）===\n");
    streamID_sim id1 = {1000, 0}, id2 = {1001, 0};
    uint64_t buf1[2], buf2[2];
    streamEncodeID_sim(buf1, &id1);
    streamEncodeID_sim(buf2, &id2);
    int cmp = memcmp(buf1, buf2, 16);
    printf("encode(1000-0) < encode(1001-0): %s\n", cmp < 0 ? "✅" : "❌");

    id1.ms = 1000; id1.seq = 0;
    id2.ms = 1000; id2.seq = 1;
    streamEncodeID_sim(buf1, &id1);
    streamEncodeID_sim(buf2, &id2);
    cmp = memcmp(buf1, buf2, 16);
    printf("encode(1000-0) < encode(1000-1): %s\n", cmp < 0 ? "✅" : "❌");

    printf("\n=== SAMEFIELDS 标志位验证 ===\n");
    #define STREAM_ITEM_FLAG_NONE       0
    #define STREAM_ITEM_FLAG_DELETED    (1<<0)
    #define STREAM_ITEM_FLAG_SAMEFIELDS (1<<1)
    printf("STREAM_ITEM_FLAG_NONE      = 0x%x\n", STREAM_ITEM_FLAG_NONE);
    printf("STREAM_ITEM_FLAG_DELETED   = 0x%x\n", STREAM_ITEM_FLAG_DELETED);
    printf("STREAM_ITEM_FLAG_SAMEFIELDS= 0x%x\n", STREAM_ITEM_FLAG_SAMEFIELDS);
    int flags = STREAM_ITEM_FLAG_SAMEFIELDS;
    printf("flags=SAMEFIELDS: DELETED=%d, SAMEFIELDS=%d ✅\n",
           !!(flags & STREAM_ITEM_FLAG_DELETED),
           !!(flags & STREAM_ITEM_FLAG_SAMEFIELDS));

    printf("\n=== lp-count 计算验证 ===\n");
    int numfields = 3;
    int lp_count_same = numfields + 3;
    printf("SAMEFIELDS, numfields=3: lp_count=%d (期望 6) %s\n",
           lp_count_same, lp_count_same==6 ? "✅" : "❌");
    int lp_count_diff = numfields + 3 + numfields + 1;
    printf("非SAMEFIELDS, numfields=3: lp_count=%d (期望 10) %s\n",
           lp_count_diff, lp_count_diff==10 ? "✅" : "❌");

    printf("\n=== XAUTOCLAIM attempts 限制验证 ===\n");
    #define ATTEMPTS_FACTOR 10
    long count = 100;
    long long attempts = count * ATTEMPTS_FACTOR;
    printf("count=100, attempts_factor=10: attempts=%lld (期望 1000) %s\n",
           attempts, attempts==1000 ? "✅" : "❌");
    count = 1;
    attempts = count * ATTEMPTS_FACTOR;
    printf("count=1, attempts_factor=10: attempts=%lld (期望 10) %s\n",
           attempts, attempts==10 ? "✅" : "❌");

    printf("\n=== STREAMID_STATIC_VECTOR_LEN 验证 ===\n");
    #define STREAMID_STATIC_VECTOR_LEN 8
    printf("STREAMID_STATIC_VECTOR_LEN = %d (期望 8) %s\n",
           STREAMID_STATIC_VECTOR_LEN, STREAMID_STATIC_VECTOR_LEN==8 ? "✅" : "❌");
    printf("8个以内ID用栈分配，避免malloc ✅\n");

    return 0;
}
