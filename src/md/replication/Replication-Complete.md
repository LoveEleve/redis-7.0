# 主从复制（replication.c）完整分析

> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理

### 0.1 本质

Redis 主从复制的本质是：**主节点将写命令序列化为 RESP 协议流，通过 `repl_buffer_blocks` 链表在主节点内存中缓存，从节点通过 TCP 长连接消费这个流，保持与主节点数据一致。**

### 0.2 为什么需要主从复制

单机 Redis 存在三个核心问题：
1. **单点故障**：主节点宕机，服务不可用
2. **读写瓶颈**：单机 QPS 有上限，无法水平扩展读
3. **数据安全**：单机数据丢失无法恢复

主从复制解决了这三个问题：从节点提供读服务（读写分离），主节点故障时从节点可晋升为主节点（高可用基础），数据有多份副本（数据安全）。

### 0.3 怎么解决

Redis 采用**异步复制 + 增量补偿**策略：

| 场景 | 机制 | 说明 |
|------|------|------|
| 首次连接 | **全量同步**（Full Resync） | 主节点 BGSAVE 生成 RDB，传输给从节点 |
| 断线重连 | **部分同步**（Partial Resync） | 从节点发送 PSYNC replid offset，主节点从 backlog 补发缺失数据 |
| 正常运行 | **命令传播**（Command Propagation） | 主节点每次写命令后，将 RESP 格式命令写入 replication buffer |

### 0.4 为什么这样设计

**为什么用异步复制而非同步复制？**  
同步复制要求每次写命令等待所有从节点确认，延迟不可接受。Redis 选择异步复制，用 `WAIT` 命令提供可选的同步语义。

**为什么需要 replid（复制 ID）？**  
断线重连时，从节点需要证明"我之前跟你同步过"。replid 是主节点的唯一身份标识，从节点持有 replid + offset，主节点验证后决定是否可以部分同步。

**为什么有两个 replid（replid + replid2）？**  
主节点故障切换后，新主节点有新 replid，但旧从节点持有旧 replid。replid2 保存旧 replid，允许旧从节点在切换后仍能部分同步，避免全量同步风暴。

**为什么 replication buffer 用链表而非环形缓冲区？**  
Redis 7.0 重构了 replication buffer：旧版本每个从节点有独立的输出缓冲区，内存浪费严重（N 个从节点 = N 份相同数据）。新版本用 `repl_buffer_blocks` 链表，所有从节点和 backlog 共享同一份数据，通过引用计数管理生命周期。

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 涉及的数据结构清单

| 结构 | 所在文件 | 作用 |
|------|---------|------|
| `replBacklog` | `server.h:1072` | 复制积压缓冲区索引，指向 repl_buffer_blocks 中的某个节点 |
| `replBufBlock` | `server.h:895` | 复制缓冲区数据块，链表节点，被多个从节点和 backlog 共享 |
| `client`（从节点视角） | `server.h:1127` | 从节点在主节点侧的表示，含 replstate/reploff/ref_repl_buf_node |
| `repl_state`（枚举） | `server.h:396` | 从节点自身的复制状态机（14 个状态） |
| `SLAVE_STATE_*`（宏） | `server.h:428` | 从节点在主节点侧的状态（5 个状态） |
| `redisServer`（复制相关字段） | `server.h:1751` | 主节点全局复制状态：replid/offset/backlog/slaves 列表 |

### 1.2 `replBufBlock`：复制缓冲区数据块

**问题推导**：主节点需要将写命令发给 N 个从节点。最朴素的方案是每个从节点维护一个独立的输出缓冲区，但这样 N 个从节点就有 N 份相同数据，内存浪费 N 倍。更好的方案是所有从节点共享同一份数据，用引用计数管理生命周期。

```c
// server.h:895
typedef struct replBufBlock {
    int refcount;           /* ★ 引用计数：有多少个从节点/backlog 引用这个块 */
    long long id;           /* ★ 单调递增 ID，用于调试和索引 */
    long long repl_offset;  /* ★ 这个块第一个字节对应的 master_repl_offset */
    size_t size, used;      /* ★ 块总容量 / 已使用字节数 */
    char buf[];             /* ★ 柔性数组：实际数据（RESP 格式命令流） */
} replBufBlock;
```

**sizeof**：`sizeof(replBufBlock)` = 4（int）+ 4（padding）+ 8 + 8 + 8 + 8 = **40 字节**（不含 buf[]）

**创建位置**：`feedReplicationBuffer()` 中，当最后一个块空间不足时，`zmalloc_usable()` 分配新块并追加到 `server.repl_buffer_blocks` 链表尾部。

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------|
| `refcount` | 创建时=0；从节点/backlog 引用时 `++`；走到下一块时 `--` | `0 ~ N+1`（N=从节点数） | `incrementalTrimReplicationBacklog()` 判断是否可以释放 |
| `repl_offset` | 创建时设为 `server.master_repl_offset + 1` | 单调递增 | `masterTryPartialResynchronization()` 二分查找 |
| `size/used` | 创建时 size=分配大小；每次写入后 used++ | `0 ~ size` | `feedReplicationBuffer()` 判断是否还有空间 |

**值域图**：

```
repl_buffer_blocks 链表：
┌──────────────┐    ┌──────────────┐    ┌──────────────┐
│ refcount=1   │───▶│ refcount=0   │───▶│ refcount=2   │
│ offset=1000  │    │ offset=2000  │    │ offset=3000  │
│ used=1000    │    │ used=1000    │    │ used=500     │
└──────────────┘    └──────────────┘    └──────────────┘
       ▲                                    ▲       ▲
       │                                   /         \
  repl_backlog                        Replica_A    Replica_B
  (ref_repl_buf_node)              (ref_repl_buf_node)

refcount=0 的块可以被 trim（从链表头部删除）
```

**设计决策**：块大小限制在 `[PROTO_REPLY_CHUNK_BYTES, repl_backlog_size/16]` 之间，避免块太小（频繁分配）或太大（trim 时浪费）。

### 1.3 `replBacklog`：复制积压缓冲区索引

**问题推导**：从节点断线重连时，需要从某个 offset 开始补发数据。主节点需要知道：(1) 这个 offset 对应的数据还在不在内存里；(2) 如果在，从哪个 `replBufBlock` 开始发。`replBacklog` 就是这个索引结构。

```c
// server.h:1072
typedef struct replBacklog {
    listNode *ref_repl_buf_node; /* ★ 指向 repl_buffer_blocks 中 backlog 开始的节点
                                  *   即"最老的还未被 trim 的数据"的位置 */
    size_t unindexed_count;      /* ★ 自上次建索引以来新增的块数，用于触发建索引 */
    rax *blocks_index;           /* ★ offset → listNode* 的 Radix Tree 索引
                                  *   加速 PSYNC 时的 offset 查找 */
    long long histlen;           /* ★ backlog 中实际保存的数据字节数 */
    long long offset;            /* ★ backlog 第一个字节对应的 master_repl_offset
                                  *   即"最老数据的起始 offset" */
} replBacklog;
```

**sizeof**：`sizeof(replBacklog)` = 8 + 8 + 8 + 8 + 8 = **40 字节**

**创建位置**：`createReplicationBacklog()`，在第一个从节点连接时创建（`syncCommand()` 中）。

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------|
| `ref_repl_buf_node` | 创建时=NULL；第一次写入数据时指向第一个块 | `listNode*` | `addReplyReplicationBacklog()` 遍历发送 |
| `histlen` | 每次 `feedReplicationBuffer()` 写入时 `+= copy` | `0 ~ repl_backlog_size` | `masterTryPartialResynchronization()` 判断 offset 是否在范围内 |
| `offset` | 创建时=`master_repl_offset+1`；trim 时更新 | 单调递增 | `masterTryPartialResynchronization()` 判断 `psync_offset >= offset` |
| `blocks_index` | `createReplicationBacklogIndex()` 每隔若干块建一次 | `rax*` | `addReplyReplicationBacklog()` 快速定位起始块 |

**PSYNC offset 范围判断**：

```
backlog 有效范围：[offset, offset + histlen)
                  ↑                    ↑
              最老数据              最新数据
              (trim 边界)         (master_repl_offset)

psync_offset 必须在此范围内才能部分同步
```

### 1.4 `client` 结构体中的复制相关字段

从节点在主节点侧表现为一个特殊的 `client` 对象（`flags & CLIENT_SLAVE`）：

```c
// server.h:1127（精选复制相关字段）
typedef struct client {
    // ...
    int replstate;              /* ★ 从节点在主节点侧的状态（SLAVE_STATE_* 宏） */
    int repl_start_cmd_stream_on_ack; /* ★ 收到第一个 ACK 后才开始发命令流（diskless 场景） */
    int repldbfd;               /* ★ 全量同步时 RDB 文件的 fd */
    off_t repldboff;            /* ★ 已发送的 RDB 字节数 */
    off_t repldbsize;           /* ★ RDB 文件总大小 */
    long long read_reploff;     /* ★ 主节点已读取的复制偏移量（含未 apply 的） */
    long long reploff;          /* ★ 主节点已 apply 的复制偏移量 */
    long long repl_ack_off;     /* ★ 从节点最后一次 ACK 的偏移量 */
    long long repl_ack_time;    /* ★ 从节点最后一次 ACK 的时间戳 */
    char replid[CONFIG_RUN_ID_SIZE+1]; /* ★ 主节点的 replid（从节点连接时记录） */
    int slave_listening_port;   /* ★ 从节点的监听端口（REPLCONF listening-port 上报） */
    int slave_capa;             /* ★ 从节点能力位图：SLAVE_CAPA_EOF | SLAVE_CAPA_PSYNC2 */
    listNode *ref_repl_buf_node; /* ★ 指向 repl_buffer_blocks 中该从节点当前消费位置 */
    size_t ref_block_pos;       /* ★ 在当前块中的读取位置（字节偏移） */
} client;
```

**`slave_capa` 位图**：

```
SLAVE_CAPA_EOF    = 1  → 支持 diskless 复制（EOF 标记结束 RDB）
SLAVE_CAPA_PSYNC2 = 2  → 支持 PSYNC v2（+CONTINUE 带新 replid）
```

**`replstate` 状态值**（从节点在主节点侧）：

```
SLAVE_STATE_WAIT_BGSAVE_START = 6  → 等待 BGSAVE 开始
SLAVE_STATE_WAIT_BGSAVE_END   = 7  → 等待 BGSAVE 完成
SLAVE_STATE_SEND_BULK         = 8  → 正在发送 RDB
SLAVE_STATE_ONLINE            = 9  → RDB 发完，正常命令传播
SLAVE_STATE_RDB_TRANSMITTED   = 10 → RDB 已发完（diskless 场景过渡状态）
```

### 1.5 `repl_state` 枚举：从节点自身的状态机

从节点自身用 `server.repl_state` 跟踪握手进度：

```c
// server.h:396
typedef enum {
    REPL_STATE_NONE = 0,              /* 未配置主节点 */
    REPL_STATE_CONNECT,               /* 需要连接主节点（触发 connectWithMaster） */
    REPL_STATE_CONNECTING,            /* TCP 连接中（非阻塞 connect） */
    /* --- 握手阶段 --- */
    REPL_STATE_RECEIVE_PING_REPLY,    /* 等待 PING 回复 */
    REPL_STATE_SEND_HANDSHAKE,        /* 发送 AUTH/REPLCONF/CAPA */
    REPL_STATE_RECEIVE_AUTH_REPLY,    /* 等待 AUTH 回复 */
    REPL_STATE_RECEIVE_PORT_REPLY,    /* 等待 REPLCONF listening-port 回复 */
    REPL_STATE_RECEIVE_IP_REPLY,      /* 等待 REPLCONF ip-address 回复 */
    REPL_STATE_RECEIVE_CAPA_REPLY,    /* 等待 REPLCONF capa 回复 */
    REPL_STATE_SEND_PSYNC,            /* 发送 PSYNC */
    REPL_STATE_RECEIVE_PSYNC_REPLY,   /* 等待 PSYNC 回复 */
    /* --- 数据传输阶段 --- */
    REPL_STATE_TRANSFER,              /* 接收 RDB（全量同步） */
    REPL_STATE_CONNECTED,             /* 已连接，正常命令传播 */
} repl_state;
```

**状态转换图**：

```mermaid
stateDiagram-v2
    [*] --> NONE
    NONE --> CONNECT : REPLICAOF 命令
    CONNECT --> CONNECTING : connectWithMaster()
    CONNECTING --> RECEIVE_PING_REPLY : TCP 连接成功，发送 PING
    RECEIVE_PING_REPLY --> SEND_HANDSHAKE : 收到 +PONG
    SEND_HANDSHAKE --> RECEIVE_AUTH_REPLY : 发送 AUTH/REPLCONF/CAPA
    RECEIVE_AUTH_REPLY --> RECEIVE_PORT_REPLY : AUTH OK
    RECEIVE_PORT_REPLY --> RECEIVE_IP_REPLY : REPLCONF port OK
    RECEIVE_IP_REPLY --> RECEIVE_CAPA_REPLY : REPLCONF ip OK
    RECEIVE_CAPA_REPLY --> SEND_PSYNC : REPLCONF capa OK
    SEND_PSYNC --> RECEIVE_PSYNC_REPLY : 发送 PSYNC
    RECEIVE_PSYNC_REPLY --> TRANSFER : +FULLRESYNC（全量同步）
    RECEIVE_PSYNC_REPLY --> CONNECTED : +CONTINUE（部分同步）
    TRANSFER --> CONNECTED : RDB 接收完毕，加载完成
    CONNECTED --> CONNECT : 连接断开，重连
```

### 1.6 `redisServer` 中的复制相关字段

```c
// server.h:1751（精选）
struct redisServer {
    /* 主节点身份 */
    char replid[CONFIG_RUN_ID_SIZE+1];  /* ★ 当前复制 ID（40字节十六进制字符串） */
    char replid2[CONFIG_RUN_ID_SIZE+1]; /* ★ 上一任主节点的复制 ID（故障切换后保留） */
    long long master_repl_offset;       /* ★ 主节点当前复制偏移量（单调递增字节数） */
    long long second_replid_offset;     /* ★ replid2 有效的最大 offset（超过此值不能用 replid2 部分同步） */

    /* 复制缓冲区 */
    replBacklog *repl_backlog;          /* ★ 复制积压缓冲区索引 */
    long long repl_backlog_size;        /* ★ backlog 最大字节数（默认 1MB） */
    time_t repl_backlog_time_limit;     /* ★ 无从节点后 backlog 保留时间（默认 3600s） */
    list *repl_buffer_blocks;           /* ★ 复制缓冲区数据块链表（所有从节点共享） */
    size_t repl_buffer_mem;             /* ★ repl_buffer_blocks 占用的总内存 */

    /* 从节点列表 */
    list *slaves;                       /* ★ 已连接的从节点列表（client* 链表） */
    int repl_min_slaves_to_write;       /* ★ 最少从节点数才允许写（默认 0=不限制） */
    int repl_min_slaves_max_lag;        /* ★ 从节点最大延迟（秒），超过不算"好"从节点 */
    int repl_good_slaves_count;         /* ★ 延迟 <= max_lag 的"好"从节点数 */

    /* 磁盘/无盘复制 */
    int repl_diskless_sync;             /* ★ 是否启用无盘复制（RDB 直接发 socket） */
    int repl_diskless_load;             /* ★ 从节点是否直接从 socket 加载 RDB */
    int repl_diskless_sync_delay;       /* ★ 无盘复制延迟启动秒数（等待更多从节点） */

    /* 从节点侧字段 */
    char *masterhost;                   /* ★ 主节点 hostname（NULL 表示自己是主节点） */
    int masterport;                     /* ★ 主节点端口 */
    int repl_state;                     /* ★ 从节点复制状态机（repl_state 枚举） */
    client *master;                     /* ★ 代表主节点的 client 对象（从节点侧） */
    client *cached_master;              /* ★ 缓存的主节点 client（断线后保留，用于 PSYNC） */
    int repl_timeout;                   /* ★ 复制超时秒数（默认 60s） */
    off_t repl_transfer_size;           /* ★ 全量同步 RDB 总大小（-1 表示未知） */
    off_t repl_transfer_read;           /* ★ 已接收的 RDB 字节数 */
    connection *repl_transfer_s;        /* ★ 与主节点的同步连接 */
    int repl_transfer_fd;               /* ★ 临时 RDB 文件 fd */
    char *repl_transfer_tmpfile;        /* ★ 临时 RDB 文件名 */
};
```

---

## 第 2 部分：算法/流程分析

### 2.1 整体架构：三条路径

```mermaid
flowchart TD
    A[从节点启动/重连] --> B[connectWithMaster]
    B --> C[syncWithMaster 握手状态机]
    C --> D{PSYNC 结果}
    D -->|+FULLRESYNC| E[readSyncBulkPayload 接收RDB]
    D -->|+CONTINUE| F[replicationResurrectCachedMaster]
    E --> G[加载RDB → REPL_STATE_CONNECTED]
    F --> G

    H[主节点收到写命令] --> I[call 执行命令]
    I --> J[propagate]
    J --> K[replicationFeedSlaves]
    K --> L[feedReplicationBuffer 写入共享缓冲区]
    L --> M[从节点 writeHandler 发送数据]

    N[replicationCron 每秒] --> O{检查超时/心跳/backlog}
    O --> P[发送 PING 给从节点]
    O --> Q[从节点发送 ACK 给主节点]
    O --> R[释放过期 backlog]

    style E fill:#f96,color:#fff
    style L fill:#f96,color:#fff
```

### 2.2 从节点握手：`syncWithMaster()`

**解决什么问题**：从节点需要与主节点建立复制关系，这是一个多步骤的握手过程，每步都是异步的（非阻塞 IO），用状态机驱动。

`syncWithMaster()` 是注册在 `repl_transfer_s` 连接上的读事件处理器，每次事件循环触发时推进状态机：

```c
// replication.c:2570
void syncWithMaster(connection *conn) {
    // ...
    /* 阶段1：TCP 连接成功，发送 PING */
    if (server.repl_state == REPL_STATE_CONNECTING) {
        connSetReadHandler(conn, syncWithMaster);   // ★ 注册读处理器
        connSetWriteHandler(conn, NULL);            // ★ 取消写处理器
        server.repl_state = REPL_STATE_RECEIVE_PING_REPLY;
        err = sendCommand(conn,"PING",NULL);        // ★ 发送 PING 检测主节点可达性
        return;
    }

    /* 阶段2：收到 PING 回复，发送握手信息 */
    if (server.repl_state == REPL_STATE_RECEIVE_PING_REPLY) {
        err = receiveSynchronousResponse(conn);
        // ★ 接受 +PONG 或 -NOAUTH/-NOPERM（需要认证）
        server.repl_state = REPL_STATE_SEND_HANDSHAKE;
    }

    if (server.repl_state == REPL_STATE_SEND_HANDSHAKE) {
        /* ★ 发送 AUTH（如果配置了 masterauth） */
        if (server.masterauth) {
            err = sendCommandArgv(conn, argc, args, lens);
        }
        /* ★ 发送 REPLCONF listening-port <port>：告知主节点自己的监听端口 */
        err = sendCommand(conn,"REPLCONF","listening-port",portstr,NULL);
        /* ★ 发送 REPLCONF ip-address <ip>（如果配置了 slave-announce-ip） */
        /* ★ 发送 REPLCONF capa eof capa psync2：声明支持的能力 */
        err = sendCommand(conn,"REPLCONF","capa","eof","capa","psync2",NULL);
        server.repl_state = REPL_STATE_RECEIVE_AUTH_REPLY;
        return;
    }

    /* 阶段3：逐一接收 AUTH/PORT/IP/CAPA 回复（每次事件循环处理一个） */
    // ... RECEIVE_AUTH_REPLY → RECEIVE_PORT_REPLY → RECEIVE_IP_REPLY → RECEIVE_CAPA_REPLY

    /* 阶段4：发送 PSYNC，尝试部分同步 */
    if (server.repl_state == REPL_STATE_SEND_PSYNC) {
        slaveTryPartialResynchronization(conn, 0);  // ★ write half：发送 PSYNC 命令
        server.repl_state = REPL_STATE_RECEIVE_PSYNC_REPLY;
        return;
    }

    /* 阶段5：接收 PSYNC 回复 */
    psync_result = slaveTryPartialResynchronization(conn, 1);  // ★ read half
    if (psync_result == PSYNC_CONTINUE) return;  // ★ 部分同步成功，直接进入命令传播

    /* 阶段6：全量同步 - 准备接收 RDB */
    if (!useDisklessLoad()) {
        // ★ 磁盘模式：创建临时文件存储 RDB
        server.repl_transfer_fd = open(tmpfile, O_CREAT|O_WRONLY|O_EXCL, 0644);
    }
    connSetReadHandler(conn, readSyncBulkPayload);  // ★ 切换读处理器为 RDB 接收函数
    server.repl_state = REPL_STATE_TRANSFER;
}
```

**设计决策**：每个状态只处理一步，立即 `return`，让事件循环继续处理其他连接。这是 Redis 单线程模型的核心——握手不阻塞其他请求。

### 2.3 PSYNC 协商：`slaveTryPartialResynchronization()`

**解决什么问题**：从节点需要告诉主节点"我上次同步到哪了"，主节点决定是全量同步还是部分同步。

```c
// replication.c:2399
int slaveTryPartialResynchronization(connection *conn, int read_reply) {
    /* ★ write half（read_reply=0）：发送 PSYNC 命令 */
    if (!read_reply) {
        if (server.cached_master) {
            /* ★ 有缓存的主节点信息：尝试部分同步
             *   psync_replid = 上次主节点的 replid
             *   psync_offset = 上次同步到的 offset + 1 */
            psync_replid = server.cached_master->replid;
            snprintf(psync_offset, sizeof(psync_offset), "%lld",
                     server.cached_master->reploff + 1);
        } else {
            /* ★ 无缓存：强制全量同步（replid="?", offset=-1） */
            psync_replid = "?";
            memcpy(psync_offset, "-1", 3);
        }
        reply = sendCommand(conn, "PSYNC", psync_replid, psync_offset, NULL);
        return PSYNC_WAIT_REPLY;
    }

    /* ★ read half（read_reply=1）：解析主节点回复 */
    reply = receiveSynchronousResponse(conn);

    if (!strncmp(reply, "+FULLRESYNC", 11)) {
        /* ★ 全量同步：解析主节点的 replid 和 offset，保存到 server.master_replid */
        memcpy(server.master_replid, replid, CONFIG_RUN_ID_SIZE);
        server.master_initial_offset = strtoll(offset, NULL, 10);
        return PSYNC_FULLRESYNC;
    }

    if (!strncmp(reply, "+CONTINUE", 9)) {
        /* ★ 部分同步成功 */
        /* 检查主节点是否更换了 replid（故障切换场景） */
        if (strcmp(new_replid, server.cached_master->replid)) {
            /* ★ replid 变了：把旧 replid 存入 replid2，更新 replid */
            memcpy(server.replid2, server.cached_master->replid, sizeof(server.replid2));
            server.second_replid_offset = server.master_repl_offset + 1;
            memcpy(server.replid, new_replid, sizeof(server.replid));
            disconnectSlaves();  // ★ 通知子从节点重新同步
        }
        replicationResurrectCachedMaster(conn);  // ★ 恢复缓存的主节点 client
        return PSYNC_CONTINUE;
    }
    // ...
}
```

**设计决策**：`read_reply` 参数将发送和接收分成两次调用，配合状态机实现非阻塞握手。

### 2.4 主节点判断是否可以部分同步：`masterTryPartialResynchronization()`

**解决什么问题**：主节点收到从节点的 PSYNC 请求后，需要判断能否部分同步，判断条件有两个：replid 匹配 + offset 在 backlog 范围内。

```c
// replication.c:725
int masterTryPartialResynchronization(client *c, long long psync_offset) {
    char *master_replid = c->argv[1]->ptr;

    /* ★ 条件1：replid 必须匹配（replid 或 replid2 之一） */
    if (strcasecmp(master_replid, server.replid) &&
        (strcasecmp(master_replid, server.replid2) ||
         psync_offset > server.second_replid_offset))
    {
        goto need_full_resync;  // ★ replid 不匹配，必须全量同步
    }

    /* ★ 条件2：offset 必须在 backlog 范围内 */
    if (!server.repl_backlog ||
        psync_offset < server.repl_backlog->offset ||
        psync_offset > (server.repl_backlog->offset + server.repl_backlog->histlen))
    {
        goto need_full_resync;  // ★ offset 超出 backlog 范围，必须全量同步
    }

    /* ★ 两个条件都满足：可以部分同步 */
    c->flags |= CLIENT_SLAVE;
    c->replstate = SLAVE_STATE_ONLINE;
    listAddNodeTail(server.slaves, c);

    /* ★ 回复 +CONTINUE（PSYNC2 带新 replid） */
    buflen = snprintf(buf, sizeof(buf), "+CONTINUE %s\r\n", server.replid);
    connWrite(c->conn, buf, buflen);

    /* ★ 从 backlog 中发送缺失的数据 */
    psync_len = addReplyReplicationBacklog(c, psync_offset);
    return C_OK;

need_full_resync:
    return C_ERR;  // ★ 调用方会触发全量同步
}
```

**设计决策**：`replid2` 机制是 Redis 4.0 引入的，解决故障切换后从节点必须全量同步的问题。新主节点保留旧主节点的 replid 作为 replid2，允许旧从节点在切换后仍能部分同步。

### 2.5 命令传播：`replicationFeedSlaves()` + `feedReplicationBuffer()` 专项深挖

#### 解决什么问题？

主节点执行写命令后，需要将命令以 RESP 格式写入共享缓冲区，供所有从节点消费。核心挑战有三个：
1. **N 个从节点不能有 N 份相同数据**（内存浪费）
2. **级联复制（从节点的从节点）不能重新序列化命令**（会破坏复制流一致性）
3. **backlog 和从节点输出缓冲区必须共享同一份数据**（避免双写）

#### 整体调用链

```mermaid
flowchart TD
    A[call 执行写命令] --> B[propagate]
    B --> C[replicationFeedSlaves]
    C --> D{server.masterhost != NULL?}
    D -->|是: 自己是从节点| E[return 直接返回]
    D -->|否: 自己是主节点| F[prepareReplicasToWrite]
    F --> G{slaveseldb != dictid?}
    G -->|是| H[feedReplicationBufferWithObject SELECT命令]
    G -->|否| I[跳过]
    H --> I
    I --> J[feedReplicationBuffer *argc CRLF]
    J --> K[循环: feedReplicationBuffer $len CRLF + 参数值 + CRLF]
    K --> L[feedReplicationBuffer 写入共享块链表]
    L --> M[更新 master_repl_offset + histlen]
    L --> N[更新从节点 ref_repl_buf_node]
    L --> O[更新 backlog ref_repl_buf_node]
    L --> P[incrementalTrimReplicationBacklog]
```

#### `replicationFeedSlaves()` 完整源码逐行注释（`replication.c:429`）

```c
// replication.c:429
void replicationFeedSlaves(list *slaves, int dictid, robj **argv, int argc) {
    int j, len;
    char llstr[LONG_STR_SIZE];

    /* ★ 断言：dictid 必须是 -1（不涉及 DB 的命令如 PING）或合法 DB 编号 */
    serverAssert(dictid == -1 || (dictid >= 0 && dictid < server.dbnum));

    /* ★ 级联复制保护：如果自己是从节点（server.masterhost != NULL），
     *    直接返回，不生成复制流。
     *
     *    深层原因：级联复制（A→B→C）中，B 既是 A 的从节点，也是 C 的主节点。
     *    B 不能自己重新序列化命令，因为：
     *    1. 重新序列化会产生不同的字节流（如整数编码方式不同），导致 B 和 A 的
     *       replication ID 相同但字节流不同，破坏 PSYNC 的一致性保证。
     *    2. B 应该直接转发从 A 收到的原始字节流（通过 replicationFeedStreamFromMasterStream），
     *       这样 B 和 A 的复制流完全相同，C 可以用 A 的 replid 向 B 做 PSYNC。
     */
    if (server.masterhost != NULL) return;

    /* ★ 快速返回：无从节点且无 backlog（backlog 为 NULL 说明从未有过从节点） */
    if (server.repl_backlog == NULL && listLength(slaves) == 0) return;

    /* ★ 断言：有从节点就必须有 backlog（backlog 在第一个从节点连接时创建） */
    serverAssert(!(listLength(slaves) != 0 && server.repl_backlog == NULL));

    /* ★ 为所有从节点安装写事件处理器（如果还没安装）
     *    prepareReplicasToWrite() 遍历 slaves 列表，对每个从节点调用
     *    prepareClientToWrite()，后者会在 ae 事件循环中注册写事件，
     *    确保数据写入共享缓冲区后能及时发送给从节点。
     *    必须在 feedReplicationBuffer 之前调用，否则写入的数据没有发送触发器。
     */
    prepareReplicasToWrite();

    /* ★ DB 切换处理：如果当前命令操作的 DB 与从节点上次 SELECT 的 DB 不同，
     *    需要先发一条 SELECT 命令，确保从节点切换到正确的 DB。
     *    server.slaveseldb 记录了上次发给从节点的 SELECT DB 编号。
     */
    if (server.slaveseldb != dictid) {
        robj *selectcmd;

        /* ★ 优化：DB 0~9 有预计算的 SELECT 命令对象，避免每次都 sdscatprintf */
        if (dictid >= 0 && dictid < PROTO_SHARED_SELECT_CMDS) {
            selectcmd = shared.select[dictid];
        } else {
            int dictid_len;
            dictid_len = ll2string(llstr, sizeof(llstr), dictid);
            selectcmd = createObject(OBJ_STRING,
                sdscatprintf(sdsempty(),
                "*2\r\n$6\r\nSELECT\r\n$%d\r\n%s\r\n",
                dictid_len, llstr));
        }

        feedReplicationBufferWithObject(selectcmd);  // ★ 写入 SELECT 命令

        if (dictid < 0 || dictid >= PROTO_SHARED_SELECT_CMDS)
            decrRefCount(selectcmd);  // ★ 非共享对象需要释放

        server.slaveseldb = dictid;  // ★ 更新记录
    }

    /* ★ 将命令序列化为 RESP 多批量格式写入共享缓冲区
     *    RESP 格式：*<argc>\r\n$<len1>\r\n<arg1>\r\n$<len2>\r\n<arg2>\r\n...
     */
    char aux[LONG_STR_SIZE+3];

    /* ★ 写 *<argc>\r\n（多批量头） */
    aux[0] = '*';
    len = ll2string(aux+1, sizeof(aux)-1, argc);
    aux[len+1] = '\r';
    aux[len+2] = '\n';
    feedReplicationBuffer(aux, len+3);

    /* ★ 逐个写每个参数：$<len>\r\n<data>\r\n */
    for (j = 0; j < argc; j++) {
        long objlen = stringObjectLen(argv[j]);

        aux[0] = '$';
        len = ll2string(aux+1, sizeof(aux)-1, objlen);
        aux[len+1] = '\r';
        aux[len+2] = '\n';
        feedReplicationBuffer(aux, len+3);           // ★ 写 $<len>\r\n
        feedReplicationBufferWithObject(argv[j]);    // ★ 写参数值（处理 INT 编码）
        feedReplicationBuffer(aux+len+1, 2);         // ★ 写结尾 \r\n（复用 aux 中的 \r\n）
    }
}
```

**设计决策：为什么 `feedReplicationBufferWithObject()` 要特殊处理 INT 编码？**

```c
// replication.c:230
void feedReplicationBufferWithObject(robj *o) {
    char llstr[LONG_STR_SIZE];
    void *p;
    size_t len;

    if (o->encoding == OBJ_ENCODING_INT) {
        /* ★ INT 编码的对象：ptr 直接存整数值（不是指针），需要先转成字符串 */
        len = ll2string(llstr, sizeof(llstr), (long)o->ptr);
        p = llstr;
    } else {
        /* ★ 其他编码（RAW/EMBSTR）：ptr 是 SDS 字符串，直接取长度和指针 */
        len = sdslen(o->ptr);
        p = o->ptr;
    }
    feedReplicationBuffer(p, len);
}
```

原因：Redis 内部用 `OBJ_ENCODING_INT` 优化小整数（ptr 直接存整数值），但 RESP 协议要求字符串格式，必须先转换。

#### `feedReplicationBuffer()` 完整源码逐行注释（`replication.c:323`）

这是命令传播的核心写入函数，实现了共享缓冲区的追加写入和引用计数管理。

```c
// replication.c:323
void feedReplicationBuffer(char *s, size_t len) {
    static long long repl_block_id = 0;  // ★ 全局块 ID，单调递增，用于调试

    if (server.repl_backlog == NULL) return;  // ★ 无 backlog 则不写（不应发生）

    while(len > 0) {
        size_t start_pos = 0;       /* 新引用节点的起始位置 */
        listNode *start_node = NULL; /* 新引用节点 */
        int add_new_block = 0;       /* 是否分配了新块 */
        listNode *ln = listLast(server.repl_buffer_blocks);
        replBufBlock *tail = ln ? listNodeValue(ln) : NULL;

        /* ★ 阶段1：尝试追加到最后一个块（避免频繁分配） */
        if (tail && tail->size > tail->used) {
            start_node = listLast(server.repl_buffer_blocks);
            start_pos = tail->used;  // ★ 记录本次写入的起始位置（用于更新引用）
            size_t avail = tail->size - tail->used;
            size_t copy = (avail >= len) ? len : avail;  // ★ 最多写满当前块
            memcpy(tail->buf + tail->used, s, copy);
            tail->used += copy;
            s += copy;
            len -= copy;
            server.master_repl_offset += copy;       // ★ 全局复制偏移量 +copy
            server.repl_backlog->histlen += copy;    // ★ backlog 有效长度 +copy
        }

        /* ★ 阶段2：当前块已满，分配新块 */
        if (len) {
            size_t usable_size;
            /* ★ 块大小限制：
             *    下限：PROTO_REPLY_CHUNK_BYTES（16KB），避免块太小导致频繁分配
             *    上限：repl_backlog_size/16，避免块太大导致 trim 时浪费
             *    （如果块太大，trim 时即使只需要释放少量数据，也要等整个块都没人引用）
             */
            size_t limit = max((size_t)server.repl_backlog_size / 16,
                               (size_t)PROTO_REPLY_CHUNK_BYTES);
            size_t size = min(max(len, (size_t)PROTO_REPLY_CHUNK_BYTES), limit);
            tail = zmalloc_usable(size + sizeof(replBufBlock), &usable_size);
            /* ★ 利用 zmalloc 的内部碎片：usable_size 可能比请求的 size 大，
             *    把多出来的空间也用上（tail->size = usable_size - header） */
            tail->size = usable_size - sizeof(replBufBlock);
            size_t copy = (tail->size >= len) ? len : tail->size;
            tail->used = copy;
            tail->refcount = 0;  // ★ 初始引用计数为 0（还没有人引用这个块）
            tail->repl_offset = server.master_repl_offset + 1;  // ★ 记录块的起始 offset
            tail->id = repl_block_id++;
            memcpy(tail->buf, s, copy);
            listAddNodeTail(server.repl_buffer_blocks, tail);
            /* ★ 块内存统计（包含 listNode 的内存） */
            server.repl_buffer_mem += (usable_size + sizeof(listNode));
            add_new_block = 1;
            if (start_node == NULL) {
                start_node = listLast(server.repl_buffer_blocks);
                start_pos = 0;
            }
            s += copy;
            len -= copy;
            server.master_repl_offset += copy;
            server.repl_backlog->histlen += copy;
        }

        /* ★ 阶段3：更新所有从节点的引用节点
         *    如果从节点的 ref_repl_buf_node 为 NULL（刚连接或刚完成全量同步），
         *    将其指向本次写入的起始节点，并递增该节点的 refcount。
         *    这样从节点就知道从哪里开始消费数据。
         */
        listIter li;
        listRewind(server.slaves, &li);
        while((ln = listNext(&li))) {
            client *slave = ln->value;
            if (!canFeedReplicaReplBuffer(slave)) continue;  // ★ 跳过不能接收数据的从节点

            if (slave->ref_repl_buf_node == NULL) {
                slave->ref_repl_buf_node = start_node;
                slave->ref_block_pos = start_pos;
                /* ★ 只递增起始块的 refcount（不是每个块都递增，
                 *    从节点消费时会自己移动 ref_repl_buf_node 并管理 refcount） */
                ((replBufBlock *)listNodeValue(start_node))->refcount++;
            }

            /* ★ 只在分配新块时检查输出缓冲区限制（避免每次小写入都检查） */
            if (add_new_block) closeClientOnOutputBufferLimitReached(slave, 1);
        }

        /* ★ 阶段4：更新 backlog 的引用节点（与从节点类似） */
        if (server.repl_backlog->ref_repl_buf_node == NULL) {
            server.repl_backlog->ref_repl_buf_node = start_node;
            ((replBufBlock *)listNodeValue(start_node))->refcount++;
            /* ★ backlog 的第一次引用必须是新块的起始位置（断言保证） */
            serverAssert(add_new_block == 1 && start_pos == 0);
        }

        /* ★ 阶段5：分配新块后触发增量 trim
         *    从链表头部删除 refcount=0 的块，保持 backlog 大小接近 repl_backlog_size。
         *    只在分配新块时 trim，避免每次小写入都触发（性能优化）。
         */
        if (add_new_block) {
            createReplicationBacklogIndex(listLast(server.repl_buffer_blocks));
            incrementalTrimReplicationBacklog(REPL_BACKLOG_TRIM_BLOCKS_PER_CALL);
        }
    }
}
```

#### 共享缓冲区内存模型

```
server.repl_buffer_blocks（双向链表）：

  [Block A: size=16K, used=16K, refcount=2, repl_offset=1000]
       ↑                    ↑
  backlog->ref_repl_buf_node  slave_A->ref_repl_buf_node（slave_A 还没消费完 A）

  [Block B: size=16K, used=8K, refcount=1, repl_offset=17384]
       ↑
  slave_B->ref_repl_buf_node（slave_B 已经消费完 A，正在消费 B）

  [Block C: size=16K, used=2K, refcount=0, repl_offset=33768]
  （最新写入的块，还没有人引用）

trim 条件：
  - Block A 的 refcount=2（backlog + slave_A 都在引用），不能 trim
  - 当 slave_A 消费完 A 并移动到 B 时，A 的 refcount 变为 1
  - 当 backlog 的 histlen 超过 repl_backlog_size 时，
    如果 A 的 refcount=1（只有 backlog 引用），才能 trim A
```

#### 三个关键设计决策

**决策1：为什么级联复制中从节点不调用 `replicationFeedSlaves()`？**

```
A（主）→ B（从/主）→ C（从）

如果 B 自己重新序列化命令：
  - A 发给 B 的是：SET key "hello"（RESP 格式，特定字节序列）
  - B 重新序列化后发给 C 的可能是：SET key "hello"（字节序列可能不同）
  - 问题：B 和 A 的 replid 相同，但字节流不同
  - 后果：C 用 A 的 replid 向 B 做 PSYNC 时，offset 对不上，必须全量同步

正确做法：B 直接转发从 A 收到的原始字节流（replicationFeedStreamFromMasterStream）
  - B 的 repl_buffer_blocks 内容与 A 完全相同
  - C 可以用 A 的 replid 向 B 做 PSYNC，offset 完全匹配
```

**决策2：为什么块大小上限是 `repl_backlog_size/16`？**

```
假设 repl_backlog_size = 1MB，上限 = 64KB

如果块太大（如 1MB）：
  - 一个块包含 1MB 数据
  - 即使只需要 trim 掉最老的 100KB，也要等整个 1MB 块的 refcount 变为 0
  - 结果：backlog 实际大小可能远超 repl_backlog_size

如果块太小（如 1KB）：
  - 频繁分配/释放，内存碎片严重
  - listNode 的开销相对较大

64KB 是一个平衡点：trim 粒度足够细，分配开销也可接受。
```

**决策3：`prepareReplicasToWrite()` 为什么必须在 `feedReplicationBuffer()` 之前调用？**

```c
// replication.c:212
int prepareReplicasToWrite(void) {
    listIter li;
    listNode *ln;
    int prepared = 0;

    listRewind(server.slaves, &li);
    while((ln = listNext(&li))) {
        client *slave = ln->value;
        if (!canFeedReplicaReplBuffer(slave)) continue;
        if (prepareClientToWrite(slave) == C_ERR) continue;  // ★ 注册写事件处理器
        prepared++;
    }
    return prepared;
}
```

`prepareClientToWrite()` 会在 ae 事件循环中为从节点的 socket 注册写事件（`connSetWriteHandlerWithBarrier`）。如果不提前注册，数据写入共享缓冲区后，没有写事件触发，从节点永远收不到数据。必须在写入之前注册，确保"写入 → 触发写事件 → 发送数据"的链路完整。

### 2.6 全量同步：`syncCommand()` 主节点侧

**解决什么问题**：主节点收到从节点的 SYNC/PSYNC 请求后，需要决定如何进行全量同步（BGSAVE 到磁盘 or 直接发 socket）。

```c
// replication.c:920
void syncCommand(client *c) {
    // ... 各种前置检查（是否已是从节点、是否有 pending 数据等）

    /* ★ 尝试部分同步（PSYNC 命令） */
    if (!strcasecmp(c->argv[0]->ptr, "psync")) {
        if (masterTryPartialResynchronization(c, psync_offset) == C_OK) {
            server.stat_sync_partial_ok++;
            return;  // ★ 部分同步成功，直接返回
        }
    }

    /* ★ 全量同步：将从节点加入 slaves 列表 */
    c->replstate = SLAVE_STATE_WAIT_BGSAVE_START;
    c->flags |= CLIENT_SLAVE;
    listAddNodeTail(server.slaves, c);

    /* ★ 首个从节点连接时创建 backlog */
    if (listLength(server.slaves) == 1 && server.repl_backlog == NULL) {
        changeReplicationId();      // ★ 生成新 replid
        clearReplicationId2();      // ★ 清空 replid2
        createReplicationBacklog(); // ★ 创建 backlog
    }

    /* ★ CASE 1：已有 BGSAVE 在进行（磁盘模式）→ 复用这次 BGSAVE */
    if (server.child_type == CHILD_TYPE_RDB &&
        server.rdb_child_type == RDB_CHILD_TYPE_DISK) {
        // 找到一个已在等待的从节点，复用其输出缓冲区
        if (ln && 能力匹配) {
            copyReplicaOutputBuffer(c, slave);  // ★ 复制已有从节点的缓冲区
            replicationSetupSlaveForFullResync(c, slave->psync_initial_offset);
        }
    }
    /* ★ CASE 2：已有 BGSAVE 在进行（socket 模式）→ 等待下次 BGSAVE */
    /* ★ CASE 3：无 BGSAVE → 立即启动 */
    else {
        if (server.repl_diskless_sync && ...) {
            // ★ 无盘模式：延迟启动，等待更多从节点（repl_diskless_sync_delay 秒）
        } else {
            startBgsaveForReplication(c->slave_capa, c->slave_req);
        }
    }
}
```

**设计决策**：CASE 1 的"复用 BGSAVE"是重要优化——如果多个从节点同时请求全量同步，只需要一次 BGSAVE，所有从节点共享这次快照。

### 2.7 `replicationCron()`：定时维护

**解决什么问题**：复制连接需要定期维护：超时检测、心跳发送、ACK 收集、backlog 清理。

`replicationCron()` 由 `serverCron()` 以 1Hz 频率调用，主要做以下事情：

| 任务 | 条件 | 操作 |
|------|------|------|
| 握手超时检测 | 从节点侧，握手中超过 `repl_timeout` | `cancelReplicationHandshake(1)` |
| RDB 传输超时 | 从节点侧，TRANSFER 状态超过 `repl_timeout` | `cancelReplicationHandshake(1)` |
| 主节点心跳超时 | 从节点侧，CONNECTED 状态超过 `repl_timeout` | `freeClient(server.master)` |
| 触发重连 | 从节点侧，`REPL_STATE_CONNECT` | `connectWithMaster()` |
| 发送 ACK | 从节点侧，已连接 | `replicationSendAck()` |
| 发送 PING | 主节点侧，每 `repl_ping_slave_period` 秒 | `replicationFeedSlaves(ping)` |
| 发送换行符 | 主节点侧，从节点在 pre-sync 阶段 | `connWrite(slave->conn, "\n", 1)` |
| 断开超时从节点 | 主节点侧，从节点 ACK 超时 | `freeClient(slave)` |
| 释放 backlog | 主节点侧，无从节点超过 `repl_backlog_time_limit` | `freeReplicationBacklog()` |

**设计决策**：发送换行符（`\n`）给 pre-sync 阶段的从节点，是为了防止从节点因长时间没有数据而超时断开。换行符在 RESP 协议中是无效命令，从节点会忽略，但会刷新 `lastinteraction` 时间戳。

### 2.8 replid 的生命周期

**问题**：replid 是什么？什么时候变？

```
replid 生命周期：
┌─────────────────────────────────────────────────────────────┐
│ 1. 首次启动 / 第一个从节点连接：changeReplicationId() 生成新 replid │
│ 2. 正常运行：replid 不变，master_repl_offset 单调递增          │
│ 3. 故障切换（从节点晋升为主节点）：                            │
│    - shiftReplicationId()：replid → replid2，生成新 replid    │
│    - second_replid_offset = master_repl_offset + 1           │
│    - 旧从节点可用 replid2 + offset 做部分同步（offset 在范围内）│
│ 4. 无从节点超过 repl_backlog_time_limit：                     │
│    - changeReplicationId() 生成新 replid                     │
│    - clearReplicationId2() 清空 replid2                      │
└─────────────────────────────────────────────────────────────┘
```

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(replBufBlock)` | C 程序 | 40 字节 |
| `sizeof(replBacklog)` | C 程序 | 40 字节 |
| 全量同步流程 | redis-cli + INFO | `sync_full` 计数增加 |
| 部分同步流程 | redis-cli + INFO | `sync_partial_ok` 计数增加 |
| replid 变化 | redis-cli INFO replication | 故障切换后 replid 变化 |
| backlog 大小 | redis-cli INFO replication | `repl_backlog_size` = 1048576 |

### 3.2 验证结果

#### 验证 1：数据结构 sizeof

```c
// src/md/tmp-file/replication/verify_repl.c
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int refcount;
    long long id;
    long long repl_offset;
    size_t size, used;
    char buf[];
} FakeReplBufBlock;

typedef struct {
    void *ref_repl_buf_node;
    size_t unindexed_count;
    void *blocks_index;
    long long histlen;
    long long offset;
} FakeReplBacklog;

int main() {
    printf("sizeof(FakeReplBufBlock) = %zu\n", sizeof(FakeReplBufBlock));
    printf("sizeof(FakeReplBacklog)  = %zu\n", sizeof(FakeReplBacklog));
    return 0;
}
```

**实测结果**：

```bash
$ gcc verify_repl.c && ./a.out
sizeof(FakeReplBufBlock) = 40
sizeof(FakeReplBacklog)  = 40
```

✅ 两个结构体均为 40 字节

#### 验证 2：全量同步与部分同步

```bash
# 启动主节点（端口 6378）
$ ./src/redis-server --port 6378 --save "" --loglevel warning --daemonize yes

# 启动从节点（端口 6379）
$ ./src/redis-server --port 6379 --save "" --loglevel warning --daemonize yes \
  --replicaof 127.0.0.1 6378

# 等待同步完成
$ sleep 2

# 查看主节点复制状态
$ ./src/redis-cli -p 6378 INFO replication
role:master
connected_slaves:1
slave0:ip=127.0.0.1,port=6379,state=online,offset=28,lag=0
master_replid:cc021a4be0f623ef7ee52d599c6ad3a4cad39220  # ✅ replid 已生成
master_repl_offset:28
repl_backlog_active:1
repl_backlog_size:1048576                               # ✅ 默认 1MB
repl_backlog_histlen:28

$ ./src/redis-cli -p 6378 INFO stats | grep sync
sync_full:1                    # ✅ 全量同步 1 次
sync_partial_ok:0
sync_partial_err:0
```

✅ 全量同步验证通过

**注意**：`REPLICAOF NO ONE` 会清空 `cached_master`，导致重连时只能发 `PSYNC ? -1` 强制全量同步。要验证部分同步，需要模拟网络断开（而非主动 REPLICAOF NO ONE），或使用 `DEBUG SLEEP` 让从节点短暂无响应后自动重连。

#### 验证 3：backlog 范围判断

```bash
# 设置很小的 backlog（100 字节），写入大量数据，触发全量同步
$ ./src/redis-cli -p 6378 CONFIG SET repl-backlog-size 100
$ for i in $(seq 1 1000); do ./src/redis-cli -p 6378 SET k$i v$i > /dev/null; done
# 断开从节点后重连（REPLICAOF NO ONE 会清空 cached_master，触发全量同步）
$ ./src/redis-cli -p 6379 REPLICAOF NO ONE && sleep 1
$ ./src/redis-cli -p 6379 REPLICAOF 127.0.0.1 6378 && sleep 2
$ ./src/redis-cli -p 6378 INFO stats | grep sync
sync_full:2                    # ✅ 触发了第二次全量同步
sync_partial_err:1             # ✅ 部分同步失败 1 次（cached_master 被清空）
```

✅ 重连后正确触发全量同步（REPLICAOF NO ONE 清空 cached_master，无法部分同步）

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class redisServer {
        +char replid[41]
        +char replid2[41]
        +long long master_repl_offset
        +long long second_replid_offset
        +replBacklog* repl_backlog
        +list* repl_buffer_blocks
        +list* slaves
        +char* masterhost
        +int repl_state
        +client* master
        +client* cached_master
    }

    class replBacklog {
        +listNode* ref_repl_buf_node
        +size_t unindexed_count
        +rax* blocks_index
        +long long histlen
        +long long offset
    }

    class replBufBlock {
        +int refcount
        +long long id
        +long long repl_offset
        +size_t size
        +size_t used
        +char buf[]
    }

    class client_slave {
        <<从节点在主节点侧>>
        +int replstate
        +long long reploff
        +long long repl_ack_off
        +char replid[41]
        +int slave_capa
        +listNode* ref_repl_buf_node
        +size_t ref_block_pos
    }

    class client_master {
        <<主节点在从节点侧>>
        +long long reploff
        +char replid[41]
    }

    redisServer "1" --> "1" replBacklog : repl_backlog
    redisServer "1" --> "N" replBufBlock : repl_buffer_blocks链表
    redisServer "1" --> "N" client_slave : slaves列表
    redisServer "1" --> "1" client_master : master（从节点侧）
    redisServer "1" --> "1" client_master : cached_master
    replBacklog ..> replBufBlock : ref_repl_buf_node（引用最老块）
    client_slave ..> replBufBlock : ref_repl_buf_node（引用当前消费块）
    note for replBufBlock "refcount = backlog引用数 + 从节点引用数\nrefcount=0时可被trim"
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

**Q1：`cached_master` 是什么？什么时候创建？**

A：`cached_master` 是从节点断线时保存的主节点 `client` 对象副本。正常情况下，从节点与主节点的连接断开时，`server.master` 这个 client 会被释放。但为了支持断线重连后的部分同步，Redis 在释放前调用 `replicationCacheMaster()` 将其保存到 `server.cached_master`。重连后，`slaveTryPartialResynchronization()` 从 `cached_master` 读取 `replid` 和 `reploff`，发送 PSYNC 请求。如果部分同步成功，`replicationResurrectCachedMaster()` 将 `cached_master` 恢复为 `server.master`。

**Q2：无盘复制（diskless）和有盘复制的区别？**

A：

| 维度 | 有盘复制 | 无盘复制 |
|------|---------|---------|
| RDB 生成 | BGSAVE 写到磁盘文件 | BGSAVE 直接写到 socket |
| 磁盘 IO | 有（写 RDB + 读 RDB 发送） | 无 |
| 并发从节点 | 可以复用同一个 RDB 文件 | 只能串行（一次只发一个从节点）或等待 delay 后批量 |
| 适用场景 | 磁盘 IO 不是瓶颈 | 磁盘 IO 是瓶颈，网络带宽充足 |
| 配置 | `repl-diskless-sync no` | `repl-diskless-sync yes` |

**Q3：`repl_min_slaves_to_write` 如何工作？**

A：主节点在执行写命令前，`checkGoodReplicasStatus()` 检查 `repl_good_slaves_count`（延迟 <= `repl_min_slaves_max_lag` 的从节点数）是否 >= `repl_min_slaves_to_write`。如果不满足，写命令返回错误。这提供了类似"半同步复制"的语义，防止主节点在所有从节点都断线时继续写入（避免数据丢失）。

**Q4：级联复制（从节点的从节点）如何工作？**

A：从节点收到主节点的命令流后，调用 `replicationFeedStreamFromMasterStream()` 将原始字节流转发给自己的从节点（子从节点）。注意 `replicationFeedSlaves()` 开头有 `if (server.masterhost != NULL) return`，防止从节点重新序列化命令（避免格式差异）。子从节点收到的是与主节点完全相同的字节流，因此可以使用相同的 replid 和 offset。

**Q5：`WAIT` 命令如何实现同步复制语义？**

A：`WAIT numreplicas timeout` 命令阻塞客户端，直到至少 `numreplicas` 个从节点确认已复制到当前 offset，或超时。实现：主节点记录当前 `master_repl_offset`，向所有从节点发送 `REPLCONF GETACK *`，从节点回复 `REPLCONF ACK <offset>`，主节点统计 offset >= 目标值的从节点数，满足条件时解除阻塞。

---

## 第 6 部分：总结

### 6.1 数据结构层面

| 结构 | 核心设计 | 解决的问题 |
|------|---------|---------|
| `replBufBlock` 链表 | 共享缓冲区 + 引用计数 | N 个从节点共享同一份数据，节省 N 倍内存 |
| `replBacklog` | 指向链表中最老块的指针 + Radix Tree 索引 | O(log n) 定位 PSYNC offset 对应的块 |
| `repl_state` 枚举 | 14 状态状态机 | 非阻塞握手，每步只处理一个 IO 操作 |
| `replid` + `replid2` | 双 replid 机制 | 故障切换后旧从节点仍可部分同步 |
| `cached_master` | 断线时保存主节点 client | 重连后可以发送 PSYNC 尝试部分同步 |

### 6.2 算法层面

| 算法 | 核心机制 | 时间复杂度 |
|------|---------|---------|
| 握手状态机 | 每次事件循环推进一步，立即 return | O(1)/步 |
| PSYNC 协商 | replid 匹配 + offset 范围检查 | O(1) |
| 命令传播 | 追加到共享缓冲区尾部，触发增量 trim | O(数据大小) |
| backlog trim | 从链表头部删除 refcount=0 的块 | O(trim 块数) |
| 部分同步发送 | Radix Tree 定位起始块，顺序遍历发送 | O(log n + 数据大小) |

**核心权衡**：Redis 主从复制的所有设计都围绕一个核心权衡——**一致性 vs 可用性**。异步复制保证了低延迟（可用性），但主节点故障时可能丢失少量数据（一致性）。`WAIT` 命令、`repl_min_slaves_to_write` 等机制让用户可以在这两者之间调节。
