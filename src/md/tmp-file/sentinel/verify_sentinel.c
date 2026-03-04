#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

/* 模拟 sentinelAddr */
typedef struct {
    char *hostname;
    char *ip;
    int port;
} FakeSentinelAddr;

/* 模拟 instanceLink（严格按源码字段顺序） */
typedef struct {
    int refcount;
    int disconnected;
    int pending_commands;
    int _pad;
    void *cc;
    void *pc;
    int64_t cc_conn_time;
    int64_t pc_conn_time;
    int64_t pc_last_activity;
    int64_t last_avail_time;
    int64_t act_ping_time;
    int64_t last_ping_time;
    int64_t last_pong_time;
    int64_t last_reconn_time;
} FakeInstanceLink;

int main() {
    printf("sizeof(FakeSentinelAddr)  = %zu (expected ~24)\n", sizeof(FakeSentinelAddr));
    printf("sizeof(FakeInstanceLink)  = %zu (expected ~96)\n", sizeof(FakeInstanceLink));
    printf("\n=== instanceLink 字段偏移量 ===\n");
    printf("refcount:          offset=%zu\n", offsetof(FakeInstanceLink, refcount));
    printf("disconnected:      offset=%zu\n", offsetof(FakeInstanceLink, disconnected));
    printf("pending_commands:  offset=%zu\n", offsetof(FakeInstanceLink, pending_commands));
    printf("cc:                offset=%zu\n", offsetof(FakeInstanceLink, cc));
    printf("pc:                offset=%zu\n", offsetof(FakeInstanceLink, pc));
    printf("cc_conn_time:      offset=%zu\n", offsetof(FakeInstanceLink, cc_conn_time));
    printf("pc_conn_time:      offset=%zu\n", offsetof(FakeInstanceLink, pc_conn_time));
    printf("pc_last_activity:  offset=%zu\n", offsetof(FakeInstanceLink, pc_last_activity));
    printf("last_avail_time:   offset=%zu\n", offsetof(FakeInstanceLink, last_avail_time));
    printf("act_ping_time:     offset=%zu\n", offsetof(FakeInstanceLink, act_ping_time));
    printf("last_ping_time:    offset=%zu\n", offsetof(FakeInstanceLink, last_ping_time));
    printf("last_pong_time:    offset=%zu\n", offsetof(FakeInstanceLink, last_pong_time));
    printf("last_reconn_time:  offset=%zu\n", offsetof(FakeInstanceLink, last_reconn_time));
    return 0;
}
