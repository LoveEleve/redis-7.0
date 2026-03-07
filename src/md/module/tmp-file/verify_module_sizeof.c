#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 模拟 RedisModule 结构体（基于 server.h:881）
typedef struct {
    void *handle;           // 8
    char *name;             // 8
    int ver;                // 4
    int apiver;             // 4
    void *types;            // 8
    void *usedby;           // 8
    void *using;            // 8
    void *filters;          // 8
    void *module_configs;   // 8
    int configs_initialized; // 4
    int in_call;            // 4
    int in_hook;            // 4
    int options;            // 4
    int blocked_clients;    // 4
    int pad;                // 4 (对齐)
    void *info_cb;          // 8
    void *defrag_cb;        // 8
    void *defrag_cb_2;      // 8
    void *defrag_start_cb;  // 8
    void *defrag_end_cb;    // 8
    void *loadmod;          // 8
    int num_commands_with_acl_categories; // 4
    int onload;             // 4
    size_t num_acl_categories_added; // 8
} SimRedisModule;

// 模拟 moduleValue（server.h:869）
typedef struct {
    void *type;   // 8
    void *value;  // 8
} SimModuleValue;

// 模拟 RedisModuleCtx（module.c:142）
typedef struct {
    void *getapifuncptr;    // 8 ★第一字段
    void *module;           // 8
    void *client;           // 8
    void *blocked_client;   // 8
    void *amqueue;          // 8
    int amqueue_len;        // 4
    int amqueue_used;       // 4
    int flags;              // 4
    int pad;                // 4
    void **postponed_arrays; // 8
    int postponed_arrays_count; // 4
    int pad2;               // 4
    void *blocked_privdata; // 8
    void *blocked_ready_key; // 8
    void *keys_result;      // 8
    void *pa_head;          // 8
    long long next_yield_time; // 8
    void *user;             // 8
} SimRedisModuleCtx;

int main() {
    printf("=== Module 系统数据结构 sizeof 验证 ===\n");
    printf("sizeof(SimRedisModule)    = %zu 字节\n", sizeof(SimRedisModule));
    printf("sizeof(SimModuleValue)    = %zu 字节\n", sizeof(SimModuleValue));
    printf("sizeof(SimRedisModuleCtx) = %zu 字节\n", sizeof(SimRedisModuleCtx));
    printf("sizeof(void*)             = %zu 字节\n", sizeof(void*));
    printf("\n=== 字段偏移量验证 ===\n");
    printf("offsetof(SimRedisModuleCtx, getapifuncptr) = %zu (必须为0)\n",
           __builtin_offsetof(SimRedisModuleCtx, getapifuncptr));
    printf("offsetof(SimRedisModuleCtx, module)        = %zu\n",
           __builtin_offsetof(SimRedisModuleCtx, module));
    printf("offsetof(SimRedisModuleCtx, client)        = %zu\n",
           __builtin_offsetof(SimRedisModuleCtx, client));
    return 0;
}
