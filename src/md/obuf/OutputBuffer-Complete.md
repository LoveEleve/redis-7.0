# 第二十六章：客户端/复制缓冲区溢出 完整分析

> **方法论**：程序 = 数据结构 + 算法
>
> **核心文件**：`networking.c`、`replication.c`、`server.h`、`config.c`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质

**输出缓冲区溢出**的本质是：**生产速度 > 消费速度**，导致缓冲区无限增长，最终 OOM 或主从断连。

```
主线程写命令 → addReply() → client->reply 链表 → writeToClient() → 网络发送
                                ↑                        ↓
                          生产速度（命令执行）      消费速度（网络带宽/客户端读取速度）
                          
当 生产 >> 消费 时：reply 链表无限增长 → 内存耗尽 → OOM
```

### 0.2 为什么需要

| 场景 | 问题 | 后果 |
|------|------|------|
| 慢消费普通客户端 | 客户端处理慢，reply 积压 | Redis 内存耗尽 |
| 主从复制延迟 | 从库网络慢，复制缓冲区积压 | 主库 OOM，触发全量同步 |
| PubSub 消费者慢 | 消息积压在 reply 链表 | 内存耗尽 |
| 大 KEYS/SCAN 命令 | 一次性返回大量数据 | 单客户端 reply 暴涨 |

### 0.3 怎么解决

Redis 的解决方案是**双阈值限制**：

```
hard_limit：立即断开（超过即死）
soft_limit：持续超过 N 秒后断开（给客户端缓冲时间）
```

### 0.4 为什么这样设计

1. **hard_limit 立即断开**：防止内存被单个客户端耗尽，保护整体服务
2. **soft_limit 延迟断开**：避免因瞬时流量峰值误杀正常客户端（如批量写入后的短暂积压）
3. **按客户端类型分级**：从库/PubSub 比普通客户端有更大的容忍度（复制延迟是正常现象）
4. **异步关闭**：`freeClientAsync()` 而非立即 `freeClient()`，避免在 addReply 调用栈中释放 client 导致 use-after-free

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

**客户端输出缓冲区溢出**：当 Redis 向客户端发送数据的速度远大于客户端消费数据的速度时，`client->reply` 链表会无限增长，最终导致 Redis OOM。

**复制缓冲区溢出**：主库向从库发送复制流时，若从库消费慢，`server.repl_buffer_blocks` 链表会无限增长，导致主库 OOM 并触发全量重同步。

### 1.2 完整调用链（Mermaid）

```mermaid
flowchart TD
    A["命令执行 call()"] --> B["addReply(c, obj)"]
    B --> C["_addReplyToBufferOrList()"]
    C --> D{"buf 空间够?"}
    D -->|"是"| E["写入 c->buf 静态缓冲区\nbufpos += len"]
    D -->|"否"| F["_addReplyProtoToList()\n写入 c->reply 链表"]
    F --> G["c->reply_bytes += tail->size"]
    G --> H["closeClientOnOutputBufferLimitReached(c, 1)"]
    H --> I["checkClientOutputBufferLimits(c)"]
    I --> J{"hard_limit 超过?"}
    J -->|"是"| K["freeClientAsync(c)\nCLIENT_CLOSE_ASAP"]
    J -->|"否"| L{"soft_limit 超过\n且持续 > soft_seconds?"}
    L -->|"是"| K
    L -->|"否"| M["记录 obuf_soft_limit_reached_time"]

    N["serverCron() → clientsCron()"] --> O["遍历所有客户端"]
    O --> P["closeClientOnOutputBufferLimitReached(c, 0)"]
    P --> I

    Q["beforeSleep() → handleClientsWithPendingWrites()"] --> R["writeToClient(c, 0)"]
    R --> S["_writeToClientNonSlave()\n发送 c->buf + c->reply"]
    S --> T["reply_bytes 减少"]

    U["replicationFeedSlaves()"] --> V["feedReplicationBuffer(s, len)"]
    V --> W["写入 server.repl_buffer_blocks 链表"]
    W --> X["closeClientOnOutputBufferLimitReached(slave, 1)"]
    X --> I
```

### 1.3 阶段划分

| 阶段 | 触发时机 | 核心操作 |
|------|---------|---------|
| **写入阶段** | `addReply()` 时 | 数据写入 `c->buf` 或 `c->reply` 链表 |
| **检查阶段（实时）** | 每次 `_addReplyProtoToList()` 后 | `closeClientOnOutputBufferLimitReached(async=1)` |
| **检查阶段（定时）** | `clientsCron()` 每 100ms | `closeClientOnOutputBufferLimitReached(async=0)` |
| **发送阶段** | `beforeSleep()` 或写事件触发 | `writeToClient()` 消费 reply 链表 |
| **异步关闭** | `beforeSleep()` 末尾 | `freeClientsInAsyncFreeQueue()` 真正释放 |

### 1.4 涉及的数据结构清单

| 结构体 | 文件 | 作用 |
|--------|------|------|
| `clientReplyBlock` | `server.h:1029` | 普通客户端 reply 链表节点 |
| `replBufBlock` | `server.h:1054` | 复制缓冲区共享块 |
| `replBacklog` | `server.h:1207` | 复制积压缓冲区索引 |
| `clientBufferLimitsConfig` | `server.h:1508` | 输出缓冲区限制配置 |
| `client`（关键字段） | `server.h:1263` | 客户端状态（reply/buf/obuf_soft_limit_reached_time） |

---

## 第 2 部分：数据结构全景

### 2.1 clientReplyBlock（普通客户端 reply 链表节点）

**源码**（`server.h:1029`）：

```c
/* This structure is used in order to represent the output buffer of a client,
 * which is actually a linked list of blocks like that, that is: client->reply. */
typedef struct clientReplyBlock {
    size_t size;   // ★ 本块总容量（zmalloc_usable 分配，含内部碎片）
    size_t used;   // ★ 本块已使用字节数
    char buf[];    // ★ 柔性数组，实际数据存储区
} clientReplyBlock;
```

**6 项分析**：

| 项目 | 内容 |
|------|------|
| **全部字段** | `size`（容量）、`used`（已用）、`buf[]`（数据） |
| **sizeof** | `sizeof(clientReplyBlock) = 16`（两个 size_t）；实际分配 = `16 + PROTO_REPLY_CHUNK_BYTES`（默认 16KB） |
| **创建位置** | `_addReplyProtoToList()` → `zmalloc_usable(size + sizeof(clientReplyBlock), &usable_size)` |
| **生命周期** | 创建：reply 链表满时；销毁：`writeToClient()` 发送完毕后 `listDelNode()` |
| **关键字段生命周期** | `size`：创建时由 `zmalloc_usable` 返回的实际可用大小设置，之后不变；`used`：每次 `memcpy` 后递增；`buf[]`：数据写入后只读 |
| **值域图** | `0 ≤ used ≤ size`；`size` 通常为 `PROTO_REPLY_CHUNK_BYTES = 16384`（16KB） |

**设计决策**：`zmalloc_usable` 获取实际分配大小（含 jemalloc 内部碎片），`tail->size = usable_size - sizeof(clientReplyBlock)` 将碎片空间也利用起来，减少内存浪费。

---

### 2.2 replBufBlock（复制缓冲区共享块）

**源码**（`server.h:1054`）：

```c
/* Similar with 'clientReplyBlock', it is used for shared buffers between
 * all replica clients and replication backlog. */
typedef struct replBufBlock {
    int refcount;           // ★ 引用计数：有多少个 replica/backlog 在引用此块
    long long id;           // ★ 全局递增 ID，用于计算 replica 落后多少块
    long long repl_offset;  // ★ 本块第一个字节对应的 master_repl_offset
    size_t size, used;      // ★ 容量和已用字节数
    char buf[];             // ★ 实际数据
} replBufBlock;
```

**6 项分析**：

| 项目 | 内容 |
|------|------|
| **全部字段** | `refcount`、`id`、`repl_offset`、`size`、`used`、`buf[]` |
| **sizeof** | `sizeof(replBufBlock) = 40`（int=4 + padding=4 + 2×long long=16 + 2×size_t=16） |
| **创建位置** | `feedReplicationBuffer()` → `zmalloc_usable(size + sizeof(replBufBlock), &usable_size)` |
| **生命周期** | 创建：`feedReplicationBuffer()` 追加新块时；销毁：`incrementalTrimReplicationBacklog()` 当 `refcount==0` 时从头部删除 |
| **关键字段生命周期** | `refcount`：replica 引用时 `++`，replica 走到下一块时 `--`；`id`：创建时 `repl_block_id++`（静态变量）；`repl_offset`：创建时 `= server.master_repl_offset + 1` |
| **值域图** | `refcount ≥ 0`；`refcount = 0` 时可被 trim；`id` 单调递增 |

**与 clientReplyBlock 的关键区别**：

| 特性 | clientReplyBlock | replBufBlock |
|------|-----------------|--------------|
| 所有者 | 单个 client | 所有 replica + backlog 共享 |
| 引用计数 | 无（独占） | 有（`refcount`） |
| 释放时机 | 发送完毕立即释放 | `refcount==0` 才能释放 |
| 存储位置 | `client->reply` 链表 | `server.repl_buffer_blocks` 链表 |

---

### 2.3 replBacklog（复制积压缓冲区索引）

**源码**（`server.h:1207`）：

```c
typedef struct replBacklog {
    listNode *ref_repl_buf_node; // ★ 指向 repl_buffer_blocks 中 backlog 起始节点
    size_t unindexed_count;      // 自上次建索引以来新增的块数
    rax *blocks_index;           // ★ 稀疏索引：repl_offset → listNode*，加速 PSYNC 定位
    long long histlen;           // ★ backlog 实际数据长度（字节）
    long long offset;            // ★ backlog 第一个字节的 master_repl_offset
} replBacklog;
```

**6 项分析**：

| 项目 | 内容 |
|------|------|
| **全部字段** | `ref_repl_buf_node`、`unindexed_count`、`blocks_index`、`histlen`、`offset` |
| **sizeof** | `sizeof(replBacklog) ≈ 48`（指针8 + size_t8 + 指针8 + 2×long long16 = 48） |
| **创建位置** | `createReplicationBacklog()` → `zmalloc(sizeof(replBacklog))` |
| **生命周期** | 创建：第一个 replica 连接时；销毁：所有 replica 断开且超过 `repl-backlog-ttl` 秒 |
| **关键字段生命周期** | `histlen`：每次 `feedReplicationBuffer()` 追加数据时 `+= copy`；`offset`：trim 时更新为新头部的 `repl_offset` |
| **值域图** | `histlen ≤ repl_backlog_size`（默认 1MB）；`offset` 单调递增 |

**Redis 7.0 重大变化**：replBacklog 不再是独立的环形缓冲区，而是 `repl_buffer_blocks` 链表的一个**消费者**（通过 `ref_repl_buf_node` 引用），与所有 replica 共享同一块内存，彻底消除了 Redis 6.x 中 backlog 和 replica 输出缓冲区的双重内存占用。

---

### 2.4 clientBufferLimitsConfig（输出缓冲区限制配置）

**源码**（`server.h:1508`）：

```c
typedef struct clientBufferLimitsConfig {
    unsigned long long hard_limit_bytes;   // ★ 硬限制：超过立即断开
    unsigned long long soft_limit_bytes;   // ★ 软限制：超过后开始计时
    time_t soft_limit_seconds;             // ★ 软限制持续时间：超过此秒数才断开
} clientBufferLimitsConfig;
```

**默认值**（`config.c:163`）：

```c
clientBufferLimitsConfig clientBufferLimitsDefaults[CLIENT_TYPE_OBUF_COUNT] = {
    {0, 0, 0},                              /* normal：无限制 */
    {1024*1024*256, 1024*1024*64, 60},      /* slave：hard=256MB, soft=64MB/60s */
    {1024*1024*32, 1024*1024*8, 60}         /* pubsub：hard=32MB, soft=8MB/60s */
};
```

**6 项分析**：

| 项目 | 内容 |
|------|------|
| **全部字段** | `hard_limit_bytes`、`soft_limit_bytes`、`soft_limit_seconds` |
| **sizeof** | `sizeof(clientBufferLimitsConfig) = 24`（2×uint64=16 + time_t=8） |
| **创建位置** | `initServerConfig()` → `server.client_obuf_limits[j] = clientBufferLimitsDefaults[j]` |
| **生命周期** | 进程启动时初始化；`CONFIG SET client-output-buffer-limit` 时动态修改 |
| **关键字段生命周期** | 只读配置，运行时通过 `server.client_obuf_limits[class]` 访问 |
| **值域图** | `hard_limit_bytes = 0` 表示无限制；`soft_limit_seconds = 0` 表示软限制立即生效 |

---

### 2.5 client 关键字段（输出缓冲区相关）

**源码**（`server.h:1263`，节选）：

```c
typedef struct client {
    // ...
    list *reply;                            // ★ reply 链表（clientReplyBlock 节点）
    unsigned long long reply_bytes;         // ★ reply 链表总字节数（含 clientReplyBlock.size）
    size_t sentlen;                         // 当前正在发送的块已发送字节数
    time_t obuf_soft_limit_reached_time;    // ★ 首次超过 soft_limit 的时间戳（0=未超过）
    // 静态缓冲区（优先使用，避免链表分配）
    size_t buf_peak;                        // 最近 5s 内 buf 使用峰值
    mstime_t buf_peak_last_reset_time;      // buf_peak 上次重置时间
    int bufpos;                             // ★ buf 已使用字节数
    size_t buf_usable_size;                 // buf 总容量
    char *buf;                              // ★ 静态输出缓冲区（默认 16KB）
    // 复制相关（仅 replica 客户端）
    listNode *ref_repl_buf_node;            // ★ 指向 repl_buffer_blocks 中当前读取位置
    size_t ref_block_pos;                   // ★ 在当前 replBufBlock 中的读取偏移
} client;
```

**两级缓冲区设计**：

```
发送数据时优先写 c->buf（静态，16KB）
    ↓ buf 满了
写 c->reply 链表（动态，每块 16KB，无上限）
    ↓ reply_bytes 超过 hard_limit
freeClientAsync(c)
```

---

## 第 3 部分：算法/流程分析

### 3.1 `_addReplyProtoToList()`：数据写入 reply 链表

**源码**（`networking.c:338`）：

```c
// 解决什么问题：将回复数据追加到 client->reply 链表，并在每次新建块后检查 obuf 限制
void _addReplyProtoToList(client *c, list *reply_list, const char *s, size_t len) {
    listNode *ln = listLast(reply_list);
    clientReplyBlock *tail = ln? listNodeValue(ln): NULL;

    /* Append to tail string when possible. */
    if (tail) {
        size_t avail = tail->size - tail->used;
        size_t copy = avail >= len? len: avail;
        memcpy(tail->buf + tail->used, s, copy);  // ★ 先填满当前尾块
        tail->used += copy;
        s += copy;
        len -= copy;
    }
    if (len) {
        /* Create a new node, make sure it is allocated to at
         * least PROTO_REPLY_CHUNK_BYTES */
        size_t usable_size;
        size_t size = len < PROTO_REPLY_CHUNK_BYTES? PROTO_REPLY_CHUNK_BYTES: len;
        tail = zmalloc_usable(size + sizeof(clientReplyBlock), &usable_size);
        /* take over the allocation's internal fragmentation */
        tail->size = usable_size - sizeof(clientReplyBlock);  // ★ 利用 jemalloc 碎片
        tail->used = len;
        memcpy(tail->buf, s, len);
        listAddNodeTail(reply_list, tail);
        c->reply_bytes += tail->size;  // ★ 注意：计入 size（容量），不是 used（已用）

        closeClientOnOutputBufferLimitReached(c, 1);  // ★ 每次新建块后检查限制
    }
}
```

**设计决策**：
- `reply_bytes += tail->size`（而非 `tail->used`）：因为 `size` 是实际占用内存，`used` 只是逻辑数据量，用 `size` 更准确反映内存压力
- 只在**新建块**时检查限制，而非每次 `memcpy` 后：减少检查频率，避免性能损耗

---

### 3.2 `checkClientOutputBufferLimits()`：双阈值检查

**源码**（`networking.c:4237`）：

```c
// 解决什么问题：判断客户端是否超过 hard/soft 输出缓冲区限制
int checkClientOutputBufferLimits(client *c) {
    int soft = 0, hard = 0, class;
    unsigned long used_mem = getClientOutputBufferMemoryUsage(c);  // ★ 获取当前 obuf 大小

    /* For unauthenticated clients the output buffer is limited to prevent
     * them from abusing it by not reading the replies */
    if (used_mem > 1024 && authRequired(c))  // ★ 未认证客户端：超过 1KB 立即断开
        return 1;

    class = getClientType(c);
    /* For the purpose of output buffer limiting, masters are handled
     * like normal clients. */
    if (class == CLIENT_TYPE_MASTER) class = CLIENT_TYPE_NORMAL;  // ★ master 按 normal 处理

    /* Note that it doesn't make sense to set the replica clients output buffer
     * limit lower than the repl-backlog-size config */
    size_t hard_limit_bytes = server.client_obuf_limits[class].hard_limit_bytes;
    if (class == CLIENT_TYPE_SLAVE && hard_limit_bytes &&
        (long long)hard_limit_bytes < server.repl_backlog_size)
        hard_limit_bytes = server.repl_backlog_size;  // ★ slave hard_limit 不能低于 backlog 大小

    if (server.client_obuf_limits[class].hard_limit_bytes &&
        used_mem >= hard_limit_bytes)
        hard = 1;  // ★ 超过 hard_limit：立即标记
    if (server.client_obuf_limits[class].soft_limit_bytes &&
        used_mem >= server.client_obuf_limits[class].soft_limit_bytes)
        soft = 1;  // ★ 超过 soft_limit：开始计时

    /* We need to check if the soft limit is reached continuously for the
     * specified amount of seconds. */
    if (soft) {
        if (c->obuf_soft_limit_reached_time == 0) {
            c->obuf_soft_limit_reached_time = server.unixtime;
            soft = 0;  // ★ 第一次超过：记录时间，本次不断开（给客户端缓冲时间）
        } else {
            time_t elapsed = server.unixtime - c->obuf_soft_limit_reached_time;
            if (elapsed <=
                server.client_obuf_limits[class].soft_limit_seconds) {
                soft = 0;  // ★ 持续时间未到：本次不断开
            }
            // elapsed > soft_limit_seconds：soft=1，触发断开
        }
    } else {
        c->obuf_soft_limit_reached_time = 0;  // ★ 恢复正常：清零计时器
    }
    return soft || hard;  // ★ 任一触发则返回 1
}
```

**双阈值状态机**：

```
状态：NORMAL
  ↓ used_mem >= soft_limit
状态：SOFT_TIMING（obuf_soft_limit_reached_time = now）
  ↓ 持续 > soft_limit_seconds
状态：SOFT_TRIGGERED → 断开
  ↓ used_mem < soft_limit（中途恢复）
状态：NORMAL（obuf_soft_limit_reached_time = 0）

状态：NORMAL
  ↓ used_mem >= hard_limit
状态：HARD_TRIGGERED → 立即断开
```

---

### 3.3 `closeClientOnOutputBufferLimitReached()`：触发关闭

**源码**（`networking.c:4301`）：

```c
// 解决什么问题：在 obuf 超限时关闭客户端（异步或同步）
int closeClientOnOutputBufferLimitReached(client *c, int async) {
    if (!c->conn) return 0;  // ★ fake client（AOF 加载用）不处理
    serverAssert(c->reply_bytes < SIZE_MAX-(1024*64));
    /* Note that c->reply_bytes is irrelevant for replica clients
     * (they use the global repl buffers). */
    if ((c->reply_bytes == 0 && !clientTypeIsSlave(c)) ||
        c->flags & CLIENT_CLOSE_ASAP) return 0;  // ★ 已标记关闭则跳过
    if (checkClientOutputBufferLimits(c)) {
        sds client = catClientInfoString(sdsempty(),c);

        if (async) {
            freeClientAsync(c);  // ★ 异步：设置 CLIENT_CLOSE_ASAP 标志，加入 clients_to_close
            serverLog(LL_WARNING,
                      "Client %s scheduled to be closed ASAP for overcoming of output buffer limits.",
                      client);
        } else {
            freeClient(c);  // ★ 同步：立即释放（仅在 clientsCron 中调用）
            serverLog(LL_WARNING,
                      "Client %s closed for overcoming of output buffer limits.",
                      client);
        }
        sdsfree(client);
        server.stat_client_outbuf_limit_disconnections++;  // ★ 统计计数器
        return 1;
    }
    return 0;
}
```

**async=1 vs async=0 的区别**：

| 参数 | 调用场景 | 原因 |
|------|---------|------|
| `async=1` | `_addReplyProtoToList()` 中 | 此时在 addReply 调用栈中，不能立即 free client（use-after-free） |
| `async=0` | `clientsCron()` 中 | 此时在独立的 cron 循环中，可以安全地立即 free |

---

### 3.4 `getClientOutputBufferMemoryUsage()`：计算 obuf 大小

**源码**（`networking.c:4139`）：

```c
// 解决什么问题：准确计算客户端输出缓冲区占用的内存（普通客户端 vs replica 客户端不同计算方式）
size_t getClientOutputBufferMemoryUsage(client *c) {
    if (unlikely(clientTypeIsSlave(c))) {
        // ★ replica 客户端：计算从 ref_repl_buf_node 到链表尾部的所有块大小
        size_t repl_buf_size = 0;
        size_t repl_node_num = 0;
        size_t repl_node_size = sizeof(listNode) + sizeof(replBufBlock);
        if (c->ref_repl_buf_node) {
            replBufBlock *last = listNodeValue(listLast(server.repl_buffer_blocks));
            replBufBlock *cur = listNodeValue(c->ref_repl_buf_node);
            // ★ 用 repl_offset 差值计算数据量（不遍历链表，O(1)）
            repl_buf_size = last->repl_offset + last->size - cur->repl_offset;
            // ★ 用 id 差值计算节点数（O(1)）
            repl_node_num = last->id - cur->id + 1;
        }
        return repl_buf_size + (repl_node_size*repl_node_num);
    } else {
        // ★ 普通客户端：reply_bytes（链表数据）+ 链表节点开销
        size_t list_item_size = sizeof(listNode) + sizeof(clientReplyBlock);
        return c->reply_bytes + (list_item_size*listLength(c->reply));
    }
}
```

**设计决策**：replica 客户端不维护独立的 `reply_bytes`（因为共享 `repl_buffer_blocks`），所以用 `repl_offset` 差值 + `id` 差值来 O(1) 计算，避免遍历整个链表。

---

### 3.5 `feedReplicationBuffer()`：写入复制缓冲区

**源码**（`replication.c:323`，核心片段）：

```c
// 解决什么问题：将主库命令写入全局复制缓冲区，同时更新所有 replica 的引用位置
void feedReplicationBuffer(char *s, size_t len) {
    static long long repl_block_id = 0;  // ★ 全局递增 ID

    if (server.repl_backlog == NULL) return;

    while(len > 0) {
        listNode *ln = listLast(server.repl_buffer_blocks);
        replBufBlock *tail = ln ? listNodeValue(ln) : NULL;

        /* Append to tail string when possible. */
        if (tail && tail->size > tail->used) {
            // ★ 尾块有空间：直接追加，不新建块
            size_t avail = tail->size - tail->used;
            size_t copy = (avail >= len) ? len : avail;
            memcpy(tail->buf + tail->used, s, copy);
            tail->used += copy;
            s += copy; len -= copy;
            server.master_repl_offset += copy;
            server.repl_backlog->histlen += copy;
        }
        if (len) {
            // ★ 新建块：大小在 [PROTO_REPLY_CHUNK_BYTES, repl_backlog_size/16] 之间
            size_t limit = max((size_t)server.repl_backlog_size / 16, (size_t)PROTO_REPLY_CHUNK_BYTES);
            size_t size = min(max(len, (size_t)PROTO_REPLY_CHUNK_BYTES), limit);
            tail = zmalloc_usable(size + sizeof(replBufBlock), &usable_size);
            tail->size = usable_size - sizeof(replBufBlock);
            tail->refcount = 0;  // ★ 初始 refcount=0，等待 replica 引用
            tail->repl_offset = server.master_repl_offset + 1;
            tail->id = repl_block_id++;
            // ... memcpy + listAddNodeTail
            server.repl_buffer_mem += (usable_size + sizeof(listNode));

            /* For output buffer of replicas. */
            listIter li;
            listRewind(server.slaves, &li);
            while((ln = listNext(&li))) {
                client *slave = ln->value;
                if (!canFeedReplicaReplBuffer(slave)) continue;
                if (slave->ref_repl_buf_node == NULL) {
                    slave->ref_repl_buf_node = start_node;
                    slave->ref_block_pos = start_pos;
                    ((replBufBlock *)listNodeValue(start_node))->refcount++;  // ★ 引用计数 +1
                }
                // ★ 只在新建块时检查 obuf 限制（减少检查频率）
                if (add_new_block) closeClientOnOutputBufferLimitReached(slave, 1);
            }
        }
    }
}
```

**Redis 7.0 共享缓冲区架构**：

```
server.repl_buffer_blocks（全局链表）：
┌──────────────┐  ┌──────────────┐  ┌──────────────┐
│ refcount=1   │  │ refcount=0   │  │ refcount=2   │
│ id=100       │  │ id=101       │  │ id=102       │
│ offset=1000  │  │ offset=2000  │  │ offset=3000  │
└──────┬───────┘  └──────────────┘  └──────┬───────┘
       │                                    │       \
  repl_backlog                          replica_A  replica_B
  ref_repl_buf_node                  ref_repl_buf_node

trim 规则：从头部删除 refcount=0 的块
```

---

### 3.6 `freeClientAsync()`：异步关闭客户端

**源码**（`networking.c:1878`）：

```c
// 解决什么问题：在不安全的调用栈中（如 addReply 内部）安全地标记客户端待关闭
void freeClientAsync(client *c) {
    if (c->running_tid != IOTHREAD_MAIN_THREAD_ID) {
        // ★ IO 线程中：通过 enqueuePendingClientsToMainThread 转交主线程处理
        int main_thread = pthread_equal(pthread_self(), server.main_thread_id);
        if (main_thread) pauseIOThread(c->tid);
        if (!(c->io_flags & CLIENT_IO_CLOSE_ASAP)) {
            c->io_flags |= CLIENT_IO_CLOSE_ASAP;
            enqueuePendingClientsToMainThread(c, 1);
        }
        if (main_thread) resumeIOThread(c->tid);
        return;
    }

    if (c->flags & CLIENT_CLOSE_ASAP || c->flags & CLIENT_SCRIPT) return;
    c->flags |= CLIENT_CLOSE_ASAP;  // ★ 设置标志，不立即 free
    /* Replicas that was marked as CLIENT_CLOSE_ASAP should not keep the
     * replication backlog from been trimmed. */
    if (c->flags & CLIENT_SLAVE) freeReplicaReferencedReplBuffer(c);  // ★ 释放 replica 对 replBufBlock 的引用
    listAddNodeTail(server.clients_to_close, c);  // ★ 加入待关闭队列
}
```

**为什么不能立即 free**：`_addReplyProtoToList()` 调用 `closeClientOnOutputBufferLimitReached()` 时，调用栈上层还持有 `client *c` 指针，立即 `freeClient(c)` 会导致 use-after-free。

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(clientReplyBlock)` | C 程序 | 16 |
| `sizeof(replBufBlock)` | C 程序 | 40 |
| `sizeof(clientBufferLimitsConfig)` | C 程序 | 24 |
| 默认 obuf 限制值 | redis-cli CONFIG GET | slave: 256mb/64mb/60s |
| soft_limit 计时机制 | redis-cli 模拟 | obuf_soft_limit_reached_time 变化 |
| replica obuf 超限断开 | redis-cli INFO replication | connected_slaves 变化 |

### 4.2 验证结果

**Level 2：C 程序验证**

```c
// /data/workspace/redis-7.0/src/md/tmp-file/obuf/verify_obuf.c
#include <stdio.h>
#include <stdint.h>
#include <time.h>

typedef struct clientReplyBlock {
    size_t size, used;
    char buf[];
} clientReplyBlock;

typedef struct replBufBlock {
    int refcount;
    long long id;
    long long repl_offset;
    size_t size, used;
    char buf[];
} replBufBlock;

typedef struct clientBufferLimitsConfig {
    unsigned long long hard_limit_bytes;
    unsigned long long soft_limit_bytes;
    time_t soft_limit_seconds;
} clientBufferLimitsConfig;

int main() {
    printf("=== sizeof 验证 ===\n");
    printf("sizeof(clientReplyBlock)        = %zu\n", sizeof(clientReplyBlock));
    printf("sizeof(replBufBlock)            = %zu\n", sizeof(replBufBlock));
    printf("sizeof(clientBufferLimitsConfig)= %zu\n", sizeof(clientBufferLimitsConfig));
    printf("\n=== 默认限制值验证 ===\n");
    printf("slave hard_limit  = %d MB\n", 1024*1024*256 / 1024 / 1024);
    printf("slave soft_limit  = %d MB\n", 1024*1024*64  / 1024 / 1024);
    printf("slave soft_secs   = 60s\n");
    printf("pubsub hard_limit = %d MB\n", 1024*1024*32  / 1024 / 1024);
    printf("pubsub soft_limit = %d MB\n", 1024*1024*8   / 1024 / 1024);
    printf("pubsub soft_secs  = 60s\n");
    printf("normal hard_limit = 0 (unlimited)\n");
    return 0;
}
```

**实际运行结果**：

```
=== sizeof 验证 ===
sizeof(clientReplyBlock)        = 16
sizeof(replBufBlock)            = 40
sizeof(clientBufferLimitsConfig)= 24

=== 默认限制值验证 ===
slave hard_limit  = 256 MB
slave soft_limit  = 64 MB
slave soft_secs   = 60s
pubsub hard_limit = 32 MB
pubsub soft_limit = 8 MB
pubsub soft_secs  = 60s
normal hard_limit = 0 (unlimited)
```

**Level 1：redis-cli 验证**

```bash
# 验证默认配置（实际运行结果）
$ redis-cli CONFIG GET client-output-buffer-limit
1) "client-output-buffer-limit"
2) "normal 0 0 0 slave 268435456 67108864 60 pubsub 33554432 8388608 60"

# 验证 INFO clients 中的 obuf 统计
$ redis-cli INFO clients | grep -E "connected|output"
connected_clients:1
client_recent_max_output_buffer:0

# 验证 CLIENT LIST 中的 omem 字段
$ redis-cli CLIENT LIST | grep -o "omem=[0-9]*"
omem=0

# 验证 obuf 超限断开统计（在 INFO everything 的 stats 扩展段）
$ redis-cli INFO everything | grep client_output_buffer_limit
client_output_buffer_limit_disconnections:0

# PROTO_REPLY_CHUNK_BYTES 验证（server.h:164）
# #define PROTO_REPLY_CHUNK_BYTES (16*1024)  /* 16k output buffer */
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. **为什么 normal 客户端默认无限制？**
2. **slave hard_limit 为什么不能低于 repl_backlog_size？**
3. **`reply_bytes` 计入 `size` 而非 `used`，会不会导致误判？**
4. **Redis 7.0 的共享复制缓冲区如何防止 replica 落后太多导致 OOM？**
5. **`CLIENT_CLOSE_ASAP` 标志何时被清除？**
6. **`obuf_soft_limit_reached_time` 用 `server.unixtime`（秒级）而非 `mstime()`，精度够吗？**
7. **`buf`（静态缓冲区）和 `reply`（动态链表）的切换逻辑是什么？**
8. **如何监控生产环境的 obuf 溢出？**

### 5.2 解答

**Q1：为什么 normal 客户端默认无限制？**

普通客户端通常是应用程序，有正常的请求-响应模式，不会长期积压。而且 Redis 无法预知业务的合理缓冲区大小，设置过小会误杀正常客户端。生产环境建议根据业务特点手动配置。

**Q2：slave hard_limit 为什么不能低于 repl_backlog_size？**

```c
// networking.c:4257
if (class == CLIENT_TYPE_SLAVE && hard_limit_bytes &&
    (long long)hard_limit_bytes < server.repl_backlog_size)
    hard_limit_bytes = server.repl_backlog_size;
```

如果 slave obuf 限制 < backlog 大小，会出现：slave 因 obuf 超限断开 → 触发 PSYNC → backlog 中有数据 → 部分同步成功 → slave 再次因 obuf 超限断开 → 无限循环。将 hard_limit 设为至少 backlog 大小，确保 slave 能消费完 backlog 中的数据。

**Q3：`reply_bytes` 计入 `size` 而非 `used`，会不会导致误判？**

会有轻微高估（`size - used` 是预分配但未使用的空间），但这是**故意的**：`size` 反映实际内存占用（包括碎片），用 `size` 做限制更保守，能更早触发保护，防止 OOM。

**Q4：Redis 7.0 共享复制缓冲区如何防止 OOM？**

```
feedReplicationBuffer() 新建块时：
  → closeClientOnOutputBufferLimitReached(slave, 1)
  → checkClientOutputBufferLimits(slave)
  → getClientOutputBufferMemoryUsage(slave)
     = last->repl_offset + last->size - cur->repl_offset  （落后的数据量）
  → 超过 hard_limit(256MB) → freeClientAsync(slave)
  → freeReplicaReferencedReplBuffer(slave)  → refcount-- → 允许 trim
```

**Q5：`CLIENT_CLOSE_ASAP` 何时被清除？**

```c
// networking.c:1956
c->flags &= ~CLIENT_CLOSE_ASAP;
freeClient(c);  // 在 freeClientsInAsyncFreeQueue() 中，真正 free 前清除
```

**Q6：`server.unixtime`（秒级）精度够吗？**

够。soft_limit_seconds 最小有意义值是 1 秒，秒级精度完全满足。使用 `server.unixtime` 而非 `time(NULL)` 是为了避免系统调用开销（`server.unixtime` 在每次事件循环开始时更新一次）。

**Q7：`buf` 和 `reply` 的切换逻辑**

```c
// _addReplyToBufferOrList() 中：
// 1. 先尝试写 c->buf（静态缓冲区，bufpos < buf_usable_size）
// 2. buf 满了或已有 reply 数据时，写 c->reply 链表
// 发送时：先发 c->buf，再发 c->reply 链表
```

**Q8：生产环境监控**

```bash
# 1. 监控 obuf 超限断开次数（持续增长说明有问题）
# 注意：该字段在 INFO everything 的 stats 扩展段，不在 INFO stats 中
redis-cli INFO everything | grep client_output_buffer_limit_disconnections

# 2. 监控当前各客户端 obuf 大小
redis-cli CLIENT LIST | awk -F'[ =]' '{for(i=1;i<=NF;i++) if($i=="omem") print $(i+1)}' | sort -rn | head

# 3. 监控 replica 落后量
redis-cli INFO replication | grep -E "slave.*lag|repl_backlog"

# 4. 告警阈值建议
# omem > 10MB 的客户端数量 > 0 → 告警
# stat_client_outbuf_limit_disconnections 增长速率 > 1/min → 告警
```

---

## 数据结构关系图

```mermaid
classDiagram
    class client {
        +list* reply
        +unsigned long long reply_bytes
        +int bufpos
        +size_t buf_usable_size
        +char* buf
        +time_t obuf_soft_limit_reached_time
        +listNode* ref_repl_buf_node
        +size_t ref_block_pos
    }

    class clientReplyBlock {
        +size_t size
        +size_t used
        +char buf[]
    }

    class replBufBlock {
        +int refcount
        +long long id
        +long long repl_offset
        +size_t size
        +size_t used
        +char buf[]
    }

    class replBacklog {
        +listNode* ref_repl_buf_node
        +size_t unindexed_count
        +rax* blocks_index
        +long long histlen
        +long long offset
    }

    class clientBufferLimitsConfig {
        +unsigned long long hard_limit_bytes
        +unsigned long long soft_limit_bytes
        +time_t soft_limit_seconds
    }

    class redisServer {
        +list* repl_buffer_blocks
        +size_t repl_buffer_mem
        +replBacklog* repl_backlog
        +clientBufferLimitsConfig client_obuf_limits[3]
        +list* clients_to_close
    }

    client "1" --> "0..*" clientReplyBlock : reply链表
    client "1" --> "0..1" replBufBlock : ref_repl_buf_node（replica专用）
    redisServer "1" --> "0..*" replBufBlock : repl_buffer_blocks链表
    redisServer "1" --> "1" replBacklog : repl_backlog
    redisServer "1" --> "3" clientBufferLimitsConfig : client_obuf_limits
    replBacklog "1" --> "1" replBufBlock : ref_repl_buf_node
```

---

## 总结

### 7.1 数据结构层面

1. **两级输出缓冲区**：`c->buf`（静态 16KB，优先使用）+ `c->reply` 链表（动态，无上限），静态缓冲区避免了小回复的链表分配开销
2. **`clientReplyBlock` 利用 jemalloc 碎片**：`zmalloc_usable` 获取实际分配大小，`size = usable_size - sizeof(clientReplyBlock)`，将内部碎片也用于存储数据
3. **Redis 7.0 共享复制缓冲区**：`replBufBlock` 通过 `refcount` 被所有 replica 和 backlog 共享，彻底消除了 Redis 6.x 中 backlog 和 replica 输出缓冲区的双重内存占用
4. **`replBufBlock.id` 的 O(1) 计算**：用 `last->id - cur->id + 1` 计算节点数，用 `last->repl_offset + last->size - cur->repl_offset` 计算数据量，避免遍历链表
5. **`clientBufferLimitsConfig` 按类型分级**：normal/slave/pubsub 三种类型有不同的默认限制，反映了不同客户端的流量特征

### 7.2 算法层面

1. **双阈值 + 状态机**：hard_limit 立即断开，soft_limit 持续超过 N 秒才断开，`obuf_soft_limit_reached_time` 记录首次超过时间，中途恢复则清零，避免误杀瞬时流量峰值
2. **异步关闭防 use-after-free**：`addReply` 调用栈中只能 `freeClientAsync()`（设置 `CLIENT_CLOSE_ASAP` + 加入 `clients_to_close`），真正的 `freeClient()` 在 `freeClientsInAsyncFreeQueue()` 中执行
3. **只在新建块时检查限制**：`_addReplyProtoToList()` 和 `feedReplicationBuffer()` 都只在 `add_new_block=1` 时调用 `closeClientOnOutputBufferLimitReached()`，减少检查频率
4. **slave hard_limit 下限保护**：`hard_limit_bytes = max(config_hard_limit, repl_backlog_size)`，防止 slave 因 obuf 超限断开后无法通过 PSYNC 恢复，陷入全量同步死循环
5. **两个检查时机互补**：实时检查（`addReply` 时，async=1）+ 定时检查（`clientsCron` 每 100ms，async=0），实时检查捕获突发，定时检查处理 soft_limit 超时
