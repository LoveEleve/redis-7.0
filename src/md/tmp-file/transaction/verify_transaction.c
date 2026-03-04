#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

/* 模拟 multiCmd */
typedef struct {
    void **argv;
    int argv_len;
    int argc;
    void *cmd;
} multiCmd_sim;

/* 模拟 multiState */
typedef struct {
    multiCmd_sim *commands;
    int count;
    int cmd_flags;
    int cmd_inv_flags;
    size_t argv_len_sums;
    int alloc_count;
} multiState_sim;

/* 模拟 watchedKey */
typedef struct {
    void *key;
    void *db;
    void *client;
    unsigned expired:1;
} watchedKey_sim;

/* 模拟 scriptRunCtx（参考 script.h） */
typedef struct {
    const char *funcname;
    void *c;
    void *original_client;
    int flags;
    int repl_flags;
    uint64_t start_time;
    int64_t snapshot_time;
} scriptRunCtx_sim;

/* 模拟 luaScript */
typedef struct {
    uint64_t flags;
    void *body;
} luaScript_sim;

int main() {
    printf("=== 事务与脚本数据结构 sizeof 验证 ===\n");
    printf("sizeof(multiCmd)     = %zu\n", sizeof(multiCmd_sim));
    printf("sizeof(multiState)   = %zu\n", sizeof(multiState_sim));
    printf("sizeof(watchedKey)   = %zu\n", sizeof(watchedKey_sim));
    printf("sizeof(scriptRunCtx) = %zu\n", sizeof(scriptRunCtx_sim));
    printf("sizeof(luaScript)    = %zu\n", sizeof(luaScript_sim));

    printf("\n=== 字段偏移量 ===\n");
    printf("multiState.commands      offset = %zu\n", offsetof(multiState_sim, commands));
    printf("multiState.count         offset = %zu\n", offsetof(multiState_sim, count));
    printf("multiState.cmd_flags     offset = %zu\n", offsetof(multiState_sim, cmd_flags));
    printf("multiState.argv_len_sums offset = %zu\n", offsetof(multiState_sim, argv_len_sums));
    printf("multiState.alloc_count   offset = %zu\n", offsetof(multiState_sim, alloc_count));
    printf("watchedKey sizeof = %zu (含 expired 1位域)\n", sizeof(watchedKey_sim));
    printf("scriptRunCtx.flags       offset = %zu\n", offsetof(scriptRunCtx_sim, flags));
    printf("scriptRunCtx.start_time  offset = %zu\n", offsetof(scriptRunCtx_sim, start_time));
    return 0;
}
