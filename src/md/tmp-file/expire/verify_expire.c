#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

/* 模拟 redisDb 结构，验证 sizeof */
typedef struct {
    void *dict;
    void *expires;
    void *blocking_keys;
    void *ready_keys;
    void *watched_keys;
    int id;
    long long avg_ttl;
    unsigned long expires_cursor;
    void *defrag_later;
    void *slots_to_keys;
} FakeRedisDb;

int main() {
    printf("=== redisDb sizeof 验证 ===\n");
    printf("sizeof(FakeRedisDb) = %zu\n", sizeof(FakeRedisDb));
    printf("  5 pointers (dict/expires/blocking/ready/watched): %zu\n", 5 * sizeof(void*));
    printf("  int id: %zu\n", sizeof(int));
    printf("  long long avg_ttl: %zu\n", sizeof(long long));
    printf("  unsigned long expires_cursor: %zu\n", sizeof(unsigned long));
    printf("  list* defrag_later: %zu\n", sizeof(void*));
    printf("  cluster* slots_to_keys: %zu\n", sizeof(void*));
    printf("\n=== dictEntry value union 验证 ===\n");
    printf("sizeof(int64_t) = %zu (过期时间戳类型)\n", sizeof(int64_t));
    printf("sizeof(uint64_t) = %zu (slaveKeysWithExpire 位图类型)\n", sizeof(uint64_t));
    printf("\n=== 时间相关 ===\n");
    printf("sizeof(long long) = %zu (mstime_t)\n", sizeof(long long));
    return 0;
}
