# Redis Sentinel 手写笔记

> 写在前面：这是我第一次认真看 Sentinel 源码。之前我一直觉得 Sentinel 就是"一个监控程序，主节点挂了就切换"，没什么好看的。直到我真的去看了 `sentinel.c`，才发现里面有很多我没想到的设计——特别是 TILT 模式、Raft 选举的细节、从节点选择的排序算法。这篇笔记记录我从0开始理解 Sentinel 的过程。

---

## 第一天：为什么需要 Sentinel？我以为主从复制已经够了

### 我最开始的误解

我以为主从复制已经解决了高可用问题：主节点挂了，从节点顶上去，不就行了？

然后我想了一下，发现有三个问题我没想清楚：

**问题1：谁来决定"主节点挂了"？**

从节点自己能判断吗？不行。从节点和主节点断开连接，可能是主节点真的挂了，也可能是网络抖动，也可能是从节点自己的网络有问题。单个节点的判断不可靠。

**问题2：如果多个从节点同时认为主节点挂了，都去晋升，怎么办？**

这就是脑裂（split brain）。两个从节点都认为自己是主节点，客户端写入哪个？数据怎么合并？

**问题3：客户端怎么知道新主节点的地址？**

主节点切换后，客户端还在连接旧地址，怎么办？

这三个问题，主从复制本身都没有解决。Sentinel 就是为了解决这三个问题而存在的。

### Sentinel 的解法

| 问题 | Sentinel 的解法 |
|------|----------------|
| 谁来判断主节点挂了 | **多个哨兵投票**（quorum），避免单点误判 |
| 多个从节点同时晋升 | **Raft 选举**，只有一个 Leader 执行切换 |
| 客户端感知新地址 | **Pub/Sub 通知**，客户端订阅 `__sentinel__:hello` 频道 |

### Sentinel 的本质

Sentinel 不是 Redis 的一部分，它是**一组独立进程**。

```
                    ┌─────────────────────────────────────────┐
                    │           Sentinel 集群（3个）            │
                    │  ┌──────────┐  ┌──────────┐  ┌────────┐ │
                    │  │Sentinel-1│  │Sentinel-2│  │Sent-3  │ │
                    │  └────┬─────┘  └────┬─────┘  └───┬────┘ │
                    └───────┼─────────────┼─────────────┼──────┘
                            │  监控        │  监控        │ 监控
                    ┌───────▼─────────────▼─────────────▼──────┐
                    │           Redis 主从集群                   │
                    │  ┌──────────┐  ┌──────────┐  ┌────────┐  │
                    │  │  Master  │→ │  Slave-1 │  │Slave-2 │  │
                    │  └──────────┘  └──────────┘  └────────┘  │
                    └───────────────────────────────────────────┘
```

每个 Sentinel 进程：
- 监控主节点和从节点（定期发 PING/INFO）
- 和其他 Sentinel 互相通信（通过 `__sentinel__:hello` 频道）
- 参与投票，决定主节点是否真的挂了
- 如果被选为 Leader，执行故障转移

### 我的第一个顿悟

**Sentinel 本质上是一个分布式共识系统**，它要解决的核心问题是：

> 在网络不可靠的情况下，多个节点如何就"主节点是否挂了"达成一致？

这和 Raft、Paxos 要解决的问题是同一类问题。只不过 Sentinel 的场景更简单：它不需要共识"写入什么数据"，只需要共识"谁是 Leader（新主节点）"。

---

## 第二天：SDOWN 和 ODOWN——我以为是一个判断，结果是两个

### 我最开始的误解

我以为故障检测就是：哨兵 PING 主节点，超时了就认为主节点挂了，然后开始故障转移。

然后我看了源码，发现有两个状态：SDOWN（主观下线）和 ODOWN（客观下线）。

### SDOWN：主观下线（单个哨兵的判断）

`sentinelCheckSubjectivelyDown()` 在 `sentinel.c:4423`：

```c
// sentinel.c:4423
void sentinelCheckSubjectivelyDown(sentinelRedisInstance *ri) {
    mstime_t elapsed = 0;

    // ★ 计算"已经多久没收到有效回复了"
    if (ri->link->act_ping_time)
        elapsed = mstime() - ri->link->act_ping_time;  // 有未回复的 PING，从发出时算
    else if (ri->link->disconnected)
        elapsed = mstime() - ri->link->last_avail_time; // 连接断了，从最后可用时算

    // ★ 超过 down_after_period（默认 30 秒）就标记 SDOWN
    if (elapsed > ri->down_after_period || ...) {
        if ((ri->flags & SRI_S_DOWN) == 0) {
            sentinelEvent(LL_WARNING,"+sdown",ri,"%@");
            ri->s_down_since_time = mstime();
            ri->flags |= SRI_S_DOWN;  // ★ 设置 SDOWN 标志
        }
    } else {
        if (ri->flags & SRI_S_DOWN) {
            sentinelEvent(LL_WARNING,"-sdown",ri,"%@");
            ri->flags &= ~(SRI_S_DOWN|SRI_SCRIPT_KILL_SENT);  // ★ 清除 SDOWN 标志
        }
    }
}
```

**关键细节**：`act_ping_time` 是"最后一个**未回复**的 PING 的发出时间"。

这里有个我一开始没注意到的设计：`act_ping_time` 在收到 PONG 时被清零，在发出新 PING 时（如果当前值为 0）被设置。所以它记录的是"当前这个 PING 等了多久"，而不是"上次 PING 是什么时候"。

### ODOWN：客观下线（多数哨兵的共识）

`sentinelCheckObjectivelyDown()` 在 `sentinel.c:4499`：

```c
// sentinel.c:4499
void sentinelCheckObjectivelyDown(sentinelRedisInstance *master) {
    unsigned int quorum = 0, odown = 0;

    if (master->flags & SRI_S_DOWN) {
        quorum = 1; // ★ 自己算一票
        // ★ 统计其他哨兵的投票
        di = dictGetIterator(master->sentinels);
        while((de = dictNext(di)) != NULL) {
            sentinelRedisInstance *ri = dictGetVal(de);
            if (ri->flags & SRI_MASTER_DOWN) quorum++;  // ★ 其他哨兵也认为主节点挂了
        }
        dictReleaseIterator(di);
        if (quorum >= master->quorum) odown = 1;  // ★ 达到 quorum 就是 ODOWN
    }

    if (odown) {
        if ((master->flags & SRI_O_DOWN) == 0) {
            sentinelEvent(LL_WARNING,"+odown",master,"%@ #quorum %d/%d",
                quorum, master->quorum);
            master->flags |= SRI_O_DOWN;  // ★ 设置 ODOWN 标志
            master->o_down_since_time = mstime();
        }
    } else {
        if (master->flags & SRI_O_DOWN) {
            sentinelEvent(LL_WARNING,"-odown",master,"%@");
            master->flags &= ~SRI_O_DOWN;  // ★ 清除 ODOWN 标志
        }
    }
}
```

**关键问题**：`ri->flags & SRI_MASTER_DOWN` 是怎么来的？

这是通过 `SENTINEL is-master-down-by-addr` 命令从其他哨兵那里收集来的。每个哨兵会定期向其他哨兵询问："你觉得这个主节点挂了吗？"，其他哨兵回复后，本地就更新 `SRI_MASTER_DOWN` 标志。

### 两阶段的意义

```
单个哨兵超时 → SDOWN（主观下线）
                    ↓
向其他哨兵询问 → 收集投票
                    ↓
quorum 个哨兵都认为挂了 → ODOWN（客观下线）
                    ↓
开始故障转移
```

**为什么需要两阶段？**

想象这个场景：哨兵 A 和主节点之间的网络断了，但主节点本身是好的。如果只有 SDOWN，哨兵 A 会立即触发故障转移，把一个好好的主节点切换掉。

两阶段要求 `quorum` 个哨兵都认为主节点挂了，才触发故障转移。如果只有哨兵 A 看不到主节点，其他哨兵都能看到，那就不会触发——说明是哨兵 A 自己的网络有问题。

### 我踩的一个坑：quorum 和 majority 的区别

我一开始以为 `quorum` 就是"多数"（majority），即 `N/2 + 1`。

然后我发现 Sentinel 里有两个不同的概念：

- **quorum**：触发 ODOWN 需要的哨兵数量（可以配置，比如 `sentinel monitor mymaster 127.0.0.1 6379 2`，这里的 2 就是 quorum）
- **majority**：选举 Leader 需要的哨兵数量（必须是 `N/2 + 1`，不可配置）

这两个是不同的！quorum 可以设置为 1（只要一个哨兵认为挂了就触发），但 Leader 选举必须获得多数票。

**实际含义**：
- `quorum = 1`：故障检测很灵敏，但容易误判
- `quorum = N/2 + 1`：故障检测和 Leader 选举使用相同的多数原则，最安全

---

## 第三天：Raft 选举——我以为很简单，结果有很多细节

### 我最开始的误解

我以为 Sentinel 的 Leader 选举就是：第一个发现主节点挂了的哨兵成为 Leader，然后执行故障转移。

然后我看了 `sentinelVoteLeader()` 和 `sentinelGetLeader()`，发现它比我想象的复杂。

### 选举的触发

当主节点变成 ODOWN 后，`sentinelStartFailoverIfNeeded()` 会触发故障转移（`sentinel.c:4864`）：

```c
// sentinel.c:4864
int sentinelStartFailoverIfNeeded(sentinelRedisInstance *master) {
    if (!(master->flags & SRI_O_DOWN)) return 0;          // ★ 必须是 ODOWN
    if (master->flags & SRI_FAILOVER_IN_PROGRESS) return 0; // ★ 没有进行中的故障转移
    // ★ 距离上次故障转移至少要过 failover_timeout（默认 3 分钟）
    if (mstime() - master->failover_start_time < master->failover_timeout*2) return 0;

    sentinelStartFailover(master);
    return 1;
}
```

`sentinelStartFailover()` 在 `sentinel.c:4840`：

```c
// sentinel.c:4840
void sentinelStartFailover(sentinelRedisInstance *master) {
    master->failover_state = SENTINEL_FAILOVER_STATE_WAIT_START;
    master->flags |= SRI_FAILOVER_IN_PROGRESS;
    master->failover_epoch = ++sentinel.current_epoch;  // ★ 递增 epoch
    // ★ 随机延迟 0~1000ms，避免多个哨兵同时发起选举
    master->failover_start_time = mstime()+rand()%SENTINEL_MAX_DESYNC;
    sentinelFlushConfig();
}
```

**关键设计**：`rand()%SENTINEL_MAX_DESYNC`（0~1000ms 随机延迟）。

这和 Raft 的选举超时随机化是同一个思路：如果多个哨兵同时发起选举，选票会分裂，没有人能赢。随机延迟让一个哨兵先发起，其他哨兵看到已经有人在选举了，就投票给它，而不是自己发起。

### 投票机制：sentinelVoteLeader

`sentinelVoteLeader()` 在 `sentinel.c:4639`：

```c
// sentinel.c:4639
char *sentinelVoteLeader(sentinelRedisInstance *master, uint64_t req_epoch,
                          char *req_runid, uint64_t *leader_epoch) {
    // ★ 如果请求的 epoch 更大，更新自己的 epoch
    if (req_epoch > sentinel.current_epoch) {
        sentinel.current_epoch = req_epoch;
        sentinelFlushConfig();
    }

    // ★ 核心投票逻辑：每个 epoch 只投一票
    if (master->leader_epoch < req_epoch && sentinel.current_epoch <= req_epoch) {
        sdsfree(master->leader);
        master->leader = sdsnew(req_runid);  // ★ 投票给请求者
        master->leader_epoch = sentinel.current_epoch;
        sentinelFlushConfig();  // ★ 持久化投票结果（防止重启后重复投票）
    }

    *leader_epoch = master->leader_epoch;
    return master->leader ? sdsnew(master->leader) : NULL;
}
```

**关键规则**：每个 epoch 只投一票（`master->leader_epoch < req_epoch`）。

这是 Raft 的核心约束：一个节点在同一个 term（epoch）内只能投一票。这保证了在同一个 epoch 内，最多只有一个候选人能获得多数票。

### 统计选票：sentinelGetLeader

`sentinelGetLeader()` 在 `sentinel.c:4697`：

```c
// sentinel.c:4697
char *sentinelGetLeader(sentinelRedisInstance *master, uint64_t epoch) {
    dict *counters;
    unsigned int voters = 0, voters_quorum;
    char *winner = NULL;
    uint64_t max_votes = 0;

    voters = dictSize(master->sentinels)+1; // ★ 所有哨兵数量（包括自己）

    // ★ 统计其他哨兵的投票
    di = dictGetIterator(master->sentinels);
    while((de = dictNext(di)) != NULL) {
        sentinelRedisInstance *ri = dictGetVal(de);
        if (ri->leader != NULL && ri->leader_epoch == sentinel.current_epoch)
            sentinelLeaderIncr(counters, ri->leader);  // ★ 计票
    }

    // ★ 找票数最多的候选人
    di = dictGetIterator(counters);
    while((de = dictNext(di)) != NULL) {
        uint64_t votes = dictGetUnsignedIntegerVal(de);
        if (votes > max_votes) {
            max_votes = votes;
            winner = dictGetKey(de);
        }
    }

    // ★ 自己也投一票（投给当前领先的候选人，或者自己）
    if (winner)
        myvote = sentinelVoteLeader(master, epoch, winner, &leader_epoch);
    else
        myvote = sentinelVoteLeader(master, epoch, sentinel.myid, &leader_epoch);

    // ★ 胜出条件：票数 > 总哨兵数/2+1，且 >= quorum
    voters_quorum = voters/2+1;
    if (winner && (max_votes < voters_quorum || max_votes < master->quorum))
        winner = NULL;

    return winner ? sdsnew(winner) : NULL;
}
```

**我的顿悟**：这里有一个很聪明的设计——自己投票时，优先投给当前领先的候选人（而不是自己）。

这是为了加速收敛：如果已经有一个候选人领先了，自己投给它，它就更容易达到多数票。如果自己也投自己，可能导致选票分裂，需要更多轮才能选出 Leader。

### 选举流程图

```mermaid
sequenceDiagram
    participant S1 as 哨兵1（发起者）
    participant S2 as 哨兵2
    participant S3 as 哨兵3

    Note over S1: 主节点 ODOWN
    Note over S1: epoch++ = 2
    Note over S1: 随机延迟 0~1000ms

    S1->>S2: is-master-down-by-addr (epoch=2, runid=S1)
    S1->>S3: is-master-down-by-addr (epoch=2, runid=S1)

    Note over S2: leader_epoch < 2，投票给 S1
    Note over S3: leader_epoch < 2，投票给 S1

    S2-->>S1: vote-for-leader S1 epoch=2
    S3-->>S1: vote-for-leader S1 epoch=2

    Note over S1: 统计：S1=3票（含自己）
    Note over S1: 3 > 3/2+1=2，且 3 >= quorum=2
    Note over S1: S1 当选 Leader！

    Note over S1: 开始故障转移
```

---

## 第四天：故障转移状态机——我以为是一步完成，结果是六个状态

### 我最开始的误解

我以为故障转移就是：Leader 哨兵向最好的从节点发送 `SLAVEOF NO ONE`，然后完成。

然后我看了 `sentinelFailoverStateMachine()`，发现有 6 个状态。

### 六个状态

```c
// sentinel.c:109
#define SENTINEL_FAILOVER_STATE_NONE 0          // 没有故障转移
#define SENTINEL_FAILOVER_STATE_WAIT_START 1    // 等待选举完成
#define SENTINEL_FAILOVER_STATE_SELECT_SLAVE 2  // 选择最优从节点
#define SENTINEL_FAILOVER_STATE_SEND_SLAVEOF_NOONE 3  // 发送 SLAVEOF NO ONE
#define SENTINEL_FAILOVER_STATE_WAIT_PROMOTION 4      // 等待从节点晋升
#define SENTINEL_FAILOVER_STATE_RECONF_SLAVES 5       // 重新配置其他从节点
#define SENTINEL_FAILOVER_STATE_UPDATE_CONFIG 6       // 更新配置（监控新主节点）
```

状态机的驱动函数（`sentinel.c:5223`）：

```c
// sentinel.c:5223
void sentinelFailoverStateMachine(sentinelRedisInstance *ri) {
    if (!(ri->flags & SRI_FAILOVER_IN_PROGRESS)) return;

    switch(ri->failover_state) {
        case SENTINEL_FAILOVER_STATE_WAIT_START:
            sentinelFailoverWaitStart(ri);      // ★ 等待选举，确认自己是 Leader
            break;
        case SENTINEL_FAILOVER_STATE_SELECT_SLAVE:
            sentinelFailoverSelectSlave(ri);    // ★ 选最优从节点
            break;
        case SENTINEL_FAILOVER_STATE_SEND_SLAVEOF_NOONE:
            sentinelFailoverSendSlaveOfNoOne(ri); // ★ 发 SLAVEOF NO ONE
            break;
        case SENTINEL_FAILOVER_STATE_WAIT_PROMOTION:
            sentinelFailoverWaitPromotion(ri);  // ★ 等从节点变成主节点
            break;
        case SENTINEL_FAILOVER_STATE_RECONF_SLAVES:
            sentinelFailoverReconfNextSlave(ri); // ★ 让其他从节点复制新主节点
            break;
        // UPDATE_CONFIG 在 sentinelHandleDictOfRedisInstances 里处理
    }
}
```

### 状态1：WAIT_START——等待选举

`sentinelFailoverWaitStart()` 在 `sentinel.c:5001`：

```c
// sentinel.c:5001
void sentinelFailoverWaitStart(sentinelRedisInstance *ri) {
    char *leader;
    int isleader;

    leader = sentinelGetLeader(ri, ri->failover_epoch);
    isleader = leader && strcasecmp(leader, sentinel.myid) == 0;
    sdsfree(leader);

    if (!isleader && !(ri->flags & SRI_FORCE_FAILOVER)) {
        // ★ 不是 Leader，等待选举超时（最多 election_timeout = 10秒）
        if (mstime() - ri->failover_start_time > election_timeout) {
            sentinelEvent(LL_WARNING,"-failover-abort-not-elected",ri,"%@");
            sentinelAbortFailover(ri);  // ★ 超时放弃
        }
        return;
    }
    // ★ 是 Leader，进入下一个状态
    ri->failover_state = SENTINEL_FAILOVER_STATE_SELECT_SLAVE;
}
```

### 状态2：SELECT_SLAVE——选最优从节点

`sentinelSelectSlave()` 在 `sentinel.c:4953`，选择从节点的排序规则（`compareSlavesForPromotion()`）：

```c
// 排序规则（优先级从高到低）：
// 1. slave_priority 越小越优先（0 表示永不晋升）
// 2. slave_repl_offset 越大越优先（数据越新）
// 3. runid 字典序越小越优先（确定性）
```

**过滤条件**（不符合的从节点直接排除）：
- 有 SDOWN 或 ODOWN 标志
- 连接断开
- 最近 5 秒没有回复 PING
- `slave_priority == 0`（配置为永不晋升）
- INFO 信息过期（超过 `info_validity_time`）
- `master_link_down_time` 过长（和主节点断开太久，数据太旧）

**我的顿悟**：`master_link_down_time` 这个过滤条件很重要。

如果一个从节点和主节点断开了很久（比如主节点挂了 10 分钟，但这个从节点在主节点挂之前就已经断开了 5 分钟），那它的数据可能比其他从节点旧很多。这个过滤条件排除了这种"数据太旧"的从节点。

### 状态3-4：SEND_SLAVEOF_NOONE + WAIT_PROMOTION

Leader 哨兵向选中的从节点发送 `SLAVEOF NO ONE`，然后等待它真正变成主节点（通过 INFO 命令确认 `role:master`）。

等待超时是 `failover_timeout`（默认 3 分钟）。如果超时，故障转移失败。

### 状态5：RECONF_SLAVES——重新配置其他从节点

向其他从节点发送 `SLAVEOF <new_master_ip> <new_master_port>`，让它们复制新主节点。

**关键参数**：`parallel-syncs`（默认 1）——每次只重新配置 1 个从节点，避免所有从节点同时全量同步，导致新主节点压力过大。

### 状态6：UPDATE_CONFIG——更新配置

在 `sentinelHandleDictOfRedisInstances()` 里处理（`sentinel.c:5310`）：

```c
// sentinel.c:5310
if (ri->failover_state == SENTINEL_FAILOVER_STATE_UPDATE_CONFIG) {
    switch_to_promoted = ri;
}
// ...
if (switch_to_promoted)
    sentinelFailoverSwitchToPromotedSlave(switch_to_promoted);
```

`sentinelFailoverSwitchToPromotedSlave()` 做的事：
1. 把原来的主节点从监控列表里移除
2. 把晋升的从节点加入监控列表，作为新主节点
3. 更新 `sentinel.conf` 文件
4. 发布 `+switch-master` 事件（客户端通过这个事件感知主节点切换）

### 完整故障转移流程图

```mermaid
stateDiagram-v2
    [*] --> NONE: 正常运行
    NONE --> WAIT_START: 主节点 ODOWN，sentinelStartFailover()
    WAIT_START --> SELECT_SLAVE: 确认自己是 Leader
    WAIT_START --> NONE: 选举超时，放弃（sentinelAbortFailover）
    SELECT_SLAVE --> SEND_SLAVEOF_NOONE: 找到合适的从节点
    SELECT_SLAVE --> NONE: 没有合适的从节点，放弃
    SEND_SLAVEOF_NOONE --> WAIT_PROMOTION: 发送 SLAVEOF NO ONE 成功
    SEND_SLAVEOF_NOONE --> NONE: 从节点连接断开且超时，放弃
    WAIT_PROMOTION --> RECONF_SLAVES: 从节点 INFO 显示 role:master
    WAIT_PROMOTION --> NONE: 等待超时，放弃
    RECONF_SLAVES --> UPDATE_CONFIG: 所有从节点重新配置完成
    UPDATE_CONFIG --> NONE: 更新监控配置，发布 +switch-master
```

---

## 第五天：TILT 模式——我完全没想到这个东西

### 我最开始完全不知道 TILT 是什么

我在看 `sentinelHandleRedisInstance()` 的时候，看到了这段代码：

```c
// sentinel.c:5283
if (sentinel.tilt) {
    if (mstime()-sentinel.tilt_start_time < sentinel_tilt_period) return;
    sentinel.tilt = 0;
    sentinelEvent(LL_WARNING,"-tilt",NULL,"#tilt mode exited");
}
```

我完全不知道 `tilt` 是什么意思。查了一下，发现这是一个我完全没想到的保护机制。

### TILT 模式是什么

TILT 模式是 Sentinel 的**自我保护机制**，当 Sentinel 检测到时钟异常时进入 TILT 模式，暂停所有"行动"（故障检测、故障转移），只保留监控。

触发条件（`sentinel.c:5353`）：

```c
// sentinel.c:5353
/* This function checks if we need to enter the TILT mode.
 * The TILT mode is entered if we detect that between two invocations of the
 * timer interrupt, a negative amount of time, or too much time has passed. */
void sentinelCheckTiltCondition(void) {
    mstime_t now = mstime();
    mstime_t delta = now - sentinel.previous_time;

    if (delta < 0 || delta > sentinel_tilt_trigger) {  // ★ 时间倒退 或 超过 2000ms
        sentinel.tilt = 1;
        sentinel.tilt_start_time = mstime();
        sentinelEvent(LL_WARNING,"+tilt",NULL,"#tilt mode entered");
    }
    sentinel.previous_time = mstime();
}
```

两种触发情况：
1. **时间倒退**（`delta < 0`）：系统时钟被调回去了（比如 NTP 同步）
2. **时间跳跃**（`delta > 2000ms`）：两次定时器调用之间超过 2 秒（说明进程被阻塞了）

进入 TILT 模式后，Sentinel 会等待 `sentinel_tilt_period = 30000ms`（30 秒）才退出。

### 为什么需要 TILT 模式

想象这个场景：

1. Sentinel 进程因为某种原因被阻塞了 10 秒（比如系统负载过高、GC 停顿、磁盘 IO 阻塞）
2. 在这 10 秒里，Sentinel 没有发送 PING，也没有收到 PONG
3. 阻塞结束后，Sentinel 发现所有节点都"超时"了（因为 10 秒没有回复）
4. 如果没有 TILT 保护，Sentinel 会认为所有节点都挂了，触发大量误判

TILT 模式的作用：**当 Sentinel 自己的时间感知不可靠时，不做任何判断**。

### 我的顿悟

TILT 模式体现了一个重要的设计原则：**不确定时，宁可什么都不做，也不要做错误的事**。

这和 Redis Cluster 的 FAIL 状态是类似的思路——当信息不完整时，主动拒绝服务，而不是用错误的信息做决策。

### TILT 模式的影响

进入 TILT 模式后（`sentinelHandleRedisInstance()` 里）：

```c
// sentinel.c:5284
if (sentinel.tilt) {
    if (mstime()-sentinel.tilt_start_time < sentinel_tilt_period) return;  // ★ 直接返回，不执行任何"行动"
    sentinel.tilt = 0;
}

// ★ 只有不在 TILT 模式时，才执行以下操作：
sentinelCheckSubjectivelyDown(ri);  // 故障检测
// ...
sentinelCheckObjectivelyDown(ri);   // 故障确认
sentinelFailoverStateMachine(ri);   // 故障转移
```

**注意**：TILT 模式只暂停"行动"，不暂停"监控"。`sentinelReconnectInstance()` 和 `sentinelSendPeriodicCommands()` 在 TILT 模式下仍然执行，Sentinel 仍然在发 PING 和收集信息，只是不做任何判断。

---

## 第六天：instanceLink 的引用计数——我以为每个连接都是独立的

### 我最开始的误解

我以为每个 `sentinelRedisInstance`（被监控的实例）都有自己独立的 TCP 连接。

然后我看了 `instanceLink` 的注释：

```c
// sentinel.c:154
/* Links are shared only for Sentinels: master and slave instances have
 * a link with refcount = 1, always. */
typedef struct instanceLink {
    int refcount;          /* Number of sentinelRedisInstance owners. */
    int disconnected;
    int pending_commands;
    redisAsyncContext *cc; /* Hiredis context for commands. */
    redisAsyncContext *pc; /* Hiredis context for Pub / Sub. */
    // ...
} instanceLink;
```

### 为什么哨兵的连接需要共享

想象这个场景：

```
3 个哨兵（S1、S2、S3）监控 100 个主节点（M1~M100）
```

在每个哨兵的视角里，它需要监控：
- 100 个主节点（每个主节点有独立连接）
- 每个主节点的从节点（每个从节点有独立连接）
- 其他 2 个哨兵（S2、S3）

**问题**：S1 监控 M1 时，需要知道 S2 和 S3 对 M1 的看法；S1 监控 M2 时，也需要知道 S2 和 S3 对 M2 的看法。

如果每个（主节点, 哨兵）组合都有独立连接，S1 需要：
- 对 S2：100 条连接（每个主节点一条）
- 对 S3：100 条连接
- 总计：200 条连接（只是 S1 到其他哨兵的）

**解决方案**：S1 到 S2 只建立 1 条连接，这条连接被 100 个"S2 监控 M1~M100"的 `sentinelRedisInstance` 共享。

```c
// 共享连接的实现：
// 当 S1 发现 S2 时，创建一个 instanceLink（1条连接）
// 当 S1 在 M1 的 sentinels 字典里添加 S2 时，refcount++
// 当 S1 在 M2 的 sentinels 字典里添加 S2 时，refcount++
// ...
// 当某个 sentinelRedisInstance 被删除时，refcount--
// 当 refcount == 0 时，关闭连接
```

### 两条连接：cc 和 pc

每个 `instanceLink` 有两条连接：
- `cc`（command connection）：发送命令（PING、INFO、SENTINEL 命令等）
- `pc`（pub/sub connection）：订阅 `__sentinel__:hello` 频道

为什么需要两条连接？因为 Redis 的 Pub/Sub 连接在订阅状态下，只能接收消息，不能发送普通命令。所以需要两条独立的连接。

### 我的顿悟

`instanceLink` 的引用计数设计，是一个典型的"资源共享"优化。

在分布式系统里，连接是昂贵的资源（每条连接需要内存、文件描述符、TCP 握手开销）。当多个逻辑实体需要和同一个物理节点通信时，共享连接是很自然的优化。

Redis 7.0 的复制缓冲区（`replBufBlock`）也用了同样的思路——多个从节点共享同一份数据，通过引用计数管理生命周期。

---

## 第七天：哨兵如何互相发现——我以为需要手动配置

### 我最开始的误解

我以为哨兵之间需要手动配置彼此的地址，就像这样：

```
sentinel monitor mymaster 127.0.0.1 6379 2
sentinel known-sentinel mymaster <sentinel2-ip> <sentinel2-port>
sentinel known-sentinel mymaster <sentinel3-ip> <sentinel3-port>
```

然后我发现 `sentinel.conf` 里根本没有 `known-sentinel` 这个配置项（虽然它会在运行时自动生成）。

### 哨兵通过 Pub/Sub 自动发现

哨兵互相发现的机制（`sentinel.c:2500`）：

```
1. 每个哨兵订阅主节点的 __sentinel__:hello 频道
2. 每个哨兵定期（每 2 秒）向这个频道发布自己的信息：
   <sentinel_ip>,<sentinel_port>,<sentinel_runid>,<epoch>,
   <master_name>,<master_ip>,<master_port>,<master_config_epoch>
3. 当哨兵 A 收到哨兵 B 发布的消息时，A 就知道了 B 的存在
4. A 向 B 建立连接，B 就出现在 A 的 sentinels 字典里
```

**关键代码**（`sentinelProcessHelloMessage()`，`sentinel.c:2859`）：

```c
// sentinel.c:2859
void sentinelProcessHelloMessage(char *hello, int hello_len) {
    // 解析 hello 消息：ip,port,runid,epoch,master_name,master_ip,master_port,master_epoch
    // ...

    // ★ 如果是自己发的消息，忽略
    if (strcasecmp(token[2], sentinel.myid) == 0) goto cleanup;

    // ★ 找到或创建这个哨兵的 sentinelRedisInstance
    si = getSentinelRedisInstanceByAddrAndRunID(master->sentinels, ip, port, runid);
    if (!si) {
        // ★ 新哨兵！创建并加入 sentinels 字典
        si = createSentinelRedisInstance(NULL, SRI_SENTINEL, ip, atoi(port), master->quorum, master);
        // ...
    }
    // ★ 更新哨兵信息（epoch、主节点配置等）
}
```

### 自动发现的优雅之处

这个设计非常优雅：

1. **不需要手动配置哨兵地址**：只需要配置主节点地址，哨兵会自动发现彼此
2. **新哨兵加入无需重启**：新哨兵启动后，订阅 `__sentinel__:hello`，其他哨兵会自动发现它
3. **哨兵故障自动感知**：如果一个哨兵停止发布消息，其他哨兵会通过 PING 超时感知到

### 哨兵如何发现从节点

哨兵发现从节点的方式更简单：通过 INFO 命令。

哨兵定期向主节点发送 INFO 命令，主节点的 INFO 响应里包含所有从节点的地址：

```
# Replication
role:master
connected_slaves:2
slave0:ip=127.0.0.1,port=6380,state=online,offset=12345,lag=0
slave1:ip=127.0.0.1,port=6381,state=online,offset=12345,lag=0
```

哨兵解析这个响应，自动创建从节点的 `sentinelRedisInstance`，开始监控它们。

---

## 第八天：我踩过的坑和最终总结

### 坑1：quorum 设置不当

我第一次配置 Sentinel 时，把 quorum 设置为 1：

```
sentinel monitor mymaster 127.0.0.1 6379 1
```

结果在网络抖动时，哨兵频繁触发故障转移，把好好的主节点切换掉了。

**正确做法**：quorum 应该设置为 `ceil(N/2)`，其中 N 是哨兵数量。3 个哨兵就设置 2，5 个哨兵就设置 3。

### 坑2：哨兵数量设置为偶数

我第一次部署了 2 个哨兵。结果发现：如果 2 个哨兵意见不一致（1 个认为主节点挂了，1 个认为没挂），永远无法达成 ODOWN，故障转移永远不会触发。

**正确做法**：哨兵数量必须是奇数（3、5、7），这样才能有多数派。

### 坑3：`down-after-milliseconds` 设置太小

我把 `down-after-milliseconds` 设置为 1000ms（1 秒），结果网络抖动时频繁触发 SDOWN，虽然不会触发故障转移（因为 quorum 设置正确），但日志里充满了 `+sdown` 和 `-sdown`，很烦。

**正确做法**：生产环境建议 30000ms（30 秒）。如果业务对可用性要求极高，可以设置 10000ms（10 秒），但要确保网络稳定。

### 坑4：忘记配置 `sentinel auth-pass`

主节点设置了密码，但忘记在 Sentinel 配置里加 `sentinel auth-pass mymaster <password>`，结果哨兵无法连接主节点，一直报错。

### 最终总结：Sentinel 的核心设计思想

```mermaid
graph TD
    A[主节点故障] --> B{单个哨兵超时?}
    B -->|是| C[SDOWN 主观下线]
    B -->|否| A
    C --> D{quorum 个哨兵都认为挂了?}
    D -->|否| A
    D -->|是| E[ODOWN 客观下线]
    E --> F[sentinelStartFailover]
    F --> G[Raft 选举 Leader]
    G --> H{我是 Leader?}
    H -->|否| I[等待，观察]
    H -->|是| J[选最优从节点]
    J --> K[SLAVEOF NO ONE]
    K --> L[等待晋升]
    L --> M[重新配置其他从节点]
    M --> N[更新配置，发布 +switch-master]
    N --> O[故障转移完成]
```

**三个核心机制**：

1. **两阶段故障检测（SDOWN → ODOWN）**：防止单点误判，需要多数哨兵确认
2. **Raft 选举**：防止脑裂，保证只有一个 Leader 执行故障转移
3. **状态机驱动**：故障转移分 6 个状态，每个状态有超时保护，失败可以回滚

**两个保护机制**：

1. **TILT 模式**：时钟异常时暂停所有判断，防止误判
2. **随机延迟**：选举时随机延迟 0~1000ms，防止选票分裂

**一个优雅设计**：

- **Pub/Sub 自动发现**：哨兵通过 `__sentinel__:hello` 频道自动发现彼此和从节点，不需要手动配置

### 还想继续深挖的地方

- [ ] `sentinelSendPeriodicCommands()` 的完整逻辑：PING、INFO、PUBLISH 的发送频率和条件
- [ ] 哨兵如何处理主节点重启（`SRI_MASTER_REBOOT` 标志）
- [ ] `sentinel.conf` 的自动更新机制（`sentinelFlushConfig()`）
- [ ] 客户端如何通过哨兵获取主节点地址（`SENTINEL get-master-addr-by-name`）
