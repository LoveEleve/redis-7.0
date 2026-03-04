#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

/* 模拟 pubsubtype */
typedef struct {
    int shard;
    void *clientPubSubChannels;
    int (*subscriptionCount)(void*);
    void **serverPubSubChannels;
    void **subscribeMsg;
    void **unsubscribeMsg;
    void **messageBulk;
} pubsubtype_sim;

int main() {
    printf("=== Pub/Sub 数据结构 sizeof 验证 ===\n");
    printf("sizeof(pubsubtype) = %zu\n", sizeof(pubsubtype_sim));
    printf("\n=== 字段偏移量 ===\n");
    printf("pubsubtype.shard                  offset = %zu\n", offsetof(pubsubtype_sim, shard));
    printf("pubsubtype.clientPubSubChannels   offset = %zu\n", offsetof(pubsubtype_sim, clientPubSubChannels));
    printf("pubsubtype.subscriptionCount      offset = %zu\n", offsetof(pubsubtype_sim, subscriptionCount));
    printf("pubsubtype.serverPubSubChannels   offset = %zu\n", offsetof(pubsubtype_sim, serverPubSubChannels));
    printf("pubsubtype.subscribeMsg           offset = %zu\n", offsetof(pubsubtype_sim, subscribeMsg));
    printf("pubsubtype.unsubscribeMsg         offset = %zu\n", offsetof(pubsubtype_sim, unsubscribeMsg));
    printf("pubsubtype.messageBulk            offset = %zu\n", offsetof(pubsubtype_sim, messageBulk));
    return 0;
}
