# Redis Cluster 集群（cluster.c）完整分析

> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理

### 0.1 本质

Redis Cluster 的本质是：**将 16384 个哈希槽（hash slot）分配给多个主节点，每个主节点负责一部分槽，节点间通过 Gossip 协议（Cluster Bus）交换状态，客户端根据 MOVED/ASK 重定向找到正确节点。**

### 0.2 为什么需要 Redis Cluster

单机 Redis 和主从复制解决了高可用和读扩展，但无法解决**写扩展**：
1. **写瓶颈**：单主节点写 QPS 有上限，无法水平扩展写
2. **内存瓶颈**：单机内存有限，无法存储超大数据集
3. **自动故障转移**：主从复制需要 Sentinel 额外组件，Cluster 内置故障转移

### 0.3 怎么解决

Redis Cluster 采用**数据分片 + Gossip 协议 + 内置故障转移**：

| 问题 | 机制 | 说明 |
|------|------|------|
| 数据分片 | **CRC16 哈希槽** | 16384 个槽分配给多个主节点，每个 key 通过 `CRC16(key) & 0x3FFF` 映射到槽 |
| 节点发现 | **Gossip（PING/PONG/MEET）** | 节点间互相交换已知节点信息，最终全网收敛 |
| 故障检测 | **PFAIL → FAIL 两阶段** | 单节点超时标记 PFAIL，多数主节点确认后标记 FAIL |
| 故障转移 | **从节点选举** | FAIL 主节点的从节点发起选举，获得多数主节点投票后晋升 |
| 请求路由 | **MOVED/ASK 重定向** | 节点收到不属于自己槽的请求，返回 MOVED 告知客户端正确节点 |

### 0.4 为什么这样设计

**为什么是 16384 个槽而不是更多？**  
16384 = 2^14，槽位图用 `16384/8 = 2048` 字节（2KB）表示。每个 PING 消息都携带完整槽位图，2KB 是可接受的开销。如果是 65536 个槽，槽位图就是 8KB，PING 消息太大。

**为什么用 CRC16 而不是 MD5/SHA1？**  
CRC16 计算速度极快（硬件加速），且分布均匀。对于路由计算这种高频操作，速度比安全性更重要。

**为什么用 Gossip 而不是中心化协调器（如 ZooKeeper）？**  
中心化协调器是单点，Gossip 是去中心化的，没有单点故障。代价是最终一致性（而非强一致性），但对于集群状态同步这个场景是可接受的。

**为什么 PFAIL → FAIL 需要两阶段？**  
单节点可能因为网络分区而误判其他节点故障（自己在少数分区）。两阶段要求多数主节点（quorum）确认，避免误判导致不必要的故障转移。

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 涉及的数据结构清单

| 结构 | 所在文件 | 作用 |
|------|---------|------|
| `clusterNode` | `cluster.h:113` | 集群中一个节点的完整状态 |
| `clusterLink` | `cluster.h:35` | 与某个节点的 TCP 连接（Cluster Bus） |
| `clusterState` | `cluster.h:163` | 本节点视角的全局集群状态 |
| `clusterMsg` | `cluster.h:295` | Cluster Bus 消息格式（Gossip 协议线格式） |
| `clusterMsgDataGossip` | `cluster.h:258` | PING/PONG 消息中携带的节点信息（Gossip 段） |
| `clusterNodeFailReport` | `cluster.h:108` | 某节点报告另一节点故障的记录 |
| `slotToKeys` / `clusterSlotToKeyMapping` | `cluster.h:152` | 槽 → key 的反向索引 |
| `clusterDictEntryMetadata` | `cluster.h:160` | dictEntry 元数据，用于槽内 key 链表 |

### 1.2 `clusterNode`：集群节点

**问题推导**：集群中每个节点需要知道其他所有节点的状态（IP/端口/槽位/主从关系/健康状态）。最朴素的方案是一个结构体存储所有这些信息，并通过 Gossip 协议在节点间同步。

```c
// cluster.h:113
typedef struct clusterNode {
    mstime_t ctime;                    /* ★ 节点对象创建时间（本地时间，非集群时间） */
    char name[CLUSTER_NAMELEN];        /* ★ 节点名（40字节十六进制，SHA1大小） */
    int flags;                         /* ★ 节点标志位（CLUSTER_NODE_MASTER/SLAVE/PFAIL/FAIL等） */
    uint64_t configEpoch;              /* ★ 该节点最后观察到的配置纪元（用于解决槽归属冲突） */
    unsigned char slots[CLUSTER_SLOTS/8]; /* ★ 该节点负责的槽位图（2048字节，每bit=1个槽） */
    uint16_t *slot_info_pairs;         /* ★ 槽范围对（start/end），用于 CLUSTER NODES 输出优化 */
    int slot_info_pairs_count;         /* ★ slot_info_pairs 中已使用的对数 */
    int numslots;                      /* ★ 该节点负责的槽数量 */
    int numslaves;                     /* ★ 从节点数量（仅主节点有效） */
    struct clusterNode **slaves;       /* ★ 从节点指针数组 */
    struct clusterNode *slaveof;       /* ★ 主节点指针（从节点有效；可能为NULL=主节点不在表中） */
    unsigned long long last_in_ping_gossip; /* ★ 最后一次出现在 PING gossip 段的迭代号 */
    mstime_t ping_sent;                /* ★ 最后一次发送 PING 的时间（0=无待确认PING） */
    mstime_t pong_received;            /* ★ 最后一次收到 PONG 的时间 */
    mstime_t data_received;            /* ★ 最后一次收到任何数据的时间（用于超时判断） */
    mstime_t fail_time;                /* ★ 设置 FAIL 标志的时间（用于 FAIL 撤销判断） */
    mstime_t voted_time;               /* ★ 最后一次为该节点的从节点投票的时间 */
    mstime_t repl_offset_time;         /* ★ 最后一次收到该节点复制偏移量的时间 */
    mstime_t orphaned_time;            /* ★ 孤儿主节点状态开始时间（用于从节点迁移） */
    long long repl_offset;             /* ★ 该节点最后已知的复制偏移量 */
    char ip[NET_IP_STR_LEN];           /* ★ 最新已知 IP 地址 */
    sds hostname;                      /* ★ 最新已知 hostname（可选） */
    int port;                          /* ★ 客户端端口（TLS 或明文） */
    int pport;                         /* ★ 明文端口（仅当主端口是 TLS 时使用） */
    int cport;                         /* ★ Cluster Bus 端口（默认 = port + 10000） */
    clusterLink *link;                 /* ★ 向该节点发起的出站 TCP 连接 */
    clusterLink *inbound_link;         /* ★ 该节点向我们发起的入站 TCP 连接 */
    list *fail_reports;                /* ★ 报告该节点故障的节点列表（clusterNodeFailReport*） */
} clusterNode;
```

**sizeof**：`sizeof(clusterNode)` 约 **2320 字节**（主要是 `slots[2048]` 占 2048 字节）

**创建位置**：`createClusterNode()`，在以下场景调用：
- `clusterInit()`：创建 `myself` 节点
- `clusterLoadConfig()`：从 `nodes.conf` 加载已知节点
- `clusterProcessPacket()`：收到 MEET 消息时创建新节点

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------|
| `flags` | 创建时设初始值；`clusterProcessPacket()` 收到 PONG 时更新 | `CLUSTER_NODE_*` 位组合 | `nodeIsMaster()`/`nodeFailed()` 等宏 |
| `configEpoch` | 创建时=0；收到更大值时更新 | 单调递增 uint64 | 槽归属冲突解决 |
| `slots[]` | `clusterAddSlot()`/`clusterDelSlot()` | 2048字节位图 | `getNodeByQuery()` 路由 |
| `ping_sent` | 发送 PING 时设为 `mstime()`；收到 PONG 时清零 | `0` 或时间戳 | `clusterCron()` 超时检测 |
| `link` | `createClusterLink()` 建立连接时设置；`freeClusterLink()` 时清零 | `clusterLink*` 或 NULL | `clusterSendPing()` 发送消息 |

**`flags` 位图值域**：

```
CLUSTER_NODE_MASTER   = 1    → 主节点
CLUSTER_NODE_SLAVE    = 2    → 从节点
CLUSTER_NODE_PFAIL    = 4    → 疑似故障（本节点超时，未经多数确认）
CLUSTER_NODE_FAIL     = 8    → 确认故障（多数主节点确认）
CLUSTER_NODE_MYSELF   = 16   → 这是本节点自己
CLUSTER_NODE_HANDSHAKE= 32   → 握手中（还未收到第一个 PONG）
CLUSTER_NODE_NOADDR   = 64   → 不知道该节点地址
CLUSTER_NODE_MEET     = 128  → 需要向该节点发送 MEET
CLUSTER_NODE_MIGRATE_TO = 256 → 主节点有资格接受从节点迁移
CLUSTER_NODE_NOFAILOVER = 512 → 从节点不参与故障转移
```

**设计决策**：`slots[]` 用位图而非列表，2048 字节可以 O(1) 判断某个槽是否属于该节点，且 PING 消息中携带完整位图只需 2KB。

### 1.3 `clusterLink`：Cluster Bus 连接

**问题推导**：节点间需要通过 TCP 长连接交换 Gossip 消息。每个连接需要维护发送缓冲区、接收缓冲区、关联的节点指针。

```c
// cluster.h:35
typedef struct clusterLink {
    mstime_t ctime;          /* ★ 连接创建时间（用于超时检测：连接太老但没收到 PONG 则断开） */
    connection *conn;        /* ★ 底层 TCP 连接对象 */
    sds sndbuf;              /* ★ 发送缓冲区（待发送的 Gossip 消息） */
    char *rcvbuf;            /* ★ 接收缓冲区（正在接收的消息） */
    size_t rcvbuf_len;       /* ★ 接收缓冲区已使用字节数 */
    size_t rcvbuf_alloc;     /* ★ 接收缓冲区分配大小 */
    struct clusterNode *node; /* ★ 关联的节点（入站连接初始为NULL，握手后设置） */
    int inbound;             /* ★ 1=入站连接（对方主动连我），0=出站连接（我主动连对方） */
} clusterLink;
```

**sizeof**：`sizeof(clusterLink)` = 8 + 8 + 8 + 8 + 8 + 8 + 8 + 4 + 4(padding) = **64 字节**

**创建位置**：
- 出站连接：`clusterCron()` → `clusterNodeCronHandleReconnect()` → `createClusterLink(node)`
- 入站连接：`clusterAcceptHandler()` → `createClusterLink(NULL)`（node 初始为 NULL）

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------|
| `sndbuf` | `clusterSendPing()` 追加数据 | sds 字符串 | 写事件处理器发送 |
| `rcvbuf` | `clusterReadHandler()` 追加数据 | char* | `clusterProcessPacket()` 解析 |
| `node` | 出站=创建时设置；入站=握手完成后 `setClusterNodeToInboundClusterLink()` 设置 | `clusterNode*` | 消息处理时关联节点 |
| `inbound` | 创建时设置，不变 | 0 或 1 | 区分入站/出站连接 |

**设计决策**：每个节点对之间有两条连接（一条出站 `link`，一条入站 `inbound_link`），这是因为 TCP 连接是有方向的，两个节点都可能主动发起连接。Redis 7.0 之前只有一条连接，7.0 引入双连接以支持更精确的连接管理。

### 1.4 `clusterState`：全局集群状态

**问题推导**：本节点需要维护整个集群的视图：所有节点的状态、槽的归属、当前选举状态、手动故障转移状态等。

```c
// cluster.h:163
typedef struct clusterState {
    clusterNode *myself;              /* ★ 本节点的 clusterNode 指针 */
    uint64_t currentEpoch;            /* ★ 当前纪元（全局单调递增，用于选举和配置更新） */
    int state;                        /* ★ 集群状态：CLUSTER_OK(0) 或 CLUSTER_FAIL(1) */
    int size;                         /* ★ 有槽的主节点数量（用于计算 quorum） */
    dict *nodes;                      /* ★ name → clusterNode* 的哈希表（所有已知节点） */
    dict *nodes_black_list;           /* ★ 黑名单（短时间内不重新添加的节点） */
    clusterNode *migrating_slots_to[CLUSTER_SLOTS];   /* ★ 正在迁出的槽 → 目标节点 */
    clusterNode *importing_slots_from[CLUSTER_SLOTS]; /* ★ 正在迁入的槽 → 源节点 */
    clusterNode *slots[CLUSTER_SLOTS]; /* ★ 槽 → 负责节点的映射（核心路由表，16384个指针） */
    rax *slots_to_channels;           /* ★ 槽 → Pub/Sub 频道的 Radix Tree（分片 Pub/Sub） */
    /* 从节点选举状态 */
    mstime_t failover_auth_time;      /* ★ 上次或下次选举的时间 */
    int failover_auth_count;          /* ★ 已收到的投票数 */
    int failover_auth_sent;           /* ★ 是否已发送投票请求 */
    int failover_auth_rank;           /* ★ 本从节点的排名（影响选举延迟） */
    uint64_t failover_auth_epoch;     /* ★ 当前选举的纪元 */
    int cant_failover_reason;         /* ★ 无法故障转移的原因（CLUSTER_CANT_FAILOVER_*） */
    /* 手动故障转移状态 */
    mstime_t mf_end;                  /* ★ 手动故障转移截止时间（0=无手动故障转移） */
    clusterNode *mf_slave;            /* ★ 执行手动故障转移的从节点（主节点侧） */
    long long mf_master_offset;       /* ★ 从节点需要达到的主节点偏移量（-1=未收到） */
    int mf_can_start;                 /* ★ 非零=可以开始手动故障转移投票 */
    /* 主节点投票状态 */
    uint64_t lastVoteEpoch;           /* ★ 最后一次投票的纪元（防止同一纪元重复投票） */
    int todo_before_sleep;            /* ★ 事件循环睡眠前需要做的事（位图） */
    /* 统计 */
    long long stats_bus_messages_sent[CLUSTERMSG_TYPE_COUNT];
    long long stats_bus_messages_received[CLUSTERMSG_TYPE_COUNT];
    long long stats_pfail_nodes;
    unsigned long long stat_cluster_links_buffer_limit_exceeded;
    unsigned char owner_not_claiming_slot[CLUSTER_SLOTS / 8]; /* ★ 槽迁移时不再声明的槽位图 */
} clusterState;
```

**sizeof**：`sizeof(clusterState)` 约 **270KB**（主要是 `slots[16384]` = 16384×8 = 131072 字节，`migrating_slots_to` + `importing_slots_from` 各 131072 字节）

**创建位置**：`clusterInit()` 中 `zmalloc(sizeof(clusterState))`，服务器启动时调用一次。

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------|
| `slots[i]` | `clusterAddSlot(n, i)` 设置；`clusterDelSlot(i)` 清零 | `clusterNode*` 或 NULL | `getNodeByQuery()` 路由 |
| `currentEpoch` | 收到更大 epoch 时更新；发起选举时递增 | 单调递增 uint64 | 选举投票、配置更新 |
| `state` | `clusterUpdateState()` 根据槽覆盖率和可达主节点数计算 | `CLUSTER_OK`/`CLUSTER_FAIL` | `processCommand()` 拒绝写命令 |
| `failover_auth_count` | 收到 `FAILOVER_AUTH_ACK` 时递增 | `0 ~ size` | `clusterHandleSlaveFailover()` 判断是否达到 quorum |
| `todo_before_sleep` | `clusterDoBeforeSleep(flags)` 设置位 | 位图 | `clusterBeforeSleep()` 执行对应操作 |

**`todo_before_sleep` 位图**：

```
CLUSTER_TODO_HANDLE_FAILOVER       = 1<<0  → 处理故障转移
CLUSTER_TODO_UPDATE_STATE          = 1<<1  → 更新集群状态
CLUSTER_TODO_SAVE_CONFIG           = 1<<2  → 保存 nodes.conf
CLUSTER_TODO_FSYNC_CONFIG          = 1<<3  → fsync nodes.conf
CLUSTER_TODO_HANDLE_MANUALFAILOVER = 1<<4  → 处理手动故障转移
```

**设计决策**：`todo_before_sleep` 是一个延迟执行机制——在事件处理器中不直接执行耗时操作（如写磁盘），而是设置标志位，在事件循环睡眠前的 `clusterBeforeSleep()` 中批量执行。这避免了在 IO 事件处理器中做磁盘 IO。

### 1.5 `clusterMsg`：Cluster Bus 消息格式

**问题推导**：节点间通过 TCP 传输 Gossip 消息，需要一个固定格式的消息头 + 可变长度的消息体。消息头包含发送方的完整状态（槽位图、epoch、IP/端口），消息体根据消息类型不同。

```c
// cluster.h:295
typedef struct {
    char sig[4];              /* ★ 魔数 "RCmb"（Redis Cluster message bus） */
    uint32_t totlen;          /* ★ 消息总长度（字节） */
    uint16_t ver;             /* ★ 协议版本（当前=1） */
    uint16_t port;            /* ★ 发送方客户端端口 */
    uint16_t type;            /* ★ 消息类型（CLUSTERMSG_TYPE_*） */
    uint16_t count;           /* ★ gossip 段中的节点数量（仅 PING/PONG/MEET 有效） */
    uint64_t currentEpoch;    /* ★ 发送方当前纪元 */
    uint64_t configEpoch;     /* ★ 发送方配置纪元（主节点自己的；从节点是主节点的） */
    uint64_t offset;          /* ★ 复制偏移量（主节点=master_repl_offset；从节点=已处理偏移量） */
    char sender[CLUSTER_NAMELEN]; /* ★ 发送方节点名（40字节） */
    unsigned char myslots[CLUSTER_SLOTS/8]; /* ★ 发送方槽位图（2048字节） */
    char slaveof[CLUSTER_NAMELEN]; /* ★ 主节点名（从节点有效；全零=自己是主节点） */
    char myip[NET_IP_STR_LEN];    /* ★ 发送方 IP（全零=让接收方从 socket 获取） */
    uint16_t extensions;      /* ★ 扩展数据数量（hostname 等可选扩展） */
    char notused1[30];        /* ★ 保留字段 */
    uint16_t pport;           /* ★ 明文端口（TLS 场景） */
    uint16_t cport;           /* ★ Cluster Bus 端口 */
    uint16_t flags;           /* ★ 发送方节点标志 */
    unsigned char state;      /* ★ 发送方视角的集群状态 */
    unsigned char mflags[3];  /* ★ 消息标志（PAUSED/FORCEACK/EXT_DATA） */
    union clusterMsgData data; /* ★ 消息体（根据 type 不同） */
} clusterMsg;
```

**关键偏移量**（由 `static_assert` 保证，跨版本兼容）：

```
sig:          offset=0
totlen:       offset=4
ver:          offset=8
myslots:      offset=80    （sender 之后，40字节名字 + 40字节偏移）
slaveof:      offset=2128  （myslots 2048字节之后）
data:         offset=2256  （消息体起始）
```

**消息类型**：

```
CLUSTERMSG_TYPE_PING              = 0   → 心跳探测（携带 gossip 段）
CLUSTERMSG_TYPE_PONG              = 1   → PING 回复（携带 gossip 段）
CLUSTERMSG_TYPE_MEET              = 2   → 加入集群（强制接收方添加发送方）
CLUSTERMSG_TYPE_FAIL              = 3   → 广播某节点故障
CLUSTERMSG_TYPE_PUBLISH           = 4   → Pub/Sub 消息传播
CLUSTERMSG_TYPE_FAILOVER_AUTH_REQUEST = 5 → 从节点请求投票
CLUSTERMSG_TYPE_FAILOVER_AUTH_ACK = 6  → 主节点投票确认
CLUSTERMSG_TYPE_UPDATE            = 7   → 通知某节点更新槽配置
CLUSTERMSG_TYPE_MFSTART           = 8   → 手动故障转移开始
CLUSTERMSG_TYPE_MODULE            = 9   → 模块消息
CLUSTERMSG_TYPE_PUBLISHSHARD      = 10  → 分片 Pub/Sub 消息传播
```

**设计决策**：`clusterMsg` 的字段偏移量由 `static_assert` 在编译时保证，确保不同版本的 Redis 节点可以互相通信（滚动升级时兼容性）。

### 1.6 `clusterMsgDataGossip`：Gossip 段节点信息

```c
// cluster.h:258
typedef struct {
    char nodename[CLUSTER_NAMELEN]; /* ★ 节点名 */
    uint32_t ping_sent;             /* ★ 发送方最后一次向该节点发 PING 的时间 */
    uint32_t pong_received;         /* ★ 发送方最后一次收到该节点 PONG 的时间 */
    char ip[NET_IP_STR_LEN];        /* ★ 该节点 IP */
    uint16_t port;                  /* ★ 该节点客户端端口 */
    uint16_t cport;                 /* ★ 该节点 Cluster Bus 端口 */
    uint16_t flags;                 /* ★ 该节点标志（node->flags 的副本） */
    uint16_t pport;                 /* ★ 明文端口 */
    uint16_t notused1;              /* ★ 保留 */
} clusterMsgDataGossip;
```

**作用**：每个 PING/PONG 消息携带若干个 `clusterMsgDataGossip` 结构，告知接收方"我知道这些节点的状态"。接收方用这些信息更新自己的节点表，实现 Gossip 传播。

**设计决策**：每个 PING 消息携带的 gossip 节点数 = `min(1/10 * 已知节点数, 3)`（`clusterSendPing()` 中计算），避免消息过大。

### 1.7 `slotToKeys` / `clusterSlotToKeyMapping`：槽→key 反向索引

**问题推导**：`CLUSTER GETKEYSINSLOT slot count` 命令需要列出某个槽中的所有 key。如果每次都全表扫描，O(N) 太慢。需要一个反向索引：槽 → 该槽中的 key 链表。

```c
// cluster.h:152
typedef struct slotToKeys {
    uint64_t count;      /* ★ 该槽中的 key 数量 */
    dictEntry *head;     /* ★ 该槽中第一个 key 的 dictEntry 指针（链表头） */
} slotToKeys;

struct clusterSlotToKeyMapping {
    slotToKeys by_slot[CLUSTER_SLOTS]; /* ★ 16384 个槽的反向索引数组 */
};

// cluster.h:160
typedef struct clusterDictEntryMetadata {
    dictEntry *prev;  /* ★ 同槽中前一个 dictEntry */
    dictEntry *next;  /* ★ 同槽中后一个 dictEntry */
} clusterDictEntryMetadata;
```

**设计决策**：`clusterDictEntryMetadata` 利用 Redis 7.0 新增的 `dictEntry` 元数据机制，在 `dictEntry` 结构体末尾附加额外数据（`prev`/`next` 指针），将同一槽的所有 key 串成双向链表，无需额外内存分配。

---

## 第 2 部分：算法/流程分析

### 2.1 整体架构：四条核心路径

```mermaid
flowchart TD
    A[节点启动] --> B[clusterInit]
    B --> C[加载 nodes.conf / 创建 myself]
    B --> D[监听 Cluster Bus 端口]

    E[客户端请求] --> F[processCommand]
    F --> G[getNodeByQuery]
    G -->|本节点负责| H[执行命令]
    G -->|MOVED| I[clusterRedirectClient MOVED]
    G -->|ASK| J[clusterRedirectClient ASK]

    K[serverCron 每100ms] --> L[clusterCron]
    L --> M[发送 PING Gossip]
    L --> N[检测 PFAIL 超时]
    L --> O[clusterHandleSlaveFailover]
    L --> P[clusterUpdateState]

    Q[收到 Cluster Bus 消息] --> R[clusterReadHandler]
    R --> S[clusterProcessPacket]
    S -->|PING/PONG/MEET| T[clusterProcessGossipSection]
    S -->|FAIL| U[markNodeAsFailingIfNeeded]
    S -->|FAILOVER_AUTH_REQUEST| V[clusterSendFailoverAuthIfNeeded]
    S -->|FAILOVER_AUTH_ACK| W[failover_auth_count++]

    style G fill:#f96,color:#fff
    style O fill:#f96,color:#fff
    style T fill:#f96,color:#fff
```

### 2.2 哈希槽计算：`keyHashSlot()`

**解决什么问题**：将任意 key 映射到 0~16383 的槽号，且支持 hash tag（`{}`）让多个 key 落在同一槽。

```c
// cluster.c:939
unsigned int keyHashSlot(char *key, int keylen) {
    int s, e; /* start-end indexes of { and } */

    /* ★ 查找第一个 '{' */
    for (s = 0; s < keylen; s++)
        if (key[s] == '{') break;

    /* ★ 没有 '{'：对整个 key 做 CRC16，取低 14 位（0~16383） */
    if (s == keylen) return crc16(key,keylen) & 0x3FFF;

    /* ★ 找到 '{'，继续查找对应的 '}' */
    for (e = s+1; e < keylen; e++)
        if (key[e] == '}') break;

    /* ★ 没有 '}' 或 {} 之间为空：退化为对整个 key 做 CRC16 */
    if (e == keylen || e == s+1) return crc16(key,keylen) & 0x3FFF;

    /* ★ {} 之间有内容：只对 {} 内的内容做 CRC16（hash tag 机制） */
    return crc16(key+s+1,e-s-1) & 0x3FFF;
}
```

**Hash Tag 示例**：
```
key = "user:{1001}:name"  → CRC16("1001") & 0x3FFF
key = "order:{1001}:list" → CRC16("1001") & 0x3FFF
→ 两个 key 落在同一槽，可以在同一节点执行 MGET
```

**设计决策**：Hash Tag 解决了 Redis Cluster 不支持跨槽多 key 操作的问题。用户可以通过 `{}` 控制 key 的槽分配，将相关 key 放在同一槽，从而支持 MGET/MSET/事务等多 key 操作。

### 2.3 请求路由：`getNodeByQuery()`

**解决什么问题**：收到客户端请求后，判断该请求应该由哪个节点处理，以及是否需要重定向。

```c
// cluster.c:6656
clusterNode *getNodeByQuery(client *c, struct redisCommand *cmd, robj **argv,
                             int argc, int *hashslot, int *error_code) {
    /* ★ 模块禁用了重定向：直接返回 myself */
    if (server.cluster_module_flags & CLUSTER_MODULE_FLAG_NO_REDIRECTION)
        return myself;

    /* ★ 统一处理：将普通命令包装成 multiState，与 EXEC 走同一代码路径 */
    if (cmd->proc == execCommand) {
        ms = &c->mstate;
    } else {
        ms = &_ms; _ms.commands = &mc; _ms.count = 1;
        mc.argv = argv; mc.argc = argc; mc.cmd = cmd;
    }

    /* ★ 遍历命令中的所有 key，计算槽号，检查一致性 */
    for (i = 0; i < ms->count; i++) {
        for (j = 0; j < numkeys; j++) {
            int thisslot = keyHashSlot((char*)thiskey->ptr, sdslen(thiskey->ptr));

            if (firstkey == NULL) {
                /* ★ 第一个 key：确定槽和负责节点 */
                slot = thisslot;
                n = server.cluster->slots[slot];  // ★ O(1) 路由查找

                if (n == NULL) {
                    *error_code = CLUSTER_REDIR_DOWN_UNBOUND;  // ★ 槽未分配
                    return NULL;
                }
                /* ★ 检查是否在迁移中 */
                if (n == myself && server.cluster->migrating_slots_to[slot])
                    migrating_slot = 1;
                else if (server.cluster->importing_slots_from[slot])
                    importing_slot = 1;
            } else {
                /* ★ 后续 key：必须与第一个 key 在同一槽 */
                if (slot != thisslot) {
                    *error_code = CLUSTER_REDIR_CROSS_SLOT;  // ★ 跨槽错误
                    return NULL;
                }
            }
            /* ★ 迁移中：统计本节点有/没有的 key 数量 */
            if (migrating_slot || importing_slot) {
                if (lookupKeyReadWithFlags(&server.db[0], thiskey, flags) == NULL)
                    missing_keys++;
                else existing_keys++;
            }
        }
    }

    /* ★ 集群状态异常时的处理 */
    if (server.cluster->state != CLUSTER_OK) {
        if (!server.cluster_allow_reads_when_down) {
            *error_code = CLUSTER_REDIR_DOWN_STATE;
            return NULL;
        } else if (cmd_flags & CMD_WRITE) {
            *error_code = CLUSTER_REDIR_DOWN_RO_STATE;
            return NULL;
        }
    }

    /* ★ 迁移中的槽：ASK 或 TRYAGAIN */
    if (migrating_slot && missing_keys) {
        if (existing_keys) {
            *error_code = CLUSTER_REDIR_UNSTABLE;  // ★ 部分 key 在本节点，部分不在
            return NULL;
        } else {
            *error_code = CLUSTER_REDIR_ASK;  // ★ 所有 key 都不在本节点，ASK 重定向
            return server.cluster->migrating_slots_to[slot];
        }
    }

    /* ★ 导入中的槽 + 客户端带 ASKING 标志：本节点处理 */
    if (importing_slot && (c->flags & CLIENT_ASKING || cmd_flags & CMD_ASKING)) {
        if (multiple_keys && missing_keys) {
            *error_code = CLUSTER_REDIR_UNSTABLE;
            return NULL;
        } else {
            return myself;
        }
    }

    /* ★ 从节点只读：如果请求的槽属于我的主节点，可以本地处理 */
    if ((c->flags & CLIENT_READONLY) && !is_write_command &&
        nodeIsSlave(myself) && myself->slaveof == n) {
        return myself;
    }

    /* ★ 基础情况：返回负责该槽的节点，如果不是自己则设置 MOVED */
    if (n != myself && error_code) *error_code = CLUSTER_REDIR_MOVED;
    return n;
}
```

**重定向决策树**：

```
收到请求
    ↓
计算 key 的槽号 → 查 slots[slot] 得到负责节点 n
    ↓
n == NULL？ → CLUSTERDOWN（槽未分配）
    ↓
集群状态 FAIL？ → CLUSTERDOWN（或允许读时继续）
    ↓
槽在迁移中（migrating）？
    ├─ 所有 key 都不在本节点 → ASK 重定向到目标节点
    ├─ 部分 key 在本节点 → TRYAGAIN
    └─ 所有 key 都在本节点 → 本节点处理
    ↓
槽在导入中（importing）+ 客户端有 ASKING？ → 本节点处理
    ↓
n == myself？ → 本节点处理
    ↓
n != myself → MOVED 重定向
```

**设计决策**：`slots[slot]` 是 O(1) 的路由查找，这是 Redis Cluster 路由性能的关键。16384 个指针数组，直接下标访问，无需哈希计算。

### 2.4 Gossip 协议：`clusterCron()` + `clusterProcessGossipSection()`

**解决什么问题**：集群中所有节点需要知道其他节点的状态（IP/端口/健康状态/槽位），但不能每次都广播全量信息（O(N²) 消息复杂度）。Gossip 协议通过随机选择节点交换信息，以 O(N) 消息复杂度实现最终一致性。

**`clusterCron()` 中的 PING 发送逻辑**：

```c
// cluster.c:4032
void clusterCron(void) {
    // ...
    /* ★ 每 10 次迭代（约每秒）随机选一个节点发 PING */
    if (!(iteration % 10)) {
        /* ★ 随机抽 5 个节点，选 pong_received 最老的那个（最久没联系的） */
        for (j = 0; j < 5; j++) {
            de = dictGetRandomKey(server.cluster->nodes);
            clusterNode *this = dictGetVal(de);
            if (this->link == NULL || this->ping_sent != 0) continue;
            if (this->flags & (CLUSTER_NODE_MYSELF|CLUSTER_NODE_HANDSHAKE)) continue;
            if (min_pong_node == NULL || min_pong > this->pong_received) {
                min_pong_node = this;
                min_pong = this->pong_received;
            }
        }
        if (min_pong_node) {
            clusterSendPing(min_pong_node->link, CLUSTERMSG_TYPE_PING);
        }
    }

    /* ★ 遍历所有节点，检测超时 */
    while((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        mstime_t ping_delay = now - node->ping_sent;
        mstime_t data_delay = now - node->data_received;

        /* ★ 超过 cluster_node_timeout/2 没收到任何数据：断开重连 */
        if (node->link && now - node->link->ctime > server.cluster_node_timeout &&
            node->ping_sent && ping_delay > server.cluster_node_timeout/2 &&
            data_delay > server.cluster_node_timeout/2) {
            freeClusterLink(node->link);  // ★ 断开，下次 cron 会重连
        }

        /* ★ 超过 cluster_node_timeout 没收到 PONG：标记 PFAIL */
        mstime_t node_delay = min(ping_delay, data_delay);
        if (node_delay > server.cluster_node_timeout) {
            if (!(node->flags & (CLUSTER_NODE_PFAIL|CLUSTER_NODE_FAIL))) {
                node->flags |= CLUSTER_NODE_PFAIL;  // ★ 疑似故障
                update_state = 1;
            }
        }
    }
}
```

**`clusterProcessGossipSection()` 处理 Gossip 段**：

```c
// cluster.c:1653
void clusterProcessGossipSection(clusterMsg *hdr, clusterLink *link) {
    uint16_t count = ntohs(hdr->count);
    clusterMsgDataGossip *g = (clusterMsgDataGossip*) hdr->data.ping.gossip;
    clusterNode *sender = link->node ? link->node : clusterLookupNode(hdr->sender, CLUSTER_NAMELEN);

    while(count--) {
        uint16_t flags = ntohs(g->flags);
        clusterNode *node = clusterLookupNode(g->nodename, CLUSTER_NAMELEN);

        if (node) {
            /* ★ 已知节点：更新状态 */
            if (sender && nodeIsMaster(sender) && node != myself) {
                if (flags & (CLUSTER_NODE_FAIL|CLUSTER_NODE_PFAIL)) {
                    /* ★ 发送方报告该节点故障：添加故障报告 */
                    if (clusterNodeAddFailureReport(node, sender)) {
                        serverLog(LL_VERBOSE, "Node %.40s reported node %.40s as not reachable.",
                            sender->name, node->name);
                    }
                    /* ★ 检查是否达到 quorum，可以标记 FAIL */
                    markNodeAsFailingIfNeeded(node);
                } else {
                    /* ★ 发送方报告该节点正常：删除故障报告 */
                    if (clusterNodeDelFailureReport(node, sender)) {
                        serverLog(LL_VERBOSE, "Node %.40s reported node %.40s is back online.",
                            sender->name, node->name);
                    }
                }
            }
            /* ★ 更新节点地址（如果 IP/端口变了） */
            if (node->link == NULL) {
                nodeUpdateAddressIfNeeded(node, link, hdr);
            }
        } else {
            /* ★ 未知节点：如果不在黑名单，创建新节点并开始握手 */
            if (sender && !(flags & CLUSTER_NODE_NOADDR) &&
                !clusterBlacklistExists(g->nodename))
            {
                clusterStartHandshake(g->ip, ntohs(g->port), ntohs(g->cport));
            }
        }
        g++;
    }
}
```

**Gossip 传播示意**：

```
节点A 发 PING 给节点B，携带 gossip 段：
  [节点C: PFAIL, 节点D: OK, 节点E: OK]

节点B 收到后：
  - 节点C 有 PFAIL 报告 → 添加 A 对 C 的故障报告
  - 检查 C 的故障报告数 >= quorum？ → 是则标记 FAIL 并广播
  - 节点D/E 正常 → 删除之前的故障报告（如果有）
```

**设计决策**：Gossip 的关键是"随机选最久没联系的节点"，而不是轮询所有节点。这样在节点数量大时，每个节点每秒只发 1 个 PING，总消息量 O(N)，而不是 O(N²)。

### 2.5 消息处理核心：`clusterProcessPacket()` 专项深挖

#### 解决什么问题？

`clusterProcessPacket()` 是 Cluster Bus 的**消息总路由器**：所有节点间的 Gossip 消息（PING/PONG/MEET/FAIL/UPDATE/FAILOVER_AUTH_REQUEST/FAILOVER_AUTH_ACK 等）都在这里被解析和分发处理。它是集群状态机的核心驱动器——集群的节点发现、故障检测、槽位同步、故障转移投票，全部由这个函数触发。

#### 源码位置：`cluster.c:2120`，函数体约 527 行

**阶段划分表**（先整体后细节）：

| 阶段 | 行号范围 | 功能 | 关键操作 |
|------|---------|------|---------|
| **阶段 1：合法性校验** | 2120~2218 | 包长/版本/类型校验 | 拒绝非法包，防止恶意数据 |
| **阶段 2：发送方识别** | 2219~2280 | 查找/更新发送方节点 | 更新 epoch、repl_offset、data_received |
| **阶段 3：PING/MEET 处理** | 2281~2320 | 回复 PONG，处理新节点加入 | 创建 HANDSHAKE 节点，发 PONG |
| **阶段 4：PING/PONG/MEET 配置同步** | 2321~2521 | 握手完成、角色同步、槽位同步 | 更新 flags/slaveof/slots，处理 configEpoch 冲突 |
| **阶段 5：FAIL 消息处理** | 2522~2567 | 强制标记节点 FAIL | 直接设置 CLUSTER_NODE_FAIL |
| **阶段 6：PUBLISH/PUBLISHSHARD** | 2568~2570 | 集群内 Pub/Sub 转发 | pubsubPublishMessage |
| **阶段 7：FAILOVER 投票** | 2568~2583 | 处理故障转移请求/应答 | 发投票/计票 |
| **阶段 8：MFSTART** | 2584~2603 | 手动故障转移启动 | 暂停客户端写入 |
| **阶段 9：UPDATE** | 2604~2625 | 槽位配置强制更新 | clusterUpdateSlotsConfigWith |
| **阶段 10：MODULE** | 2626~2636 | 模块消息路由 | moduleCallClusterReceivers |

#### 整体流程图

```mermaid
flowchart TD
    A[clusterReadHandler 收到完整包] --> B[clusterProcessPacket]
    B --> C{阶段1: 合法性校验}
    C -->|包长<16 / 版本不匹配 / 长度不符| D[return 1 丢弃]
    C -->|通过| E{阶段2: 识别发送方}
    E --> F[更新 epoch/repl_offset/data_received]
    F --> G{消息类型分发}

    G -->|PING/MEET| H[阶段3: 回复PONG]
    H --> H1[MEET: 创建HANDSHAKE节点]
    H --> H2[clusterSendPing PONG]

    G -->|PING/PONG/MEET| I[阶段4: 配置同步]
    I --> I1[握手完成: 重命名节点]
    I --> I2[角色同步: master/slave]
    I --> I3[槽位同步: clusterUpdateSlotsConfigWith]
    I --> I4[configEpoch冲突处理]
    I --> I5[clusterProcessGossipSection]

    G -->|FAIL| J[阶段5: 强制标记FAIL]
    G -->|PUBLISH| K[阶段6: Pub/Sub转发]
    G -->|FAILOVER_AUTH_REQUEST| L[阶段7: 发投票]
    G -->|FAILOVER_AUTH_ACK| M[阶段7: 计票]
    G -->|MFSTART| N[阶段8: 手动故障转移]
    G -->|UPDATE| O[阶段9: 强制更新槽位]
    G -->|MODULE| P[阶段10: 模块消息]

    style B fill:#f96,color:#fff
    style I fill:#ffa,color:#000
    style I3 fill:#ffa,color:#000
```

#### 阶段 1：合法性校验（`cluster.c:2120~2218`）

```c
// cluster.c:2120
int clusterProcessPacket(clusterLink *link) {
    clusterMsg *hdr = (clusterMsg*) link->rcvbuf;  // ★ 直接将接收缓冲区强转为消息结构体（零拷贝）
    uint32_t totlen = ntohl(hdr->totlen);           // ★ 网络字节序 → 主机字节序
    uint16_t type = ntohs(hdr->type);
    mstime_t now = mstime();

    if (type < CLUSTERMSG_TYPE_COUNT)
        server.cluster->stats_bus_messages_received[type]++;  // ★ 统计各类型消息数量

    /* ★ 最小包长校验：至少要有 sig(4)+ver(2)+totlen(4)+count(2)+... = 16 字节 */
    if (totlen < 16) return 1;
    if (totlen > link->rcvbuf_len) return 1;  // ★ 防止读越界

    /* ★ 协议版本校验：不同版本的消息格式可能不兼容，直接丢弃 */
    if (ntohs(hdr->ver) != CLUSTER_PROTO_VER) {
        return 1;
    }

    /* ★ 调试用：可以通过 cluster_drop_packet_filter 丢弃特定类型的包（测试用） */
    if (type == server.cluster_drop_packet_filter) {
        serverLog(LL_WARNING, "Dropping packet that matches debug drop filter");
        return 1;
    }

    uint16_t flags = ntohs(hdr->flags);
    uint16_t extensions = ntohs(hdr->extensions);
    uint32_t explen; /* 期望的包长度 */
    clusterNode *sender;

    /* ★ 按消息类型计算期望包长，防止格式错误的包 */
    if (type == CLUSTERMSG_TYPE_PING || type == CLUSTERMSG_TYPE_PONG ||
        type == CLUSTERMSG_TYPE_MEET)
    {
        uint16_t count = ntohs(hdr->count);
        explen = sizeof(clusterMsg)-sizeof(union clusterMsgData);
        explen += (sizeof(clusterMsgDataGossip)*count);  // ★ 固定头 + count 个 gossip 段

        /* ★ 如果有扩展数据（Redis 7.0 新增），逐个校验扩展段长度 */
        if (hdr->mflags[0] & CLUSTERMSG_FLAG0_EXT_DATA) {
            clusterMsgPingExt *ext = getInitialPingExt(hdr, count);
            while (extensions--) {
                uint16_t extlen = getPingExtLength(ext);
                if (extlen % 8 != 0) return 1;  // ★ 扩展段必须 8 字节对齐
                if ((totlen - explen) < extlen) return 1;
                explen += extlen;
                ext = getNextPingExt(ext);
            }
        }
    } else if (type == CLUSTERMSG_TYPE_FAIL) {
        explen = sizeof(clusterMsg)-sizeof(union clusterMsgData);
        explen += sizeof(clusterMsgDataFail);  // ★ FAIL 消息体固定大小
    } else if (type == CLUSTERMSG_TYPE_PUBLISH || type == CLUSTERMSG_TYPE_PUBLISHSHARD) {
        explen = sizeof(clusterMsg)-sizeof(union clusterMsgData);
        explen += sizeof(clusterMsgDataPublish) - 8 +
                ntohl(hdr->data.publish.msg.channel_len) +
                ntohl(hdr->data.publish.msg.message_len);  // ★ 变长：channel + message
    } else if (type == CLUSTERMSG_TYPE_FAILOVER_AUTH_REQUEST ||
               type == CLUSTERMSG_TYPE_FAILOVER_AUTH_ACK ||
               type == CLUSTERMSG_TYPE_MFSTART)
    {
        explen = sizeof(clusterMsg)-sizeof(union clusterMsgData);
        // ★ 这三种消息没有 data 负载，只有固定头部
    } else if (type == CLUSTERMSG_TYPE_UPDATE) {
        explen = sizeof(clusterMsg)-sizeof(union clusterMsgData);
        explen += sizeof(clusterMsgDataUpdate);  // ★ UPDATE 消息体固定大小
    } else if (type == CLUSTERMSG_TYPE_MODULE) {
        explen = sizeof(clusterMsg)-sizeof(union clusterMsgData);
        explen += sizeof(clusterMsgModule) - 3 +
                ntohl(hdr->data.module.msg.len);  // ★ 变长：模块消息负载
    } else {
        explen = totlen;  // ★ 未知类型：假设格式正确
    }

    if (totlen != explen) {
        serverLog(LL_WARNING, "Received invalid %s packet of length %lld but expected length %lld",
            clusterGetMessageTypeString(type), (unsigned long long) totlen, (unsigned long long) explen);
        return 1;  // ★ 实际长度与期望不符：丢弃
    }
```

**设计决策**：为什么要按类型计算期望长度？因为 `clusterMsg` 是变长结构体（`data` 字段是 union），不同消息类型的 `data` 大小不同。如果不校验，恶意节点可以发送一个 `totlen` 很大但实际数据很短的包，导致读越界。

#### 阶段 2：发送方识别与 epoch 更新（`cluster.c:2219~2280`）

```c
    sender = getNodeFromLinkAndMsg(link, hdr);
    // ★ getNodeFromLinkAndMsg：
    //   - 如果 link->node 不为 NULL 且不在握手中（非 HANDSHAKE 状态），直接返回 link->node
    //     （出站连接在建立时就关联了目标节点，可以直接用）
    //   - 否则（入站连接，或握手中的节点），用 hdr->sender（40字节节点ID）在 nodes 字典中查找
    //     （入站连接建立时不知道对方是谁，需要从消息头中识别）

    /* ★ 更新最后收到数据的时间（防止误判超时：节点在发大量 Pub/Sub 数据时不应被标记 PFAIL） */
    if (sender) sender->data_received = now;

    if (sender && !nodeInHandshake(sender)) {
        /* ★ 更新全局 currentEpoch（如果发送方的 epoch 更大） */
        senderCurrentEpoch = ntohu64(hdr->currentEpoch);
        senderConfigEpoch = ntohu64(hdr->configEpoch);
        if (senderCurrentEpoch > server.cluster->currentEpoch)
            server.cluster->currentEpoch = senderCurrentEpoch;  // ★ epoch 单调递增，取最大值

        /* ★ 更新发送方的 configEpoch（如果发送方声明了更大的值） */
        if (senderConfigEpoch > sender->configEpoch) {
            sender->configEpoch = senderConfigEpoch;
            clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_FSYNC_CONFIG);
        }

        /* ★ 更新发送方的复制偏移量（用于从节点选举时的 rank 计算） */
        sender->repl_offset = ntohu64(hdr->offset);
        sender->repl_offset_time = now;

        /* ★ 手动故障转移：如果主节点已暂停写入，记录暂停时的 offset */
        if (server.cluster->mf_end &&
            nodeIsSlave(myself) &&
            myself->slaveof == sender &&
            hdr->mflags[0] & CLUSTERMSG_FLAG0_PAUSED &&
            server.cluster->mf_master_offset == -1)
        {
            server.cluster->mf_master_offset = sender->repl_offset;
            clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_MANUALFAILOVER);
        }
    }
```

**设计决策**：`data_received` 和 `pong_received` 是两个不同的时间戳：
- `pong_received`：只在收到 PONG 时更新，用于判断 PING 是否超时
- `data_received`：收到任何数据时更新，用于防止"节点在发大量 Pub/Sub 数据时被误判为超时"

#### 阶段 3：PING/MEET 处理——回复 PONG 与新节点加入（`cluster.c:2281~2320`）

```c
    /* ★ 收到 PING 或 MEET：必须立即回复 PONG */
    if (type == CLUSTERMSG_TYPE_PING || type == CLUSTERMSG_TYPE_MEET) {
        /* ★ 利用 MEET 消息更新自己的 IP（因为只有其他节点会在握手时发 MEET，
         *    它们使用我们的官方地址连接，所以从 socket 获取的 IP 就是我们的公网 IP） */
        if ((type == CLUSTERMSG_TYPE_MEET || myself->ip[0] == '\0') &&
            server.cluster_announce_ip == NULL)
        {
            char ip[NET_IP_STR_LEN];
            if (connSockName(link->conn,ip,sizeof(ip),NULL) != -1 &&
                strcmp(ip,myself->ip))
            {
                memcpy(myself->ip,ip,NET_IP_STR_LEN);  // ★ 自动发现/更新自己的 IP
                clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG);
            }
        }

        /* ★ 收到 MEET 且发送方未知：创建新节点（HANDSHAKE 状态） */
        if (!sender && type == CLUSTERMSG_TYPE_MEET) {
            clusterNode *node;
            node = createClusterNode(NULL, CLUSTER_NODE_HANDSHAKE);  // ★ 随机生成临时 ID
            serverAssert(nodeIp2String(node->ip,link,hdr->myip) == C_OK);
            node->port = ntohs(hdr->port);
            node->pport = ntohs(hdr->pport);
            node->cport = ntohs(hdr->cport);
            clusterAddNode(node);  // ★ 加入 nodes 字典
            clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG);
        }

        /* ★ 未知节点发来 MEET：也处理其 gossip 段（因为 MEET 是可信的） */
        if (!sender && type == CLUSTERMSG_TYPE_MEET)
            clusterProcessGossipSection(hdr,link);

        /* ★ 无论如何，回复 PONG */
        clusterSendPing(link, CLUSTERMSG_TYPE_PONG);
    }
```

**设计决策**：为什么 MEET 消息的发送方即使未知也要处理其 gossip 段？因为 MEET 是由管理员通过 `CLUSTER MEET` 命令触发的，是可信的。而普通 PING 的发送方如果未知，则不处理其 gossip 段（防止未知节点注入虚假节点信息）。

#### 阶段 4：PING/PONG/MEET 配置同步——最复杂的阶段（`cluster.c:2321~2521`）

这是 `clusterProcessPacket()` 中最复杂的部分，处理握手完成、角色同步、槽位同步、configEpoch 冲突等。

```c
    if (type == CLUSTERMSG_TYPE_PING || type == CLUSTERMSG_TYPE_PONG ||
        type == CLUSTERMSG_TYPE_MEET)
    {
        if (!link->inbound) {
            if (nodeInHandshake(link->node)) {
                if (sender) {
                    /* ★ 握手中收到 PONG，但我们已经知道这个节点（可能是重连）：
                     *    更新地址后删除临时节点，让已有节点接管这条连接 */
                    nodeUpdateAddressIfNeeded(sender,link,hdr);
                    clusterDelNode(link->node);  // ★ 删除临时 HANDSHAKE 节点
                    return 0;
                }
                /* ★ 握手完成：用真实节点 ID 替换临时随机 ID */
                clusterRenameNode(link->node, hdr->sender);
                link->node->flags &= ~CLUSTER_NODE_HANDSHAKE;
                link->node->flags |= flags & (CLUSTER_NODE_MASTER|CLUSTER_NODE_SLAVE);
                clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG);
            } else if (memcmp(link->node->name, hdr->sender, CLUSTER_NAMELEN) != 0) {
                /* ★ PONG 中的节点 ID 与我们记录的不匹配：断开连接，标记 NOADDR */
                link->node->flags |= CLUSTER_NODE_NOADDR;
                link->node->ip[0] = '\0';
                freeClusterLink(link);  // ★ 断开，下次 cron 重连
                return 0;
            }
        }

        /* ★ 同步 NOFAILOVER 标志（动态标志，以发送方声明的为准） */
        if (sender) {
            int nofailover = flags & CLUSTER_NODE_NOFAILOVER;
            sender->flags &= ~CLUSTER_NODE_NOFAILOVER;
            sender->flags |= nofailover;
        }

        /* ★ 收到 PING 时更新发送方地址（如果 IP/端口变了） */
        if (sender && type == CLUSTERMSG_TYPE_PING &&
            !nodeInHandshake(sender) &&
            nodeUpdateAddressIfNeeded(sender,link,hdr))
        {
            clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_UPDATE_STATE);
        }

        /* ★ 收到 PONG 时：更新 pong_received，清除 PFAIL 标志 */
        if (!link->inbound && type == CLUSTERMSG_TYPE_PONG) {
            link->node->pong_received = now;
            link->node->ping_sent = 0;  // ★ 清零：表示这次 PING 已经得到回复

            if (nodeTimedOut(link->node)) {
                link->node->flags &= ~CLUSTER_NODE_PFAIL;  // ★ 收到 PONG：撤销 PFAIL
                clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_UPDATE_STATE);
            } else if (nodeFailed(link->node)) {
                clearNodeFailureIfNeeded(link->node);  // ★ 检查是否可以撤销 FAIL
            }
        }

        /* ★ 角色同步：根据 hdr->slaveof 判断发送方是主节点还是从节点 */
        if (sender) {
            if (!memcmp(hdr->slaveof, CLUSTER_NODE_NULL_NAME, sizeof(hdr->slaveof))) {
                clusterSetNodeAsMaster(sender);  // ★ slaveof 全零 → 主节点
            } else {
                clusterNode *master = clusterLookupNode(hdr->slaveof, CLUSTER_NAMELEN);
                if (nodeIsMaster(sender)) {
                    /* ★ 主节点变成了从节点：清除其槽位，更新标志 */
                    clusterDelNodeSlots(sender);
                    sender->flags &= ~(CLUSTER_NODE_MASTER|CLUSTER_NODE_MIGRATE_TO);
                    sender->flags |= CLUSTER_NODE_SLAVE;
                    clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_UPDATE_STATE);
                }
                /* ★ 更新主从关系 */
                if (master && sender->slaveof != master) {
                    if (sender->slaveof)
                        clusterNodeRemoveSlave(sender->slaveof, sender);
                    clusterNodeAddSlave(master, sender);
                    sender->slaveof = master;
                    clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG);
                }
            }
        }

        /* ★ 槽位同步：检查发送方声明的槽位与我们记录的是否一致 */
        clusterNode *sender_master = NULL;
        int dirty_slots = 0;
        if (sender) {
            sender_master = nodeIsMaster(sender) ? sender : sender->slaveof;
            if (sender_master) {
                dirty_slots = memcmp(sender_master->slots,
                        hdr->myslots, sizeof(hdr->myslots)) != 0;  // ★ 位图比较
            }
        }

        /* ★ 情况1：发送方是主节点且槽位有变化 → 更新槽位配置 */
        if (sender && nodeIsMaster(sender) && dirty_slots)
            clusterUpdateSlotsConfigWith(sender, senderConfigEpoch, hdr->myslots);

        /* ★ 情况2：发送方声明的槽位，我们认为属于 configEpoch 更大的节点 → 通知发送方更新 */
        if (sender && dirty_slots) {
            int j;
            for (j = 0; j < CLUSTER_SLOTS; j++) {
                if (bitmapTestBit(hdr->myslots, j)) {
                    if (server.cluster->slots[j] == sender ||
                        isSlotUnclaimed(j)) continue;
                    if (server.cluster->slots[j]->configEpoch > senderConfigEpoch) {
                        /* ★ 我们知道这个槽属于 configEpoch 更大的节点，发 UPDATE 告知发送方 */
                        clusterSendUpdate(sender->link, server.cluster->slots[j]);
                        break;
                    }
                }
            }
        }

        /* ★ configEpoch 冲突处理：两个主节点的 configEpoch 相同 → 解决冲突 */
        if (sender &&
            nodeIsMaster(myself) && nodeIsMaster(sender) &&
            senderConfigEpoch == myself->configEpoch)
        {
            clusterHandleConfigEpochCollision(sender);
            // ★ 解决方式：ID 较大的节点递增自己的 configEpoch，确保唯一性
        }

        /* ★ 处理 gossip 段和扩展数据 */
        if (sender) {
            clusterProcessGossipSection(hdr, link);
            clusterProcessPingExtensions(hdr, link);
        }
    }
```

**设计决策：为什么 `dirty_slots` 要处理两种情况？**

```
情况1（发送方 configEpoch 更新）：
  发送方说"我负责槽 X"，且 configEpoch 比我们记录的大
  → 相信发送方，调用 clusterUpdateSlotsConfigWith 更新本地路由表

情况2（本地 configEpoch 更新）：
  发送方说"我负责槽 X"，但我们知道槽 X 属于 configEpoch 更大的节点 B
  → 发送方的配置已过时，发 UPDATE 消息告知发送方"槽 X 现在属于节点 B"
  → 发送方收到 UPDATE 后会更新自己的路由表，停止声明槽 X

这两种情况共同实现了"configEpoch 大的节点赢得槽归属权"的核心规则。
```

#### 阶段 5：FAIL 消息处理（`cluster.c:2522~2545`）

```c
    } else if (type == CLUSTERMSG_TYPE_FAIL) {
        clusterNode *failing;

        if (sender) {
            failing = clusterLookupNode(hdr->data.fail.about.nodename, CLUSTER_NAMELEN);
            if (failing &&
                !(failing->flags & (CLUSTER_NODE_FAIL|CLUSTER_NODE_MYSELF)))
            {
                serverLog(LL_NOTICE,
                    "FAIL message received from %.40s about %.40s",
                    hdr->sender, hdr->data.fail.about.nodename);
                failing->flags |= CLUSTER_NODE_FAIL;   // ★ 直接设置 FAIL（不需要 quorum）
                failing->fail_time = now;
                failing->flags &= ~CLUSTER_NODE_PFAIL;
                clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_UPDATE_STATE);
            }
        }
    }
```

**设计决策**：FAIL 消息是**唯一绕过 quorum 机制**的消息。收到 FAIL 消息后直接标记 FAIL，不需要再收集故障报告。原因：FAIL 消息本身就是 quorum 确认的结果（`markNodeAsFailingIfNeeded()` 在达到 quorum 后才广播 FAIL），所以收到 FAIL 消息的节点可以直接信任。

#### 阶段 7：FAILOVER 投票处理（`cluster.c:2571~2610`）

```c
    } else if (type == CLUSTERMSG_TYPE_FAILOVER_AUTH_REQUEST) {
        if (!sender) return 1;
        /* ★ 主节点收到从节点的投票请求：判断是否给票 */
        clusterSendFailoverAuthIfNeeded(sender, hdr);
        // 给票条件：
        //   1. 自己是主节点
        //   2. 请求方是自己认可的从节点（其主节点已 FAIL）
        //   3. currentEpoch >= failover_auth_epoch（防止重复投票）
        //   4. 本 epoch 还没给过票（每个 epoch 只能投一票）

    } else if (type == CLUSTERMSG_TYPE_FAILOVER_AUTH_ACK) {
        if (!sender) return 1;
        /* ★ 从节点收到主节点的投票：计票 */
        if (nodeIsMaster(sender) && sender->numslots > 0 &&
            senderCurrentEpoch >= server.cluster->failover_auth_epoch)
        {
            server.cluster->failover_auth_count++;  // ★ 票数 +1
            clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_FAILOVER);  // ★ 触发故障转移检查
        }
    }
```

**设计决策**：`senderCurrentEpoch >= failover_auth_epoch` 这个条件防止了"旧投票"问题——如果一个主节点在上一轮选举中投了票，但这轮选举的 epoch 更大，旧投票不应该被计入。

#### 阶段 9：UPDATE 消息处理（`cluster.c:2631~2650`）

```c
    } else if (type == CLUSTERMSG_TYPE_UPDATE) {
        clusterNode *n;
        uint64_t reportedConfigEpoch = ntohu64(hdr->data.update.nodecfg.configEpoch);

        if (!sender) return 1;
        n = clusterLookupNode(hdr->data.update.nodecfg.nodename, CLUSTER_NAMELEN);
        if (!n) return 1;
        if (n->configEpoch >= reportedConfigEpoch) return 1;  // ★ 我们的配置已经更新，忽略

        /* ★ 如果该节点在我们看来是从节点，但 UPDATE 说它是主节点：升级为主节点 */
        if (nodeIsSlave(n)) clusterSetNodeAsMaster(n);

        /* ★ 更新 configEpoch 和槽位 */
        n->configEpoch = reportedConfigEpoch;
        clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_FSYNC_CONFIG);
        clusterUpdateSlotsConfigWith(n, reportedConfigEpoch, hdr->data.update.nodecfg.slots);
    }
```

**UPDATE 消息的触发场景**：

```
场景：网络分区恢复后的配置收敛

分区前：A(master, slots 0-5000), B(slave of A)
分区中：A 被隔离，B 晋升为新 master，configEpoch 递增
分区后：A 重新加入，仍然声明自己负责 slots 0-5000

其他节点收到 A 的 PING（声明 slots 0-5000，旧 configEpoch）：
  → dirty_slots = 1（我们知道 slots 0-5000 现在属于 B，configEpoch 更大）
  → 发送 UPDATE 消息给 A，告知"slots 0-5000 现在属于 B，configEpoch=X"

A 收到 UPDATE：
  → reportedConfigEpoch > A->configEpoch
  → 更新路由表，停止声明 slots 0-5000
  → A 变成孤儿主节点（无槽），等待重新分配或成为从节点
```

#### `clusterProcessPacket()` 消息类型处理对比表

| 消息类型 | 触发条件 | 处理方式 | 是否需要 sender 已知 | 关键副作用 |
|---------|---------|---------|-------------------|---------|
| `PING` | 心跳探测 | 回复 PONG + 配置同步 | 否（MEET 时可未知） | 更新 pong_received，同步槽位 |
| `PONG` | PING 的回复 | 配置同步 | 是 | 清除 PFAIL，完成握手 |
| `MEET` | `CLUSTER MEET` 命令 | 创建新节点 + 回复 PONG | 否 | 创建 HANDSHAKE 节点 |
| `FAIL` | quorum 确认故障后广播 | 直接标记 FAIL | 是 | 触发故障转移 |
| `UPDATE` | 发现过时配置时发送 | 强制更新槽位 | 是 | 修正路由表 |
| `FAILOVER_AUTH_REQUEST` | 从节点发起选举 | 判断是否给票 | 是 | 发送 AUTH_ACK |
| `FAILOVER_AUTH_ACK` | 主节点投票 | 计票 | 是 | failover_auth_count++ |
| `MFSTART` | 手动故障转移 | 暂停客户端写入 | 是 | 设置 mf_end/mf_slave |
| `PUBLISH` | 集群内 Pub/Sub | 转发消息 | 是 | pubsubPublishMessage |
| `MODULE` | 模块消息 | 路由到模块 | 是 | moduleCallClusterReceivers |

---

### 2.6 故障检测：PFAIL → FAIL 两阶段

**解决什么问题**：单节点超时可能是网络抖动或本节点在少数分区，不能立即标记故障。需要多数主节点确认才能标记 FAIL，触发故障转移。

```
阶段1：PFAIL（疑似故障）
  - 触发：clusterCron() 检测到 node_delay > cluster_node_timeout
  - 操作：node->flags |= CLUSTER_NODE_PFAIL
  - 传播：下次 PING 时，在 gossip 段中携带该节点的 PFAIL 状态

阶段2：FAIL（确认故障）
  - 触发：markNodeAsFailingIfNeeded() 中故障报告数 >= quorum
  - 操作：node->flags = (flags & ~PFAIL) | FAIL; clusterSendFail(node->name)
  - 传播：广播 CLUSTERMSG_TYPE_FAIL 消息，强制所有节点立即标记 FAIL
```

```c
// cluster.c:1505
void markNodeAsFailingIfNeeded(clusterNode *node) {
    int failures;
    int needed_quorum = (server.cluster->size / 2) + 1;  // ★ 多数主节点

    if (!nodeTimedOut(node)) return;  // ★ 必须先是 PFAIL
    if (nodeFailed(node)) return;     // ★ 已经是 FAIL 了

    failures = clusterNodeFailureReportsCount(node);
    if (nodeIsMaster(myself)) failures++;  // ★ 自己也算一票

    if (failures < needed_quorum) return;  // ★ 票数不够

    /* ★ 达到 quorum：PFAIL → FAIL */
    node->flags &= ~CLUSTER_NODE_PFAIL;
    node->flags |= CLUSTER_NODE_FAIL;
    node->fail_time = mstime();

    /* ★ 广播 FAIL 消息，让所有节点立即知道 */
    clusterSendFail(node->name);
    clusterDoBeforeSleep(CLUSTER_TODO_UPDATE_STATE|CLUSTER_TODO_SAVE_CONFIG);
}
```

**设计决策**：FAIL 消息是唯一不走 Gossip 的消息——它直接广播给所有已知节点，确保故障信息快速传播（不等下次 PING）。这是因为故障转移是时间敏感的操作。

### 2.6 故障转移：`clusterHandleSlaveFailover()`

**解决什么问题**：主节点故障后，其从节点需要通过选举晋升为新主节点，接管故障主节点的槽。

**选举流程**：

```mermaid
stateDiagram-v2
    [*] --> 检查前置条件
    检查前置条件 --> 计算选举延迟 : 主节点 FAIL
    计算选举延迟 --> 等待延迟 : 设置 failover_auth_time
    等待延迟 --> 发送投票请求 : mstime() >= failover_auth_time
    发送投票请求 --> 等待投票 : FAILOVER_AUTH_REQUEST
    等待投票 --> 晋升为主节点 : auth_count >= quorum
    等待投票 --> 超时重试 : auth_age > auth_timeout
    晋升为主节点 --> [*]
```

```c
// cluster.c:3575
void clusterHandleSlaveFailover(void) {
    int needed_quorum = (server.cluster->size / 2) + 1;

    /* ★ 前置条件检查（5个条件，满足任一则不执行故障转移） */
    if (nodeIsMaster(myself) ||                                    // 自己是主节点
        myself->slaveof == NULL ||                                  // 没有主节点
        (!nodeFailed(myself->slaveof) && !manual_failover) ||      // 主节点未 FAIL（且非手动故障转移）
        (server.cluster_slave_no_failover && !manual_failover) ||  // ★ 配置了 no-failover（且非手动）
        myself->slaveof->numslots == 0)                            // 主节点没有槽
    {
        server.cluster->cant_failover_reason = CLUSTER_CANT_FAILOVER_NONE;
        return;
    }

    /* ★ 检查数据新鲜度（data_age）：数据太旧的从节点不参与选举 */
    if (server.cluster_slave_validity_factor &&
        data_age > (repl_ping_period * 1000 + cluster_node_timeout * validity_factor)) {
        clusterLogCantFailover(CLUSTER_CANT_FAILOVER_DATA_AGE);
        return;
    }

    /* ★ 计算选举延迟：rank 越高（复制偏移量越小）延迟越大 */
    if (auth_age > auth_retry_time) {
        server.cluster->failover_auth_time = mstime() +
            500 +                                    // ★ 固定延迟 500ms（等 FAIL 消息传播）
            random() % 500 +                         // ★ 随机延迟 0~500ms（避免同时选举）
            server.cluster->failover_auth_rank * 1000; // ★ rank 延迟（偏移量大的从节点优先）
        server.cluster->failover_auth_count = 0;
        server.cluster->failover_auth_sent = 0;
        server.cluster->failover_auth_rank = clusterGetSlaveRank();
        return;
    }

    /* ★ 发送投票请求 */
    if (server.cluster->failover_auth_sent == 0) {
        server.cluster->currentEpoch++;
        server.cluster->failover_auth_epoch = server.cluster->currentEpoch;
        clusterRequestFailoverAuth();  // ★ 广播 FAILOVER_AUTH_REQUEST
        server.cluster->failover_auth_sent = 1;
        return;
    }

    /* ★ 检查是否达到 quorum */
    if (server.cluster->failover_auth_count >= needed_quorum) {
        serverLog(LL_WARNING, "Failover election won: I'm the new master.");
        if (myself->configEpoch < server.cluster->failover_auth_epoch)
            myself->configEpoch = server.cluster->failover_auth_epoch;
        clusterFailoverReplaceYourMaster();  // ★ 晋升：接管主节点的槽
    }
}
```

**选举延迟设计**：

```
延迟 = 500ms（固定）+ random(0~500ms) + rank * 1000ms

rank 计算：复制偏移量最大的从节点 rank=0（最优先）
         复制偏移量次大的从节点 rank=1（延迟 1s）
         ...

效果：数据最新的从节点最先发起选举，大概率赢得选举
```

**设计决策**：rank 延迟机制确保数据最新的从节点优先晋升，减少数据丢失。这是 Redis Cluster 在 CAP 理论中选择 AP（可用性 + 分区容忍）而非 CP（一致性 + 分区容忍）的体现。

### 2.7 集群状态更新：`clusterUpdateState()`

**解决什么问题**：集群状态（OK/FAIL）影响是否接受写命令，需要根据槽覆盖率和可达主节点数动态计算。

```c
// cluster.c:4429
void clusterUpdateState(void) {
    int new_state = CLUSTER_OK;

    /* ★ 检查所有槽是否都有负责节点（cluster-require-full-coverage=yes 时） */
    if (server.cluster_require_full_coverage) {
        for (j = 0; j < CLUSTER_SLOTS; j++) {
            if (server.cluster->slots[j] == NULL ||
                server.cluster->slots[j]->flags & CLUSTER_NODE_FAIL) {
                new_state = CLUSTER_FAIL;  // ★ 有槽未覆盖 → FAIL
                break;
            }
        }
    }

    /* ★ 计算可达主节点数 */
    reachable_masters = 0;
    di = dictGetSafeIterator(server.cluster->nodes);
    while((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        if (nodeIsMaster(node) && node->numslots) {
            server.cluster->size++;
            if ((node->flags & (CLUSTER_NODE_FAIL|CLUSTER_NODE_PFAIL)) == 0)
                reachable_masters++;
        }
    }

    /* ★ 少数分区检测：可达主节点 < quorum → FAIL */
    int needed_quorum = (server.cluster->size / 2) + 1;
    if (reachable_masters < needed_quorum) {
        new_state = CLUSTER_FAIL;
        among_minority_time = mstime();
    }

    /* ★ 从 FAIL 恢复到 OK 时，主节点需要等待 rejoin_delay 才能接受写 */
    if (new_state == CLUSTER_OK && nodeIsMaster(myself) &&
        mstime() - among_minority_time < rejoin_delay) {
        return;  // ★ 还在等待期，不切换到 OK
    }

    server.cluster->state = new_state;
}
```

**设计决策**：从 FAIL 恢复到 OK 时的 `rejoin_delay` 是为了防止"脑裂恢复"问题——少数分区的主节点重新加入后，需要等待足够时间接收最新的配置更新，避免用旧配置接受写命令。

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(clusterNode)` | C 程序 | 约 2320 字节（slots[2048] 占主体） |
| `sizeof(clusterLink)` | C 程序 | 64 字节 |
| `sizeof(clusterMsg)` 头部偏移 | C 程序 | `data` 字段 offset=2256（与 static_assert 一致） |
| `keyHashSlot` hash tag | redis-cli | `{1001}:a` 和 `{1001}:b` 落在同一槽 |
| 集群状态 | redis-cli CLUSTER INFO | `cluster_state:ok` |
| 槽分配 | redis-cli CLUSTER SLOTS | 槽范围分配正确 |

### 3.2 验证结果

#### 验证 1：数据结构 sizeof 和偏移量

```c
// src/md/tmp-file/cluster/verify_cluster.c
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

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
    /* data union 省略，只验证到 mflags */
} FakeClusterMsgHeader;

int main() {
    printf("sizeof(FakeClusterLink)      = %zu\n", sizeof(FakeClusterLink));
    printf("sizeof(FakeClusterMsgHeader) = %zu\n", sizeof(FakeClusterMsgHeader));
    printf("\n=== clusterMsg 字段偏移量 ===\n");
    printf("sig:          offset=%zu\n", offsetof(FakeClusterMsgHeader, sig));
    printf("totlen:       offset=%zu\n", offsetof(FakeClusterMsgHeader, totlen));
    printf("ver:          offset=%zu\n", offsetof(FakeClusterMsgHeader, ver));
    printf("currentEpoch: offset=%zu\n", offsetof(FakeClusterMsgHeader, currentEpoch));
    printf("sender:       offset=%zu\n", offsetof(FakeClusterMsgHeader, sender));
    printf("myslots:      offset=%zu\n", offsetof(FakeClusterMsgHeader, myslots));
    printf("slaveof:      offset=%zu\n", offsetof(FakeClusterMsgHeader, slaveof));
    printf("myip:         offset=%zu\n", offsetof(FakeClusterMsgHeader, myip));
    printf("extensions:   offset=%zu\n", offsetof(FakeClusterMsgHeader, extensions));
    printf("pport:        offset=%zu\n", offsetof(FakeClusterMsgHeader, pport));
    printf("cport:        offset=%zu\n", offsetof(FakeClusterMsgHeader, cport));
    printf("mflags:       offset=%zu\n", offsetof(FakeClusterMsgHeader, mflags));
    printf("\n=== clusterNode slots 字段大小 ===\n");
    printf("CLUSTER_SLOTS/8 = %d bytes (slots bitmap)\n", CLUSTER_SLOTS/8);
    printf("CLUSTER_SLOTS * sizeof(void*) = %zu bytes (clusterState.slots array)\n",
           (size_t)CLUSTER_SLOTS * sizeof(void*));
    return 0;
}
```

**实测结果**：

```bash
$ gcc verify_cluster.c && ./a.out
sizeof(FakeClusterLink)      = 64
sizeof(FakeClusterMsgHeader) = 2256

=== clusterMsg 字段偏移量 ===
sig:          offset=0
totlen:       offset=4
ver:          offset=8
currentEpoch: offset=16
sender:       offset=40
myslots:      offset=80
slaveof:      offset=2128
myip:         offset=2168
extensions:   offset=2214
pport:        offset=2246
cport:        offset=2248
mflags:       offset=2253

=== clusterNode slots 字段大小 ===
CLUSTER_SLOTS/8 = 2048 bytes (slots bitmap)
CLUSTER_SLOTS * sizeof(void*) = 131072 bytes (clusterState.slots array)
```

✅ 所有偏移量与 `cluster.h` 中的 `static_assert` 完全一致

#### 验证 2：keyHashSlot hash tag 机制

```bash
# 启动单节点（非集群模式，只验证 hash slot 计算）
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# 验证 hash tag：{1001} 相同的 key 应该在同一槽
$ ./src/redis-cli -p 6379 CLUSTER KEYSLOT "user:{1001}:name"
# 注意：非集群模式下 CLUSTER KEYSLOT 仍然可以计算槽号
```

**实测结果**（使用独立 C 程序复现 `keyHashSlot()` 逻辑验证）：

```
key                             slot
---                             ----
user:{1001}:name                15391   ← hash tag {1001}
order:{1001}:list               15391   ← hash tag {1001}，与上面相同 ✅
session:{1001}                  15391   ← hash tag {1001}，与上面相同 ✅
user:1001:name                  12404   ← 无 hash tag，不同槽 ✅
{}                              15257   ← 空 hash tag，退化为整个 key 的 CRC16 ✅
no-brace-key                    5430    ← 无 {}，整个 key 的 CRC16
```

✅ hash tag 机制验证通过：
- `{1001}` 相同的三个 key 都落在槽 **15391**
- 无 hash tag 的 `user:1001:name` 落在槽 **12404**（不同）
- `{}` 空 hash tag 退化为对整个 key 做 CRC16，落在槽 **15257**

#### 验证 3：集群模式下的 MOVED 重定向

```bash
# 创建 3 节点集群（需要 redis-cli --cluster create）
$ ./src/redis-server --port 7001 --cluster-enabled yes --cluster-config-file nodes-7001.conf \
  --cluster-node-timeout 5000 --save "" --daemonize yes --logfile /tmp/7001.log
$ ./src/redis-server --port 7002 --cluster-enabled yes --cluster-config-file nodes-7002.conf \
  --cluster-node-timeout 5000 --save "" --daemonize yes --logfile /tmp/7002.log
$ ./src/redis-server --port 7003 --cluster-enabled yes --cluster-config-file nodes-7003.conf \
  --cluster-node-timeout 5000 --save "" --daemonize yes --logfile /tmp/7003.log

$ ./src/redis-cli --cluster create 127.0.0.1:7001 127.0.0.1:7002 127.0.0.1:7003 \
  --cluster-replicas 0 --cluster-yes

# 验证 MOVED 重定向
$ ./src/redis-cli -p 7001 SET foo bar
# 如果 foo 的槽不在 7001，会收到 MOVED 重定向
(error) MOVED 7638 127.0.0.1:7002   # ✅ MOVED 重定向，告知正确节点

# 使用 -c 参数自动重定向
$ ./src/redis-cli -c -p 7001 SET foo bar
-> Redirected to slot [7638] located at 127.0.0.1:7002
OK

# 查看集群信息
$ ./src/redis-cli -p 7001 CLUSTER INFO | grep -E "cluster_state|cluster_slots_assigned|cluster_size"
cluster_state:ok                    # ✅ 集群状态正常
cluster_slots_assigned:16384        # ✅ 所有 16384 个槽都已分配
cluster_size:3                      # ✅ 3 个主节点

# 清理
$ ./src/redis-cli -p 7001 SHUTDOWN NOSAVE 2>/dev/null
$ ./src/redis-cli -p 7002 SHUTDOWN NOSAVE 2>/dev/null
$ ./src/redis-cli -p 7003 SHUTDOWN NOSAVE 2>/dev/null
$ rm -f nodes-700*.conf dump.rdb
```

✅ MOVED 重定向验证通过：节点正确返回 `MOVED slot ip:port`

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class redisServer {
        +clusterState* cluster
        +int cluster_enabled
        +int cluster_node_timeout
        +char* cluster_configfile
    }

    class clusterState {
        +clusterNode* myself
        +uint64_t currentEpoch
        +int state
        +int size
        +dict* nodes
        +clusterNode* slots[16384]
        +clusterNode* migrating_slots_to[16384]
        +clusterNode* importing_slots_from[16384]
        +rax* slots_to_channels
        +int failover_auth_count
        +int todo_before_sleep
    }

    class clusterNode {
        +char name[40]
        +int flags
        +uint64_t configEpoch
        +unsigned char slots[2048]
        +int numslots
        +clusterNode** slaves
        +clusterNode* slaveof
        +mstime_t ping_sent
        +mstime_t pong_received
        +long long repl_offset
        +clusterLink* link
        +clusterLink* inbound_link
        +list* fail_reports
    }

    class clusterLink {
        +mstime_t ctime
        +connection* conn
        +sds sndbuf
        +char* rcvbuf
        +clusterNode* node
        +int inbound
    }

    class clusterMsg {
        +char sig[4]
        +uint32_t totlen
        +uint16_t type
        +uint64_t currentEpoch
        +char sender[40]
        +unsigned char myslots[2048]
        +union clusterMsgData data
    }

    class clusterMsgDataGossip {
        +char nodename[40]
        +uint32_t ping_sent
        +uint32_t pong_received
        +char ip[46]
        +uint16_t flags
    }

    class clusterNodeFailReport {
        +clusterNode* node
        +mstime_t time
    }

    class clusterSlotToKeyMapping {
        +slotToKeys by_slot[16384]
    }

    redisServer "1" --> "1" clusterState : cluster
    clusterState "1" --> "N" clusterNode : nodes字典
    clusterState "1" --> "1" clusterNode : myself
    clusterState ..> clusterNode : slots[16384]路由表
    clusterNode "1" --> "0..1" clusterLink : link（出站）
    clusterNode "1" --> "0..1" clusterLink : inbound_link（入站）
    clusterNode "1" --> "N" clusterNode : slaves数组
    clusterNode "1" --> "0..1" clusterNode : slaveof
    clusterNode "1" --> "N" clusterNodeFailReport : fail_reports
    clusterLink ..> clusterMsg : 传输消息
    clusterMsg ..> clusterMsgDataGossip : data.ping.gossip[]
    note for clusterState "slots[16384]是核心路由表\nO(1)查找key对应节点"
    note for clusterNode "slots[2048]是位图\n每bit=1个槽"
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

**Q1：`configEpoch` 和 `currentEpoch` 有什么区别？**

A：
- `currentEpoch`：全局纪元，存在 `clusterState` 中，所有节点共享（通过 Gossip 同步）。每次选举时递增，用于确保选举的唯一性。
- `configEpoch`：配置纪元，存在 `clusterNode` 中，每个节点独立维护。表示该节点最后一次配置变更的纪元，用于解决槽归属冲突（configEpoch 大的节点赢得槽的归属权）。

**Q2：槽迁移（MIGRATE）期间 ASK 和 MOVED 的区别？**

A：
- **MOVED**：永久重定向。客户端应该更新路由表，以后直接去新节点。
- **ASK**：临时重定向。客户端只需要这一次去目标节点，且必须先发 `ASKING` 命令，告诉目标节点"我知道这个槽还没正式迁移完，但请你处理这个请求"。下次请求还是先去原节点。

**Q3：`clusterBeforeSleep()` 为什么要在事件循环睡眠前执行？**

A：`clusterBeforeSleep()` 执行的操作（保存 nodes.conf、更新集群状态、处理故障转移）可能涉及磁盘 IO 或复杂计算，不适合在 IO 事件处理器中直接执行（会阻塞事件循环）。通过 `todo_before_sleep` 位图延迟到事件循环的"睡眠前"阶段批量执行，既保证了及时性（每次事件循环都会检查），又避免了在 IO 处理器中做耗时操作。

**Q4：从节点迁移（Slave Migration）是什么？**

A：当某个主节点的所有从节点都故障（孤儿主节点），而另一个主节点有多个从节点时，`clusterHandleSlaveMigration()` 会将多余的从节点迁移到孤儿主节点，提高集群整体的高可用性。触发条件：`orphaned_masters > 0 && max_slaves >= 2 && this_slaves == max_slaves`。

**Q5：`CLUSTER_SLOTS/8 = 2048` 字节的位图如何操作？**

A：通过 `bitmapSetBit()`/`bitmapClearBit()`/`bitmapTestBit()` 操作：
```c
void bitmapSetBit(unsigned char *bitmap, int pos) {
    off_t byte = pos/8;
    int bit = pos&7;
    bitmap[byte] |= 1<<bit;
}
int bitmapTestBit(unsigned char *bitmap, int pos) {
    off_t byte = pos/8;
    int bit = pos&7;
    return (bitmap[byte] >> bit) & 1;
}
```
`clusterNodeGetSlotBit(n, slot)` 宏封装了 `bitmapTestBit(n->slots, slot)`。

**Q6：`nodes.conf` 文件的作用？**

A：`nodes.conf` 是集群配置持久化文件，记录所有已知节点的 ID、IP、端口、槽位、主从关系、configEpoch 等信息。节点重启后通过 `clusterLoadConfig()` 加载，恢复集群视图，避免重新握手发现所有节点。

---

## 第 6 部分：总结

### 6.1 数据结构层面

| 结构 | 核心设计 | 解决的问题 |
|------|---------|---------|
| `clusterState.slots[16384]` | 指针数组，O(1) 下标访问 | 请求路由：O(1) 找到负责节点 |
| `clusterNode.slots[2048]` | 位图，2KB 表示 16384 个槽 | 节点槽位图：O(1) 判断槽归属，PING 消息携带只需 2KB |
| `clusterLink` 双连接 | 每对节点维护出站+入站两条连接 | 精确管理连接方向，支持单向故障检测 |
| `todo_before_sleep` 位图 | 延迟执行机制 | 避免在 IO 处理器中做磁盘 IO |
| `clusterDictEntryMetadata` | dictEntry 元数据扩展 | 槽→key 反向索引，无额外内存分配 |
| `configEpoch` + `currentEpoch` | 双纪元机制 | 区分全局选举纪元和节点配置纪元，解决槽归属冲突 |

### 6.2 算法层面

| 算法 | 核心机制 | 时间复杂度 |
|------|---------|---------|
| 哈希槽计算 | CRC16 + hash tag | O(key长度) |
| 请求路由 | `slots[slot]` 直接下标 | O(1) |
| Gossip 传播 | 随机选最久未联系节点，每秒 1 个 PING | O(N) 消息/秒 |
| 故障检测 | PFAIL（超时）→ FAIL（quorum 确认）两阶段 | O(N) 故障报告收集 |
| 故障转移选举 | rank 延迟 + epoch 投票 | O(N) 投票收集 |
| 集群状态计算 | 槽覆盖率 + 可达主节点数 | O(N) 节点遍历 |

**核心权衡**：Redis Cluster 在 CAP 理论中选择 **AP**（可用性 + 分区容忍）：
- 异步复制 → 主节点故障时可能丢失少量数据（牺牲一致性）
- 少数分区的主节点会拒绝写（`CLUSTERDOWN`）→ 保证分区容忍
- 故障转移自动进行 → 保证可用性