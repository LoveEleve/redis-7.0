#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

#define CLUSTER_SLOTS 16384
#define CLUSTER_NAMELEN 40
#define NET_IP_STR_LEN 46

typedef struct {
    int64_t ctime;
    void *conn;
    void *sndbuf;
    char *rcvbuf;
    size_t rcvbuf_len;
    size_t rcvbuf_alloc;
    void *node;
    int inbound;
} FakeClusterLink;

typedef struct {
    char sig[4];
    uint32_t totlen;
    uint16_t ver;
    uint16_t port;
    uint16_t type;
    uint16_t count;
    uint64_t currentEpoch;
    uint64_t configEpoch;
    uint64_t offset;
    char sender[CLUSTER_NAMELEN];
    unsigned char myslots[CLUSTER_SLOTS/8];
    char slaveof[CLUSTER_NAMELEN];
    char myip[NET_IP_STR_LEN];
    uint16_t extensions;
    char notused1[30];
    uint16_t pport;
    uint16_t cport;
    uint16_t flags;
    unsigned char state;
    unsigned char mflags[3];
} FakeClusterMsgHeader;

int main() {
    printf("sizeof(FakeClusterLink)      = %zu\n", sizeof(FakeClusterLink));
    printf("sizeof(FakeClusterMsgHeader) = %zu\n", sizeof(FakeClusterMsgHeader));
    printf("\n=== clusterMsg 字段偏移量 ===\n");
    printf("sig:          offset=%zu (expected=0)\n", offsetof(FakeClusterMsgHeader, sig));
    printf("totlen:       offset=%zu (expected=4)\n", offsetof(FakeClusterMsgHeader, totlen));
    printf("ver:          offset=%zu (expected=8)\n", offsetof(FakeClusterMsgHeader, ver));
    printf("currentEpoch: offset=%zu (expected=16)\n", offsetof(FakeClusterMsgHeader, currentEpoch));
    printf("sender:       offset=%zu (expected=40)\n", offsetof(FakeClusterMsgHeader, sender));
    printf("myslots:      offset=%zu (expected=80)\n", offsetof(FakeClusterMsgHeader, myslots));
    printf("slaveof:      offset=%zu (expected=2128)\n", offsetof(FakeClusterMsgHeader, slaveof));
    printf("myip:         offset=%zu (expected=2168)\n", offsetof(FakeClusterMsgHeader, myip));
    printf("extensions:   offset=%zu (expected=2214)\n", offsetof(FakeClusterMsgHeader, extensions));
    printf("pport:        offset=%zu (expected=2246)\n", offsetof(FakeClusterMsgHeader, pport));
    printf("cport:        offset=%zu (expected=2248)\n", offsetof(FakeClusterMsgHeader, cport));
    printf("mflags:       offset=%zu (expected=2253)\n", offsetof(FakeClusterMsgHeader, mflags));
    printf("\n=== 内存大小 ===\n");
    printf("CLUSTER_SLOTS/8 = %d bytes (slots bitmap per node)\n", CLUSTER_SLOTS/8);
    printf("CLUSTER_SLOTS * sizeof(void*) = %zu bytes (clusterState.slots array)\n",
           (size_t)CLUSTER_SLOTS * sizeof(void*));
    return 0;
}
