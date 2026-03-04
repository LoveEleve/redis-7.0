#include <stdio.h>
#include <stddef.h>
#include "/data/workspace/redis-7.0/src/server.h"

int main() {
    printf("=== sizeof 验证 ===\n");
    printf("sizeof(client)       = %zu bytes\n", sizeof(client));
    printf("sizeof(redisCommand) = %zu bytes\n", sizeof(struct redisCommand));
    printf("sizeof(redisDb)      = %zu bytes\n", sizeof(redisDb));
    printf("sizeof(robj)         = %zu bytes\n", sizeof(robj));
    printf("\n=== client 关键字段 offset ===\n");
    printf("offsetof(client, id)           = %zu\n", offsetof(client, id));
    printf("offsetof(client, flags)        = %zu\n", offsetof(client, flags));
    printf("offsetof(client, querybuf)     = %zu\n", offsetof(client, querybuf));
    printf("offsetof(client, qb_pos)       = %zu\n", offsetof(client, qb_pos));
    printf("offsetof(client, argc)         = %zu\n", offsetof(client, argc));
    printf("offsetof(client, argv)         = %zu\n", offsetof(client, argv));
    printf("offsetof(client, cmd)          = %zu\n", offsetof(client, cmd));
    printf("offsetof(client, reqtype)      = %zu\n", offsetof(client, reqtype));
    printf("offsetof(client, multibulklen) = %zu\n", offsetof(client, multibulklen));
    printf("offsetof(client, bulklen)      = %zu\n", offsetof(client, bulklen));
    printf("offsetof(client, bufpos)       = %zu\n", offsetof(client, bufpos));
    printf("offsetof(client, buf)          = %zu\n", offsetof(client, buf));
    printf("offsetof(client, reply)        = %zu\n", offsetof(client, reply));
    printf("\n=== redisCommand 关键字段 offset ===\n");
    printf("offsetof(redisCommand, declared_name) = %zu\n", offsetof(struct redisCommand, declared_name));
    printf("offsetof(redisCommand, proc)          = %zu\n", offsetof(struct redisCommand, proc));
    printf("offsetof(redisCommand, arity)         = %zu\n", offsetof(struct redisCommand, arity));
    printf("offsetof(redisCommand, flags)         = %zu\n", offsetof(struct redisCommand, flags));
    printf("offsetof(redisCommand, calls)         = %zu\n", offsetof(struct redisCommand, calls));
    printf("offsetof(redisCommand, microseconds)  = %zu\n", offsetof(struct redisCommand, microseconds));
    return 0;
}
