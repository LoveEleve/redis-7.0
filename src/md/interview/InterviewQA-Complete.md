# 第二十一章：高频面试题与源码对应 完整分析

> **方法论**：每道面试题 = 源码入口 + 核心逻辑 + 设计决策 + 一句话总结

---

## 零、本章定位

本章不是"背答案"，而是**每道题都能从源码出发讲清楚**。面试官最怕的是候选人只会背，最喜欢的是候选人能说出"这个结论来自 `xxx.c:行号`，因为……"。

---

## Q1：为什么 Redis 是单线程却这么快？

### 核心答案（5 个维度）

| 维度 | 说明 | 源码依据 |
|------|------|---------|
| **纯内存操作** | 所有数据在内存，无磁盘 IO 瓶颈 | `db.c:lookupKey()` 直接操作内存 |
| **IO 多路复用** | epoll 单线程监听大量连接，无阻塞等待 | `ae_epoll.c:aeApiPoll()` |
| **简单数据结构** | Hash/List/Set 操作多为 O(1) | `t_hash.c/t_list.c` |
| **无锁竞争** | 命令执行单线程，无 mutex/spinlock 开销 | `server.c:processCommand()` |
| **IO 多线程（6.0+）** | 网络读写并行，命令执行仍单线程 | `networking.c:IOThreadMain()` |

### 源码核心：事件循环（`ae.c:357`）

```c
// ae.c:357 - aeProcessEvents：单线程处理所有事件的核心
int aeProcessEvents(aeEventLoop *eventLoop, int flags) {
    // ...
    // ★ 调用 epoll_wait，等待 IO 事件（超时时间由最近定时器决定）
    numevents = aeApiPoll(eventLoop, tvp);  // ae_epoll.c 中调用 epoll_wait

    // ★ 遍历所有就绪事件，逐个处理（单线程串行）
    for (j = 0; j < numevents; j++) {
        int fd = eventLoop->fired[j].fd;
        aeFileEvent *fe = &eventLoop->events[fd];
        int mask = eventLoop->fired[j].mask;

        // ★ 先处理可读事件（读取命令），再处理可写事件（发送响应）
        // 这样可以在同一次循环中完成"读请求→执行→写响应"
        int invert = fe->mask & AE_BARRIER;
        if (!invert && fe->mask & mask & AE_READABLE) {
            fe->rfileProc(eventLoop,fd,fe->clientData,mask);  // 读处理器
            fired++;
        }
        if (fe->mask & mask & AE_WRITABLE) {
            fe->wfileProc(eventLoop,fd,fe->clientData,mask);  // 写处理器
        }
    }
}
```

**设计决策**：为什么不用多线程处理命令？
- 多线程需要加锁保护共享数据（dict、expire 等），锁竞争开销 > 多核收益
- Redis 的瓶颈在网络 IO，不在 CPU 计算，单线程命令执行已足够
- 6.0 引入 IO 多线程后，网络读写并行化，命令执行仍单线程保证原子性

### 源码核心：IO 多线程自动降级（`networking.c:4196`）

```c
// networking.c:4196 - 低并发时自动降级为单线程
int stopThreadedIOIfNeeded(void) {
    int pending = listLength(server.clients_pending_write);
    if (server.io_threads_num == 1) return 1;

    // ★ 待写客户端数 < io_threads_num * 2 时，降级为单线程
    // 原因：线程切换开销 > 多线程收益
    if (pending < (server.io_threads_num * 2)) {
        if (server.io_threads_active) stopThreadedIO();
        return 1;
    }
    return 0;
}
```

**一句话总结**：Redis 快的本质是"内存 + epoll + 无锁"，IO 多线程是锦上添花，不是核心原因。

---

## Q2：Redis 如何保证原子性？

### 三种场景的原子性机制

| 场景 | 原子性保证 | 源码位置 |
|------|-----------|---------|
| **单条命令** | 主线程串行执行，天然原子 | `server.c:call()` |
| **MULTI/EXEC** | 命令队列化，顺序执行，但**无回滚** | `multi.c:execCommand()` |
| **Lua 脚本** | 执行期间不处理其他客户端命令 | `script.c:scriptPrepareForRun()` |

### 源码核心：MULTI/EXEC（`multi.c:148`）

```c
// multi.c:148 - execCommand：执行事务队列
void execCommand(client *c) {
    // ★ 检查 WATCH 的 key 是否被修改（CAS 机制）
    if (c->flags & (CLIENT_DIRTY_CAS | CLIENT_DIRTY_EXEC)) {
        if (c->flags & CLIENT_DIRTY_EXEC) {
            addReplyErrorObject(c, shared.execaborterr); // 入队时有语法错误
        } else {
            addReply(c, shared.nullarray[c->resp]);      // WATCH key 被修改，返回 nil
        }
        discardTransaction(c);
        return;
    }

    server.in_exec = 1;  // ★ 标记正在执行事务（防止嵌套）

    // ★ 逐条执行队列中的命令（注意：没有 try-catch，某条命令失败不影响后续）
    for (j = 0; j < c->mstate.count; j++) {
        c->argc = c->mstate.commands[j].argc;
        c->argv = c->mstate.commands[j].argv;
        c->cmd  = c->mstate.commands[j].cmd;

        // ★ 执行时再次检查 ACL（权限可能在入队后被修改）
        int acl_retval = ACLCheckAllPerm(c, &acl_errpos);
        if (acl_retval != ACL_OK) {
            addReplyErrorFormat(c, "-NOPERM ...");  // 单条命令报错，继续执行下一条
        } else {
            call(c, CMD_CALL_FULL);  // ★ 正常执行
        }
    }

    server.in_exec = 0;  // ★ 清除事务标记
    discardTransaction(c);
}
```

**关键设计**：MULTI/EXEC **不是严格原子**——某条命令执行失败（如类型错误），其他命令仍然执行，**没有回滚**。这是 Redis 的设计取舍：回滚需要记录 undo log，增加复杂度，而 Redis 认为事务中的错误通常是编程错误，不应该在生产环境出现。

### 源码核心：Lua 脚本原子性（`script.c:131`）

```c
// script.c:131 - scriptPrepareForRun：设置脚本执行上下文
int scriptPrepareForRun(scriptRunCtx *run_ctx, client *engine_client, client *caller, ...) {
    // ...
    server.script_caller = curr_client;  // ★ 标记当前正在执行脚本的客户端（script.c:218）

    // ★ 脚本执行期间，主线程不会处理其他客户端的命令
    // 原因：processCommand() 中检查 scriptIsRunning()，
    //       脚本超时前不允许其他命令插入
    // curr_run_ctx 是全局唯一指针，保证同一时刻只有一个脚本在运行
    curr_run_ctx = run_ctx;  // ★ 全局唯一的 run_ctx（script.c:44 定义）
    return C_OK;
}
```

**Lua vs MULTI/EXEC 的区别**：
- Lua：执行期间完全阻塞其他命令，**严格原子**（但超时后可被 SCRIPT KILL 中断）
- MULTI/EXEC：命令逐条执行，中间可能有其他客户端的命令插入吗？**不会**——因为命令执行是单线程的，EXEC 执行完所有命令才返回事件循环

**一句话总结**：单命令天然原子；MULTI/EXEC 顺序执行但无回滚；Lua 脚本执行期间独占主线程，最严格。

---

## Q3：LRU 为什么是近似的？

### 精确 LRU 的代价

精确 LRU 需要维护**全局双向链表**，每次 key 被访问都要：
1. 从链表中找到该节点（O(1) 需要额外 hash 索引）
2. 将节点移到链表头部（O(1)）
3. 淘汰时从链表尾部取节点（O(1)）

**问题**：每个 key 需要额外 2 个指针（16 字节），1 亿个 key 就是 1.6GB 额外内存。

### Redis 的近似 LRU：采样池算法（`evict.c:146`）

```c
// evict.c:146 - evictionPoolPopulate：填充淘汰候选池
void evictionPoolPopulate(int dbid, dict *sampledict, dict *keydict,
                          struct evictionPoolEntry *pool) {
    int j, k, count;
    // ★ 采样数组大小 = maxmemory_samples（默认5）
    dictEntry *samples[server.maxmemory_samples];

    // ★ 从字典中随机取 maxmemory_samples 个 key
    count = dictGetSomeKeys(sampledict, samples, server.maxmemory_samples);

    for (j = 0; j < count; j++) {
        unsigned long long idle;
        // ...
        if (server.maxmemory_policy & MAXMEMORY_FLAG_LRU) {
            idle = estimateObjectIdleTime(o);    // ★ LRU：idle = 当前时间 - 最后访问时间
        } else if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
            idle = 255 - LFUDecrAndReturn(o);   // ★ LFU：频率越低，idle 越大
        } else if (server.maxmemory_policy == MAXMEMORY_VOLATILE_TTL) {
            idle = ULLONG_MAX - (long)dictGetVal(de); // ★ TTL：剩余时间越短，idle 越大
        }

        // ★ 将 idle 值插入 eviction pool（固定大小 EVPOOL_SIZE=16，升序排列）
        // pool 跨多次调用累积，每次补充新样本，保留 idle 最大的候选
        k = 0;
        while (k < EVPOOL_SIZE && pool[k].key && pool[k].idle < idle) k++;
        // 插入排序：idle 小的在左，idle 大的在右
        // 淘汰时从右端（idle 最大）取
    }
}
```

**精妙设计**：`eviction pool` 是**跨多次调用的全局候选池**（16个槽位），每次淘汰操作都会补充新样本，累积效果使精度接近真实 LRU。

### LFU 的对数计数器（`evict.c:299`）

```c
// evict.c:299 - LFULogIncr：对数递增计数器
uint8_t LFULogIncr(uint8_t counter) {
    if (counter == 255) return 255;  // ★ 最大值 255，防止溢出
    double r = (double)rand()/RAND_MAX;
    double baseval = counter - LFU_INIT_VAL;
    if (baseval < 0) baseval = 0;
    // ★ 概率递增：counter 越大，递增概率越小（对数分布）
    // p = 1 / (baseval * lfu_log_factor + 1)
    // lfu_log_factor=10 时：counter=5 → p≈9%，counter=100 → p≈0.1%
    double p = 1.0/(baseval*server.lfu_log_factor+1);
    if (r < p) counter++;
    return counter;
}

// evict.c:319 - LFUDecrAndReturn：时间衰减
unsigned long LFUDecrAndReturn(robj *o) {
    unsigned long ldt = o->lru >> 8;      // ★ 高16位：最后访问时间（分钟）
    unsigned long counter = o->lru & 255; // ★ 低8位：访问频率计数器
    // ★ 按 lfu_decay_time 衰减：每经过 lfu_decay_time 分钟，counter 减 1
    unsigned long num_periods = server.lfu_decay_time ?
        LFUTimeElapsed(ldt) / server.lfu_decay_time : 0;
    if (num_periods)
        counter = (num_periods > counter) ? 0 : counter - num_periods;
    return counter;
}
```

**LFU 的精妙**：用 `robj.lru` 字段的 24 位同时存储"最后访问时间（高16位）"和"访问频率（低8位）"，零额外内存开销。

**一句话总结**：近似 LRU 用随机采样 + 固定大小候选池代替全局链表，精度可调（`maxmemory-samples`），内存开销极低。

---

## Q4：AOF 重写期间数据如何保证不丢失？

### 旧版（Redis 7.0 之前）的问题

```
父进程 ──写命令──→ aof_rewrite_buf（内存缓冲区）
                         ↓ 重写完成后追加
子进程 ──重写──→ temp-rewriteaof-bg-xxx.aof
```

**问题**：`aof_rewrite_buf` 在内存中，如果重写期间父进程崩溃，缓冲区数据丢失。

### Redis 7.0 Multi-Part AOF 方案（`aof.c:62-87`）

```
文件类型：
BASE  = 上次重写时的 RDB 快照（最多1个）
INCR  = 重写后的增量命令（可以有多个，按序号排列）
HIST  = 历史文件（重写完成后旧的 BASE+INCR 变为 HIST，等待删除）
```

**重写期间的数据流**（`aof.c:790`）：

```c
// aof.c:790 - openNewIncrAofForAppend：重写开始时打开新 INCR 文件
int openNewIncrAofForAppend(void) {
    // ★ 重写开始时，父进程立即切换到新的 INCR 文件写入
    // 新命令写入新 INCR 文件（而不是旧文件或内存缓冲区）
    // 这样即使子进程崩溃，新 INCR 文件中的数据也不会丢失
    sds new_incr_filename = getNewIncrAofName(temp_am);
    // ...
    server.aof_fd = open(new_incr_filepath, O_WRONLY|O_APPEND|O_CREAT, 0644);
}
```

**重写完成后的原子替换**（`aof.c:2572`）：

```c
// aof.c:2572 - backgroundRewriteDoneHandler：重写完成处理
void backgroundRewriteDoneHandler(int exitcode, int bysignal) {
    if (!bysignal && exitcode == 0) {
        // ★ Step1：将临时 BASE 文件 rename 为正式 BASE 文件（原子操作）
        rename(tmpfile, new_base_filepath);

        // ★ Step2：将临时 INCR 文件 rename 为正式 INCR 文件
        if (server.aof_state == AOF_WAIT_REWRITE) {
            rename(temp_incr_filepath, new_incr_filepath);
        }

        // ★ Step3：将旧的 BASE+INCR 标记为 HIST（等待异步删除）
        markRewrittenIncrAofAsHistory(temp_am);

        // ★ Step4：持久化新的 manifest 文件（原子更新元数据）
        persistAofManifest(temp_am);

        // ★ Step5：更新 server.aof_manifest 指针
        aofManifestFreeAndUpdate(temp_am);
    }
}
```

**为什么不丢数据**：
1. 重写期间父进程写新 INCR 文件（磁盘），不是内存缓冲区
2. 子进程写 BASE 文件（临时文件）
3. 完成后通过 `rename()` 原子替换（rename 是 POSIX 原子操作）
4. manifest 文件记录所有文件的状态，崩溃后可以从 manifest 恢复

**一句话总结**：7.0 Multi-Part AOF 让父进程直接写磁盘 INCR 文件，彻底消除了内存缓冲区丢数据的风险。

---

## Q5：集群 slot 迁移期间如何处理请求？

### 迁移状态机

```
slot 迁移状态：
源节点：migrating_slots_to[slot] = 目标节点
目标节点：importing_slots_from[slot] = 源节点
```

### 源码核心：getNodeByQuery（`cluster.c:6656`）

```c
// cluster.c:6656 - getNodeByQuery：判断请求应该由哪个节点处理
clusterNode *getNodeByQuery(client *c, struct redisCommand *cmd, robj **argv, int argc, int *hashslot, int *error_code) {
    // ...
    // ★ 情况1：slot 正在迁出（migrating），且 key 不在本节点
    if (migrating_slot && missing_keys) {
        if (existing_keys) {
            // 部分 key 在本节点，部分不在 → TRYAGAIN（客户端稍后重试）
            if (error_code) *error_code = CLUSTER_REDIR_UNSTABLE;
            return NULL;
        } else {
            // ★ key 完全不在本节点（已迁移到目标节点）→ ASK 重定向
            if (error_code) *error_code = CLUSTER_REDIR_ASK;
            return server.cluster->migrating_slots_to[slot];
        }
    }

    // ★ 情况2：slot 正在迁入（importing），且客户端带了 ASKING 标记
    if (importing_slot &&
        (c->flags & CLIENT_ASKING || cmd_flags & CMD_ASKING)) {
        // 客户端已经发了 ASKING 命令 → 允许在目标节点执行
        return myself;
    }

    // ★ 情况3：slot 不在本节点 → MOVED 永久重定向
    if (n != myself && error_code) *error_code = CLUSTER_REDIR_MOVED;
    return n;
}
```

### ASK vs MOVED 的本质区别

| | ASK | MOVED |
|--|-----|-------|
| **含义** | 临时重定向（迁移中） | 永久重定向（迁移完成） |
| **客户端行为** | 先发 ASKING，再重发请求 | 更新本地路由表，直接发到新节点 |
| **下次请求** | 仍然先问原节点 | 直接问新节点 |
| **源码** | `CLUSTER_REDIR_ASK` | `CLUSTER_REDIR_MOVED` |

### ASKING 命令（`cluster.c:6593`）

```c
// cluster.c:6593 - askingCommand：设置 CLIENT_ASKING 标记
void askingCommand(client *c) {
    if (server.cluster_enabled == 0) {
        addReplyError(c,"This instance has cluster support disabled");
        return;
    }
    c->flags |= CLIENT_ASKING;  // ★ 设置标记，允许访问正在迁入的 slot
    addReply(c,shared.ok);
}
```

**一句话总结**：迁移中的 slot，key 已迁走返回 ASK（临时），迁移完成返回 MOVED（永久），ASK 需要先发 ASKING 命令告诉目标节点"我知道这个 slot 还没正式归你"。

---

## Q6：主从复制数据一致性如何保证？

### 四种一致性保证机制

**机制1：WAIT 命令（同步等待 ACK）**（`replication.c:3461`）

```c
// replication.c:3461 - waitCommand：等待从节点确认
void waitCommand(client *c) {
    long numreplicas, ackreplicas;
    long long offset = c->woff;  // ★ 当前客户端最后一条命令的复制偏移量

    // ★ 先尝试不阻塞：检查是否已有足够从节点确认
    ackreplicas = replicationCountAcksByOffset(c->woff);
    if (ackreplicas >= numreplicas || c->flags & CLIENT_MULTI) {
        addReplyLongLong(c, ackreplicas);
        return;  // 已满足，直接返回
    }

    // ★ 不满足则阻塞客户端，等待从节点 ACK
    c->bpop.timeout = timeout;
    c->bpop.reploffset = offset;
    c->bpop.numreplicas = numreplicas;
    listAddNodeHead(server.clients_waiting_acks, c);
    blockClient(c, BLOCKED_WAIT);

    // ★ 触发向所有从节点发送 REPLCONF GETACK（要求立即回复偏移量）
    replicationRequestAckFromSlaves();
}
```

**机制2：min-replicas-to-write（写操作门槛）**（`replication.c:3401`）

```c
// replication.c:3401 - checkGoodReplicasStatus：检查从节点健康状态
int checkGoodReplicasStatus(void) {
    return server.masterhost ||                    // 自己是从节点，不检查
           !server.repl_min_slaves_max_lag ||      // 未配置 max_lag，不检查
           !server.repl_min_slaves_to_write ||     // 未配置 min_to_write，不检查
           // ★ 在线且延迟 < max_lag 的从节点数 >= min_to_write
           server.repl_good_slaves_count >= server.repl_min_slaves_to_write;
}
// 如果返回 false，主节点拒绝写操作（返回 NOREPLICAS 错误）
```

**机制3：PSYNC 断线重连（增量同步）**

```
从节点断线重连时：
1. 发送 PSYNC <replid> <offset>
2. 主节点检查 replid 是否匹配，offset 是否在 repl_backlog 范围内
3. 在范围内 → 增量同步（发送 backlog 中的命令）
4. 不在范围内 → 全量同步（重新 BGSAVE + 发送 RDB）
```

**一致性级别对比**：

| 方案 | 一致性 | 性能 | 适用场景 |
|------|--------|------|---------|
| 默认异步复制 | 弱（可能丢数据） | 最好 | 缓存场景 |
| `WAIT 1 0` | 强（至少1个从节点确认） | 差（同步等待） | 重要数据 |
| `min-replicas-to-write 1` | 中（有从节点才写） | 好（不阻塞） | 防止脑裂 |

**一句话总结**：Redis 默认异步复制，可通过 WAIT 命令实现同步等待，通过 min-replicas-to-write 防止脑裂场景下的数据丢失。

---

## Q7：Redis 的 RESP 协议

### RESP2 协议格式（`networking.c:2264`）

```c
// networking.c:2264 - processMultibulkBuffer：解析 RESP 多批量请求
int processMultibulkBuffer(client *c) {
    // ★ 第一个字节决定请求类型
    // '*' → RESP 多批量（正常命令）
    // '+' → 简单字符串
    // '-' → 错误
    // ':' → 整数
    // '$' → 批量字符串

    // 解析 *3\r\n（3个参数）
    if (c->multibulklen == 0) {
        newline = strchr(c->querybuf+c->qb_pos,'\r');
        // ★ 读取参数个数
        ok = string2ll(c->querybuf+1+c->qb_pos, newline-(c->querybuf+1+c->qb_pos), &ll);
        c->multibulklen = ll;  // 参数个数
    }

    // 逐个解析每个参数（$3\r\nSET\r\n）
    while(c->multibulklen) {
        if (c->bulklen == -1) {
            newline = strchr(c->querybuf+c->qb_pos,'\r');
            // ★ 读取参数长度（$3）
            ok = string2ll(c->querybuf+1+c->qb_pos, newline-(c->querybuf+1+c->qb_pos), &ll);
            c->bulklen = ll;  // 参数字节数
        }
        // ★ 读取参数内容（SET）
        c->argv[c->argc++] = createStringObject(c->querybuf+c->qb_pos, c->bulklen);
        c->multibulklen--;
    }
}
```

**RESP2 数据类型**：

| 首字节 | 类型 | 示例 |
|--------|------|------|
| `+` | 简单字符串 | `+OK\r\n` |
| `-` | 错误 | `-ERR unknown command\r\n` |
| `:` | 整数 | `:1000\r\n` |
| `$` | 批量字符串 | `$6\r\nfoobar\r\n` |
| `*` | 数组 | `*2\r\n$3\r\nfoo\r\n$3\r\nbar\r\n` |

**RESP3 新增类型**（首字节）：

| 首字节 | 类型 | 用途 |
|--------|------|------|
| `%` | Map | 字典类型响应（如 HGETALL 直接返回 Map） |
| `~` | Set | 集合类型响应 |
| `,` | Double | 浮点数 |
| `(` | BigNumber | 大整数 |
| `=` | Verbatim String | 带类型标注的字符串 |
| `>` | **Push** | **服务端主动推送（客户端缓存 invalidation）** |

**一句话总结**：RESP 是文本协议，解析简单，`*` 开头是命令，`$` 是字符串长度前缀；RESP3 新增 Push 类型支持服务端主动推送。

---

## Q8：Redis 为什么用跳表而不用红黑树？

### 跳表核心结构（`server.h:482`）

```c
// server.h:482
#define ZSKIPLIST_MAXLEVEL 32  // ★ 最大层数 32，支持 2^64 个元素
#define ZSKIPLIST_P 0.25       // ★ 每层晋升概率 1/4

// t_zset.c:71 - zskiplistNode
zskiplistNode *zslCreateNode(int level, double score, sds ele) {
    zskiplistNode *zn = zmalloc(sizeof(*zn)+level*sizeof(struct zskiplistLevel));
    // ★ 每个节点有 level 个 forward 指针（变长结构）
    // level 由 zslRandomLevel() 随机决定
    zn->score = score;
    zn->ele = ele;
    return zn;
}
```

### 随机层数算法（`t_zset.c:122`）

```c
// t_zset.c:122 - zslRandomLevel：幂律分布随机层数
int zslRandomLevel(void) {
    static const int threshold = ZSKIPLIST_P * RAND_MAX;  // 0.25 * RAND_MAX
    int level = 1;
    // ★ 每次以 25% 概率晋升到下一层
    // 期望层数 = 1/(1-0.25) = 1.33 层（大多数节点只有1-2层）
    while (random() < threshold)
        level += 1;
    return (level < ZSKIPLIST_MAXLEVEL) ? level : ZSKIPLIST_MAXLEVEL;
}
```

### 跳表 vs 红黑树对比

| 对比项 | 跳表 | 红黑树 |
|--------|------|--------|
| **实现复杂度** | 简单（随机层数 + 链表操作） | 复杂（旋转、变色、双旋） |
| **范围查询** | ★ 天然支持（第0层是有序链表，直接遍历） | 需要中序遍历，实现复杂 |
| **内存占用** | 略高（多级 forward 指针） | 略低（左右子节点 + 父节点指针） |
| **缓存友好性** | 较好（第0层顺序访问） | 较差（树形结构跳跃访问） |
| **调试难度** | 低（可视化简单） | 高（旋转后结构复杂） |
| **并发友好** | 更好（局部锁，只锁相关层） | 较差（旋转影响范围大） |

**Redis 选跳表的核心原因**：
1. **ZRANGEBYSCORE / ZRANGE** 等范围查询是 ZSet 的核心操作，跳表第0层天然是有序链表，范围查询只需找到起点后顺序遍历
2. 实现简单，antirez 在博客中明确说"跳表比红黑树更容易实现和调试"
3. 性能与红黑树相当（O(log N) 查找/插入/删除）

**一句话总结**：跳表的范围查询天然高效（第0层有序链表），实现简单，性能与红黑树相当，是 ZSet 的最佳选择。

---

## Q9：大 key 和热 key 如何处理？

### 大 key：UNLINK 异步删除（`lazyfree.c:104`）

```c
// lazyfree.c:104 - lazyfreeGetFreeEffort：评估释放代价
size_t lazyfreeGetFreeEffort(robj *key, robj *obj, int dbid) {
    if (obj->type == OBJ_LIST) {
        quicklist *ql = obj->ptr;
        return ql->len;                    // ★ List：节点数
    } else if (obj->type == OBJ_SET && obj->encoding == OBJ_ENCODING_HT) {
        dict *ht = obj->ptr;
        return dictSize(ht);               // ★ Set（hashtable）：元素数
    } else if (obj->type == OBJ_ZSET && obj->encoding == OBJ_ENCODING_SKIPLIST) {
        zset *zs = obj->ptr;
        return zs->zsl->length;            // ★ ZSet（skiplist）：元素数
    } else if (obj->type == OBJ_HASH && obj->encoding == OBJ_ENCODING_HT) {
        dict *ht = obj->ptr;
        return dictSize(ht);               // ★ Hash（hashtable）：字段数
    } else {
        return 1;                          // ★ String/listpack 编码：代价=1，同步删除
    }
}

// lazyfree.c:156 - LAZYFREE_THRESHOLD 定义
#define LAZYFREE_THRESHOLD 64  // ★ 释放代价 > 64 才异步删除

// lazyfree.c:159 - freeObjAsync：决定同步还是异步删除
void freeObjAsync(robj *key, robj *obj, int dbid) {
    size_t free_effort = lazyfreeGetFreeEffort(key, obj, dbid);
    if (free_effort > LAZYFREE_THRESHOLD && obj->refcount == 1) {
        // ★ 代价大（元素多）→ 提交到 BIO 线程异步释放
        atomicIncr(lazyfree_objects, 1);
        bioCreateLazyFreeJob(lazyfreeFreeObject, 1, obj);
    } else {
        // ★ 代价小 → 同步释放（异步反而更慢，有线程切换开销）
        decrRefCount(obj);
    }
}
```

**大 key 处理方案**：

| 阶段 | 方案 | 命令/工具 |
|------|------|---------|
| **发现** | 扫描大 key | `redis-cli --bigkeys`（SCAN + OBJECT ENCODING） |
| **删除** | 异步删除 | `UNLINK key`（代价>64时异步，否则同步） |
| **分批删除** | 逐步删除集合元素 | `HSCAN/SSCAN/ZSCAN` + `HDEL/SREM/ZREM` |
| **预防** | 业务层拆分 | 将大 Hash 拆成多个小 Hash（如按 uid % N 分片） |

### 热 key：LFU 统计（`evict.c:319`）

```c
// evict.c:319 - LFUDecrAndReturn：读取 LFU 计数（含时间衰减）
unsigned long LFUDecrAndReturn(robj *o) {
    unsigned long ldt = o->lru >> 8;       // ★ 高16位：最后访问时间（分钟粒度）
    unsigned long counter = o->lru & 255;  // ★ 低8位：访问频率（对数计数器，最大255）
    // ★ 时间衰减：每 lfu_decay_time 分钟，counter 减 1
    unsigned long num_periods = server.lfu_decay_time ?
        LFUTimeElapsed(ldt) / server.lfu_decay_time : 0;
    if (num_periods)
        counter = (num_periods > counter) ? 0 : counter - num_periods;
    return counter;
}
```

**热 key 处理方案**：

| 方案 | 说明 | 适用场景 |
|------|------|---------|
| **本地缓存** | 应用层缓存热 key，减少 Redis 请求 | 读多写少 |
| **读写分离** | 从节点分担读请求 | 有从节点 |
| **key 打散** | `key:1`~`key:N`，随机选一个读 | 纯读热 key |
| **LFU 策略** | `maxmemory-policy allkeys-lfu`，自动保留热 key | 内存有限 |

**一句话总结**：大 key 用 UNLINK 异步删除（代价>64才真正异步），热 key 用本地缓存或 key 打散分散压力。

---

## Q10：Redis 分布式锁的正确实现

### 单节点：SET NX PX 原子性（`t_string.c:84`）

```c
// t_string.c:84 - setGenericCommand：SET 命令的通用实现
void setGenericCommand(client *c, int flags, robj *key, robj *val,
                       robj *expire, int unit, robj *ok_reply, robj *abort_reply) {
    // ★ 检查 key 是否存在
    found = (lookupKeyWrite(c->db, key) != NULL);

    // ★ NX（Not eXists）：key 已存在则返回 nil，不设置
    if ((flags & OBJ_SET_NX && found) ||
        (flags & OBJ_SET_XX && !found)) {
        if (!(flags & OBJ_SET_GET)) {
            addReply(c, abort_reply ? abort_reply : shared.null[c->resp]);
        }
        return;
    }

    // ★ 设置 key 和过期时间（在同一个命令中原子完成）
    setKey(c, c->db, key, val, setkey_flags);
    if (expire) {
        setExpire(c, c->db, key, milliseconds);  // ★ NX + PX 原子设置
    }
    addReply(c, ok_reply ? ok_reply : shared.ok);
}
```

**为什么 SET key value NX PX 30000 是原子的**：
- 单条命令在主线程中执行，不会被其他命令打断
- NX 检查和设置在同一个函数调用中完成，没有 TOCTOU 问题
- 旧版 `SETNX` + `EXPIRE` 两条命令**不原子**（中间可能崩溃导致锁永不释放）

### 释放锁：Lua 脚本保证原子性

```lua
-- 释放锁的 Lua 脚本（原子性：GET + DEL 合并为一个操作）
if redis.call("get", KEYS[1]) == ARGV[1] then
    return redis.call("del", KEYS[1])
else
    return 0
end
```

**为什么需要 Lua**：
- `GET` + `DEL` 两条命令之间可能有其他客户端修改了 key
- Lua 脚本执行期间独占主线程（`server.script_caller` 标记），不会被打断
- 必须验证 value（唯一标识）再删除，防止误删其他客户端的锁

### 锁的正确实现要点

| 要点 | 错误做法 | 正确做法 |
|------|---------|---------|
| **加锁原子性** | `SETNX` + `EXPIRE`（两条命令） | `SET key value NX PX 30000`（一条命令） |
| **value 唯一性** | value 固定（如"1"） | value = UUID（防止误删） |
| **释放原子性** | `GET` + `DEL`（两条命令） | Lua 脚本（GET + 验证 + DEL 原子） |
| **锁超时** | 无超时（死锁风险） | `PX 30000`（30秒超时） |
| **续期** | 无续期（业务超时锁自动释放） | 看门狗机制（Redisson 实现） |

### Redlock 的争议

**Redlock 方案**：向 N（≥5）个独立 Redis 节点申请锁，超过 N/2+1 个成功且总耗时 < 锁有效期，则加锁成功。

**Martin Kleppmann 的批评**：
- 时钟漂移（NTP 调整）可能导致锁提前过期
- GC pause 可能导致客户端认为持有锁但实际已过期
- 建议用 fencing token（单调递增序号）配合存储层验证

**antirez 的回应**：Redlock 在实践中足够安全，时钟漂移在合理范围内不影响正确性。

**一句话总结**：单节点用 `SET NX PX` 加锁 + Lua 脚本释放锁；集群用 Redlock（有争议），生产环境推荐 Redisson 等成熟实现。

---

## 整体知识图谱

```mermaid
mindmap
  root((Redis 面试核心))
    性能
      单线程 + epoll
        ae.c:aeProcessEvents
        ae_epoll.c:aeApiPoll
      IO多线程(6.0+)
        networking.c:IOThreadMain
        stopThreadedIOIfNeeded
      纯内存操作
    原子性
      单命令天然原子
      MULTI/EXEC
        multi.c:execCommand
        无回滚设计
        WATCH/CAS
      Lua脚本
        script.c:scriptPrepareForRun
        独占主线程
    内存管理
      近似LRU/LFU
        evict.c:evictionPoolPopulate
        采样池EVPOOL_SIZE=16
      大key异步删除
        lazyfree.c:freeObjAsync
        LAZYFREE_THRESHOLD=64
    持久化
      Multi-Part AOF
        aof.c:backgroundRewriteDoneHandler
        BASE+INCR+HIST
        rename原子替换
    集群
      slot迁移
        cluster.c:getNodeByQuery
        ASK临时 vs MOVED永久
    复制
      WAIT同步等待
        replication.c:waitCommand
      min-replicas-to-write
        checkGoodReplicasStatus
    数据结构
      跳表 vs 红黑树
        t_zset.c:zslRandomLevel
        范围查询天然高效
    分布式锁
      SET NX PX原子
        t_string.c:setGenericCommand
      Lua释放锁
      Redlock争议
```

---

## 总结

### 数据结构层面

- **eviction pool**（`evictionPoolEntry[16]`）：近似 LRU/LFU 的核心，固定大小候选池跨多次采样累积
- **robj.lru 字段**：LFU 模式下高16位存时间、低8位存频率，零额外内存
- **aofManifest**：Multi-Part AOF 的元数据，记录 BASE/INCR/HIST 文件列表，支持原子替换
- **client.mstate**：MULTI/EXEC 的命令队列，`commands[]` 数组存储待执行命令

### 算法层面

- **近似 LRU**：随机采样 + 固定候选池，精度可调，内存开销极低
- **LFU 对数计数器**：概率递增（counter 越大递增概率越小）+ 时间衰减，用 8 位表达访问频率
- **Multi-Part AOF 原子替换**：`rename()` 系统调用原子性保证元数据一致
- **WAIT 命令**：阻塞客户端 + 触发 REPLCONF GETACK，实现同步复制语义
- **ASK/MOVED 重定向**：迁移中临时 ASK，迁移完成永久 MOVED，客户端路由表按需更新
