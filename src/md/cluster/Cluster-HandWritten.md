# Redis Cluster 手写笔记

> 这不是教程，是我自己啃 Redis Cluster 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从0开始——为什么需要 Cluster？

### 我最开始的问题

我第一次接触 Redis Cluster 的时候，脑子里只有一个问题：

> **为什么不直接用一台更大的机器？**

这个问题听起来很蠢，但我觉得这才是真正的起点。

### 单机 Redis 的三堵墙

我在生产环境里用过单机 Redis，踩过三个坑：

**第一堵墙：内存上限**

单台机器的内存是有限的。假设服务器有 128GB 内存，Redis 能用的大概 100GB（留一些给 OS 和其他进程）。

但业务数据量可能远超 100GB。这时候怎么办？

我当时的第一反应是：**换更大的机器**。

但"换更大的机器"有两个问题：
1. 单台机器的内存上限是有天花板的（目前主流服务器最多几 TB）
2. 成本是指数级增长的——128GB 的机器可能 1 万块，512GB 的机器可能 10 万块

**第二堵墙：写入性能**

Redis 是单线程处理命令的（6.0 之前完全单线程，6.0 之后 IO 多线程但命令处理还是单线程）。

单线程的极限大概是每秒 10 万次操作（QPS 10W）。如果业务需要每秒 50 万次写入，单机根本扛不住。

**第三堵墙：高可用**

单机 Redis 宕机了，整个服务就挂了。

我知道有主从复制（Replication）可以解决高可用问题，但主从复制解决不了前两个问题——从节点只是主节点的副本，内存和写入性能都没有提升。

### 我推导出来的解法

既然单机有上限，那就**多台机器一起扛**。

最朴素的方案：把数据分散到多台机器上，每台机器只存一部分数据。

```
机器 A：存 key1, key2, key3...
机器 B：存 key4, key5, key6...
机器 C：存 key7, key8, key9...
```

这就是**数据分片（Sharding）**的核心思路。

但这里立刻有一个问题：**客户端怎么知道某个 key 在哪台机器上？**

我想了几个方案：

**方案1：客户端自己算**

客户端知道有 3 台机器，用 `hash(key) % 3` 决定去哪台机器。

问题：如果加一台机器变成 4 台，`hash(key) % 4` 的结果和 `hash(key) % 3` 完全不同，几乎所有 key 都要迁移。这叫**取模路由的扩容问题**。

**方案2：一致性哈希**

把哈希空间想象成一个环，每台机器占环上的一段。key 落在哪段就去哪台机器。

加机器时只影响相邻的一段，迁移量少。

问题：数据分布不均匀（热点问题），而且 Redis 官方没有采用这个方案。

**方案3：固定槽位 + 路由表**

把哈希空间分成固定数量的槽（比如 16384 个），每台机器负责一部分槽。

```
机器 A：负责槽 0~5460
机器 B：负责槽 5461~10922
机器 C：负责槽 10923~16383
```

客户端先算出 key 属于哪个槽，再查路由表找到对应机器。

加机器时，只需要把部分槽从旧机器迁移到新机器，其他槽不受影响。

**Redis 选择了方案3**，这就是 Redis Cluster 的核心设计。

### 为什么是 16384 个槽？

我当时看到 16384 这个数字，第一反应是：为什么不是 65536？或者 1024？

我去看了源码注释，找到了 Antirez（Redis 作者）的解释：

```c
// cluster.h:22
#define CLUSTER_SLOTS 16384
```

Antirez 在 GitHub issue 里解释过：

- **65536 太大**：每个节点的心跳消息（PING/PONG）里要携带槽位图（bitmap），65536 个槽需要 65536/8 = 8KB 的 bitmap，对于一个心跳消息来说太大了
- **16384 刚好**：16384/8 = 2048 字节 = 2KB，心跳消息可以接受
- **Redis Cluster 的节点数通常不超过 1000 个**：16384 个槽分给 1000 个节点，每个节点平均 16 个槽，足够用了

这个设计决策的本质是：**在槽的粒度（影响迁移灵活性）和心跳消息大小（影响网络开销）之间取平衡**。

### Cluster 的整体架构

搞清楚"为什么"之后，我画了一张图，帮自己理解 Cluster 的整体结构：

```mermaid
flowchart TB
    subgraph 客户端
        C["redis-cli / SDK"]
    end

    subgraph "Redis Cluster（6个节点，3主3从）"
        subgraph "分片1（槽 0~5460）"
            A1["节点A（主）"]
            A2["节点A'（从）"]
            A1 -->|复制| A2
        end
        subgraph "分片2（槽 5461~10922）"
            B1["节点B（主）"]
            B2["节点B'（从）"]
            B1 -->|复制| B2
        end
        subgraph "分片3（槽 10923~16383）"
            C1["节点C（主）"]
            C2["节点C'（从）"]
            C1 -->|复制| C2
        end
    end

    C -->|"SET foo bar\n→ 算出槽号 7638\n→ 路由到节点B"| B1
    A1 <-->|Gossip心跳| B1
    B1 <-->|Gossip心跳| C1
    A1 <-->|Gossip心跳| C1
```

**三个核心问题**，后面几天我会逐一搞清楚：

1. **路由**：key 怎么映射到槽？槽怎么映射到节点？（第一天、第二天）
2. **通信**：节点之间怎么互相感知？怎么传播状态变化？（第三天）
3. **容错**：节点宕机了怎么办？怎么自动恢复？（第四天、第五天、第六天）

---

## 第一天：我以为我懂了哈希槽，结果没懂

### 我最开始的理解（是错的）

刚开始看 Cluster 的时候，我以为哈希槽就是个简单的取模：

```
slot = CRC16(key) % 16384
```

然后我去看源码，发现 `keyHashSlot()` 里有一堆 `{` 和 `}` 的处理逻辑，我完全不知道这是干嘛的。

```c
// cluster.c:939
unsigned int keyHashSlot(char *key, int keylen) {
    int s, e;
    for (s = 0; s < keylen; s++)
        if (key[s] == '{') break;
    if (s == keylen) return crc16(key,keylen) & 0x3FFF;
    for (e = s+1; e < keylen; e++)
        if (key[e] == '}') break;
    if (e == keylen || e == s+1) return crc16(key,keylen) & 0x3FFF;
    return crc16(key+s+1,e-s-1) & 0x3FFF;
}
```

我第一反应：这个 `{` `}` 是什么鬼？为什么要特殊处理？

### 我踩的坑

我在测试环境里试了一下：

```bash
$ redis-cli CLUSTER KEYSLOT "user:1001"
(integer) 12404

$ redis-cli CLUSTER KEYSLOT "order:1001"
(integer) 5649
```

然后我写了个脚本，想用 `MGET user:1001 order:1001` 一次取两个 key，结果报错：

```
(error) CROSSSLOT Keys in request don't hash to the same slot
```

我当时懵了——这两个 key 明明都是关于用户 1001 的数据，为什么不能一起取？

然后我才意识到：**Cluster 不支持跨槽的多 key 操作**。`user:1001` 在槽 12404，`order:1001` 在槽 5649，它们在不同节点上，一个命令没法同时操作两个节点。

### 顿悟：hash tag 是给用户的逃生舱

这时候我才真正理解 `{` `}` 的意义——这是 Redis 给用户的一个"逃生舱"：

```
user:{1001}:name   → 只对 "1001" 做 CRC16 → 槽 15391
order:{1001}:list  → 只对 "1001" 做 CRC16 → 槽 15391
```

两个 key 都落在同一个槽，就可以用 `MGET` 了。

我再回去看源码，这次看懂了：

```c
// cluster.c:939
// 解决什么问题：将 key 映射到 0~16383 的槽号，支持 hash tag 让相关 key 落同一槽
unsigned int keyHashSlot(char *key, int keylen) {
    int s, e; /* s = '{' 的位置，e = '}' 的位置 */

    /* 第一步：找第一个 '{' */
    for (s = 0; s < keylen; s++)
        if (key[s] == '{') break;

    /* 没有 '{'：对整个 key 做 CRC16
     * & 0x3FFF 等价于 % 16384，但位运算更快
     * 0x3FFF = 0011 1111 1111 1111，取低 14 位 */
    if (s == keylen) return crc16(key,keylen) & 0x3FFF;

    /* 找对应的 '}' */
    for (e = s+1; e < keylen; e++)
        if (key[e] == '}') break;

    /* 两种退化情况，都退化为整个 key 的 CRC16：
     * 1. 没有 '}'（e == keylen）：比如 key = "foo{"
     * 2. {} 之间为空（e == s+1）：比如 key = "foo{}"
     * 为什么空 hash tag 不生效？如果 "{}" 生效，所有带 "{}" 的 key 都落同一槽，
     * 那这个槽就成了热点，违背了分片的初衷 */
    if (e == keylen || e == s+1) return crc16(key,keylen) & 0x3FFF;

    /* {} 之间有内容：只对 {} 内的内容做 CRC16
     * key+s+1 = '{' 后面第一个字符的地址
     * e-s-1   = {} 内容的字节长度 */
    return crc16(key+s+1,e-s-1) & 0x3FFF;
}
```

我验证了一下：

```bash
$ redis-cli CLUSTER KEYSLOT "user:{1001}:name"
(integer) 15391

$ redis-cli CLUSTER KEYSLOT "order:{1001}:list"
(integer) 15391   # ✅ 相同槽

$ redis-cli CLUSTER KEYSLOT "{}"
(integer) 15257   # ✅ 空 hash tag 退化，不是 0
```

---

## 第一天半：回头补课——clusterNode 里有几个字段我一直没搞清楚

> **为什么这一节夹在这里？**
>
> 我第一次看完路由（第一天）就直接去看 Gossip（第三天）了，结果在看故障检测（第四天）的时候，发现自己对 `clusterNode` 里的几个字段完全没概念——`ping_sent`、`pong_received`、`data_received` 傻傻分不清，`fail_reports` 里存的是什么也不知道，`repl_offset` 从哪来的更是一头雾水。
>
> 这些字段是故障检测和故障转移的基础，不搞清楚后面根本看不懂。所以我回来补了这一节，放在这里，方便后面引用。

### 三个时间戳：ping_sent、pong_received、data_received

我最开始以为这三个时间戳是重复的，只看了 `ping_sent` 和 `pong_received`，以为超时判断就是 `now - ping_sent > timeout`。

然后我在第四天看故障检测代码的时候，发现还有 `data_received`，才意识到这三个时间戳各有用途：

```c
// cluster.h:133
mstime_t ping_sent;      /* ★ 我上次发出 PING 的时间
                          *   用途：计算 PING 的往返时间
                          *   发出 PING 时设置，收到 PONG 后清零（设为 0）
                          *   如果 ping_sent != 0 说明有一个 PING 还没收到回复 */
mstime_t pong_received;  /* ★ 我上次收到对方 PONG 的时间
                          *   用途：判断对方是否长时间没有回复 PING
                          *   每次收到 PONG 时更新 */
mstime_t data_received;  /* ★ 我上次收到对方任何数据的时间（不只是 PONG）
                          *   用途：防止误判——对方在发大量数据但没回 PING
                          *   收到任何消息（PING/PONG/FAIL/UPDATE/...）都更新 */
```

**为什么需要 `data_received`？**

我想了一个场景：

```
节点 A 正在向节点 B 发送大量 Pub/Sub 消息（每秒几千条）
但节点 A 的 PING 处理队列积压了，没有及时回复节点 B 的 PING

如果只看 pong_received：
  now - pong_received > 15s → 标记 PFAIL → 错误！
  节点 A 明明是活的，只是 PING 回复慢

如果同时看 data_received：
  now - data_received < 1s → 说明节点 A 还在活跃发数据
  不标记 PFAIL → 正确！
```

超时判断用的是两者中较小的那个（第四天源码里有）：

```c
// cluster.c:4144（clusterCron 内部，ping_delay/data_delay 定义）
mstime_t ping_delay = now - node->ping_sent;
mstime_t data_delay = now - node->data_received;
// ...
// cluster.c:4193（node_delay 计算）
mstime_t node_delay = (ping_delay < data_delay) ? ping_delay : data_delay;
// 取 ping_delay 和 data_delay 中较小的那个
// 只要有任何一种数据在 timeout 内收到，就不标记 PFAIL
```

### fail_reports：里面存的是什么？

我在看 `markNodeAsFailingIfNeeded()` 的时候，看到它遍历 `node->fail_reports` 来统计票数，但我一直没搞清楚这个链表里存的是什么结构。

去看源码：

```c
// cluster.h:110
/* This structure represent elements of node->fail_reports. */
typedef struct clusterNodeFailReport {
    struct clusterNode *node;  /* ★ 谁报告了这个故障（哪个节点认为目标节点挂了） */
    mstime_t time;             /* ★ 这条报告的时间（用于清理过期报告） */
} clusterNodeFailReport;
```

**生命周期**：

```
节点 B 收到 PING/PONG，Gossip 段里说"节点 A 是 PFAIL"
    ↓
clusterProcessGossipSection() 调用 clusterNodeAddFailureReport(A, B)
    ↓
在 A->fail_reports 链表里追加一条：{node=B, time=now}
    ↓
markNodeAsFailingIfNeeded() 遍历 A->fail_reports，统计有效报告数
（过期的报告——time 超过 2*cluster_node_timeout——会被忽略）
    ↓
有效报告数 >= quorum → A 升级为 FAIL
```

**关键细节**：`fail_reports` 里存的是"谁报告了故障"，不是"故障发生了几次"。每个节点最多贡献一票，防止同一个节点重复报告刷票。

### repl_offset：从哪里来的？怎么更新的？

我在看故障转移的 `clusterGetSlaveRank()` 时，发现它用 `master->slaves[j]->repl_offset` 来比较各从节点的数据新鲜度。

我当时的问题是：**这个 `repl_offset` 是怎么知道的？主节点怎么知道每个从节点复制到哪里了？**

去看源码，发现答案在消息头里：

```c
// cluster.h:326
uint64_t offset;    /* Master replication offset if node is a master or
                       processed replication offset if node is a slave. */
```

每个 PING/PONG 消息头里都带了发送方的复制偏移量！

```c
// cluster.c:2233（处理收到的 PING/PONG 时）
/* Update the replication offset info for this node. */
sender->repl_offset = ntohu64(hdr->offset);  /* ★ 从消息头里读取对方的复制偏移量 */
sender->repl_offset_time = now;              /* ★ 记录更新时间（用于判断数据是否过期） */
```

**完整链路**：

```
从节点 B 每次发 PING/PONG 时，消息头里带上自己的 repl_offset
    ↓
主节点 A 收到 B 的 PING/PONG，更新 B->repl_offset = hdr->offset
    ↓
其他从节点 C 也收到 B 的 PING/PONG（Gossip 是广播的），同样更新 B->repl_offset
    ↓
故障转移时，C 调用 clusterGetSlaveRank()，比较自己和 B 的 repl_offset
    ↓
repl_offset 更大的从节点 rank 更低（更优先晋升）
```

**顿悟**：`repl_offset` 不是主动查询来的，而是通过 Gossip 消息被动更新的。每次 PING/PONG 都顺带同步了复制进度，不需要额外的"复制状态查询"消息。这是 Gossip 协议"顺带传播"思想的又一个体现。

---

## 第二天：路由表——我以为是遍历，结果是数组下标

### 我的第一个问题

算出槽号之后，怎么知道这个槽在哪个节点上？

我的第一反应：遍历所有节点，看谁声明了这个槽。

然后我去找代码，搜了一下 `slots[slot]`，找到了 `clusterState` 里的这个字段：

```c
// cluster.h:163（clusterState 结构体内）
clusterNode *slots[CLUSTER_SLOTS]; /* 16384 个指针，下标 = 槽号，值 = 负责节点 */
```

我当时愣了一下——就这么简单？下标就是槽号，直接取值就是节点指针？

```c
clusterNode *n = server.cluster->slots[slot]; // O(1)，就一行
```

然后我想了想，这其实很合理：16384 个指针，每个指针 8 字节，总共 `16384 * 8 = 131072` 字节，才 128KB。用 128KB 换来 O(1) 的路由查找，完全值得。

### 我卡住的地方：MOVED 和 ASK 的区别

我看 `getNodeByQuery()` 的时候，发现有两种重定向：`CLUSTER_REDIR_MOVED` 和 `CLUSTER_REDIR_ASK`。

我最开始以为它们是一样的——都是"去那个节点"。

然后我在测试环境里做了一次槽迁移，发现了奇怪的现象：

- 迁移过程中，有些请求返回 `MOVED`，有些返回 `ASK`
- 返回 `MOVED` 的，客户端会更新路由缓存
- 返回 `ASK` 的，客户端**不更新**路由缓存，只是这次临时去那个节点问

我去看源码，找到了关键的判断逻辑：

```c
// cluster.c:6656（getNodeByQuery 完整流程，分两部分看）
// 解决什么问题：判断命令应该在哪个节点执行，返回目标节点或重定向错误码

// ★ 第一部分：计算 migrating_slot 和 missing_keys（这是理解 ASK 的关键前提）
int migrating_slot = 0, importing_slot = 0, missing_keys = 0, existing_keys = 0;

for (i = 0; i < ms->count; i++) {
    // ... 遍历命令中的所有 key ...
    for (j = 0; j < numkeys; j++) {
        int thisslot = keyHashSlot(...);

        if (firstkey == NULL) {
            slot = thisslot;
            n = server.cluster->slots[slot];  /* ★ O(1) 路由查找 */

            /* ★ 判断槽是否在迁移中
             *   migrating_slots_to[slot] != NULL：本节点正在把这个槽迁出去
             *   importing_slots_from[slot] != NULL：本节点正在把这个槽迁进来 */
            if (n == myself &&
                server.cluster->migrating_slots_to[slot] != NULL)
            {
                migrating_slot = 1;  /* ★ 槽正在从本节点迁出 */
            } else if (server.cluster->importing_slots_from[slot] != NULL) {
                importing_slot = 1;  /* ★ 槽正在迁入本节点 */
            }
        }

        /* ★ 如果槽在迁移中，检查每个 key 是否还在本节点
         *   lookupKeyReadWithFlags 返回 NULL → key 不在本节点（已迁走）
         *   missing_keys：已经迁走的 key 数量
         *   existing_keys：还在本节点的 key 数量 */
        if ((migrating_slot || importing_slot) && !is_pubsubshard) {
            if (lookupKeyReadWithFlags(&server.db[0], thiskey, flags) == NULL)
                missing_keys++;
            else
                existing_keys++;
        }
    }
}
```

有了这两个变量，再看决策逻辑就清晰多了：

```c
// cluster.c:6824（getNodeByQuery 末尾，决策部分）
// 解决什么问题：根据槽的迁移状态，决定返回 MOVED 还是 ASK

/* 情况1：槽正在迁出，且这个 key 已经不在本节点了 */
if (migrating_slot && missing_keys) {
    if (existing_keys) {
        /* 部分 key 在本节点，部分不在：事务中间状态，让客户端重试 */
        *error_code = CLUSTER_REDIR_UNSTABLE;
        return NULL;
    } else {
        /* 所有 key 都不在本节点了：ASK 重定向到目标节点
         * 为什么是 ASK 而不是 MOVED？
         * 因为槽还没迁完，下次请求这个 key 可能还在本节点（如果迁移回滚了）
         * 所以客户端不应该更新路由缓存 */
        *error_code = CLUSTER_REDIR_ASK;
        return server.cluster->migrating_slots_to[slot];
    }
}

/* 情况2：槽正在迁入，且客户端带了 ASKING 标志：本节点处理 */
if (importing_slot && (c->flags & CLIENT_ASKING || cmd_flags & CMD_ASKING)) {
    return myself;
}

/* 情况3：基础情况，槽不在本节点：MOVED 重定向
 * MOVED 表示槽永久在那个节点，客户端可以更新路由缓存 */
if (n != myself && error_code) *error_code = CLUSTER_REDIR_MOVED;
return n;
```

**我的顿悟**：MOVED 和 ASK 的本质区别是**"这个状态是永久的还是临时的"**：

- `MOVED`：槽已经永久搬到那个节点了，以后都去那里，更新缓存
- `ASK`：槽正在搬，这次临时去那里问，但下次还是先来这里，不更新缓存

```mermaid
flowchart TD
    A["客户端: GET foo"] --> B["计算槽号 slot=7638"]
    B --> C["查 server.cluster->slots[7638]"]
    C --> D{"slots[7638] == myself?"}
    D -->|是| E["本节点处理，返回结果"]
    D -->|否| F{"槽在迁移中?"}
    F -->|否| G["MOVED 7638 目标节点地址\n客户端更新路由缓存"]
    F -->|"是，key 已迁走"| H["ASK 7638 目标节点地址\n客户端不更新缓存\n先发 ASKING 再发请求"]
    F -->|"是，key 还在"| E

    style G fill:#f96,color:#fff
    style H fill:#ffa,color:#000
```

---

## 第三天：Gossip——我以为很简单，结果细节很多

### 我的误解

我最开始以为 Gossip 就是"每个节点定期广播自己的状态给所有人"。

然后我去看 `clusterCron()`，发现不是这样的：

```c
// cluster.c:4032（clusterCron 内部）
// 每 10 次迭代（约每秒）随机选一个节点发 PING
if (!(iteration % 10)) {
    int j;
    /* 随机抽 5 个节点，选 pong_received 最老的那个 */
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
```

我当时有两个疑问：

**疑问1：为什么不直接找全局最老的节点，而是随机抽 5 个？**

找全局最老需要遍历所有节点，O(N)。随机抽 5 个是 O(1)。虽然不是严格最优，但统计上效果接近——每个节点被选中的概率均等，最终每个节点都会被定期 PING 到。

**疑问2：PING 消息里带什么？**

我去看 `clusterMsg` 结构体，发现消息头里有个 `myslots[2048]`：

```c
// cluster.h:329（clusterMsg 结构体内）
unsigned char myslots[CLUSTER_SLOTS/8]; /* 发送方的槽位图，2048 字节 */
```

每次 PING 都带上自己的完整槽位图！这样接收方每次收到 PING/PONG 都能更新发送方的槽位信息，不需要额外的"槽位同步"消息。

### 我之前没展开的细节：Gossip 段携带多少个节点？怎么选的？

我之前只说了"PING 消息里带 Gossip 段"，但没说带多少个节点、怎么选的。这个细节其实很重要——它直接影响故障信息的传播速度。

去看 `clusterSendPing()`（`cluster.c:2925`）：

```c
// cluster.c:2925
// 解决什么问题：构建并发送 PING/PONG 消息，Gossip 段携带部分节点的状态
void clusterSendPing(clusterLink *link, int type) {
    int gossipcount = 0;
    int wanted;      /* 希望携带的 Gossip 节点数 */
    int freshnodes = dictSize(server.cluster->nodes)-2;  /* 可选节点数（排除自己和对方）*/

    /* ★ wanted = max(floor(N/10), 3)
     *   N = 集群节点总数
     *   为什么是 1/10？
     *   数学推导：假设有 N 个主节点，每个节点每次 PING 携带 N/10 个 Gossip 条目
     *   在 node_timeout 时间内，每对节点至少交换 4 个包
     *   一个 PFAIL 节点被某个包携带的概率 = 1/N
     *   期望收到的故障报告数 = (1/N) * (N/10) * (4 * N) = 0.4N
     *   0.4N > N/2（quorum），所以 1/10 足以让故障信息在 node_timeout 内传播到多数节点 */
    wanted = floor(dictSize(server.cluster->nodes)/10);
    if (wanted < 3) wanted = 3;  /* ★ 至少 3 个，小集群也能正常传播 */
    if (wanted > freshnodes) wanted = freshnodes;

    /* ★ PFAIL 节点强制全部携带（额外追加，不占 wanted 配额）
     *   为什么？PFAIL 节点的故障信息需要尽快传播，让其他节点也标记 PFAIL
     *   只有多数节点都标记了 PFAIL，才能升级为 FAIL
     *   如果 PFAIL 节点只是随机被选中，传播太慢，故障转移会延迟 */
    int pfail_wanted = server.cluster->stats_pfail_nodes;

    /* ★ 随机选 wanted 个节点填入 Gossip 段
     *   最多尝试 wanted*3 次（避免无限循环）
     *   跳过：自己、PFAIL 节点（后面单独处理）、HANDSHAKE 状态、NOADDR 节点
     *   last_in_ping_gossip 防止同一个节点在同一次 PING 里被重复选中 */
    int maxiterations = wanted*3;
    while(freshnodes > 0 && gossipcount < wanted && maxiterations--) {
        dictEntry *de = dictGetRandomKey(server.cluster->nodes);  /* ★ 随机选 */
        clusterNode *this = dictGetVal(de);
        if (this == myself) continue;
        if (this->flags & CLUSTER_NODE_PFAIL) continue;  /* ★ PFAIL 后面单独处理 */
        if (this->flags & (CLUSTER_NODE_HANDSHAKE|CLUSTER_NODE_NOADDR) ||
            (this->link == NULL && this->numslots == 0)) {
            freshnodes--;
            continue;
        }
        if (this->last_in_ping_gossip == cluster_pings_sent) continue;  /* ★ 去重 */
        clusterSetGossipEntry(hdr, gossipcount, this);
        this->last_in_ping_gossip = cluster_pings_sent;
        freshnodes--;
        gossipcount++;
    }

    /* ★ PFAIL 节点追加到末尾（强制携带，不受 wanted 限制）*/
    if (pfail_wanted) {
        di = dictGetSafeIterator(server.cluster->nodes);
        while((de = dictNext(di)) != NULL && pfail_wanted > 0) {
            clusterNode *node = dictGetVal(de);
            if (!(node->flags & CLUSTER_NODE_PFAIL)) continue;
            clusterSetGossipEntry(hdr, gossipcount, node);
            gossipcount++;
            pfail_wanted--;
        }
        dictReleaseIterator(di);
    }
    // ... 发送消息 ...
}
```

**我的顿悟**：Gossip 段的节点选择有两层策略：

| 策略 | 节点类型 | 数量 | 原因 |
|------|---------|------|------|
| 随机选 | 正常节点 | max(N/10, 3) | 均匀传播状态，数学上保证故障信息能在 timeout 内传播到多数节点 |
| 强制全选 | PFAIL 节点 | 全部 | 故障信息需要快速传播，不能等随机选中 |

这个设计让 Gossip 在"低开销"和"故障快速传播"之间取得了平衡。

### 我真正卡住的地方：新节点是怎么被发现的？

我一直没搞清楚：一个新节点加入集群，其他节点是怎么知道它的？

我以为需要手动 `CLUSTER MEET`，但实际上 Gossip 会自动传播。

我去看 `clusterProcessGossipSection()`，找到了关键逻辑：

```c
// cluster.c:1653
// 解决什么问题：处理 PING/PONG 消息中携带的 Gossip 段，更新本地节点表
void clusterProcessGossipSection(clusterMsg *hdr, clusterLink *link) {
    uint16_t count = ntohs(hdr->count);
    clusterMsgDataGossip *g = (clusterMsgDataGossip*) hdr->data.ping.gossip;
    clusterNode *sender = link->node ? link->node :
                          clusterLookupNode(hdr->sender, CLUSTER_NAMELEN);

    while(count--) {
        uint16_t flags = ntohs(g->flags);
        clusterNode *node = clusterLookupNode(g->nodename, CLUSTER_NAMELEN);

        if (node) {
            /* 已知节点：更新故障报告（后面故障检测部分会讲） */
            // ...
        } else {
            /* ★ 未知节点：这是 Gossip 传播的关键！
             * 如果不在黑名单，就开始握手
             * 这意味着：只要有一个节点知道新节点，
             * 通过 Gossip 传播，最终全网都会知道 */
            if (sender && !(flags & CLUSTER_NODE_NOADDR) &&
                !clusterBlacklistExists(g->nodename))
            {
                clusterStartHandshake(g->ip, ntohs(g->port), ntohs(g->cport));
            }
        }
        g++; /* 移动到下一个 Gossip 节点信息 */
    }
}
```

**顿悟**：Gossip 的"病毒式传播"就在这里——

```
节点 A 发 PING 给节点 B，Gossip 段里带了节点 C 的信息
    ↓
节点 B 发现节点 C 是未知节点
    ↓
节点 B 调用 clusterStartHandshake(C的IP, C的端口)
    ↓
节点 B 向节点 C 发 MEET 消息
    ↓
节点 C 回复 PONG，握手完成
    ↓
节点 B 现在认识节点 C 了，下次 PING 时会把 C 的信息带给其他节点
```

每个节点都在帮忙介绍新节点，最终全网收敛。

---

## 第四天：故障检测——我以为超时就是 FAIL，结果有两阶段

### 我踩的坑

我在测试环境里模拟了一次节点宕机，发现从节点并没有立刻晋升，而是等了大概 15 秒。

我以为是 bug，去看代码，才发现这是设计：**PFAIL → FAIL 两阶段**。

### 为什么要两阶段？

我想了一个场景：

```
网络分区：
  分区 A（少数）：节点 1、节点 2
  分区 B（多数）：节点 3、节点 4、节点 5

节点 1 PING 不到节点 3、4、5
→ 如果直接判 FAIL，节点 1 就会尝试故障转移
→ 但实际上是节点 1 自己在少数分区里！
```

两阶段的关键：**FAIL 需要多数主节点确认**，少数分区里的节点永远凑不够多数，所以不会触发错误的故障转移。

### 第一阶段：PFAIL（我自己超时了）

```c
// cluster.c:4144（clusterCron 内部）
// 解决什么问题：检测超时节点，标记 PFAIL（疑似故障）
mstime_t ping_delay = now - node->ping_sent;
mstime_t data_delay = now - node->data_received;

/* 为什么有两个时间戳？
 * ping_delay：从发出 PING 到现在的时间
 * data_delay：从收到任何数据到现在的时间
 *
 * 场景：节点在发大量 Pub/Sub 数据，但没有回复 PING
 * 这种情况不应该被标记 PFAIL，所以用两者中较小的那个 */
// cluster.c:4193
mstime_t node_delay = (ping_delay < data_delay) ? ping_delay : data_delay;

if (node_delay > server.cluster_node_timeout) {
    /* 超过 cluster_node_timeout（默认 15s）没收到任何数据：标记 PFAIL */
    if (!(node->flags & (CLUSTER_NODE_PFAIL|CLUSTER_NODE_FAIL))) {
        serverLog(LL_DEBUG,"*** NODE %.40s possibly failing", node->name);
        node->flags |= CLUSTER_NODE_PFAIL; /* 疑似故障，还不确定 */
        update_state = 1;
    }
}
```

我当时没注意到 `data_received` 这个字段，只看了 `ping_sent`，以为超时判断只看 PING 的回复。后来才发现还有 `data_received`——只要收到任何数据（包括 Pub/Sub 消息），就重置这个时间戳，不会被误判为超时。

### 第二阶段：FAIL（多数节点确认）

```c
// cluster.c:1505
// 解决什么问题：收集到足够多的 PFAIL 报告后，升级为 FAIL 并广播
void markNodeAsFailingIfNeeded(clusterNode *node) {
    int failures;
    /* quorum = 多数主节点 = 有槽主节点数/2 + 1 */
    int needed_quorum = (server.cluster->size / 2) + 1;

    if (!nodeTimedOut(node)) return;  /* 必须先是 PFAIL */
    if (nodeFailed(node)) return;     /* 已经是 FAIL 了 */

    /* 统计故障报告数：遍历 node->fail_reports 链表 */
    failures = clusterNodeFailureReportsCount(node);
    /* 自己也算一票（因为自己也超时了，才调用这个函数） */
    if (nodeIsMaster(myself)) failures++;

    if (failures < needed_quorum) return; /* 票数不够，继续等待 */

    serverLog(LL_NOTICE,
        "Marking node %.40s as failing (quorum reached).", node->name);

    /* 达到 quorum：PFAIL → FAIL */
    node->flags &= ~CLUSTER_NODE_PFAIL;
    node->flags |= CLUSTER_NODE_FAIL;
    node->fail_time = mstime();

    /* ★ 广播 FAIL 消息，不走 Gossip，直接广播给所有已知节点
     * 为什么不走 Gossip？
     * Gossip 是慢慢传播的，可能要几秒才能全网收敛
     * 故障转移是时间敏感的，不能等
     * 所以 FAIL 消息直接广播，让所有节点立即知道 */
    if (nodeIsMaster(myself)) clusterSendFail(node->name);
    clusterDoBeforeSleep(CLUSTER_TODO_UPDATE_STATE|CLUSTER_TODO_SAVE_CONFIG);
}
```

**我的顿悟**：Gossip 协议里有一个"快速通道"——FAIL 消息不走 Gossip，直接广播。这是因为故障转移是时间敏感的，不能等 Gossip 慢慢传播。

这个设计让我想到了一个原则：**大多数情况用 Gossip（低开销），紧急情况用广播（低延迟）**。

---

## 第五天：故障转移——我以为是随机选，结果有排名

### 我的困惑

有多个从节点时，谁来晋升？

我以为是随机选一个，或者选 ID 最小的。

然后我去看 `clusterHandleSlaveFailover()`，发现有个 `rank` 的概念：

```c
// cluster.c:3450
// 解决什么问题：计算本从节点在所有兄弟从节点中的数据新鲜度排名
int clusterGetSlaveRank(void) {
    long long myoffset;
    int j, rank = 0;
    clusterNode *master;

    serverAssert(nodeIsSlave(myself));
    master = myself->slaveof;
    if (master == NULL) return 0;

    myoffset = replicationGetSlaveOffset(); /* 获取本节点的复制偏移量 */
    for (j = 0; j < master->numslaves; j++)
        if (master->slaves[j] != myself &&
            !nodeCantFailover(master->slaves[j]) &&
            master->slaves[j]->repl_offset > myoffset) /* 有多少兄弟比我新 */
            rank++; /* 每有一个比我新的，rank 就加 1 */
    return rank;
    /* rank=0 表示我是最新的（没有人比我新）
     * rank=1 表示有 1 个兄弟比我新
     * ... */
}
```

然后 rank 被用来计算选举延迟：

```c
// cluster.c:3650（clusterHandleSlaveFailover 内部）
server.cluster->failover_auth_rank = clusterGetSlaveRank();

/* 选举延迟 = 固定延迟 + 随机延迟 + rank 延迟
 * 固定 500ms：等待 FAIL 消息传播到所有节点
 * 随机 0~500ms：避免多个从节点同时发起选举（即使 rank 相同）
 * rank * 1000ms：rank=0 的从节点最先发起，rank=1 的延迟 1s，以此类推 */
server.cluster->failover_auth_time = mstime() +
    500 +                                          /* 固定延迟 */
    random() % 500 +                               /* 随机延迟 */
    server.cluster->failover_auth_rank * 1000;     /* rank 延迟 */
```

**顿悟**：这个设计很优雅——

- 数据最新的从节点（rank=0）最先发起选举，大概率先拿到足够的票
- 数据次新的从节点（rank=1）延迟 1 秒，如果 rank=0 的已经成功了，它就不需要再选了
- 随机延迟是为了打破平局（两个从节点 repl_offset 完全相同时）

这样既保证了数据最新的节点优先晋升，又避免了多个节点同时发起选举导致的混乱。

### 主节点怎么投票

我去看 `clusterSendFailoverAuthIfNeeded()`，发现投票有 5 个条件：

```c
// cluster.c:3335（简化）
// 解决什么问题：主节点收到从节点的投票请求，判断是否给票
void clusterSendFailoverAuthIfNeeded(clusterNode *node, clusterMsg *request) {
    /* 条件1：自己必须是主节点 */
    if (nodeIsSlave(myself) || myself->numslots == 0) return;

    /* 条件2：请求的 epoch 必须 >= 当前 epoch（防止旧请求） */
    uint64_t requestCurrentEpoch = ntohu64(request->currentEpoch);
    if (requestCurrentEpoch < server.cluster->currentEpoch) {
        serverLog(LL_WARNING, "Failover auth denied to %.40s: reqEpoch (%llu) < curEpoch(%llu)",
            node->name, (unsigned long long) requestCurrentEpoch,
            (unsigned long long) server.cluster->currentEpoch);
        return;
    }

    /* 条件3：本 epoch 还没给过票（每个 epoch 只能投一票，防止重复投票）
     * 这是防止脑裂的关键：同一个 epoch 里，每个主节点只能投给一个从节点 */
    if (server.cluster->lastVoteEpoch == server.cluster->currentEpoch) {
        serverLog(LL_WARNING,
            "Failover auth denied to %.40s: already voted for epoch %llu",
            node->name, (unsigned long long) server.cluster->currentEpoch);
        return;
    }

    /* 条件4：请求方的主节点必须已经是 FAIL 状态 */
    clusterNode *master = node->slaveof;
    if (master == NULL || !nodeFailed(master)) return;

    /* 条件5：请求方必须是该主节点的从节点 */
    if (!nodeIsSlave(node) || node->slaveof != master) return;

    /* 所有条件满足：投票 */
    server.cluster->lastVoteEpoch = server.cluster->currentEpoch;
    node->voted_time = mstime();
    clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_FSYNC_CONFIG);
    clusterSendFailoverAuth(node); /* 发送 FAILOVER_AUTH_ACK */
}
```

条件3是我之前没想到的——**每个 epoch 每个主节点只能投一票**。这是防止脑裂的关键：如果两个从节点同时发起选举，它们会用不同的 epoch，每个主节点只能给其中一个投票，所以最多只有一个从节点能拿到多数票。

---

## 第六天：configEpoch——我以为是全局时钟，结果是版本号

### 我最开始的误解

我以为 `configEpoch` 是一个全局递增的时钟，所有节点共享同一个值。

然后我发现不对——每个节点都有自己的 `configEpoch`，而且可以不同。

### configEpoch 的真正含义

`configEpoch` 是**槽位配置的版本号**。当两个节点都声明负责同一个槽时，`configEpoch` 大的那个赢。

这个场景在网络分区恢复后会发生：

```
分区前：节点 A 是主节点，负责槽 0-5460，configEpoch=5
分区中：节点 A 被隔离，节点 B（A 的从节点）晋升，configEpoch=6
分区后：节点 A 重新加入，还以为自己是主节点，声明槽 0-5460 是自己的
```

这时候集群里有两个节点都声明负责槽 0-5460，怎么办？

**规则：configEpoch 大的节点赢**。节点 B 的 configEpoch=6 > 节点 A 的 configEpoch=5，所以槽 0-5460 归节点 B。

### 冲突解决：两个节点 configEpoch 相同怎么办？

我去看代码，发现有个 `clusterHandleConfigEpochCollision()`：

```c
// cluster.c:1389
// 解决什么问题：两个主节点 configEpoch 相同时，确定性地解决冲突
void clusterHandleConfigEpochCollision(clusterNode *sender) {
    /* 只有 configEpoch 相同时才处理 */
    if (sender->configEpoch != myself->configEpoch ||
        !nodeIsMaster(sender) || !nodeIsMaster(myself)) return;

    /* 节点名字典序更大的那个递增 configEpoch
     *
     * 为什么用节点名？
     * 节点名是随机生成的 40 字节十六进制，全局唯一
     * 字典序比较确保两个节点的决策一致（都选同一个节点递增）
     * 如果用随机数，两个节点可能做出不同的决策，冲突无法解决 */
    if (memcmp(myself->name, sender->name, CLUSTER_NAMELEN) <= 0) return;

    /* 我的名字更大：递增我的 configEpoch */
    server.cluster->currentEpoch++;
    myself->configEpoch = server.cluster->currentEpoch;
    clusterSaveConfigOrDie(0);
    serverLog(LL_VERBOSE,
        "WARNING: configEpoch collision with node %.40s."
        " configEpoch set to %llu",
        sender->name,
        (unsigned long long) myself->configEpoch);
}
```

**顿悟**：用节点名（随机生成的唯一 ID）来打破平局，是一个很聪明的设计——

- 节点名是全局唯一的，不会有两个节点名字相同
- 字典序比较是确定性的，两个节点看到同样的情况会做出同样的决策
- 不需要额外的协调，每个节点独立决策，结果一致

### UPDATE 消息：分区恢复后的配置收敛

节点 A 重新加入后，其他节点会发 UPDATE 消息告知它：

```c
// cluster.c:2631（clusterProcessPacket 中处理 UPDATE 消息的分支）
// 解决什么问题：收到 UPDATE 消息，强制更新本地槽位配置
} else if (type == CLUSTERMSG_TYPE_UPDATE) {
    clusterNode *n;
    uint64_t reportedConfigEpoch = ntohu64(hdr->data.update.nodecfg.configEpoch);

    if (!sender) return 1;
    n = clusterLookupNode(hdr->data.update.nodecfg.nodename, CLUSTER_NAMELEN);
    if (!n) return 1;
    /* 如果我们的配置已经更新（configEpoch 更大），忽略这个 UPDATE */
    if (n->configEpoch >= reportedConfigEpoch) return 1;

    /* 如果该节点在我们看来是从节点，但 UPDATE 说它是主节点：升级为主节点 */
    if (nodeIsSlave(n)) clusterSetNodeAsMaster(n);

    /* 更新 configEpoch 和槽位 */
    n->configEpoch = reportedConfigEpoch;
    clusterDoBeforeSleep(CLUSTER_TODO_SAVE_CONFIG|CLUSTER_TODO_FSYNC_CONFIG);
    clusterUpdateSlotsConfigWith(n, reportedConfigEpoch, hdr->data.update.nodecfg.slots);
}
```

---

## 把所有东西串起来：一次完整的故障转移

学完这些之后，我自己画了一条时间线，把所有知识点串起来：

```mermaid
sequenceDiagram
    participant A as 节点A（主，槽0-5460）
    participant B as 节点B（A的从，repl_offset最大）
    participant C as 节点C（主节点）
    participant D as 节点D（主节点）

    Note over A: T=0s，节点A宕机

    Note over B,D: T=0~15s，B/C/D 向 A 发 PING，无响应

    Note over B: T=15s，clusterCron 检测到超时
    Note over B: ping_delay > cluster_node_timeout(15s)
    Note over B: node->flags |= CLUSTER_NODE_PFAIL

    B->>C: PING（Gossip段携带：A=PFAIL）
    C->>B: PONG（Gossip段携带：A=PFAIL）
    Note over B: clusterProcessGossipSection：A.fail_reports++
    Note over B: markNodeAsFailingIfNeeded：fail_reports >= quorum
    Note over B: A.flags: PFAIL → FAIL

    B->>C: FAIL消息（直接广播，不走Gossip）
    B->>D: FAIL消息
    Note over C,D: 直接标记A为FAIL

    Note over B: clusterHandleSlaveFailover：检查前置条件
    Note over B: clusterGetSlaveRank：rank=0（我的repl_offset最大）
    Note over B: failover_auth_time = now + 500ms + random(0~500ms) + 0*1000ms

    Note over B: T≈15.5s，到了选举时间
    Note over B: currentEpoch++ → 6
    B->>C: FAILOVER_AUTH_REQUEST（epoch=6）
    B->>D: FAILOVER_AUTH_REQUEST（epoch=6）

    Note over C: clusterSendFailoverAuthIfNeeded：5个条件全满足
    C->>B: FAILOVER_AUTH_ACK
    Note over D: clusterSendFailoverAuthIfNeeded：5个条件全满足
    D->>B: FAILOVER_AUTH_ACK

    Note over B: failover_auth_count=2 >= needed_quorum=2 ✅
    Note over B: clusterFailoverReplaceYourMaster()
    Note over B: myself->configEpoch = 6
    Note over B: slots[0~5460] = myself

    B->>C: PONG（我是新主节点，槽0-5460归我）
    B->>D: PONG
    Note over C,D: 更新 slots[0~5460] = 节点B
    Note over C,D: clusterUpdateState：集群恢复 CLUSTER_OK
```

**总耗时约 15~16 秒**，主要时间花在等待 PFAIL 超时（15s）上。

---

## 数据结构关系图

学完之后，我画了一张关系图，帮助自己理解各个结构体之间的关系：

```mermaid
classDiagram
    class redisServer {
        +clusterState* cluster
        +int cluster_enabled
        +int cluster_node_timeout
    }

    class clusterState {
        +clusterNode* myself
        +uint64_t currentEpoch
        +int state: OK/FAIL
        +int size: 有槽主节点数
        +dict* nodes: name→clusterNode
        +clusterNode* slots[16384]: 核心路由表 O(1)
        +clusterNode* migrating_slots_to[16384]
        +clusterNode* importing_slots_from[16384]
        +int failover_auth_count
        +uint64_t lastVoteEpoch
    }

    class clusterNode {
        +char name[40]: 节点ID
        +int flags: MASTER/SLAVE/PFAIL/FAIL
        +uint64_t configEpoch: 槽位配置版本号
        +unsigned char slots[2048]: 槽位图
        +int numslots
        +clusterNode** slaves
        +clusterNode* slaveof
        +mstime_t ping_sent
        +mstime_t pong_received
        +mstime_t data_received
        +long long repl_offset
        +clusterLink* link: 出站连接
        +clusterLink* inbound_link: 入站连接
        +list* fail_reports
    }

    class clusterLink {
        +connection* conn: TCP连接
        +sds sndbuf: 发送缓冲区
        +char* rcvbuf: 接收缓冲区
        +clusterNode* node
        +int inbound: 0=出站 1=入站
    }

    class clusterMsg {
        +char sig[4]: RCmb
        +uint16_t type: PING/PONG/FAIL等
        +uint64_t currentEpoch
        +char sender[40]
        +unsigned char myslots[2048]: 发送方槽位图
        +union clusterMsgData data
    }

    class clusterMsgDataGossip {
        +char nodename[40]
        +char ip[46]
        +uint16_t port
        +uint16_t flags
    }

    redisServer "1" --> "1" clusterState
    clusterState "1" --> "N" clusterNode : nodes字典
    clusterState "1" --> "1" clusterNode : myself
    clusterState ..> clusterNode : slots[16384]路由表 O(1)查找
    clusterNode "1" --> "0..1" clusterLink : link出站
    clusterNode "1" --> "0..1" clusterLink : inbound_link入站
    clusterNode "1" --> "N" clusterNode : slaves数组
    clusterNode "1" --> "0..1" clusterNode : slaveof
    clusterLink ..> clusterMsg : 传输
    clusterMsg ..> clusterMsgDataGossip : data.ping.gossip[]
```

---

## 我学完之后的几个感悟

**感悟1：Redis Cluster 的设计哲学是"够用就好"**

16384 个槽不是最优的，随机抽 5 个节点不是最优的，Gossip 不是强一致的——但这些"够用"的设计，换来了极低的实现复杂度和运维成本。

**感悟2：两个"快速通道"**

Gossip 是慢通道（低开销），FAIL 消息广播是快通道（低延迟）。Redis 在大多数情况下用慢通道，只在紧急情况（故障确认）用快通道。这个设计思路值得借鉴。

**感悟3：epoch 是解决分布式冲突的万能钥匙**

`configEpoch` 解决槽位冲突，`currentEpoch` 解决选举冲突，`lastVoteEpoch` 防止重复投票。本质上都是同一个思路：**用单调递增的版本号来确定"谁说了算"**。

**感悟4：我最开始没理解的东西，往往是最重要的**

hash tag 的 `{}`、`data_received` 时间戳、`rank` 延迟——这些我第一遍看都跳过了，结果都是关键细节。

---

## 还没搞懂的地方

- [x] **槽迁移的完整流程**：第七天补上了

- [ ] **`clusterProcessPacket()` 的完整逻辑**：这个函数有 527 行，我只看了 PING/PONG/FAIL/UPDATE 这几种消息类型，还有 MEET、FAILOVER_AUTH_REQUEST、FAILOVER_AUTH_ACK、MFSTART 等没看。卡在 MFSTART（手动故障转移）这里——它的流程和自动故障转移有什么区别？

- [ ] **从节点迁移（slave migration）**：`clusterHandleSlaveMigration()` 这个函数我完全没看。我知道它是处理"孤儿主节点"（没有从节点的主节点）的，但具体怎么把从节点从有多个从节点的主节点迁移过去，还没搞清楚

- [ ] **`clusterUpdateState()` 的完整逻辑**：我知道集群在有槽位未覆盖时会变成 FAIL 状态，但 `cluster_allow_reads_when_down` 这个配置项的具体影响还没搞清楚——它到底允许哪些读操作？

→ 这些在 [`Cluster-Complete.md`](./Cluster-Complete.md) 里有完整分析

---

## 第七天：槽迁移——我以为是原子的，结果是分步的

### 我最开始的误解

我以为槽迁移是这样的：

```
redis-cli --cluster reshard 127.0.0.1:7001
→ 内部一个命令，把槽 0~100 从节点 A 搬到节点 B
→ 搬完之前客户端看不到任何变化
→ 搬完之后路由表更新，客户端自动路由到节点 B
```

然后我去看 `redis-cli --cluster reshard` 的实现，发现它其实是一个**脚本**，在外部协调多个命令：

```
1. CLUSTER SETSLOT <slot> MIGRATING <target-node-id>  （在源节点执行）
2. CLUSTER SETSLOT <slot> IMPORTING <source-node-id>  （在目标节点执行）
3. CLUSTER GETKEYSINSLOT <slot> <count>               （在源节点执行，获取 key 列表）
4. MIGRATE <target-ip> <target-port> "" 0 5000 KEYS <key1> <key2>...  （在源节点执行，迁移 key）
5. 重复 3-4，直到槽里没有 key
6. CLUSTER SETSLOT <slot> NODE <target-node-id>        （在源节点和目标节点都执行）
```

我当时愣了——这不是原子的！迁移过程中，槽里的 key 有些在源节点，有些在目标节点，客户端怎么知道去哪里找？

这就是第二天的 ASK 重定向发挥作用的地方。我当时只知道 ASK 是"临时重定向"，但没想到它是专门为槽迁移设计的。

### 第一步：设置迁移状态

```c
// cluster.c:5429（clusterCommand 内部，处理 CLUSTER SETSLOT MIGRATING）
// 解决什么问题：在源节点标记"我正在把这个槽迁出去"
if (!strcasecmp(c->argv[3]->ptr,"migrating") && c->argc == 5) {
    /* 前置检查：只有槽的当前负责节点才能设置 MIGRATING */
    if (server.cluster->slots[slot] != myself) {
        addReplyErrorFormat(c,"I'm not the owner of hash slot %u",slot);
        return;
    }
    n = clusterLookupNode(c->argv[4]->ptr, sdslen(c->argv[4]->ptr));
    if (n == NULL) {
        addReplyErrorFormat(c,"I don't know about node %s",
            (char*)c->argv[4]->ptr);
        return;
    }
    if (nodeIsSlave(n)) {
        addReplyError(c,"Target node is not a master");
        return;
    }
    /* ★ 核心：在路由表里记录"这个槽正在迁往节点 n"
     *   migrating_slots_to[slot] = n
     *   这个字段在 getNodeByQuery() 里被检查，触发 ASK 重定向 */
    server.cluster->migrating_slots_to[slot] = n;
}
```

同时在目标节点执行：

```c
// cluster.c:5459（处理 CLUSTER SETSLOT IMPORTING）
// 解决什么问题：在目标节点标记"我正在把这个槽迁进来"
} else if (!strcasecmp(c->argv[3]->ptr,"importing") && c->argc == 5) {
    /* 前置检查：如果这个槽已经是我的了，不需要 IMPORTING */
    if (server.cluster->slots[slot] == myself) {
        addReplyErrorFormat(c,
            "I'm already the owner of hash slot %u",slot);
        return;
    }
    // ...
    /* ★ 核心：记录"这个槽正在从节点 n 迁进来"
     *   importing_slots_from[slot] = n
     *   这个字段让目标节点在收到带 ASKING 标志的请求时，接受处理 */
    server.cluster->importing_slots_from[slot] = n;
}
```

**我的顿悟**：这两个字段（`migrating_slots_to` 和 `importing_slots_from`）是槽迁移的"双向锁"——

- 源节点设置 `migrating_slots_to[slot] = 目标节点`：告诉自己"这个槽的 key 可能已经迁走了，如果找不到就 ASK 重定向"
- 目标节点设置 `importing_slots_from[slot] = 源节点`：告诉自己"这个槽的 key 正在迁进来，如果客户端带了 ASKING 标志就接受处理"

### 第二步：迁移 key（MIGRATE 命令）

这是我之前卡住的地方。`MIGRATE` 命令的实现比我想象的复杂，但核心逻辑其实很清晰。

**连接复用：migrateCachedSocket**

我第一次看到 `migrateGetSocket()` 的时候，以为每次 MIGRATE 都会新建一个 TCP 连接。

然后我发现有个连接缓存：

```c
// cluster.c:6135
#define MIGRATE_SOCKET_CACHE_ITEMS 64  /* 最多缓存 64 个连接 */
#define MIGRATE_SOCKET_CACHE_TTL 10    /* 10 秒不用就关闭 */

typedef struct migrateCachedSocket {
    connection *conn;      /* ★ TCP 连接 */
    long last_dbid;        /* ★ 上次 SELECT 的 db 编号（避免重复发 SELECT 命令）*/
    time_t last_use_time;  /* ★ 上次使用时间（用于 TTL 清理）*/
} migrateCachedSocket;
```

```c
// cluster.c:6155（migrateGetSocket 核心逻辑）
// 解决什么问题：复用到目标节点的 TCP 连接，避免每次 MIGRATE 都重新握手
migrateCachedSocket* migrateGetSocket(client *c, robj *host, robj *port, long timeout) {
    /* ★ 先查缓存：key = "ip:port" */
    name = sdscatlen(name,host->ptr,sdslen(host->ptr));
    name = sdscatlen(name,":",1);
    name = sdscatlen(name,port->ptr,sdslen(port->ptr));
    cs = dictFetchValue(server.migrate_cached_sockets,name);
    if (cs) {
        cs->last_use_time = server.unixtime;
        return cs;  /* ★ 缓存命中，直接返回 */
    }

    /* 缓存未命中，新建连接 */
    if (dictSize(server.migrate_cached_sockets) == MIGRATE_SOCKET_CACHE_ITEMS) {
        /* ★ 缓存满了：随机淘汰一个（不是 LRU，是随机）
         *   为什么随机？实现简单，而且迁移场景下连接数通常不多，随机淘汰够用 */
        dictEntry *de = dictGetRandomKey(server.migrate_cached_sockets);
        cs = dictGetVal(de);
        connClose(cs->conn);
        zfree(cs);
        dictDelete(server.migrate_cached_sockets,dictGetKey(de));
    }

    /* 建立同步阻塞连接（迁移是管理操作，可以阻塞）*/
    conn = server.tls_cluster ? connCreateTLS() : connCreateSocket();
    if (connBlockingConnect(conn, host->ptr, atoi(port->ptr), timeout) != C_OK) {
        addReplyError(c,"-IOERR error or timeout connecting to the client");
        connClose(conn);
        return NULL;
    }
    connEnableTcpNoDelay(conn);  /* ★ 禁用 Nagle 算法，减少延迟 */

    cs = zmalloc(sizeof(*cs));
    cs->conn = conn;
    cs->last_dbid = -1;  /* ★ -1 表示还没 SELECT 过任何 db */
    cs->last_use_time = server.unixtime;
    dictAdd(server.migrate_cached_sockets,name,cs);
    return cs;
}
```

**序列化 + 发送：RESTORE-ASKING**

```c
// cluster.c:6380（migrateCommand 核心：序列化 key 并发送）
// 解决什么问题：把 key 序列化成 RDB 格式，通过 RESTORE-ASKING 命令发送到目标节点

for (j = 0; j < num_keys; j++) {
    // ... 处理 TTL ...

    /* ★ 在 Cluster 模式下，用 RESTORE-ASKING 而不是 RESTORE
     *   RESTORE-ASKING 会让目标节点在 importing 状态下接受这个 key
     *   即使目标节点还没有正式接管这个槽 */
    if (server.cluster_enabled)
        rioWriteBulkString(&cmd,"RESTORE-ASKING",14);
    else
        rioWriteBulkString(&cmd,"RESTORE",7);

    rioWriteBulkString(&cmd,kv[j]->ptr,sdslen(kv[j]->ptr));  /* key 名 */
    rioWriteBulkLongLong(&cmd,ttl);                           /* TTL */

    /* ★ createDumpPayload：把 value 序列化成 RDB 格式
     *   格式：[RDB编码的value][8字节CRC64校验和][2字节RDB版本]
     *   这是 DUMP 命令的输出格式，RESTORE 命令可以直接反序列化 */
    createDumpPayload(&payload,ov[j],kv[j],dbid);
    rioWriteBulkString(&cmd,payload.io.buffer.ptr,
                       sdslen(payload.io.buffer.ptr));
}

/* ★ 分 64KB 块发送（避免一次性发送大量数据阻塞事件循环）*/
while ((towrite = sdslen(buf)-pos) > 0) {
    towrite = (towrite > (64*1024) ? (64*1024) : towrite);
    nwritten = connSyncWrite(cs->conn,buf+pos,towrite,timeout);
    // ...
    pos += nwritten;
}
```

**等待响应 + 删除本地 key**

```c
// cluster.c:6440（migrateCommand：读取响应，删除本地 key）
// 解决什么问题：确认目标节点成功接收后，删除本地 key（保证不重复）

for (j = 0; j < num_keys; j++) {
    if (connSyncReadLine(cs->conn, buf2, sizeof(buf2), timeout) <= 0) {
        socket_error = 1;
        break;
    }
    if (buf2[0] == '-') {
        /* 目标节点返回错误：不删除本地 key */
        error_from_target = 1;
        addReplyErrorFormat(c,"Target instance replied with error: %s", errbuf+1);
    } else {
        if (!copy) {
            /* ★ 目标节点成功接收：删除本地 key
             *   这里是"先写后删"——先确认目标节点有了，再删本地的
             *   如果先删后写，网络断了就丢数据了 */
            dbDelete(c->db,kv[j]);
            signalModifiedKey(c,c->db,kv[j]);
            notifyKeyspaceEvent(NOTIFY_GENERIC,"del",kv[j],c->db->id);
            server.dirty++;
        }
    }
}
```

**我的顿悟**：MIGRATE 的原子性保证是"先写后删"——

```
源节点：序列化 key → 发送给目标节点 → 等待 +OK → 删除本地 key
```

如果网络断了，最坏情况是两个节点都有这个 key（重复），但不会丢数据。`REPLACE` 选项就是为了处理这种重复情况的。

### 第三步：完成迁移（CLUSTER SETSLOT NODE）

所有 key 迁移完成后，执行最后一步：

```c
// cluster.c:5490（处理 CLUSTER SETSLOT NODE）
// 解决什么问题：正式把槽的所有权转移给目标节点，清除迁移状态

} else if (!strcasecmp(c->argv[3]->ptr,"node") && c->argc == 5) {
    /* 前置检查：槽里不能还有 key（必须先迁完所有 key）*/
    if (server.cluster->slots[slot] == myself && n != myself) {
        if (countKeysInSlot(slot) != 0) {
            addReplyErrorFormat(c,
                "Can't assign hashslot %d to a different node "
                "while I still hold keys for this hash slot.", slot);
            return;
        }
    }

    /* ★ 如果槽里没有 key 了，自动清除 MIGRATING 状态 */
    if (countKeysInSlot(slot) == 0 &&
        server.cluster->migrating_slots_to[slot])
        server.cluster->migrating_slots_to[slot] = NULL;

    /* ★ 更新路由表：把槽从当前节点转移给目标节点
     *   clusterDelSlot(slot)：server.cluster->slots[slot] = NULL
     *   clusterAddSlot(n,slot)：server.cluster->slots[slot] = n */
    clusterDelSlot(slot);
    clusterAddSlot(n,slot);

    /* ★ 如果目标节点是自己（IMPORTING 完成）：
     *   1. 清除 importing_slots_from[slot]
     *   2. 递增 configEpoch（让新配置传播出去）
     *   3. 广播 PONG 给所有节点（让全网立即知道槽位变化）*/
    if (n == myself &&
        server.cluster->importing_slots_from[slot])
    {
        if (clusterBumpConfigEpochWithoutConsensus() == C_OK) {
            serverLog(LL_WARNING,
                "configEpoch updated after importing slot %d", slot);
        }
        server.cluster->importing_slots_from[slot] = NULL;
        /* ★ 广播 PONG，不等 Gossip 慢慢传播
         *   原因：槽位变化是路由关键信息，需要立即让所有节点知道
         *   否则其他节点还会把这个槽的请求路由到旧节点 */
        clusterBroadcastPong(CLUSTER_BROADCAST_ALL);
    }
}
```

### 迁移过程中客户端的体验

我在测试环境里做了一次迁移，用 `redis-cli --cluster reshard` 迁移槽 100，同时用另一个终端不断发 `GET` 请求，观察到了这样的现象：

```
迁移前：
  GET key_in_slot_100 → 直接返回值（在节点 A）

迁移中（key 已迁走，但槽还没正式转移）：
  GET key_in_slot_100 → ASK 7638 127.0.0.1:7002
  客户端自动发：ASKING → GET key_in_slot_100 → 返回值（在节点 B）
  客户端不更新路由缓存（下次还是先去节点 A 问）

迁移完成（CLUSTER SETSLOT NODE 执行后）：
  GET key_in_slot_100 → MOVED 7638 127.0.0.1:7002
  客户端更新路由缓存（以后直接去节点 B）
```

**整个迁移过程对客户端是透明的**——客户端可能多一次重定向，但不会报错，也不会丢数据。

### 完整流程图

```mermaid
sequenceDiagram
    participant CLI as redis-cli --cluster reshard
    participant A as 节点A（源，槽100）
    participant B as 节点B（目标）
    participant C as 客户端

    CLI->>A: CLUSTER SETSLOT 100 MIGRATING <B的ID>
    Note over A: migrating_slots_to[100] = B
    A-->>CLI: OK

    CLI->>B: CLUSTER SETSLOT 100 IMPORTING <A的ID>
    Note over B: importing_slots_from[100] = A
    B-->>CLI: OK

    loop 直到槽里没有 key
        CLI->>A: CLUSTER GETKEYSINSLOT 100 100
        A-->>CLI: [key1, key2, ...]

        CLI->>A: MIGRATE 127.0.0.1 7002 "" 0 5000 KEYS key1 key2...
        Note over A: 1. 序列化 key（RDB格式）
        Note over A: 2. 发送 RESTORE-ASKING 给节点B
        A->>B: RESTORE-ASKING key1 ttl <RDB数据>
        B-->>A: +OK
        Note over A: 3. 收到 +OK 后删除本地 key
        A-->>CLI: +OK
    end

    Note over C: 迁移中，客户端访问 key1
    C->>A: GET key1（路由缓存还是节点A）
    Note over A: migrating_slots_to[100]!=NULL 且 key1 不在本地
    A-->>C: ASK 100 127.0.0.1:7002
    C->>B: ASKING
    C->>B: GET key1
    B-->>C: "value1"（key 已在节点B）

    CLI->>A: CLUSTER SETSLOT 100 NODE <B的ID>
    Note over A: clusterDelSlot(100); clusterAddSlot(B,100)
    Note over A: migrating_slots_to[100] = NULL
    A-->>CLI: OK

    CLI->>B: CLUSTER SETSLOT 100 NODE <B的ID>
    Note over B: clusterDelSlot(100); clusterAddSlot(B,100)
    Note over B: importing_slots_from[100] = NULL
    Note over B: clusterBumpConfigEpoch()
    Note over B: clusterBroadcastPong() → 全网立即知道
    B-->>CLI: OK

    Note over C: 迁移完成，客户端再次访问
    C->>A: GET key1（路由缓存还是节点A）
    A-->>C: MOVED 100 127.0.0.1:7002
    Note over C: 更新路由缓存：槽100 → 节点B
    C->>B: GET key1
    B-->>C: "value1"
```

### 我踩的一个坑：迁移中途中断怎么办？

我在测试的时候，故意在迁移到一半的时候 Ctrl+C 中断了 `redis-cli --cluster reshard`。

结果：
- 槽 100 的部分 key 在节点 A，部分 key 在节点 B
- 节点 A 的 `migrating_slots_to[100]` 还是指向节点 B
- 节点 B 的 `importing_slots_from[100]` 还是指向节点 A

这时候集群处于"中间状态"，客户端访问槽 100 的 key 会得到 ASK 重定向（在节点 A 的 key）或直接返回（在节点 B 的 key，如果带了 ASKING）。

**恢复方法**：重新运行 `redis-cli --cluster reshard`，它会检测到迁移状态并继续（或者手动执行 `CLUSTER SETSLOT 100 STABLE` 回滚）。

**为什么不会丢数据？**

因为 MIGRATE 是"先写后删"的：
1. 先把 key 写到目标节点（RESTORE-ASKING）
2. 确认目标节点写成功（收到 +OK）
3. 再删除源节点的 key

如果步骤 2 和 3 之间断了，两个节点都有这个 key，但不会丢。下次迁移时，`REPLACE` 选项会覆盖目标节点的旧值。

### 我的感悟

**感悟1：槽迁移是"外部协调"的，不是"内部原子"的**

Redis 没有把槽迁移做成一个原子操作，而是把它拆成多个步骤，由外部工具（`redis-cli --cluster reshard`）来协调。

这个设计的好处是：每个步骤都很简单，出错了可以重试，不需要复杂的分布式事务。

**感悟2：ASK 和 MOVED 的设计是为槽迁移量身定制的**

我之前以为 ASK 只是 MOVED 的"临时版本"，现在才明白它的真正用途：

- 迁移中：key 可能在源节点，也可能在目标节点，用 ASK 让客户端去目标节点试试，但不更新缓存（因为下次这个 key 可能还在源节点）
- 迁移完成：用 MOVED 告诉客户端"槽永久搬走了，更新你的缓存"

**感悟3：configEpoch 在迁移完成时递增**

迁移完成后，目标节点调用 `clusterBumpConfigEpochWithoutConsensus()` 递增自己的 configEpoch，然后广播 PONG。

这样其他节点收到 PONG 时，看到目标节点的 configEpoch 更大，就会更新路由表，把槽 100 的所有权转移给目标节点。

这和故障转移后的配置传播是同一套机制——**configEpoch 是所有配置变更的"版本号"**。

---

## 第八天：手动故障转移——我以为和自动故障转移一样，结果差很多

### 我最开始的误解

我以为 `CLUSTER FAILOVER` 就是"手动触发一次自动故障转移"，内部走的是同一套流程。

然后我去看源码，发现它们的差异比我想象的大得多。

### 三种模式：FAILOVER、FORCE、TAKEOVER

先看 `CLUSTER FAILOVER` 命令的入口（`cluster.c:5800`）：

```c
// cluster.c:5800
/* Check preconditions. */
if (nodeIsMaster(myself)) {
    addReplyError(c,"You should send CLUSTER FAILOVER to a replica");
    return;
} else if (myself->slaveof == NULL) {
    addReplyError(c,"I'm a replica but my master is unknown to me");
    return;
} else if (!force &&
           (nodeFailed(myself->slaveof) ||
            myself->slaveof->link == NULL))
{
    addReplyError(c,"Master is down or failed, "
                    "please use CLUSTER FAILOVER FORCE");
    return;
}
resetManualFailover();
server.cluster->mf_end = mstime() + CLUSTER_MF_TIMEOUT;  // ★ 5秒超时

if (takeover) {
    // ★ TAKEOVER：不需要共识，直接抢占
    clusterBumpConfigEpochWithoutConsensus();
    clusterFailoverReplaceYourMaster();
} else if (force) {
    // ★ FORCE：跳过偏移量同步，直接开始选举
    server.cluster->mf_can_start = 1;
} else {
    // ★ 普通模式：先和主节点协商，等偏移量追上再选举
    clusterSendMFStart(myself->slaveof);
}
```

三种模式的区别：

| 模式 | 命令 | 主节点状态 | 数据安全 | 速度 |
|------|------|-----------|---------|------|
| 普通 | `CLUSTER FAILOVER` | 必须在线 | **零数据丢失** | 慢（需等偏移量同步） |
| FORCE | `CLUSTER FAILOVER FORCE` | 可以宕机 | 可能丢数据 | 快 |
| TAKEOVER | `CLUSTER FAILOVER TAKEOVER` | 可以宕机 | 可能丢数据 | **最快**（不需要投票） |

### 普通模式的精妙之处：零数据丢失

普通模式是我觉得设计最精妙的地方。它的核心问题是：

> **怎么保证故障转移时不丢数据？**

自动故障转移做不到这一点——主节点宕机了，从节点的复制偏移量可能落后，切换后会丢数据。

但手动故障转移可以做到，因为主节点还活着，可以协商。

**流程（`cluster.c:3858` 注释）：**

```
1. 从节点发送 MFSTART 消息给主节点
   → 主节点收到后，暂停所有写客户端（CLIENT_PAUSE_WRITE）
   → 主节点设置 mf_end 和 mf_slave

2. 主节点在 PING 消息里带上 CLUSTERMSG_FLAG0_PAUSED 标志
   → 同时把当前复制偏移量 mf_master_offset 放进 PING

3. 从节点收到带 PAUSED 标志的 PING
   → 记录 mf_master_offset
   → 等待自己的复制偏移量追上 mf_master_offset

4. 从节点偏移量追上后，设置 mf_can_start = 1
   → 进入正常的选举流程（clusterHandleSlaveFailover）
   → 但这次选举不需要等待延迟，立即开始
```

关键代码在 `clusterHandleManualFailover()`（`cluster.c:3916`）：

```c
// cluster.c:3916
void clusterHandleManualFailover(void) {
    if (server.cluster->mf_end == 0) return;
    if (server.cluster->mf_can_start) return;  // ★ 已经可以开始了，交给 clusterHandleSlaveFailover

    if (server.cluster->mf_master_offset == -1) return; /* 还没收到主节点偏移量 */

    if (server.cluster->mf_master_offset == replicationGetSlaveOffset()) {
        // ★ 偏移量追上了！可以开始故障转移
        server.cluster->mf_can_start = 1;
        serverLog(LL_WARNING,
            "All master replication stream processed, "
            "manual failover can start.");
        clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_FAILOVER);
        return;
    }
    // ★ 还没追上，下次 cron 再检查
    clusterDoBeforeSleep(CLUSTER_TODO_HANDLE_MANUALFAILOVER);
}
```

**我的顿悟**：这里的"等偏移量追上"是关键。主节点暂停写入后，复制偏移量就固定了。从节点只需要把这个固定的偏移量追上，就能保证数据完全同步，然后再切换——**零数据丢失**。

### 主节点收到 MFSTART 后做了什么

主节点收到 MFSTART 消息（`cluster.c:2584`）：

```c
// cluster.c:2584
} else if (type == CLUSTERMSG_TYPE_MFSTART) {
    /* 只接受来自自己从节点的 MFSTART */
    if (!sender || sender->slaveof != myself) return 1;

    resetManualFailover();
    server.cluster->mf_end = now + CLUSTER_MF_TIMEOUT;  // ★ 5秒超时
    server.cluster->mf_slave = sender;                   // ★ 记录是哪个从节点发起的
    pauseClients(PAUSE_DURING_FAILOVER,
                 now + (CLUSTER_MF_TIMEOUT * CLUSTER_MF_PAUSE_MULT),  // ★ 暂停 10秒（2倍超时）
                 CLIENT_PAUSE_WRITE);                                   // ★ 只暂停写，读不受影响
    serverLog(LL_WARNING,"Manual failover requested by replica %.40s.",
        sender->name);
    /* 立即发一个 PING 给从节点，携带当前偏移量 */
    clusterSendPing(link, CLUSTERMSG_TYPE_PING);
}
```

**设计细节**：
- 暂停时间是 `CLUSTER_MF_TIMEOUT * CLUSTER_MF_PAUSE_MULT = 5000 * 2 = 10秒`，比超时时间长一倍，给从节点足够时间追上偏移量
- 只暂停写操作（`CLIENT_PAUSE_WRITE`），读操作不受影响，对业务影响最小
- 立即发 PING 给从节点，让从节点尽快知道主节点已暂停的偏移量

### 手动故障转移 vs 自动故障转移的关键差异

在 `clusterHandleSlaveFailover()` 里，`manual_failover` 标志会绕过几个检查（`cluster.c:3579`）：

```c
// cluster.c:3579
int manual_failover = server.cluster->mf_end != 0 &&
                      server.cluster->mf_can_start;

// 1. 主节点没有 FAIL 标志也可以故障转移
if (nodeIsMaster(myself) ||
    myself->slaveof == NULL ||
    (!nodeFailed(myself->slaveof) && !manual_failover) ||  // ★ 手动模式跳过 FAIL 检查
    (server.cluster_slave_no_failover && !manual_failover) ||  // ★ 手动模式忽略 no-failover 配置
    myself->slaveof->numslots == 0)
{
    return;
}

// 2. 数据新鲜度检查也跳过
if (server.cluster_slave_validity_factor &&
    data_age > ...) {
    if (!manual_failover) {  // ★ 手动模式跳过数据新鲜度检查
        clusterLogCantFailover(CLUSTER_CANT_FAILOVER_DATA_AGE);
        return;
    }
}

// 3. 选举延迟直接设为 0
if (server.cluster->mf_end) {
    server.cluster->failover_auth_time = mstime();  // ★ 立即开始，不等待
    server.cluster->failover_auth_rank = 0;         // ★ 排名直接设为 0（最高优先级）
}
```

**总结**：手动故障转移绕过了 3 个检查：
1. 主节点不需要有 FAIL 标志
2. 不检查数据新鲜度
3. 不等待选举延迟（立即开始）

### 我踩的一个坑：FORCE 和 TAKEOVER 的区别

我一开始以为 FORCE 和 TAKEOVER 差不多，都是"强制故障转移"。

后来才发现它们有本质区别：

- **FORCE**：还是走选举流程，需要获得多数主节点的投票，只是跳过了偏移量同步
- **TAKEOVER**：完全不走选举，直接调用 `clusterBumpConfigEpochWithoutConsensus()` 自己给自己一个新 epoch，然后宣布自己是主节点

TAKEOVER 的风险：如果集群里有多个节点同时执行 TAKEOVER，可能会出现脑裂——两个节点都认为自己是主节点，configEpoch 冲突。

所以 TAKEOVER 只应该在极端情况下使用（比如整个数据中心宕机，需要在另一个数据中心强制接管）。

### 完整流程图

```mermaid
sequenceDiagram
    participant User as 运维人员
    participant Slave as 从节点
    participant Master as 主节点
    participant Others as 其他主节点

    User->>Slave: CLUSTER FAILOVER（普通模式）
    Note over Slave: mf_end = now + 5000ms
    Slave->>Master: MFSTART 消息

    Note over Master: 收到 MFSTART
    Note over Master: pauseClients(WRITE, 10秒)
    Note over Master: mf_slave = Slave
    Master->>Slave: PING（带 PAUSED 标志 + 当前偏移量）

    Note over Slave: 收到 PAUSED PING
    Note over Slave: mf_master_offset = master.repl_offset
    Note over Slave: 等待自己的偏移量追上...

    loop 每次 clusterCron
        Note over Slave: clusterHandleManualFailover()
        Note over Slave: 检查 replicationGetSlaveOffset() == mf_master_offset?
    end

    Note over Slave: 偏移量追上！mf_can_start = 1
    Note over Slave: 立即开始选举（无延迟）
    Slave->>Others: FAILOVER_AUTH_REQUEST（带 FORCEACK 标志）
    Others-->>Slave: FAILOVER_AUTH_ACK（投票）

    Note over Slave: 获得多数票
    Note over Slave: clusterFailoverReplaceYourMaster()
    Note over Master: 被降级为从节点
    Note over Master: unpauseClients()（客户端恢复）
```

---

## 第九天：从节点迁移——我以为需要手动操作，结果是自动的

### 我最开始的误解

我以为从节点迁移（slave migration）是需要运维手动执行的操作，类似于 `CLUSTER REPLICATE`。

然后我发现它是**完全自动的**，由 `clusterHandleSlaveMigration()` 在每次 cron 里自动执行。

### 它解决什么问题？

想象这个场景：

```
初始状态：
  主节点A → 从节点A1、从节点A2（2个从节点）
  主节点B → 从节点B1（1个从节点）
  主节点C → （没有从节点！）← 孤儿主节点

如果主节点C宕机，没有从节点可以接管，集群里这部分槽就永久不可用了。
```

从节点迁移就是为了解决这个问题：**自动把"富裕"主节点的从节点迁移给"孤儿"主节点**。

### 迁移的触发条件

`clusterHandleSlaveMigration()` 在 `clusterCron()` 里被调用，但有前置条件（`cluster.c:4230`）：

```c
// cluster.c:4230（clusterCron 里的调用处）
if (orphaned_masters && max_slaves >= 2 && this_slaves == max_slaves &&
    server.cluster_allow_replica_migration)
    clusterHandleSlaveMigration(max_slaves);
```

四个条件缺一不可：
1. `orphaned_masters > 0`：存在孤儿主节点
2. `max_slaves >= 2`：某个主节点至少有 2 个从节点（迁走一个后还剩至少 1 个）
3. `this_slaves == max_slaves`：**我的主节点**就是从节点最多的那个
4. `cluster_allow_replica_migration`：配置允许自动迁移

### 迁移算法：谁来迁移？

`clusterHandleSlaveMigration()` 的核心逻辑（`cluster.c:3780`）：

```c
// cluster.c:3780
void clusterHandleSlaveMigration(int max_slaves) {
    int j, okslaves = 0;
    clusterNode *mymaster = myself->slaveof, *target = NULL, *candidate = NULL;

    /* Step 1: 集群状态不 OK 时不迁移 */
    if (server.cluster->state != CLUSTER_OK) return;

    /* Step 2: 迁走后，我的主节点至少还要剩 migration-barrier 个从节点 */
    if (mymaster == NULL) return;
    for (j = 0; j < mymaster->numslaves; j++)
        if (!nodeFailed(mymaster->slaves[j]) &&
            !nodeTimedOut(mymaster->slaves[j])) okslaves++;
    if (okslaves <= server.cluster_migration_barrier) return;  // ★ 默认 barrier=1

    /* Step 3: 找候选从节点——在所有"从节点最多的主节点"的从节点里，
     *         选 node ID 最小的那个 */
    candidate = myself;
    di = dictGetSafeIterator(server.cluster->nodes);
    while((de = dictNext(di)) != NULL) {
        clusterNode *node = dictGetVal(de);
        int okslaves = 0, is_orphaned = 1;

        /* 找孤儿主节点：有槽、没有工作从节点、有 MIGRATE_TO 标志 */
        if (nodeIsSlave(node) || nodeFailed(node)) is_orphaned = 0;
        if (!(node->flags & CLUSTER_NODE_MIGRATE_TO)) is_orphaned = 0;
        if (nodeIsMaster(node)) okslaves = clusterCountNonFailingSlaves(node);
        if (okslaves > 0) is_orphaned = 0;

        if (is_orphaned) {
            if (!target && node->numslots > 0) target = node;  // ★ 找到迁移目标
            if (!node->orphaned_time) node->orphaned_time = mstime();
        } else {
            node->orphaned_time = 0;
        }

        /* 在从节点最多的主节点的所有从节点里，找 node ID 最小的 */
        if (okslaves == max_slaves) {
            for (j = 0; j < node->numslaves; j++) {
                if (memcmp(node->slaves[j]->name,
                           candidate->name,
                           CLUSTER_NAMELEN) < 0)
                {
                    candidate = node->slaves[j];  // ★ 更小的 ID 成为候选
                }
            }
        }
    }
    dictReleaseIterator(di);

    /* Step 4: 如果我是候选，且目标孤儿主节点已经孤儿超过 5 秒，执行迁移 */
    if (target && candidate == myself &&
        (mstime()-target->orphaned_time) > CLUSTER_SLAVE_MIGRATION_DELAY &&  // ★ 5秒延迟
       !(server.cluster_module_flags & CLUSTER_MODULE_FLAG_NO_FAILOVER))
    {
        serverLog(LL_WARNING,"Migrating to orphaned master %.40s",
            target->name);
        clusterSetMaster(target);  // ★ 改变复制关系，开始复制新主节点
    }
}
```

**设计细节**：

1. **用 node ID 最小来选候选**：这是一个确定性算法，所有节点看到同样的信息，会选出同一个候选，避免多个从节点同时迁移

2. **5 秒延迟（`CLUSTER_SLAVE_MIGRATION_DELAY`）**：等待孤儿状态稳定。如果主节点刚刚故障转移，新的从节点还没来得及更新自己的主节点信息，这时候不应该立即迁移

3. **`migration-barrier`（默认 1）**：迁走后，原主节点至少还要保留 1 个从节点，不能把所有从节点都迁走

4. **`CLUSTER_NODE_MIGRATE_TO` 标志**：只有带这个标志的主节点才是迁移目标。这个标志在节点创建时设置，表示"这个节点应该有从节点"

### 我的感悟

**感悟1：这是一个"自愈"机制**

从节点迁移是集群的自愈能力之一。不需要运维介入，集群会自动把资源（从节点）从"富裕"的地方迁移到"贫困"的地方。

**感悟2：node ID 最小的选举策略很聪明**

用 node ID 最小来选候选，是一个简单但有效的分布式共识方法。所有节点看到同样的集群视图，就会选出同一个候选，不需要额外的协商。

这和 Raft 里用 term 来选 leader 是类似的思路——用一个全局可见的、确定性的值来做决策。

**感悟3：迁移后还需要重新同步**

`clusterSetMaster(target)` 只是改变了复制关系，从节点还需要和新主节点重新建立复制连接，进行全量或增量同步。这个过程可能需要一段时间，在此期间从节点的数据可能是旧的。

---

## 第十天：集群状态机——我以为只有 OK 和 FAIL，结果有很多细节

### 我最开始的误解

我以为集群状态就是两种：OK 和 FAIL。FAIL 了就不能用，OK 了就能用。

然后我去看 `clusterUpdateState()`，发现里面有很多我没想到的细节。

### clusterUpdateState() 做了什么

`clusterUpdateState()` 在 `cluster.c:4429`，每次 cron 都会调用，决定集群是 OK 还是 FAIL：

```c
// cluster.c:4429
void clusterUpdateState(void) {
    int j, new_state;
    int reachable_masters = 0;
    static mstime_t among_minority_time;
    static mstime_t first_call_time = 0;

    /* ★ 重启后有 2 秒的保护期：主节点不会立即变成可写状态
     *   防止重启后还没收到最新配置就开始服务 */
    if (first_call_time == 0) first_call_time = mstime();
    if (nodeIsMaster(myself) &&
        server.cluster->state == CLUSTER_FAIL &&
        mstime() - first_call_time < CLUSTER_WRITABLE_DELAY) return;  // ★ 2秒保护期

    new_state = CLUSTER_OK;

    /* ★ 条件1：所有槽都必须有节点负责（cluster-require-full-coverage=yes 时） */
    if (server.cluster_require_full_coverage) {
        for (j = 0; j < CLUSTER_SLOTS; j++) {
            if (server.cluster->slots[j] == NULL ||
                server.cluster->slots[j]->flags & (CLUSTER_NODE_FAIL))
            {
                new_state = CLUSTER_FAIL;
                break;
            }
        }
    }

    /* ★ 条件2：可达的主节点数必须超过半数（防止脑裂） */
    {
        int needed_quorum = (server.cluster->size / 2) + 1;
        if (reachable_masters < needed_quorum) {
            new_state = CLUSTER_FAIL;
            among_minority_time = mstime();
        }
    }

    /* ★ 从 FAIL 恢复到 OK 时，有一个"重新加入延迟"
     *   防止刚从少数分区恢复的主节点立即开始服务（可能有旧数据） */
    if (new_state == CLUSTER_OK &&
        nodeIsMaster(myself) &&
        mstime() - among_minority_time < rejoin_delay)
    {
        return;  // ★ 还在延迟期，不切换到 OK
    }

    server.cluster->state = new_state;
}
```

### 两个触发 FAIL 的条件

**条件1：槽未完全覆盖**

当 `cluster-require-full-coverage=yes`（默认值）时，只要有任何一个槽没有正常的主节点负责，集群就变成 FAIL 状态。

这意味着：一个主节点宕机，故障转移完成之前，整个集群都不可用。

**条件2：少数分区**

如果当前节点能联系到的主节点数量不超过半数，说明自己在少数分区，集群变成 FAIL。

这是防止脑裂的关键：少数分区的节点不能继续服务，否则会和多数分区产生数据不一致。

### cluster-allow-reads-when-down 的真正含义

这个配置项我之前一直没搞清楚。现在看了源码（`cluster.c:6790`）才明白：

```c
// cluster.c:6790
if (server.cluster->state != CLUSTER_OK) {
    if (!server.cluster_allow_reads_when_down) {
        /* 集群 FAIL，且不允许降级读，直接拒绝 */
        if (error_code) *error_code = CLUSTER_REDIR_DOWN_STATE;
        return NULL;
    } else if (cmd_flags & CMD_WRITE) {
        /* 集群 FAIL，允许降级读，但写命令还是拒绝 */
        if (error_code) *error_code = CLUSTER_REDIR_DOWN_RO_STATE;
        return NULL;
    } else {
        /* ★ 集群 FAIL，允许降级读，且是读命令，放行 */
    }
}
```

**`cluster-allow-reads-when-down=yes` 的效果**：
- 集群 FAIL 时，**读命令**仍然可以执行（可能读到旧数据）
- **写命令**仍然被拒绝
- 适用于"宁可读到旧数据，也不要完全不可用"的场景

**`cluster-allow-reads-when-down=no`（默认）的效果**：
- 集群 FAIL 时，所有命令都被拒绝
- 适用于"数据一致性优先"的场景

### 两个我没想到的保护机制

**保护机制1：重启后 2 秒保护期（`CLUSTER_WRITABLE_DELAY = 2000ms`）**

主节点重启后，不会立即变成可写状态，而是等 2 秒。

为什么？因为重启后，节点还没有收到其他节点的最新配置（比如某个槽已经被迁移走了）。如果立即开始服务，可能会用旧的路由表处理请求，导致数据错误。

**保护机制2：从少数分区恢复后的"重新加入延迟"**

当节点从少数分区恢复，重新能联系到多数节点时，不会立即变成 OK 状态，而是等一段时间（`rejoin_delay`，在 `CLUSTER_MIN_REJOIN_DELAY` 和 `CLUSTER_MAX_REJOIN_DELAY` 之间）。

为什么？因为在少数分区期间，多数分区可能已经发生了故障转移、槽迁移等配置变更。节点需要时间接收这些更新，才能安全地开始服务。

### 我的感悟

**感悟1：集群 FAIL 不是"坏了"，是"主动拒绝服务"**

集群变成 FAIL 状态，不是因为出了什么 bug，而是 Redis 主动选择拒绝服务，以保证数据一致性。

这是 CAP 定理的体现：Redis Cluster 在网络分区时选择了 CP（一致性 + 分区容忍），而不是 AP（可用性 + 分区容忍）。

**感悟2：`cluster-require-full-coverage=no` 是一个重要的权衡**

如果把 `cluster-require-full-coverage` 设为 `no`，那么即使有槽未覆盖，集群也不会变成 FAIL——只有访问那些未覆盖槽的请求才会报错，其他槽的请求正常服务。

这是一个"局部不可用"vs"全局不可用"的权衡。对于大集群来说，`no` 通常是更好的选择。

**感悟3：这些保护机制都是为了防止"脑裂后的数据不一致"**

重启保护期、少数分区延迟、全槽覆盖检查……这些机制看起来很复杂，但它们的目标都是同一个：**防止节点在信息不完整的情况下开始服务，导致数据不一致**。

### 集群状态转换图

```mermaid
stateDiagram-v2
    [*] --> FAIL: 启动时（等待配置加载）
    FAIL --> FAIL: 重启后 2秒保护期内
    FAIL --> OK: 所有槽覆盖 + 多数主节点可达 + 保护期结束
    OK --> FAIL: 有槽未覆盖（require-full-coverage=yes）
    OK --> FAIL: 可达主节点 < 半数（少数分区）
    FAIL --> OK: 故障转移完成 + 重新加入延迟结束

    note right of FAIL
        cluster-allow-reads-when-down=yes 时
        读命令仍然可以执行
    end note
```

---

## 最终总结：我学完 Cluster 源码的感悟

### 整体架构回顾

```mermaid
graph TD
    A[客户端请求] --> B{getNodeByQuery}
    B -->|槽在本节点| C[直接处理]
    B -->|槽在其他节点| D[MOVED 重定向]
    B -->|槽正在迁移| E[ASK 重定向]
    B -->|集群 FAIL| F{allow_reads_when_down?}
    F -->|yes + 读命令| C
    F -->|no 或写命令| G[CLUSTERDOWN 错误]

    H[clusterCron 每100ms] --> I[发送 PING/PONG]
    H --> J[检测超时节点 → PFAIL]
    H --> K[clusterHandleSlaveFailover]
    H --> L[clusterHandleManualFailover]
    H --> M[clusterHandleSlaveMigration]
    H --> N[clusterUpdateState]

    K --> O{获得多数票?}
    O -->|yes| P[clusterFailoverReplaceYourMaster]
    O -->|no| Q[等待下次重试]
```

### 我最大的几个认知转变

1. **哈希槽不是"分片"，是"路由表"**：16384 个槽，每个槽对应一个主节点，路由就是一次数组下标访问

2. **Gossip 不是"广播"，是"随机采样"**：每次 PING 只携带部分节点信息，通过随机传播最终让所有节点知道全局状态

3. **故障检测是"两阶段"的**：PFAIL（主观下线）→ FAIL（客观下线），需要多数节点确认，防止误判

4. **手动故障转移可以做到零数据丢失**：通过暂停主节点写入 + 等待从节点追上偏移量，保证切换时数据完全同步

5. **集群 FAIL 是主动选择，不是被动崩溃**：Redis 在信息不完整时主动拒绝服务，保证数据一致性

6. **configEpoch 是所有配置变更的"版本号"**：故障转移、槽迁移、从节点迁移，所有配置变更都通过递增 configEpoch 来传播

### 还想继续深挖的地方

- [ ] `clusterProcessPacket()` 里 MEET 消息的完整握手流程（节点是怎么加入集群的？）
- [ ] 复制偏移量（`repl_offset`）是怎么在集群里传播的？和单机复制有什么区别？
- [ ] `cluster-node-timeout` 的最优值怎么设置？太小会误判，太大会导致故障转移太慢
