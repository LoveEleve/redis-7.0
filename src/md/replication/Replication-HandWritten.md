# Redis 主从复制手写笔记

> 这不是教程，是我自己啃 Redis 主从复制源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——为什么需要主从复制？

### 我最开始的问题

我第一次接触 Redis 主从复制的时候，脑子里只有一个问题：

> **Redis 不是单机就能跑得很快吗？为什么还需要主从？**

这个问题问对了。我后来才明白，主从复制解决的不是"快不快"的问题，而是"挂了怎么办"和"一台机器扛不住怎么办"的问题。

### 单机 Redis 的三个死穴

我在生产环境里用过单机 Redis，踩过三个坑：

**第一个死穴：单点故障**

```
主节点宕机 → 服务不可用 → 所有请求失败
```

没有备份，一台机器挂了，整个服务就挂了。

**第二个死穴：读写瓶颈**

```
单机 QPS 有上限（约 10 万/秒）
所有读写都打到一台机器
无法水平扩展
```

**第三个死穴：数据安全**

```
单机数据只有一份
磁盘故障 → 数据永久丢失
```

### 我推导出来的解法

既然一台机器不够，那就多台机器一起扛。

最朴素的方案：**一台主节点处理写请求，多台从节点复制主节点的数据，处理读请求**。

```
主节点（Master）：处理所有写请求
从节点（Slave）：复制主节点数据，处理读请求

→ 读写分离：从节点分担读压力
→ 高可用基础：主节点故障时，从节点可晋升（Sentinel/Cluster 实现）
→ 数据安全：数据有多份副本
```

但这里立刻有一个问题：**从节点怎么"复制"主节点的数据？**

我想了几个方案：

**方案1：从节点定期拉取全量数据**

每隔一段时间，从节点把主节点的所有数据拉过来，覆盖本地数据。

问题：如果数据有几十 GB，每次全量拉取代价太大，而且拉取期间数据不一致。

**方案2：主节点推送每条写命令**

主节点每执行一条写命令，就把这条命令发给所有从节点，从节点重放这条命令。

问题：从节点第一次连接时，没有任何数据，需要先同步全量数据。

**我没想到的：两种方案结合**

Redis 的解法是：
- **首次连接**：全量同步（传 RDB 快照）
- **正常运行**：命令传播（推送每条写命令）
- **断线重连**：部分同步（只补发断线期间的命令）

这就是 Redis 主从复制的三种场景。

| 场景 | 机制 | 说明 |
|------|------|------|
| 首次连接 | **全量同步** | 主节点生成 RDB，传输给从节点 |
| 断线重连 | **部分同步** | 从节点发送上次同步位置，主节点补发缺失数据 |
| 正常运行 | **命令传播** | 主节点每次写命令后，实时发给从节点 |

---

## 第一天：搞懂全量同步——第一次连接发生了什么？

### 我以为全量同步传的是 AOF 文件

我最开始以为，全量同步就是把 AOF 文件发给从节点，从节点重放所有命令。

结果我去看源码，发现传的是 **RDB 文件**。

我当时的反应是：**为什么不用 AOF？**

AOF 文件记录的是所有历史操作，可能有几十 GB。而且 AOF 需要逐条重放命令，速度慢。

RDB 是内存快照，文件更小（压缩后），加载时直接反序列化对象，速度快 10 倍以上。

**所以全量同步传的是 RDB 文件。**

### 全量同步的完整流程

```mermaid
sequenceDiagram
    participant S as 从节点
    participant M as 主节点

    S->>M: PING（检查连接）
    M->>S: PONG
    S->>M: AUTH password（如果有密码）
    S->>M: REPLCONF listening-port 6380
    S->>M: REPLCONF capa psync2
    S->>M: PSYNC ? -1（第一次，不知道 replid）

    Note over M: 触发 BGSAVE，生成 RDB
    M->>S: +FULLRESYNC replid offset

    Note over M: RDB 生成完成
    M->>S: RDB 文件（二进制流）

    Note over S: 清空本地数据，加载 RDB
    Note over M: 同时：把 RDB 传输期间的新命令缓存在 repl_buffer

    M->>S: 传输期间积累的命令（backlog）
    Note over S: 应用 backlog 命令，与主节点同步
    Note over M,S: 进入命令传播阶段
```

### 我当时没想到的：BGSAVE 复用

我以为每个从节点请求全量同步，主节点都会触发一次 BGSAVE。

结果我去看源码，发现主节点会**复用已有的 BGSAVE**：

```
场景：从节点 A 和从节点 B 同时请求全量同步

朴素方案：触发两次 BGSAVE，生成两份 RDB，传输两次
Redis 的做法：只触发一次 BGSAVE，两个从节点共享同一次 RDB 传输
```

这个设计在主节点重启后特别有用——所有从节点同时重连，只需要一次 BGSAVE。

### 源码：`syncCommand()`（`replication.c`）

```c
// replication.c
// 解决什么问题：处理从节点的 PSYNC 请求，决定全量同步还是部分同步
void syncCommand(client *c) {
    /* ★ 已经是从节点：不允许重复 SYNC */
    if (c->flags & CLIENT_SLAVE) return;

    /* ★ 检查是否可以部分同步（PSYNC replid offset） */
    if (!strcasecmp(c->argv[0]->ptr, "psync")) {
        /* ★ masterTryPartialResynchronization：
         *   检查从节点的 replid 和 offset 是否在 backlog 范围内
         *   如果可以：发送 +CONTINUE，从 backlog 补发数据
         *   如果不可以：返回 C_ERR，继续走全量同步 */
        if (masterTryPartialResynchronization(c, 0) == C_OK) {
            server.stat_sync_partial_ok++;
            return;  // ★ 部分同步成功，直接返回
        } else {
            /* ★ 部分同步失败：继续走全量同步 */
            char *master_replid = c->argv[1]->ptr;
            if (master_replid[0] != '?')
                server.stat_sync_partial_err++;
        }
    } else {
        /* ★ 旧版 SYNC 命令（Redis 2.8 之前）：强制全量同步 */
        c->flags |= CLIENT_PRE_PSYNC;
    }

    /* ★ 全量同步：触发 BGSAVE */
    server.stat_sync_full++;
    c->replstate = SLAVE_STATE_WAIT_BGSAVE_START;

    /* ★ 检查是否已有 BGSAVE 在进行（可以复用） */
    if (server.rdb_child_pid != -1) {
        /* ★ 已有 BGSAVE：检查是否可以复用（同样是为了复制目的的 BGSAVE）
         *   如果可以复用：直接等待这次 BGSAVE 完成，不重新触发 */
        client *slave;
        listNode *ln;
        listIter li;
        listRewind(server.slaves, &li);
        while ((ln = listNext(&li))) {
            slave = ln->value;
            if (slave->replstate == SLAVE_STATE_WAIT_BGSAVE_END) break;
        }
        if (ln && ((c->slave_capa & slave->slave_capa) == slave->slave_capa)) {
            /* ★ 复用：把这个从节点加入等待队列，共享同一次 BGSAVE 结果 */
            copyReplicaOutputBuffer(c, slave);
            c->replstate = SLAVE_STATE_WAIT_BGSAVE_END;
            serverLog(LL_NOTICE, "Waiting for end of BGSAVE for SYNC");
        } else {
            serverLog(LL_NOTICE, "Can't attach the replica to the current BGSAVE. "
                "Waiting for next BGSAVE for SYNC");
        }
    } else if (server.aof_child_pid != -1) {
        /* ★ 有 BGREWRITEAOF 在进行：等它完成再触发 BGSAVE */
        serverLog(LL_NOTICE, "No BGSAVE in progress, but an AOF rewrite is active. "
            "BGSAVE for replication delayed");
    } else {
        /* ★ 没有子进程：立即触发 BGSAVE */
        if (server.repl_diskless_sync && (c->slave_capa & SLAVE_CAPA_EOF) &&
            server.repl_diskless_sync_delay)
        {
            /* ★ 无盘复制（diskless）：不生成 RDB 文件，直接通过 socket 传输
             *   等待 repl_diskless_sync_delay 秒，让更多从节点加入，共享一次传输 */
            serverLog(LL_NOTICE, "Delay next BGSAVE for diskless SYNC");
        } else {
            startBgsaveForReplication(c->slave_capa, c->slave_req);
        }
    }

    /* ★ 将从节点加入 server.slaves 列表 */
    listAddNodeTail(server.slaves, c);
    c->flags |= CLIENT_SLAVE;
}
```

---

## 第二天：搞懂部分同步——断线重连为什么不需要全量同步？

### 我踩的坑：以为断线重连一定要全量同步

我最开始以为，从节点断线重连后，必须重新全量同步——毕竟断线期间主节点的数据变了。

结果我去看源码，发现 Redis 有一套**部分同步（PSYNC）**机制，断线时间不长的话，只需要补发断线期间的命令。

我当时的反应是：**这怎么可能？主节点怎么知道从节点断线期间错过了哪些命令？**

### 关键设计：replid + offset + backlog

我去看源码，发现 Redis 维护了三个关键状态：

```
replid：主节点的唯一身份标识（40 字节随机字符串）
         每次主节点重启或晋升时重新生成

offset：复制偏移量（主节点已发送的字节数）
         每发送一个字节，offset + 1

backlog：复制积压缓冲区（默认 1MB 的环形缓冲区）
          保存最近发送的命令数据
          offset 超出 backlog 范围时，旧数据被覆盖
```

**断线重连时的判断逻辑**：

```
从节点发送：PSYNC <master_replid> <master_repl_offset>
主节点检查：
  1. replid 匹配吗？（确认是同一个主节点）
  2. offset 在 backlog 范围内吗？（确认能补发）
如果都满足：部分同步（发送 backlog 中 offset 之后的数据）
否则：全量同步
```

### 我没想到的：为什么有两个 replid？

我以为主节点只有一个 replid。

结果我去看源码，发现有 `replid` 和 `replid2` 两个。

我当时的反应是：**为什么要两个？**

```
场景：主节点 A 故障，从节点 B 晋升为新主节点

晋升后：
  B 生成新的 replid（B 的身份）
  B 保存旧的 replid（A 的身份）→ replid2

其他从节点 C 重连时：
  C 发送：PSYNC <A的replid> <offset>
  B 检查：replid2 == A的replid ✅，offset 在 backlog 范围内 ✅
  → 部分同步成功！

如果没有 replid2：
  C 发送 A 的 replid，B 不认识 → 全量同步
  所有从节点都要全量同步 → 全量同步风暴
```

**replid2 的本质**：主节点切换时，保留旧主节点的身份，让旧从节点仍能部分同步，避免全量同步风暴。

### 源码：`masterTryPartialResynchronization()`（`replication.c`）

```c
// replication.c
// 解决什么问题：判断是否可以部分同步，如果可以则发送 +CONTINUE 和缺失数据
int masterTryPartialResynchronization(client *c, int read_replid) {
    long long psync_offset;
    char *master_replid = c->argv[1]->ptr;

    /* ★ 解析从节点发来的 offset */
    if (getLongLongFromObjectOrReply(c, c->argv[2], &psync_offset, NULL) != C_OK)
        goto need_full_resync;

    /* ★ 检查 replid 是否匹配（当前 replid 或旧 replid2） */
    if (strcasecmp(master_replid, server.replid) &&
        (strcasecmp(master_replid, server.replid2) ||
         psync_offset > server.second_replid_offset))
    {
        /* ★ replid 不匹配：需要全量同步
         *   可能原因：从节点之前连的是不同的主节点 */
        if (master_replid[0] != '?') {
            serverLog(LL_NOTICE, "Partial resynchronization not accepted: "
                "Replication ID mismatch (Replica asked for '%s', my "
                "replication IDs are '%s' and '%s')",
                master_replid, server.replid, server.replid2);
        }
        goto need_full_resync;
    }

    /* ★ 检查 offset 是否在 backlog 范围内 */
    if (!server.repl_backlog ||
        psync_offset < server.repl_backlog->offset ||
        psync_offset > (server.repl_backlog->offset + (long long)server.repl_backlog->histlen))
    {
        /* ★ offset 超出 backlog 范围：需要全量同步
         *   可能原因：断线时间太长，backlog 已经被覆盖 */
        serverLog(LL_NOTICE,
            "Unable to partial resync with replica %s for lack of backlog "
            "(Replica request was: %lld).", replicationGetSlaveName(c), psync_offset);
        if (psync_offset > server.master_repl_offset) {
            serverLog(LL_WARNING,
                "Warning: replica %s tried to PSYNC with an offset that is greater "
                "than the master replication offset.", replicationGetSlaveName(c));
        }
        goto need_full_resync;
    }

    /* ★ 可以部分同步！ */
    c->flags |= CLIENT_SLAVE;
    c->replstate = SLAVE_STATE_ONLINE;
    c->repl_ack_time = server.unixtime;
    c->repl_start_cmd_stream_on_ack = 0;
    listAddNodeTail(server.slaves, c);

    /* ★ 发送 +CONTINUE 响应（告知从节点可以部分同步） */
    char buf[128];
    int buflen;
    if (c->slave_capa & SLAVE_CAPA_PSYNC2) {
        buflen = snprintf(buf, sizeof(buf), "+CONTINUE %s\r\n", server.replid);
    } else {
        buflen = snprintf(buf, sizeof(buf), "+CONTINUE\r\n");
    }
    if (connWrite(c->conn, buf, buflen) != buflen) {
        freeClientAsync(c);
        return C_OK;
    }

    /* ★ 从 backlog 补发缺失的数据 */
    long long psync_len = addReplyReplicationBacklog(c, psync_offset);
    serverLog(LL_NOTICE,
        "Partial resynchronization request from %s accepted. "
        "Sending %lld bytes of backlog starting from offset %lld.",
        replicationGetSlaveName(c), psync_len, psync_offset);

    refreshGoodSlavesCount();
    return C_OK;

need_full_resync:
    return C_ERR;
}
```

**我当时觉得最妙的设计**：`goto need_full_resync` 的用法。三个检查条件（replid 不匹配、offset 超范围、backlog 为空），任何一个失败都跳到同一个出口，代码非常清晰。

---

## 第三天：搞懂命令传播——正常运行时怎么同步？

### 我以为每个从节点有独立的缓冲区

我最开始以为，主节点给每个从节点维护一个独立的输出缓冲区，写命令时复制 N 份（N = 从节点数量）。

结果我去看 Redis 7.0 的源码，发现引入了**共享 replication buffer**：

```
旧方案（Redis 7.0 之前）：
  每个从节点有独立的 client.buf（输出缓冲区）
  写命令时复制 N 份，内存占用 = 命令大小 × 从节点数量

新方案（Redis 7.0）：
  repl_buffer_blocks：链表，存储最近的命令数据块
  每个从节点只保存一个指针（ref_repl_buf_node），指向它还没发送的位置
  所有从节点共享同一份数据，通过引用计数管理生命周期
  内存占用 = 命令大小 × 1（无论多少个从节点）
```

**为什么 Redis 7.0 才改？**

因为这个改动涉及整个复制缓冲区的生命周期管理，引用计数的实现比较复杂。旧方案虽然浪费内存，但实现简单。

### 源码：`replicationFeedSlaves()`（`replication.c`）

```c
// replication.c
// 解决什么问题：将写命令追加到 replication buffer，供所有从节点消费
void replicationFeedSlaves(list *slaves, int dictid, robj **argv, int argc) {
    listNode *ln;
    listIter li;
    int j, len;
    char llstr[LONG_STR_SIZE];

    /* ★ 没有从节点且没有 backlog：直接返回（快速路径）
     *   大多数单机部署走这里，几乎零开销 */
    if (server.repl_backlog == NULL && listLength(slaves) == 0) return;

    /* ★ 如果当前数据库不是上次复制的数据库，先发 SELECT 命令
     *   为什么？从节点需要知道命令在哪个 db 上执行 */
    if (server.slaveseldb != dictid) {
        robj *selectcmd;
        if (dictid >= 0 && dictid < PROTO_SHARED_SELECT_CMDS) {
            selectcmd = shared.select[dictid];
        } else {
            selectcmd = createObject(OBJ_STRING,
                sdscatprintf(sdsempty(), "select %d\r\n", dictid));
        }
        replicationFeedSlavesFromMasterStream(slaves,
            selectcmd->ptr, sdslen(selectcmd->ptr));
        server.slaveseldb = dictid;
    }

    /* ★ 将命令序列化为 RESP 格式，追加到 replication buffer
     *   序列化格式：*argc\r\n$len\r\narg\r\n...
     *   追加到 server.repl_buffer_blocks 链表
     *   更新 server.master_repl_offset */
    // ... 序列化逻辑
}
```

**我当时没想到的细节**：`replicationFeedSlaves()` 的快速路径——`repl_backlog == NULL && listLength(slaves) == 0` 时直接返回。这意味着没有从节点的情况下，每次写操作的额外开销只是两次判断，几乎为零。

---

## 第四天：搞懂数据结构——复制状态存在哪里？

### 我以为复制状态是全局的

我最开始以为，复制状态存在某个全局结构里。

结果我去看源码，发现复制状态分散在两个地方：
- **`server` 结构体**：主节点视角的状态（replid、offset、backlog、从节点列表）
- **`client` 结构体**：每个从节点连接的状态（replstate、repl_offset、ref_repl_buf_node）

### 先推导需要什么字段

```
主节点需要：
  自己的身份标识 → server.replid（40字节随机字符串）
  旧身份标识（主节点切换时保留）→ server.replid2
  已发送的字节数 → server.master_repl_offset
  最近命令的缓冲区 → server.repl_backlog（环形缓冲区）
  所有从节点的连接 → server.slaves（链表）

每个从节点连接需要：
  当前同步状态 → client.replstate（握手中/等待BGSAVE/在线）
  从节点已确认的 offset → client.repl_ack_offset
  从节点在共享缓冲区中的位置 → client.ref_repl_buf_node
  从节点的能力标志 → client.slave_capa（是否支持 PSYNC2、EOF 等）
```

### `replBacklog`：复制积压缓冲区

```c
// server.h（replBacklog 结构体）
// 解决什么问题：保存最近的命令数据，供断线重连的从节点部分同步
typedef struct replBacklog {
    char *ref_repl_buf_node;  /* ★ 指向 repl_buffer_blocks 链表中
                               *   backlog 起始位置的节点
                               *   backlog 的数据实际存在共享缓冲区里 */
    size_t unindexed_count;   /* ★ 还没有建立索引的数据量
                               *   用于决定何时建立 backlog 索引 */
    rax *blocks_index;        /* ★ backlog 的索引（基数树）
                               *   key = repl offset，value = 对应的 block 节点
                               *   用于快速定位某个 offset 对应的数据块 */
    long long histlen;        /* ★ backlog 中有效数据的长度（字节）
                               *   histlen <= repl-backlog-size（默认 1MB） */
    long long offset;         /* ★ backlog 中第一个字节对应的 repl offset
                               *   用于判断从节点的 offset 是否在 backlog 范围内 */
} replBacklog;
```

**backlog 的范围判断**：

```
backlog 覆盖的 offset 范围：
  [backlog->offset, backlog->offset + backlog->histlen)

从节点的 psync_offset 必须在这个范围内，才能部分同步
如果 psync_offset < backlog->offset：断线太久，backlog 已被覆盖 → 全量同步
如果 psync_offset > master_repl_offset：从节点的 offset 比主节点还大（异常）→ 全量同步
```

### `replBufBlock`：共享复制缓冲区的数据块

```c
// server.h（replBufBlock 结构体）
// 解决什么问题：存储命令数据，供所有从节点共享消费
typedef struct replBufBlock {
    int refcount;             /* ★ 引用计数：有多少个从节点还没消费这个块
                               *   refcount = 0 时释放内存
                               *   backlog 本身也算一个引用 */
    long long id;             /* ★ 块的唯一 ID（单调递增）
                               *   用于 backlog 索引的 key */
    long long repl_offset;    /* ★ 这个块第一个字节对应的 repl offset
                               *   用于定位从节点需要从哪里开始读 */
    size_t size;              /* ★ 块的总容量（字节） */
    size_t used;              /* ★ 块中已使用的字节数
                               *   used <= size */
    char buf[];               /* ★ 实际数据（柔性数组）
                               *   命令的 RESP 格式序列化数据 */
} replBufBlock;
```

**引用计数的生命周期**：

```
创建时：refcount = 1（backlog 持有一个引用）
从节点开始消费这个块时：refcount++
从节点消费完这个块时：refcount--
backlog 不再需要这个块时：refcount--
refcount == 0：释放内存
```

---

## 第五天：把所有东西串起来——一次完整的主从同步

### 我想搞清楚的问题

我想知道：从从节点启动，到最终和主节点保持实时同步，Redis 内部到底发生了什么？

### 完整时间线

```
初始状态：主节点 M（6379），从节点 S（6380）

T=0s    从节点启动，配置 replicaof 127.0.0.1 6379
        → replicationCron() 检测到需要连接主节点
        → connectWithMaster()：建立 TCP 连接
        ↓
T=0s+   握手阶段：
        S → M: PING
        M → S: PONG
        S → M: REPLCONF listening-port 6380
        S → M: REPLCONF capa psync2
        S → M: PSYNC ? -1（第一次，replid 未知）
        ↓
T=0s+   主节点处理 PSYNC：
        → masterTryPartialResynchronization：replid="?" → 全量同步
        → 触发 BGSAVE（或复用已有的 BGSAVE）
        M → S: +FULLRESYNC <replid> <offset>
        ↓
T=2s    BGSAVE 完成，RDB 文件生成
        M → S: RDB 文件（二进制流，带长度前缀）
        ↓
T=2s+   从节点接收 RDB：
        → 清空本地所有数据
        → 加载 RDB（反序列化所有 key-value）
        → 记录 master_replid = M 的 replid
        → 记录 master_repl_offset = RDB 对应的 offset
        ↓
T=2s+   主节点发送 backlog（RDB 传输期间的新命令）
        从节点应用 backlog 命令
        ↓
T=2s+   进入命令传播阶段：
        M 每次写命令 → replicationFeedSlaves() → 追加到 repl_buffer_blocks
        → 从节点的 ref_repl_buf_node 指针推进
        → 从节点消费数据，应用命令

T=10s   从节点断线（网络故障）
        主节点：继续处理写请求，命令追加到 repl_buffer_blocks

T=11s   从节点重连：
        S → M: PSYNC <master_replid> <master_repl_offset>
        M: masterTryPartialResynchronization
          → replid 匹配 ✅
          → offset 在 backlog 范围内 ✅（只断了 1 秒）
          → 部分同步！
        M → S: +CONTINUE <replid>
        M → S: backlog 中 offset 之后的数据（约 1 秒的命令）
        ↓
        恢复命令传播阶段
```

### 验证：用 redis-cli 观察主从同步

```bash
# 启动主节点
$ ./src/redis-server --port 6379 --loglevel debug --save ""

# 启动从节点
$ ./src/redis-server --port 6380 --replicaof 127.0.0.1 6379 --loglevel debug --save ""

# 观察主节点日志（全量同步触发）
# [master] Replica 127.0.0.1:6380 asks for synchronization
# [master] Starting BGSAVE for SYNC with target: disk
# [master] Background saving started by pid 12345
# [master] Background saving terminated with success
# [master] Synchronization with replica 127.0.0.1:6380 succeeded

# 在主节点写入数据
$ ./src/redis-cli -p 6379 SET foo bar

# 在从节点读取（验证同步成功）
$ ./src/redis-cli -p 6380 GET foo
"bar"   ← ✅ 同步成功

# 查看复制状态
$ ./src/redis-cli -p 6379 INFO replication
# role:master
# connected_slaves:1
# slave0:ip=127.0.0.1,port=6380,state=online,offset=196,lag=0
# master_replid:xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
# master_repl_offset:196
# repl_backlog_active:1
# repl_backlog_size:1048576
# repl_backlog_first_byte_offset:1
# repl_backlog_histlen:196
```

---

## 总结：三个最重要的设计决策

| 决策 | 原因 | 源码位置 |
|------|------|---------|
| 全量同步传 RDB 而非 AOF | RDB 加载速度快 10 倍以上，文件更小 | `replication.c syncCommand` |
| 两个 replid（replid + replid2） | 主节点切换后，旧从节点仍能部分同步，避免全量同步风暴 | `replication.c masterTryPartialResynchronization` |
| 共享 replication buffer（7.0 新特性） | N 个从节点共享一份数据，内存节省 N 倍 | `replication.c replicationFeedSlaves` |

### 两个最容易忽略的细节

1. **BGSAVE 复用**：多个从节点同时请求全量同步时，主节点只触发一次 BGSAVE，所有从节点共享同一次 RDB 传输
2. **backlog 大小限制**：默认 1MB（`repl-backlog-size`），断线时间过长会导致 backlog 被覆盖，强制全量同步

### 想深入看源码？

- 完整数据结构字段分析（6项标准）→ [`Replication-Complete.md`](./Replication-Complete.md) 第1部分
- `replBufBlock` 共享缓冲区详解 → `Replication-Complete.md` 第1.2节
- GDB 验证数据（replid/offset/backlog 状态）→ `Replication-Complete.md` 第3部分
