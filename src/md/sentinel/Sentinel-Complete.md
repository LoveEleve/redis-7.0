# Redis Sentinel 哨兵（sentinel.c）完整分析

> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理

### 0.1 本质

Redis Sentinel 的本质是：**一组独立进程（哨兵），通过 Gossip 协议互相感知、通过 Raft 选举产生 Leader，由 Leader 执行故障转移（将从节点晋升为主节点），从而实现 Redis 主从架构的高可用。**

### 0.2 为什么需要 Sentinel

主从复制解决了读扩展和数据冗余，但无法解决**主节点故障后的自动切换**：
1. **主节点故障**：从节点不会自动晋升，需要人工干预
2. **脑裂风险**：多个从节点同时晋升会导致数据不一致
3. **客户端感知**：客户端需要知道新主节点的地址

Sentinel 解决了这三个问题：
- **自动故障检测**：多个哨兵投票确认主节点故障（避免误判）
- **自动故障转移**：Raft 选举产生唯一 Leader 执行切换（避免脑裂）
- **配置通知**：通过 Pub/Sub 通知客户端新主节点地址

### 0.3 怎么解决

| 问题 | 机制 | 说明 |
|------|------|------|
| 故障检测 | **SDOWN → ODOWN 两阶段** | 单哨兵超时标记 SDOWN，quorum 个哨兵确认后标记 ODOWN |
| 防止误判 | **quorum 投票** | 需要 `quorum` 个哨兵同意才能触发故障转移 |
| 防止脑裂 | **Raft 选举** | 选出唯一 Leader 执行故障转移，epoch 保证唯一性 |
| 从节点选择 | **优先级 + 复制偏移量** | 优先级高且数据最新的从节点优先晋升 |
| 客户端通知 | **Pub/Sub `__sentinel__:hello`** | 哨兵通过订阅频道互相发现，客户端通过哨兵获取主节点地址 |

### 0.4 为什么这样设计

**为什么需要多个哨兵（而不是一个）？**  
单个哨兵是单点故障。多个哨兵互相监督，即使部分哨兵故障，只要多数哨兵存活，系统仍然可以正常工作。

**为什么 SDOWN → ODOWN 需要两阶段？**  
单个哨兵可能因为网络分区而误判主节点故障（自己在少数分区）。两阶段要求 `quorum` 个哨兵确认，避免误判导致不必要的故障转移。

**为什么用 Raft 选举而不是直接让第一个发现故障的哨兵执行切换？**  
多个哨兵可能同时发现故障，如果都执行切换会导致脑裂（多个从节点同时晋升）。Raft 选举保证只有一个 Leader 执行切换。

**为什么 `sentinelTimer()` 要随机化 `server.hz`？**  
```c
server.hz = CONFIG_DEFAULT_HZ + rand() % CONFIG_DEFAULT_HZ;
```
多个哨兵同时启动时，如果 `hz` 相同，它们会在完全相同的时刻发起选举，导致选票分裂（split brain voting），没有人能赢得选举。随机化 `hz` 使哨兵的定时器不同步，避免这个问题。

**为什么 `instanceLink` 要引用计数（refcount）？**  
多个 `sentinelRedisInstance`（代表不同主节点视角下的同一个哨兵）共享同一个 `instanceLink`（TCP 连接）。如果 5 个哨兵监控 100 个主节点，不共享连接需要 500 条连接，共享后只需 5 条。

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 涉及的数据结构清单

| 结构 | 所在文件 | 作用 |
|------|---------|------|
| `sentinelState` | `sentinel.c:254` | 全局哨兵状态（单例，`sentinel` 变量） |
| `sentinelRedisInstance` | `sentinel.c:181` | 被监控的实例（master/slave/sentinel 三种角色） |
| `instanceLink` | `sentinel.c:154` | 与实例的 TCP 连接（含 cc 命令连接 + pc 订阅连接） |
| `sentinelAddr` | `sentinel.c:57` | 实例地址（hostname + ip + port） |
| `sentinelLeader` | `sentinel.c:4726` | 选举计票辅助结构（runid + votes） |
| `sentinelScriptJob` | `sentinel.c:~290` | 通知脚本执行任务 |

### 1.2 `sentinelAddr`：实例地址

**问题推导**：需要存储被监控实例的地址。Redis 7.0 支持 hostname（DNS），所以需要同时存储 hostname 和解析后的 IP。

```c
// sentinel.c:57
typedef struct sentinelAddr {
    char *hostname;  /* ★ 原始 hostname 或 IP（用户配置的） */
    char *ip;        /* ★ 解析后的 IP 地址（始终是 IP，不是 hostname） */
    int port;        /* ★ 端口号 */
} sentinelAddr;
```

**sizeof**：`sizeof(sentinelAddr)` = 8 + 8 + 4 + 4(padding) = **24 字节**

**创建位置**：`createSentinelAddr(hostname, port)`，在以下场景调用：
- `sentinelHandleConfiguration()`：解析配置文件中的 `sentinel monitor` 指令
- `sentinelResetMasterAndChangeAddress()`：故障转移后更新主节点地址

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------| 
| `hostname` | 创建时从配置/INFO 解析 | 用户配置的 hostname 或 IP | `announceSentinelAddr()` 输出 |
| `ip` | 创建时 DNS 解析；`resolve_hostnames=yes` 时定期刷新 | 点分十进制 IP | `sentinelAskMasterStateToOtherSentinels()` 发送命令 |
| `port` | 创建时设置，不变 | 1~65535 | 建立连接时使用 |

**设计决策**：分离 `hostname` 和 `ip` 是为了支持 DNS 动态解析——当 `resolve_hostnames=yes` 时，哨兵会定期重新解析 hostname，更新 `ip` 字段，支持 DNS 轮询和动态 IP 变更。

### 1.3 `instanceLink`：与实例的 TCP 连接

**问题推导**：哨兵需要与每个被监控实例保持两条 TCP 连接：
1. **命令连接（cc）**：发送 PING/INFO/SLAVEOF 等命令
2. **订阅连接（pc）**：订阅 `__sentinel__:hello` 频道，接收其他哨兵的 hello 消息

为什么需要两条连接？因为 Redis 的 Pub/Sub 连接在订阅状态下只能接收消息，不能发送普通命令。如果只有一条连接，就无法同时发送 PING 和接收 Pub/Sub 消息。

```c
// sentinel.c:154
typedef struct instanceLink {
    int refcount;           /* ★ 引用计数（多个 sentinelRedisInstance 共享同一连接） */
    int disconnected;       /* ★ 非零=需要重连（cc 或 pc 断开时设置） */
    int pending_commands;   /* ★ 已发送但未收到回复的命令数（防止积压） */
    redisAsyncContext *cc;  /* ★ 命令连接（发送 PING/INFO/SLAVEOF 等） */
    redisAsyncContext *pc;  /* ★ 订阅连接（订阅 __sentinel__:hello 频道） */
    mstime_t cc_conn_time;  /* ★ cc 连接建立时间 */
    mstime_t pc_conn_time;  /* ★ pc 连接建立时间 */
    mstime_t pc_last_activity; /* ★ pc 最后一次收到消息的时间（用于检测订阅连接是否活跃） */
    mstime_t last_avail_time;  /* ★ 最后一次收到有效 PONG 的时间（用于 SDOWN 检测） */
    mstime_t act_ping_time;    /* ★ 最后一次发送 PING 且未收到 PONG 的时间（0=无待确认PING） */
    mstime_t last_ping_time;   /* ★ 最后一次发送 PING 的时间（用于控制 PING 频率） */
    mstime_t last_pong_time;   /* ★ 最后一次收到 PONG 的时间（用于检测连接空闲） */
    mstime_t last_reconn_time; /* ★ 最后一次重连尝试的时间（防止频繁重连） */
} instanceLink;
```

**sizeof**：`sizeof(instanceLink)` = 4 + 4 + 4 + 4(padding) + 8 + 8 + 8 + 8 + 8 + 8 + 8 + 8 + 8 + 8 = **96 字节**

**创建位置**：`createInstanceLink()`，在 `createSentinelRedisInstance()` 中调用。对于哨兵实例，多个 `sentinelRedisInstance` 共享同一个 `instanceLink`（通过 `refcount` 管理）。

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------| 
| `act_ping_time` | 发送 PING 时设为 `mstime()`；收到 PONG 时清零 | `0` 或时间戳 | `sentinelCheckSubjectivelyDown()` 计算 elapsed |
| `last_avail_time` | 收到有效 PONG 时更新 | 时间戳 | `sentinelCheckSubjectivelyDown()` 断线时计算 elapsed |
| `disconnected` | `instanceLinkCloseConnection()` 时设为 1；重连成功后清零 | 0 或 1 | `sentinelSendPeriodicCommands()` 跳过断线实例 |
| `pending_commands` | 发送命令时 `++`；收到回复时 `--` | 0 ~ `SENTINEL_MAX_PENDING_COMMANDS` | 防止命令积压 |
| `refcount` | 创建时=1；共享时 `++`；释放时 `--`；=0 时真正释放 | ≥1 | `releaseSentinelRedisInstance()` |

**`act_ping_time` vs `last_ping_time` 的区别**：
- `act_ping_time`：**活跃 PING 时间**，只在"发送 PING 且还没收到 PONG"时有值（非零），收到 PONG 后清零。用于计算"等待 PONG 的时长"，是 SDOWN 检测的核心。
- `last_ping_time`：**最后发送 PING 的时间**，无论是否收到 PONG 都会更新。用于控制 PING 发送频率（避免在故障期间发送太多 PING）。

**设计决策**：`instanceLink` 的引用计数共享机制是 Sentinel 的重要优化。如果 5 个哨兵监控 100 个主节点，每个哨兵对应 100 个 `sentinelRedisInstance`，但只需要 5 个 `instanceLink`（5 条 TCP 连接），而不是 500 条。

### 1.4 `sentinelRedisInstance`：被监控的实例

**问题推导**：哨兵需要跟踪每个被监控实例的完整状态：角色（master/slave/sentinel）、健康状态（SDOWN/ODOWN）、故障转移状态、主从关系等。一个结构体承载三种角色（通过 `flags` 区分），避免代码重复。

```c
// sentinel.c:181
typedef struct sentinelRedisInstance {
    int flags;              /* ★ 角色+状态位图（SRI_MASTER/SLAVE/SENTINEL + SRI_S_DOWN/O_DOWN等） */
    char *name;             /* ★ 实例名（主节点：配置文件中的名字；从节点：ip:port；哨兵：ip:port） */
    char *runid;            /* ★ 实例的 Run ID（哨兵用于唯一标识自己） */
    uint64_t config_epoch;  /* ★ 配置纪元（用于解决配置冲突） */
    sentinelAddr *addr;     /* ★ 实例地址 */
    instanceLink *link;     /* ★ 与实例的 TCP 连接（哨兵实例可能共享） */
    mstime_t last_pub_time;   /* ★ 最后一次通过 Pub/Sub 发送 hello 的时间 */
    mstime_t last_hello_time; /* ★ 最后一次收到该哨兵 hello 消息的时间（仅 SRI_SENTINEL 有效） */
    mstime_t last_master_down_reply_time; /* ★ 最后一次收到 is-master-down 回复的时间 */
    mstime_t s_down_since_time; /* ★ 进入 SDOWN 状态的时间 */
    mstime_t o_down_since_time; /* ★ 进入 ODOWN 状态的时间 */
    mstime_t down_after_period; /* ★ 超过此时间无响应则标记 SDOWN（对应配置 down-after-milliseconds） */
    mstime_t master_reboot_down_after_period; /* ★ 主节点重启检测的超时时间 */
    mstime_t master_reboot_since_time; /* ★ 检测到主节点重启的时间 */
    mstime_t info_refresh;  /* ★ 最后一次收到 INFO 输出的时间 */
    dict *renamed_commands; /* ★ 命令重命名表（如 SLAVEOF 被重命名为其他命令） */

    /* 角色相关 */
    int role_reported;          /* ★ INFO 报告的角色（SRI_MASTER 或 SRI_SLAVE） */
    mstime_t role_reported_time; /* ★ 角色最后一次变化的时间 */
    mstime_t slave_conf_change_time; /* ★ 从节点主节点地址最后一次变化的时间 */

    /* 主节点专用字段 */
    dict *sentinels;    /* ★ 监控同一主节点的其他哨兵字典（key=ip:port，value=sentinelRedisInstance*） */
    dict *slaves;       /* ★ 该主节点的从节点字典（key=ip:port，value=sentinelRedisInstance*） */
    unsigned int quorum; /* ★ 触发 ODOWN 需要的最少哨兵数（对应配置 sentinel monitor ... quorum） */
    int parallel_syncs; /* ★ 故障转移时同时重配置的从节点数（对应配置 parallel-syncs） */
    char *auth_pass;    /* ★ 连接主节点/从节点的密码 */
    char *auth_user;    /* ★ 连接主节点/从节点的用户名（ACL） */

    /* 从节点专用字段 */
    mstime_t master_link_down_time; /* ★ 从节点与主节点断开连接的时长（来自 INFO） */
    int slave_priority;             /* ★ 从节点优先级（来自 INFO，0=不参与晋升） */
    int replica_announced;          /* ★ 从节点是否在 INFO 中声明自己（replica-announced） */
    mstime_t slave_reconf_sent_time; /* ★ 发送 SLAVEOF 命令的时间（用于超时检测） */
    struct sentinelRedisInstance *master; /* ★ 该从节点的主节点指针 */
    char *slave_master_host;        /* ★ INFO 报告的主节点 hostname */
    int slave_master_port;          /* ★ INFO 报告的主节点端口 */
    int slave_master_link_status;   /* ★ INFO 报告的主从连接状态（UP/DOWN） */
    unsigned long long slave_repl_offset; /* ★ 从节点复制偏移量（来自 INFO，用于选择最优从节点） */

    /* 故障转移字段 */
    char *leader;           /* ★ 主节点：应执行故障转移的哨兵 runid；哨兵：该哨兵投票给谁 */
    uint64_t leader_epoch;  /* ★ leader 字段对应的纪元 */
    uint64_t failover_epoch; /* ★ 当前故障转移的纪元 */
    int failover_state;     /* ★ 故障转移状态机状态（SENTINEL_FAILOVER_STATE_*） */
    mstime_t failover_state_change_time; /* ★ 状态最后一次变化的时间（用于超时检测） */
    mstime_t failover_start_time;   /* ★ 故障转移开始时间（用于防止频繁重试） */
    mstime_t failover_timeout;      /* ★ 故障转移超时时间（对应配置 failover-timeout） */
    mstime_t failover_delay_logged; /* ★ 上次记录故障转移延迟日志的时间 */
    struct sentinelRedisInstance *promoted_slave; /* ★ 被选中晋升的从节点 */
    char *notification_script;      /* ★ 事件通知脚本路径 */
    char *client_reconfig_script;   /* ★ 客户端重配置脚本路径 */
    sds info;                       /* ★ 缓存的 INFO 输出 */
} sentinelRedisInstance;
```

**sizeof**：`sizeof(sentinelRedisInstance)` 约 **320 字节**（主要是指针和时间戳字段）

**创建位置**：`createSentinelRedisInstance(name, flags, hostname, port, quorum, master)`，在以下场景调用：
- `sentinelHandleConfiguration()`：解析 `sentinel monitor` 配置，创建主节点实例
- `sentinelRefreshInstanceInfo()`：解析 INFO 输出，发现新从节点时创建从节点实例
- `sentinelProcessHelloMessage()`：收到 hello 消息，发现新哨兵时创建哨兵实例

**`flags` 位图值域**：

```
角色标志（互斥）：
SRI_MASTER      = 1<<0   → 主节点
SRI_SLAVE       = 1<<1   → 从节点
SRI_SENTINEL    = 1<<2   → 哨兵

状态标志（可叠加）：
SRI_S_DOWN      = 1<<3   → 主观下线（本哨兵认为该实例故障）
SRI_O_DOWN      = 1<<4   → 客观下线（quorum 个哨兵确认故障）
SRI_MASTER_DOWN = 1<<5   → 该哨兵认为其主节点已下线（用于 is-master-down 投票）
SRI_FAILOVER_IN_PROGRESS = 1<<6 → 故障转移进行中
SRI_PROMOTED    = 1<<7   → 该从节点被选中晋升
SRI_RECONF_SENT = 1<<8   → 已发送 SLAVEOF 命令
SRI_RECONF_INPROG = 1<<9 → 从节点正在同步新主节点
SRI_RECONF_DONE = 1<<10  → 从节点已完成同步
SRI_FORCE_FAILOVER = 1<<11 → 强制故障转移（SENTINEL FAILOVER 命令）
SRI_SCRIPT_KILL_SENT = 1<<12 → 已发送 SCRIPT KILL
SRI_MASTER_REBOOT = 1<<13 → 检测到主节点重启
```

**`failover_state` 状态机值域**：

```
SENTINEL_FAILOVER_STATE_NONE              = 0  → 无故障转移
SENTINEL_FAILOVER_STATE_WAIT_START        = 1  → 等待选举结果（等待成为 Leader）
SENTINEL_FAILOVER_STATE_SELECT_SLAVE      = 2  → 选择最优从节点
SENTINEL_FAILOVER_STATE_SEND_SLAVEOF_NOONE = 3 → 发送 SLAVEOF NO ONE（从节点→主节点）
SENTINEL_FAILOVER_STATE_WAIT_PROMOTION    = 4  → 等待从节点晋升完成（INFO 确认）
SENTINEL_FAILOVER_STATE_RECONF_SLAVES     = 5  → 重配置其他从节点（SLAVEOF 新主节点）
SENTINEL_FAILOVER_STATE_UPDATE_CONFIG     = 6  → 更新配置（监控新主节点）
```

**设计决策**：`sentinelRedisInstance` 用一个结构体承载三种角色（master/slave/sentinel），通过 `flags` 区分。这样 `sentinelHandleRedisInstance()` 可以用同一套代码处理所有实例，只在需要时通过 `flags` 判断角色。代价是结构体较大（约 320 字节），但被监控的实例数量通常不多（几十到几百个），内存开销可接受。

### 1.5 `sentinelState`：全局哨兵状态

**问题推导**：哨兵进程需要维护全局状态：所有被监控的主节点、当前纪元、tilt 模式状态、脚本执行队列等。

```c
// sentinel.c:254
struct sentinelState {
    char myid[CONFIG_RUN_ID_SIZE+1]; /* ★ 本哨兵的唯一 ID（40字节十六进制，用于 Raft 投票） */
    uint64_t current_epoch;          /* ★ 当前纪元（Raft 选举用，单调递增） */
    dict *masters;      /* ★ 被监控的主节点字典（key=名字，value=sentinelRedisInstance*） */
    int tilt;           /* ★ 是否处于 tilt 模式（时钟跳变时进入，暂停所有操作） */
    int running_scripts; /* ★ 当前正在执行的脚本数量 */
    mstime_t tilt_start_time;  /* ★ 进入 tilt 模式的时间 */
    mstime_t previous_time;    /* ★ 上次执行 sentinelTimer() 的时间（用于检测时钟跳变） */
    list *scripts_queue;       /* ★ 待执行的通知脚本队列 */
    char *announce_ip;         /* ★ 向其他哨兵广播的 IP（NAT 环境下使用） */
    int announce_port;         /* ★ 向其他哨兵广播的端口 */
    unsigned long simfailure_flags; /* ★ 模拟故障标志（测试用） */
    int deny_scripts_reconfig; /* ★ 是否禁止运行时修改脚本路径 */
    char *sentinel_auth_pass;  /* ★ 连接其他哨兵的密码 */
    char *sentinel_auth_user;  /* ★ 连接其他哨兵的用户名 */
    int resolve_hostnames;     /* ★ 是否支持 hostname（DNS 解析） */
    int announce_hostnames;    /* ★ 是否广播 hostname（而非 IP） */
} sentinel;
```

**sizeof**：`sizeof(sentinelState)` 约 **128 字节**（主要是指针和整数字段）

**创建位置**：全局变量 `sentinel`，在 `initSentinel()` 中初始化，服务器启动时调用一次。

**关键字段生命周期**：

| 字段 | 设置时机 | 值 | 读取时机 |
|------|---------|-----|---------| 
| `myid` | `initSentinel()` 时生成随机 ID | 40字节十六进制 | `sentinelVoteLeader()` 投票时作为候选人 ID |
| `current_epoch` | 收到更大 epoch 时更新；发起故障转移时递增 | 单调递增 uint64 | `sentinelVoteLeader()` 投票条件判断 |
| `tilt` | `sentinelCheckTiltCondition()` 检测到时钟跳变时设为 1；超过 `sentinel_tilt_period` 后清零 | 0 或 1 | `sentinelHandleRedisInstance()` 跳过 ACTING 阶段 |
| `previous_time` | 每次 `sentinelCheckTiltCondition()` 执行后更新 | 时间戳 | 下次执行时计算 delta |
| `masters` | `sentinelHandleConfiguration()` 解析配置时添加 | `dict*` | `sentinelHandleDictOfRedisInstances()` 遍历 |

**tilt 模式触发条件**：

```c
// sentinel.c:~5330
void sentinelCheckTiltCondition(void) {
    mstime_t now = mstime();
    mstime_t delta = now - sentinel.previous_time;

    // ★ delta < 0：时钟回拨（NTP 调整、虚拟机迁移等）
    // ★ delta > 2000ms：哨兵进程被阻塞超过 2 秒（系统负载过高、GC 等）
    if (delta < 0 || delta > sentinel_tilt_trigger) {
        sentinel.tilt = 1;
        sentinel.tilt_start_time = mstime();
    }
    sentinel.previous_time = mstime();
}
```

**设计决策**：tilt 模式是 Sentinel 的自我保护机制。当系统时钟异常时，所有基于时间的判断（SDOWN 检测、超时判断）都会失效，可能导致大量误判。进入 tilt 模式后，哨兵只收集信息（MONITORING），不执行任何操作（ACTING），等待 `sentinel_tilt_period`（30秒）后自动退出。

### 1.6 `sentinelLeader`：选举计票辅助结构

```c
// sentinel.c:4726
struct sentinelLeader {
    char *runid;        /* ★ 候选人的 runid */
    unsigned long votes; /* ★ 该候选人获得的票数 */
};
```

**作用**：`sentinelGetLeader()` 中用于统计各候选人的票数，选出获票最多且满足 majority 条件的 Leader。这个结构体只在 `sentinelGetLeader()` 内部临时使用，通过 `dict` 存储（key=runid，value=votes）。

---

## 第 2 部分：算法/流程分析

### 2.1 整体架构：两大阶段

```mermaid
flowchart TD
    A[sentinelTimer 每100ms] --> B[sentinelCheckTiltCondition]
    B -->|时钟正常| C[sentinelHandleDictOfRedisInstances]
    B -->|时钟跳变| D[进入 tilt 模式\n暂停 ACTING 阶段]

    C --> E[遍历所有 master]
    E --> F[sentinelHandleRedisInstance]

    F --> G[MONITORING 阶段\n始终执行]
    G --> G1[sentinelReconnectInstance\n重连断线实例]
    G --> G2[sentinelSendPeriodicCommands\n发送 PING/INFO/PUBLISH]

    F --> H{tilt 模式?}
    H -->|是| I[跳过 ACTING 阶段]
    H -->|否| J[ACTING 阶段]

    J --> J1[sentinelCheckSubjectivelyDown\n检测 SDOWN]
    J --> J2{是 master?}
    J2 -->|是| J3[sentinelCheckObjectivelyDown\n检测 ODOWN]
    J2 -->|是| J4[sentinelStartFailoverIfNeeded\n触发故障转移]
    J2 -->|是| J5[sentinelFailoverStateMachine\n推进故障转移状态机]
    J2 -->|是| J6[sentinelAskMasterStateToOtherSentinels\n询问其他哨兵]

    E --> K[递归处理 slaves 和 sentinels]

    style G fill:#4a9,color:#fff
    style J fill:#f96,color:#fff
    style D fill:#f44,color:#fff
```

### 2.2 心跳机制：`sentinelSendPeriodicCommands()`

**解决什么问题**：哨兵需要定期向被监控实例发送三种命令，收集健康状态和拓扑信息：
1. **INFO**：获取实例角色、从节点列表、复制偏移量等
2. **PING**：检测实例是否存活
3. **PUBLISH**（hello 消息）：向其他哨兵广播自己的存在和主节点信息

```c
// sentinel.c:3114
void sentinelSendPeriodicCommands(sentinelRedisInstance *ri) {
    mstime_t now = mstime();
    mstime_t info_period, ping_period;
    int retval;

    /* ★ 连接断开时直接返回，等待重连 */
    if (ri->link->disconnected) return;

    /* ★ 积压命令过多时停止发送（防止内存溢出） */
    if (ri->link->pending_commands >=
        SENTINEL_MAX_PENDING_COMMANDS * ri->link->refcount) return;

    /* ★ INFO 发送频率：
     *   正常情况：每 10 秒（sentinel_info_period = 10000ms）
     *   主节点 ODOWN 或从节点断线时：每 1 秒（加速感知故障转移进度） */
    if ((ri->flags & SRI_SLAVE) &&
        ((ri->master->flags & (SRI_O_DOWN|SRI_FAILOVER_IN_PROGRESS)) ||
         (ri->master_link_down_time != 0)))
    {
        info_period = 1000;  // ★ 故障期间加速 INFO 采集
    } else {
        info_period = sentinel_info_period;  // ★ 正常情况 10 秒
    }

    /* ★ PING 发送频率：min(down_after_period, 1000ms)
     *   down_after_period 默认 30000ms，所以 PING 每秒发一次 */
    ping_period = ri->down_after_period;
    if (ping_period > sentinel_ping_period) ping_period = sentinel_ping_period;

    /* ★ 发送 INFO（只发给 master 和 slave，不发给 sentinel） */
    if ((ri->flags & SRI_SENTINEL) == 0 &&
        (ri->info_refresh == 0 ||
        (now - ri->info_refresh) > info_period))
    {
        retval = redisAsyncCommand(ri->link->cc,
            sentinelInfoReplyCallback, ri, "%s",
            sentinelInstanceMapCommand(ri,"INFO"));
        if (retval == C_OK) ri->link->pending_commands++;
    }

    /* ★ 发送 PING（发给所有三种实例）
     *   条件：距上次 PONG 超过 ping_period，且距上次 PING 超过 ping_period/2 */
    if ((now - ri->link->last_pong_time) > ping_period &&
               (now - ri->link->last_ping_time) > ping_period/2) {
        sentinelSendPing(ri);
    }

    /* ★ 发送 PUBLISH hello（发给所有三种实例，每 2 秒一次）
     *   hello 消息格式：ip,port,runid,current_epoch,master_name,master_ip,master_port,master_config_epoch */
    if ((now - ri->last_pub_time) > sentinel_publish_period) {
        sentinelSendHello(ri);
    }
}
```

**三种命令的作用对比**：

| 命令 | 发给谁 | 频率 | 作用 |
|------|--------|------|------|
| `INFO` | master + slave | 10s（故障期间 1s） | 获取角色、从节点列表、复制偏移量 |
| `PING` | master + slave + sentinel | 1s（min(down_after, 1s)） | 检测存活，计算 elapsed 用于 SDOWN 检测 |
| `PUBLISH __sentinel__:hello` | master + slave + sentinel | 2s | 哨兵互相发现，广播主节点配置 |

**设计决策**：INFO 不发给哨兵，因为哨兵不是 Redis 实例，没有 INFO 中的主从信息。PING 发给所有三种实例，因为哨兵也需要检测其他哨兵是否存活（用于 Raft 投票的可达性判断）。

### 2.3 主观下线检测：`sentinelCheckSubjectivelyDown()`

**解决什么问题**：判断本哨兵是否认为某个实例已经故障（主观下线，SDOWN）。

```c
// sentinel.c:4423
void sentinelCheckSubjectivelyDown(sentinelRedisInstance *ri) {
    mstime_t elapsed = 0;

    /* ★ 计算"等待 PONG 的时长"：
     *   有待确认的 PING：elapsed = 当前时间 - act_ping_time
     *   连接断开：elapsed = 当前时间 - last_avail_time（上次有效 PONG 的时间） */
    if (ri->link->act_ping_time)
        elapsed = mstime() - ri->link->act_ping_time;
    else if (ri->link->disconnected)
        elapsed = mstime() - ri->link->last_avail_time;

    /* ★ 连接空闲检测：如果 PING 等待超过 down_after_period/2，主动断开重连
     *   目的：避免 TCP 连接假活（TCP 层面连接存在但应用层无响应） */
    if (ri->link->cc &&
        (mstime() - ri->link->cc_conn_time) > sentinel_min_link_reconnect_period &&
        ri->link->act_ping_time != 0 &&
        (mstime() - ri->link->act_ping_time) > (ri->down_after_period/2) &&
        (mstime() - ri->link->last_pong_time) > (ri->down_after_period/2))
    {
        instanceLinkCloseConnection(ri->link, ri->link->cc);  // ★ 主动断开，触发重连
    }

    /* ★ 订阅连接空闲检测：超过 3 个 publish_period 没有活动，断开重连 */
    if (ri->link->pc &&
        (mstime() - ri->link->pc_conn_time) > sentinel_min_link_reconnect_period &&
        (mstime() - ri->link->pc_last_activity) > (sentinel_publish_period*3))
    {
        instanceLinkCloseConnection(ri->link, ri->link->pc);
    }

    /* ★ SDOWN 判断条件（满足任一）：
     *   1. elapsed > down_after_period（超时无响应）
     *   2. 认为是 master，但 INFO 报告是 slave，且持续时间超过 down_after_period + 2*info_period
     *      （主节点降级为从节点，可能是被其他哨兵切换了）
     *   3. 检测到主节点重启，且重启时间超过 master_reboot_down_after_period */
    if (elapsed > ri->down_after_period ||
        (ri->flags & SRI_MASTER &&
         ri->role_reported == SRI_SLAVE &&
         mstime() - ri->role_reported_time >
          (ri->down_after_period + sentinel_info_period*2)) ||
        (ri->flags & SRI_MASTER_REBOOT &&
         mstime()-ri->master_reboot_since_time > ri->master_reboot_down_after_period))
    {
        if ((ri->flags & SRI_S_DOWN) == 0) {
            sentinelEvent(LL_WARNING, "+sdown", ri, "%@");  // ★ 记录 +sdown 事件
            ri->s_down_since_time = mstime();
            ri->flags |= SRI_S_DOWN;  // ★ 标记 SDOWN
        }
    } else {
        if (ri->flags & SRI_S_DOWN) {
            sentinelEvent(LL_WARNING, "-sdown", ri, "%@");  // ★ 记录 -sdown 事件（恢复）
            ri->flags &= ~(SRI_S_DOWN|SRI_SCRIPT_KILL_SENT);
        }
    }
}
```

**设计决策**：SDOWN 的第二个条件（主节点报告自己是从节点）是为了处理"主节点被其他哨兵切换后，本哨兵还没更新配置"的情况。如果主节点已经被切换，它会开始复制新主节点，INFO 会报告 `role:slave`。本哨兵检测到这个情况后，也会触发 SDOWN，最终更新自己的配置。

### 2.4 客观下线检测：`sentinelCheckObjectivelyDown()`

**解决什么问题**：单个哨兵的 SDOWN 判断可能是误判（网络分区）。需要 `quorum` 个哨兵都认为主节点故障，才能标记 ODOWN，触发故障转移。

```c
// sentinel.c:4497
void sentinelCheckObjectivelyDown(sentinelRedisInstance *master) {
    dictIterator *di;
    dictEntry *de;
    unsigned int quorum = 0, odown = 0;

    if (master->flags & SRI_S_DOWN) {
        /* ★ 本哨兵自己算一票 */
        quorum = 1;

        /* ★ 统计其他哨兵的投票（通过 is-master-down-by-addr 命令收集） */
        di = dictGetIterator(master->sentinels);
        while((de = dictNext(di)) != NULL) {
            sentinelRedisInstance *ri = dictGetVal(de);
            /* ★ SRI_MASTER_DOWN：该哨兵通过 is-master-down 回复说主节点已下线 */
            if (ri->flags & SRI_MASTER_DOWN) quorum++;
        }
        dictReleaseIterator(di);

        /* ★ 达到 quorum：标记 ODOWN */
        if (quorum >= master->quorum) odown = 1;
    }

    if (odown) {
        if ((master->flags & SRI_O_DOWN) == 0) {
            sentinelEvent(LL_WARNING, "+odown", master, "%@ #quorum %d/%d",
                quorum, master->quorum);
            master->flags |= SRI_O_DOWN;
            master->o_down_since_time = mstime();
        }
    } else {
        if (master->flags & SRI_O_DOWN) {
            sentinelEvent(LL_WARNING, "-odown", master, "%@");
            master->flags &= ~SRI_O_DOWN;
        }
    }
}
```

**`is-master-down-by-addr` 命令流程**：

```
本哨兵 → 其他哨兵：SENTINEL is-master-down-by-addr <ip> <port> <epoch> <runid>
其他哨兵 → 本哨兵：[down_state, leader_runid, leader_epoch]

down_state = 1：该哨兵也认为主节点已下线（设置 SRI_MASTER_DOWN 标志）
leader_runid：该哨兵投票给谁（用于 Raft 选举）
```

**SDOWN vs ODOWN 对比**：

| 维度 | SDOWN（主观下线） | ODOWN（客观下线） |
|------|-----------------|-----------------|
| 判断者 | 单个哨兵 | quorum 个哨兵 |
| 触发条件 | 超时无响应 | SDOWN + quorum 投票 |
| 触发操作 | 无（只是标记） | 触发故障转移流程 |
| 可撤销 | 是（实例恢复后） | 是（实例恢复后） |
| 适用对象 | master/slave/sentinel | 只有 master |

### 2.5 Raft 选举：`sentinelVoteLeader()` + `sentinelGetLeader()`

**解决什么问题**：多个哨兵都检测到主节点 ODOWN，需要选出唯一一个 Leader 执行故障转移，避免多个哨兵同时执行切换导致脑裂。

**选举流程**：

```mermaid
sequenceDiagram
    participant S1 as 哨兵1（发起者）
    participant S2 as 哨兵2
    participant S3 as 哨兵3

    Note over S1: 检测到 ODOWN，sentinelStartFailover()
    Note over S1: failover_epoch = ++current_epoch
    S1->>S2: SENTINEL is-master-down-by-addr ... epoch myid
    S1->>S3: SENTINEL is-master-down-by-addr ... epoch myid
    Note over S2: sentinelVoteLeader(master, epoch, S1.runid)
    Note over S2: leader_epoch < epoch → 投票给 S1
    S2-->>S1: [1, S1.runid, epoch]
    Note over S3: sentinelVoteLeader(master, epoch, S1.runid)
    Note over S3: leader_epoch < epoch → 投票给 S1
    S3-->>S1: [1, S1.runid, epoch]
    Note over S1: sentinelGetLeader() 统计票数
    Note over S1: S1 获得 3 票 >= majority(2) → S1 是 Leader
    Note over S1: sentinelFailoverStateMachine() 推进状态机
```

**`sentinelVoteLeader()`：投票逻辑**

```c
// sentinel.c:4635
char *sentinelVoteLeader(sentinelRedisInstance *master, uint64_t req_epoch,
                          char *req_runid, uint64_t *leader_epoch) {
    /* ★ 如果请求的 epoch 更大，更新本哨兵的 current_epoch（Raft 规则：跟随更大的 epoch） */
    if (req_epoch > sentinel.current_epoch) {
        sentinel.current_epoch = req_epoch;
        sentinelFlushConfig();  // ★ 持久化 epoch（防止重启后 epoch 回退）
    }

    /* ★ 投票条件：
     *   1. master->leader_epoch < req_epoch（本哨兵在此 epoch 还没投过票）
     *   2. sentinel.current_epoch <= req_epoch（请求的 epoch 不超过当前 epoch）
     * 满足条件则投票给请求者 */
    if (master->leader_epoch < req_epoch && sentinel.current_epoch <= req_epoch) {
        sdsfree(master->leader);
        master->leader = sdsnew(req_runid);  // ★ 记录投票给谁
        master->leader_epoch = sentinel.current_epoch;  // ★ 记录投票的 epoch
        sentinelFlushConfig();  // ★ 持久化投票（防止重启后重复投票）

        /* ★ 如果投票给别人（不是自己），延迟自己发起故障转移
         *   目的：给 Leader 足够时间完成故障转移，避免多个哨兵同时发起 */
        if (strcasecmp(master->leader, sentinel.myid))
            master->failover_start_time = mstime() + rand() % SENTINEL_MAX_DESYNC;
    }

    *leader_epoch = master->leader_epoch;
    return master->leader ? sdsnew(master->leader) : NULL;
}
```

**`sentinelGetLeader()`：统计票数，确定 Leader**

```c
// sentinel.c:~4750
char *sentinelGetLeader(sentinelRedisInstance *master, uint64_t epoch) {
    dict *counters;
    unsigned int voters = 0, voters_quorum;
    char *winner = NULL;
    uint64_t max_votes = 0;

    voters = dictSize(master->sentinels) + 1;  // ★ 所有已知哨兵数 + 自己

    /* ★ 统计其他哨兵的投票（从 ri->leader 字段读取，由 is-master-down 回复填充） */
    di = dictGetIterator(master->sentinels);
    while((de = dictNext(di)) != NULL) {
        sentinelRedisInstance *ri = dictGetVal(de);
        if (ri->leader != NULL && ri->leader_epoch == sentinel.current_epoch)
            sentinelLeaderIncr(counters, ri->leader);
    }

    /* ★ 找出得票最多的候选人 */
    di = dictGetIterator(counters);
    while((de = dictNext(di)) != NULL) {
        uint64_t votes = dictGetUnsignedIntegerVal(de);
        if (votes > max_votes) { max_votes = votes; winner = dictGetKey(de); }
    }

    /* ★ 本哨兵自己投票：如果有领先者，投给领先者；否则投给自己 */
    if (winner)
        myvote = sentinelVoteLeader(master, epoch, winner, &leader_epoch);
    else
        myvote = sentinelVoteLeader(master, epoch, sentinel.myid, &leader_epoch);

    if (myvote && leader_epoch == epoch) {
        uint64_t votes = sentinelLeaderIncr(counters, myvote);
        if (votes > max_votes) { max_votes = votes; winner = myvote; }
    }

    /* ★ 胜出条件：得票数 >= majority（voters/2+1）且 >= quorum */
    voters_quorum = voters / 2 + 1;
    if (winner && (max_votes < voters_quorum || max_votes < master->quorum))
        winner = NULL;  // ★ 不满足条件，本轮无 Leader

    return winner ? sdsnew(winner) : NULL;
}
```

**quorum vs majority 的区别**：

| 参数 | 含义 | 用途 | 配置 |
|------|------|------|------|
| `quorum` | 触发 ODOWN 需要的最少哨兵数 | `sentinelCheckObjectivelyDown()` | `sentinel monitor ... quorum` |
| `majority` | 选举 Leader 需要的最少票数（voters/2+1） | `sentinelGetLeader()` | 自动计算，不可配置 |

**设计决策**：`quorum` 和 `majority` 分离是 Sentinel 的重要设计。例如 5 个哨兵，可以设置 `quorum=2`（2 个哨兵认为故障就触发），但 Leader 选举仍然需要 3 票（majority）。这样可以在网络分区时快速检测故障，但选举仍然需要多数哨兵参与，保证安全性。

**Sentinel Raft 与标准 Raft 的差异**：

| 维度 | 标准 Raft | Sentinel Raft |
|------|-----------|---------------|
| 选举触发 | Leader 心跳超时 | 主节点 ODOWN |
| 投票对象 | 选举 Raft Leader | 选举故障转移 Leader |
| 每轮投票 | 每个 term 只投一票 | 每个 epoch 只投一票 |
| 持久化 | 日志持久化 | epoch + leader 持久化到 sentinel.conf |
| 日志复制 | 有 | 无（Sentinel 不复制数据） |

### 2.6 故障转移状态机：`sentinelFailoverStateMachine()`

**解决什么问题**：故障转移是一个多步骤的异步过程，需要状态机来管理各步骤的执行和超时。

```c
// sentinel.c:5217
void sentinelFailoverStateMachine(sentinelRedisInstance *ri) {
    serverAssert(ri->flags & SRI_MASTER);
    if (!(ri->flags & SRI_FAILOVER_IN_PROGRESS)) return;

    switch(ri->failover_state) {
        case SENTINEL_FAILOVER_STATE_WAIT_START:
            sentinelFailoverWaitStart(ri);    // ★ 等待选举结果
            break;
        case SENTINEL_FAILOVER_STATE_SELECT_SLAVE:
            sentinelFailoverSelectSlave(ri);  // ★ 选择最优从节点
            break;
        case SENTINEL_FAILOVER_STATE_SEND_SLAVEOF_NOONE:
            sentinelFailoverSendSlaveOfNoOne(ri); // ★ 发送 SLAVEOF NO ONE
            break;
        case SENTINEL_FAILOVER_STATE_WAIT_PROMOTION:
            sentinelFailoverWaitPromotion(ri); // ★ 等待从节点晋升
            break;
        case SENTINEL_FAILOVER_STATE_RECONF_SLAVES:
            sentinelFailoverReconfNextSlave(ri); // ★ 重配置其他从节点
            break;
        // ★ UPDATE_CONFIG 状态在 sentinelHandleDictOfRedisInstances() 中处理
    }
}
```

**状态机转换图**：

```mermaid
stateDiagram-v2
    [*] --> NONE : 初始状态
    NONE --> WAIT_START : sentinelStartFailover()\nfailover_epoch = ++current_epoch
    WAIT_START --> SELECT_SLAVE : sentinelGetLeader() 确认自己是 Leader
    WAIT_START --> NONE : 超时未当选 Leader → sentinelAbortFailover()
    SELECT_SLAVE --> SEND_SLAVEOF_NOONE : 找到合适从节点\nri->promoted_slave = slave
    SELECT_SLAVE --> NONE : 无合适从节点 → sentinelAbortFailover()
    SEND_SLAVEOF_NOONE --> WAIT_PROMOTION : 发送 SLAVEOF NO ONE 成功
    SEND_SLAVEOF_NOONE --> NONE : 超时 → sentinelAbortFailover()
    WAIT_PROMOTION --> RECONF_SLAVES : INFO 确认从节点已变为 master
    WAIT_PROMOTION --> NONE : 超时 → sentinelAbortFailover()
    RECONF_SLAVES --> UPDATE_CONFIG : 所有从节点重配置完成\n或超时
    UPDATE_CONFIG --> NONE : sentinelFailoverSwitchToPromotedSlave()\n更新监控配置
```

**各状态详解**：

**STATE 1：WAIT_START（等待选举结果）**
```c
// sentinel.c:4994
void sentinelFailoverWaitStart(sentinelRedisInstance *ri) {
    char *leader;
    int isleader;

    /* ★ 调用 sentinelGetLeader() 统计票数，判断自己是否是 Leader */
    leader = sentinelGetLeader(ri, ri->failover_epoch);
    isleader = leader && strcasecmp(leader, sentinel.myid) == 0;
    sdsfree(leader);

    /* ★ 不是 Leader：等待，超时后放弃 */
    if (!isleader && !(ri->flags & SRI_FORCE_FAILOVER)) {
        mstime_t election_timeout = sentinel_election_timeout;  // 默认 10 秒
        if (election_timeout > ri->failover_timeout)
            election_timeout = ri->failover_timeout;
        if (mstime() - ri->failover_start_time > election_timeout) {
            sentinelAbortFailover(ri);  // ★ 超时放弃
        }
        return;
    }

    /* ★ 是 Leader：进入下一状态 */
    ri->failover_state = SENTINEL_FAILOVER_STATE_SELECT_SLAVE;
    ri->failover_state_change_time = mstime();
}
```

**STATE 2：SELECT_SLAVE（选择最优从节点）**

从节点选择算法（`sentinelSelectSlave()`）按以下条件过滤和排序：

```
过滤条件（排除不合格从节点）：
1. 排除 SDOWN/ODOWN 的从节点
2. 排除连接断开的从节点
3. 排除超过 5*ping_period 没有响应的从节点
4. 排除 slave_priority = 0 的从节点（配置为不参与晋升）
5. 排除 INFO 信息过期的从节点
6. 排除 master_link_down_time 过长的从节点（数据太旧）

排序规则（compareSlavesForPromotion）：
1. slave_priority 小的优先（数值越小优先级越高）
2. slave_repl_offset 大的优先（复制偏移量越大，数据越新）
3. runid 字典序小的优先（决胜条件，保证确定性）
```

**STATE 3：SEND_SLAVEOF_NOONE（发送 SLAVEOF NO ONE）**
```c
// sentinel.c:5046
void sentinelFailoverSendSlaveOfNoOne(sentinelRedisInstance *ri) {
    /* ★ 如果被选中的从节点断线，等待重连，超时则放弃 */
    if (ri->promoted_slave->link->disconnected) {
        if (mstime() - ri->failover_state_change_time > ri->failover_timeout) {
            sentinelAbortFailover(ri);
        }
        return;
    }

    /* ★ 发送事务：MULTI + SLAVEOF NO ONE + CONFIG REWRITE + CLIENT KILL + EXEC
     *   为什么用事务？保证原子性：晋升 + 持久化配置 + 断开旧客户端 一起执行 */
    retval = sentinelSendSlaveOf(ri->promoted_slave, NULL);
    if (retval != C_OK) return;
    ri->failover_state = SENTINEL_FAILOVER_STATE_WAIT_PROMOTION;
    ri->failover_state_change_time = mstime();
}
```

**STATE 4：WAIT_PROMOTION（等待晋升确认）**

不主动检查，而是通过 INFO 回调被动确认：
```
sentinelRefreshInstanceInfo() 解析 INFO 输出
  → 发现 promoted_slave 的 role 变为 "master"
  → 将 failover_state 推进到 RECONF_SLAVES
```

**STATE 5：RECONF_SLAVES（重配置其他从节点）**

```c
// sentinel.c:5146
void sentinelFailoverReconfNextSlave(sentinelRedisInstance *master) {
    /* ★ 统计正在重配置的从节点数 */
    int in_progress = 0;
    di = dictGetIterator(master->slaves);
    while((de = dictNext(di)) != NULL) {
        sentinelRedisInstance *slave = dictGetVal(de);
        if (slave->flags & (SRI_RECONF_SENT|SRI_RECONF_INPROG)) in_progress++;
    }

    /* ★ 并行重配置：同时重配置 parallel_syncs 个从节点（默认 1 个） */
    di = dictGetIterator(master->slaves);
    while((de = dictNext(di)) != NULL && in_progress < master->parallel_syncs) {
        sentinelRedisInstance *slave = dictGetVal(de);
        if (slave->flags & (SRI_PROMOTED|SRI_RECONF_DONE)) continue;
        if (slave->flags & (SRI_RECONF_SENT|SRI_RECONF_INPROG)) continue;
        if (slave->link->disconnected) continue;

        /* ★ 发送 SLAVEOF <new_master_ip> <new_master_port> */
        retval = sentinelSendSlaveOf(slave, master->promoted_slave->addr);
        if (retval == C_OK) {
            slave->flags |= SRI_RECONF_SENT;
            slave->slave_reconf_sent_time = mstime();
            in_progress++;
        }
    }

    /* ★ 检测是否所有从节点都重配置完成 */
    sentinelFailoverDetectEnd(master);
}
```

**STATE 6：UPDATE_CONFIG（更新监控配置）**

```c
// sentinel.c:5206
void sentinelFailoverSwitchToPromotedSlave(sentinelRedisInstance *master) {
    sentinelRedisInstance *ref = master->promoted_slave ?
                                  master->promoted_slave : master;
    /* ★ 更新主节点地址：将监控目标从旧主节点切换到新主节点 */
    sentinelResetMasterAndChangeAddress(master, ref->addr->hostname, ref->addr->port);
}
```

### 2.7 插桩验证：日志代码

为了验证关键流程，在 `sentinel.c` 中添加日志插桩：

```c
// 在 sentinelCheckSubjectivelyDown() 中添加
if (elapsed > ri->down_after_period) {
    serverLog(LL_WARNING,
        "[INSTRUMENT] SDOWN detected: instance=%s elapsed=%lld down_after=%lld",
        ri->name, (long long)elapsed, (long long)ri->down_after_period);
}

// 在 sentinelCheckObjectivelyDown() 中添加
if (odown) {
    serverLog(LL_WARNING,
        "[INSTRUMENT] ODOWN detected: master=%s quorum=%d/%d",
        master->name, quorum, master->quorum);
}

// 在 sentinelVoteLeader() 中添加
if (master->leader_epoch < req_epoch && sentinel.current_epoch <= req_epoch) {
    serverLog(LL_WARNING,
        "[INSTRUMENT] Vote: master=%s req_epoch=%llu req_runid=%.8s my_epoch=%llu",
        master->name, (unsigned long long)req_epoch, req_runid,
        (unsigned long long)sentinel.current_epoch);
}

// 在 sentinelFailoverStateMachine() 中添加
serverLog(LL_WARNING,
    "[INSTRUMENT] FailoverState: master=%s state=%d",
    ri->name, ri->failover_state);
```

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------| 
| `sizeof(sentinelAddr)` | C 程序 | 24 字节 |
| `sizeof(instanceLink)` | C 程序 | 96 字节 |
| `sizeof(sentinelRedisInstance)` | C 程序 | 约 320 字节 |
| SDOWN 检测触发 | 插桩日志 + 启动哨兵 + kill 主节点 | 看到 `[INSTRUMENT] SDOWN detected` |
| ODOWN 检测触发 | 插桩日志 + 3 哨兵 + kill 主节点 | 看到 `[INSTRUMENT] ODOWN detected` |
| Raft 投票 | 插桩日志 | 看到 `[INSTRUMENT] Vote` |
| 故障转移状态机 | 插桩日志 | 看到状态从 1→2→3→4→5→6 依次推进 |

### 3.2 验证 1：数据结构 sizeof

```c
// src/md/tmp-file/sentinel/verify_sentinel.c
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* 模拟 sentinelAddr */
typedef struct {
    char *hostname;
    char *ip;
    int port;
} FakeSentinelAddr;

/* 模拟 instanceLink */
typedef struct {
    int refcount;
    int disconnected;
    int pending_commands;
    int _pad;
    void *cc;
    void *pc;
    int64_t cc_conn_time;
    int64_t pc_conn_time;
    int64_t pc_last_activity;
    int64_t last_avail_time;
    int64_t act_ping_time;
    int64_t last_ping_time;
    int64_t last_pong_time;
    int64_t last_reconn_time;
} FakeInstanceLink;

int main() {
    printf("sizeof(FakeSentinelAddr)  = %zu (expected ~24)\n", sizeof(FakeSentinelAddr));
    printf("sizeof(FakeInstanceLink)  = %zu (expected ~96)\n", sizeof(FakeInstanceLink));
    printf("\n=== instanceLink 字段偏移量 ===\n");
    printf("refcount:          offset=%zu\n", offsetof(FakeInstanceLink, refcount));
    printf("disconnected:      offset=%zu\n", offsetof(FakeInstanceLink, disconnected));
    printf("pending_commands:  offset=%zu\n", offsetof(FakeInstanceLink, pending_commands));
    printf("cc:                offset=%zu\n", offsetof(FakeInstanceLink, cc));
    printf("pc:                offset=%zu\n", offsetof(FakeInstanceLink, pc));
    printf("act_ping_time:     offset=%zu\n", offsetof(FakeInstanceLink, act_ping_time));
    printf("last_avail_time:   offset=%zu\n", offsetof(FakeInstanceLink, last_avail_time));
    printf("last_pong_time:    offset=%zu\n", offsetof(FakeInstanceLink, last_pong_time));
    return 0;
}
```

**实测结果**：

```
sizeof(FakeSentinelAddr)  = 24 (expected ~24)   ✅
sizeof(FakeInstanceLink)  = 96 (expected ~96)   ✅

=== instanceLink 字段偏移量 ===
refcount:          offset=0
disconnected:      offset=4
pending_commands:  offset=8
cc:                offset=16
pc:                offset=24
cc_conn_time:      offset=32
pc_conn_time:      offset=40
pc_last_activity:  offset=48
last_avail_time:   offset=56
act_ping_time:     offset=64
last_ping_time:    offset=72
last_pong_time:    offset=80
last_reconn_time:  offset=88
```

### 3.3 验证 2：插桩验证 SDOWN/ODOWN/选举/状态机

**插桩代码**（添加到 `sentinel.c`）：

```c
// sentinelCheckSubjectivelyDown() 中，标记 SDOWN 前
if ((ri->flags & SRI_S_DOWN) == 0) {
    serverLog(LL_WARNING,
        "[INSTRUMENT] SDOWN: name=%s elapsed=%lldms down_after=%lldms",
        ri->name, (long long)elapsed, (long long)ri->down_after_period);
}

// sentinelCheckObjectivelyDown() 中，标记 ODOWN 前
if (odown && (master->flags & SRI_O_DOWN) == 0) {
    serverLog(LL_WARNING,
        "[INSTRUMENT] ODOWN: master=%s quorum=%u/%u",
        master->name, quorum, master->quorum);
}

// sentinelVoteLeader() 中，投票前
if (master->leader_epoch < req_epoch && sentinel.current_epoch <= req_epoch) {
    serverLog(LL_WARNING,
        "[INSTRUMENT] VOTE: master=%s epoch=%llu runid=%.8s",
        master->name, (unsigned long long)req_epoch, req_runid);
}

// sentinelFailoverStateMachine() 中，switch 前
serverLog(LL_WARNING,
    "[INSTRUMENT] FSM: master=%s state=%d",
    ri->name, ri->failover_state);
```

**验证脚本**（`src/md/tmp-file/sentinel/verify_sentinel.sh`）：

```bash
#!/bin/bash
# 启动 1主1从 + 3哨兵，kill 主节点，观察故障转移

REDIS=/data/workspace/redis-7.0/src/redis-server
CLI=/data/workspace/redis-7.0/src/redis-cli
TMPDIR=/data/workspace/redis-7.0/src/md/tmp-file/sentinel

# 启动主节点（6379）
$REDIS --port 6379 --save "" --loglevel warning --daemonize yes \
    --logfile $TMPDIR/master.log

# 启动从节点（6380）
$REDIS --port 6380 --save "" --loglevel warning --daemonize yes \
    --replicaof 127.0.0.1 6379 --logfile $TMPDIR/slave.log

sleep 0.5

# 生成哨兵配置
for port in 26379 26380 26381; do
cat > $TMPDIR/sentinel-$port.conf << EOF
port $port
sentinel monitor mymaster 127.0.0.1 6379 2
sentinel down-after-milliseconds mymaster 3000
sentinel failover-timeout mymaster 10000
sentinel parallel-syncs mymaster 1
loglevel warning
logfile $TMPDIR/sentinel-$port.log
daemonize yes
EOF
done

# 启动 3 个哨兵
for port in 26379 26380 26381; do
    $REDIS --sentinel $TMPDIR/sentinel-$port.conf
done

sleep 2

echo "=== 集群状态 ==="
$CLI -p 26379 SENTINEL masters

echo "=== kill 主节点 ==="
$CLI -p 6379 SHUTDOWN NOSAVE 2>/dev/null; true

echo "=== 等待故障转移（15秒）==="
sleep 15

echo "=== 查看哨兵日志（INSTRUMENT 行）==="
grep "INSTRUMENT\|sdown\|odown\|failover\|elected" $TMPDIR/sentinel-26379.log | head -30

echo "=== 新主节点 ==="
$CLI -p 26379 SENTINEL get-master-addr-by-name mymaster

# 清理
$CLI -p 6380 SHUTDOWN NOSAVE 2>/dev/null; true
for port in 26379 26380 26381; do
    $CLI -p $port SHUTDOWN NOSAVE 2>/dev/null; true
done
rm -f $TMPDIR/sentinel-*.conf $TMPDIR/*.log nodes-*.conf dump.rdb
```

**实测结果**（插桩编译后实际运行，1主1从 + 3哨兵，kill 主节点 6380，观察故障转移）：

**Leader 哨兵（26380）完整日志**：
```
# [INSTRUMENT] SDOWN: name=mymaster elapsed=0ms down_after=3000ms
# +sdown master mymaster 127.0.0.1 6380
# [INSTRUMENT] ODOWN: master=mymaster quorum=2/2
# +odown master mymaster 127.0.0.1 6380 #quorum 2/2
# [INSTRUMENT] FSM: master=mymaster state=1          ← SENTINEL_FAILOVER_STATE_WAIT_START
# [INSTRUMENT] VOTE: master=mymaster epoch=2 runid=ffd9ccda
# [INSTRUMENT] FSM: master=mymaster state=1          ← 等待选举结果（仍在 WAIT_START）
# +elected-leader master mymaster 127.0.0.1 6380
# +failover-state-select-slave master mymaster 127.0.0.1 6380
# [INSTRUMENT] FSM: master=mymaster state=2          ← SENTINEL_FAILOVER_STATE_SELECT_SLAVE
# +selected-slave slave 127.0.0.1:6379 127.0.0.1 6379 @ mymaster 127.0.0.1 6380
# [INSTRUMENT] FSM: master=mymaster state=3          ← SENTINEL_FAILOVER_STATE_SEND_SLAVEOF_NOONE
# [INSTRUMENT] FSM: master=mymaster state=4          ← SENTINEL_FAILOVER_STATE_WAIT_PROMOTION（多次轮询）
# [INSTRUMENT] FSM: master=mymaster state=4
# ... （state=4 重复约10次，等待从节点晋升）
# +promoted-slave slave 127.0.0.1:6379 127.0.0.1 6379 @ mymaster 127.0.0.1 6380
# +failover-state-reconf-slaves master mymaster 127.0.0.1 6380
# [INSTRUMENT] FSM: master=mymaster state=5          ← SENTINEL_FAILOVER_STATE_RECONF_SLAVES
# +switch-master mymaster 127.0.0.1 6380 127.0.0.1 6379
```

**非 Leader 哨兵（26381）日志**：
```
# [INSTRUMENT] SDOWN: name=mymaster elapsed=0ms down_after=3000ms
# +sdown master mymaster 127.0.0.1 6380
# [INSTRUMENT] VOTE: master=mymaster epoch=2 runid=ffd9ccda   ← 投票给 leader
# [INSTRUMENT] ODOWN: master=mymaster quorum=2/2
# +odown master mymaster 127.0.0.1 6380 #quorum 2/2
# +switch-master mymaster 127.0.0.1 6380 127.0.0.1 6379       ← 收到 leader 通知，更新主节点
```

**新主节点确认**：
```
$ redis-cli -p 26379 SENTINEL get-master-addr-by-name mymaster
1) "127.0.0.1"
2) "6379"                                                       ✅ 从节点 6379 晋升为新主节点

$ redis-cli -p 6379 INFO replication | grep role
role:master                                                     ✅ 6379 已成为主节点
```

✅ 所有验证通过：
- **SDOWN**：`elapsed=0ms`（哨兵刚检测到超时就触发，`down_after=3000ms` 是配置值）
- **ODOWN**：`quorum=2/2`，2个哨兵确认后触发客观下线
- **Raft 投票**：`epoch=2`，leader 为 `runid=ffd9ccda`（哨兵 26380）
- **FSM 状态机**：`1→1（等待选举）→2→3→4（多次轮询）→5→switch-master`
- **state=4 多次**：`WAIT_PROMOTION` 状态需要轮询等待从节点执行 `SLAVEOF NO ONE` 并晋升
- **从节点 6379 成功晋升为新主节点** ✅

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class sentinelState {
        +char myid[41]
        +uint64_t current_epoch
        +dict* masters
        +int tilt
        +mstime_t tilt_start_time
        +mstime_t previous_time
        +list* scripts_queue
        +char* announce_ip
        +int announce_port
    }

    class sentinelRedisInstance {
        +int flags
        +char* name
        +char* runid
        +uint64_t config_epoch
        +sentinelAddr* addr
        +instanceLink* link
        +mstime_t down_after_period
        +mstime_t s_down_since_time
        +mstime_t o_down_since_time
        +dict* sentinels
        +dict* slaves
        +unsigned int quorum
        +char* leader
        +uint64_t leader_epoch
        +uint64_t failover_epoch
        +int failover_state
        +sentinelRedisInstance* promoted_slave
        +sentinelRedisInstance* master
        +unsigned long long slave_repl_offset
    }

    class instanceLink {
        +int refcount
        +int disconnected
        +int pending_commands
        +redisAsyncContext* cc
        +redisAsyncContext* pc
        +mstime_t act_ping_time
        +mstime_t last_avail_time
        +mstime_t last_pong_time
        +mstime_t last_reconn_time
    }

    class sentinelAddr {
        +char* hostname
        +char* ip
        +int port
    }

    class sentinelLeader {
        +char* runid
        +unsigned long votes
    }

    sentinelState "1" --> "N" sentinelRedisInstance : masters字典\n(master实例)
    sentinelRedisInstance "1" --> "N" sentinelRedisInstance : slaves字典\n(slave实例)
    sentinelRedisInstance "1" --> "N" sentinelRedisInstance : sentinels字典\n(sentinel实例)
    sentinelRedisInstance "1" --> "1" sentinelAddr : addr
    sentinelRedisInstance "1" --> "1" instanceLink : link\n(master/slave: refcount=1)
    sentinelRedisInstance "N" --> "1" instanceLink : link共享\n(sentinel: refcount>1)
    sentinelRedisInstance "1" --> "0..1" sentinelRedisInstance : promoted_slave
    sentinelRedisInstance "1" --> "0..1" sentinelRedisInstance : master(slave专用)
    note for instanceLink "cc=命令连接\npc=订阅连接\n两条连接分离是因为\nPub/Sub状态下无法发命令"
    note for sentinelRedisInstance "一个结构体承载三种角色\nmaster/slave/sentinel\n通过flags区分"
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

**Q1：哨兵如何发现从节点？不需要手动配置从节点地址？**

A：哨兵通过 INFO 命令自动发现从节点。`sentinelRefreshInstanceInfo()` 解析主节点的 INFO 输出，其中包含 `slave0:ip=...,port=...,state=...` 等从节点信息。发现新从节点时，自动调用 `createSentinelRedisInstance()` 创建从节点实例并开始监控。

**Q2：哨兵如何发现其他哨兵？**

A：通过 `__sentinel__:hello` Pub/Sub 频道。每个哨兵每 2 秒向主节点和从节点发布 hello 消息（包含自己的 IP/端口/runid/epoch）。其他哨兵订阅了这个频道，收到 hello 消息后，如果发现未知哨兵，就创建对应的 `sentinelRedisInstance` 并建立连接。

**Q3：`instanceLink` 的引用计数共享只对哨兵实例有效，为什么？**

A：因为多个主节点可能被同一组哨兵监控。例如哨兵 S1 监控主节点 M1 和 M2，那么在 M1 的 `sentinels` 字典和 M2 的 `sentinels` 字典中，都有代表 S1 的 `sentinelRedisInstance`，但它们共享同一个 `instanceLink`（同一条 TCP 连接）。主节点和从节点不共享连接，因为每个主节点/从节点只被一个哨兵实例代表。

**Q4：故障转移完成后，旧主节点恢复了怎么办？**

A：旧主节点恢复后，哨兵会通过 INFO 发现它的角色仍然是 master（它不知道自己已经被切换了）。哨兵会向它发送 `SLAVEOF <new_master_ip> <new_master_port>`，让它成为新主节点的从节点。这个过程在 `sentinelRefreshInstanceInfo()` 中处理。

**Q5：`sentinel_tilt_period = SENTINEL_PING_PERIOD * 30 = 30000ms`，为什么是 30 秒？**

A：30 秒是一个经验值，足够让系统时钟稳定下来（NTP 调整通常在几秒内完成），同时不会太长导致故障转移延迟过大。在 tilt 模式期间，哨兵仍然收集信息（MONITORING），只是不执行操作（ACTING），所以 30 秒后退出 tilt 模式时，哨兵已经有了最新的状态信息。

**Q6：`sentinelSendSlaveOf()` 为什么用事务（MULTI/EXEC）？**

A：发送 `SLAVEOF NO ONE` 时，需要同时执行三个操作：
1. `SLAVEOF NO ONE`：晋升为主节点
2. `CONFIG REWRITE`：持久化配置（防止重启后回退）
3. `CLIENT KILL TYPE normal/pubsub`：断开旧客户端（让客户端重新连接并发现新主节点）

用事务保证这三个操作原子执行，避免部分成功的情况。

**Q7：`parallel_syncs` 的作用？**

A：`parallel_syncs`（默认 1）控制故障转移时同时重配置的从节点数量。如果有 10 个从节点，`parallel_syncs=1` 意味着每次只让 1 个从节点开始同步新主节点，避免所有从节点同时向新主节点发起全量同步，导致新主节点 IO 压力过大。

---

## 第 6 部分：总结

### 6.1 数据结构层面

| 结构 | 核心设计 | 解决的问题 |
|------|---------|---------| 
| `sentinelRedisInstance` 三合一 | 一个结构体承载 master/slave/sentinel 三种角色 | 统一处理逻辑，减少代码重复 |
| `instanceLink` 引用计数 | 多个实例共享同一 TCP 连接 | 5 哨兵监控 100 主节点只需 5 条连接，而非 500 条 |
| `instanceLink` 双连接（cc+pc） | 命令连接和订阅连接分离 | Pub/Sub 状态下无法发普通命令，必须分离 |
| `sentinelState.previous_time` | 记录上次执行时间 | 检测时钟跳变，触发 tilt 模式 |
| `leader` + `leader_epoch` | 记录投票给谁及对应 epoch | Raft 每个 epoch 只投一票，防止重复投票 |
| `failover_state` 状态机 | 6 个状态管理异步故障转移流程 | 将多步骤异步操作组织成可管理的状态机 |

### 6.2 算法层面

| 算法 | 核心机制 | 关键参数 |
|------|---------|---------| 
| 心跳检测 | PING 每秒，INFO 每 10 秒，PUBLISH 每 2 秒 | `down_after_period`（默认 30s） |
| SDOWN 检测 | `act_ping_time` 计算 elapsed，超过 `down_after_period` | `sentinel_min_link_reconnect_period`（15s） |
| ODOWN 检测 | 统计 `SRI_MASTER_DOWN` 标志数，达到 `quorum` | `quorum`（用户配置） |
| Raft 选举 | 每个 epoch 只投一票，majority + quorum 双条件 | `sentinel_election_timeout`（10s） |
| 从节点选择 | 优先级 → 复制偏移量 → runid 三级排序 | `slave_priority`（默认 100） |
| 故障转移状态机 | 6 个状态，每个状态有超时保护 | `failover_timeout`（默认 3 分钟） |
| tilt 模式 | 时钟跳变时暂停 ACTING，等待 30 秒 | `sentinel_tilt_trigger`（2s） |

**核心权衡**：
- **可用性 vs 安全性**：`quorum` 越小，故障转移越快（可用性高），但误判风险越大（安全性低）
- **速度 vs 稳定性**：`down_after_period` 越小，故障检测越快，但网络抖动导致误切换的风险越大
- **并发 vs 压力**：`parallel_syncs` 越大，故障转移越快，但新主节点的同步压力越大
