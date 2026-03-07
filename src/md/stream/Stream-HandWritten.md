# Redis Stream 手写笔记

> 这不是教程，是我自己啃 Redis Stream 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 List 到 Stream——我为什么放弃用 List 做消息队列

### 我最开始的方案

我第一次需要在 Redis 里做消息队列，用的是 List：

```bash
# 生产者
$ redis-cli LPUSH queue "msg1"
$ redis-cli LPUSH queue "msg2"

# 消费者
$ redis-cli BRPOP queue 0   # 阻塞等待消息
```

用起来很简单，但很快就遇到了三个问题：

**问题 1：多个消费者会抢消息**

```bash
# 消费者1 和消费者2 同时 BRPOP
# msg1 只会被其中一个拿到，另一个拿不到
# 我想要的是：两个消费者都能收到 msg1（广播语义）
```

**问题 2：消费失败了怎么办？**

```bash
# 消费者 BRPOP 拿到消息后，进程崩溃了
# 消息已经从 List 里删除了，永远丢失
# 没有任何重试机制
```

**问题 3：历史消息看不了**

```bash
# 消费者1 消费了 msg1
# 消费者2 想回头看 msg1 → 看不到了，已经被删了
```

这三个问题，List 都解决不了。

我去查了一下，Redis 5.0 加了 Stream，专门解决这些问题。

### Stream 的三个核心能力

| 能力 | List | Stream |
|------|------|--------|
| 广播（多消费者都收到） | ❌ | ✅ 消费者组 |
| ACK 确认（消费失败可重试） | ❌ | ✅ PEL 机制 |
| 历史回溯（已消费的消息还能看） | ❌ | ✅ 消息永久保留 |

### 我踩的第一个坑：Stream 不是 Kafka

我最开始以为 Stream 是 Redis 版的 Kafka，结果发现差距很大：

| 维度 | Redis Stream | Kafka |
|------|-------------|-------|
| 消息持久化 | 内存（可 RDB/AOF 持久化，但重启有风险） | 磁盘（持久化是核心设计） |
| 消息量级 | 百万级（受内存限制） | 十亿级（磁盘无限扩展） |
| 消费者组 | 支持，但功能简单 | 支持，功能完整 |
| 消息回放 | 支持（按 ID 范围查询） | 支持（按 offset） |
| 分区 | 无（单 key 单线程） | 有（水平扩展） |

**结论**：Stream 适合轻量级消息队列（百万级消息、低延迟、不需要极高可靠性）。需要高可靠性的场景，还是用 Kafka。

---

## 第一天：搞懂消息 ID——为什么要用大端序存储？

### 消息 ID 的格式

Stream 的消息 ID 格式是 `ms-seq`，比如 `1700000000000-0`：

```c
// stream.h:11
typedef struct streamID {
    uint64_t ms;   // Unix 毫秒时间戳
    uint64_t seq;  // 同一毫秒内的序列号
} streamID;
```

这个设计很直观：时间戳保证大致有序，序列号处理同一毫秒内的多条消息。

### 我没想到的问题：时钟回拨

我当时想：如果服务器时钟回拨了（比如 NTP 校时），新消息的 ms 会比上一条消息的 ms 小，ID 就不单调递增了。

Redis 的解法（`t_stream.c:140`）：

```c
void streamNextID(streamID *last_id, streamID *new_id) {
    uint64_t ms = mstime();
    if (ms > last_id->ms) {
        new_id->ms = ms;      // ★ 时钟正常：用当前时间，seq 归零
        new_id->seq = 0;
    } else {
        *new_id = *last_id;   // ★ 时钟回拨或同一毫秒：沿用上一条消息的 ms
        streamIncrID(new_id); // ★ seq +1，保证单调递增
    }
}
```

**设计决策**：时钟回拨时不报错，而是沿用旧时间戳 + 递增序列号。

代价是：ID 的时间语义可能略有偏差（比如时钟回拨了 1 秒，这 1 秒内的消息 ID 的 ms 部分会比实际时间大）。但实际影响极小，而且保证了 ID 的单调性——这比时间精确性更重要。

### 为什么要大端序存储 ID？

Stream 的消息存在 Radix Tree（基数树）里，key 是消息 ID 的 128bit 编码。

Radix Tree 按**字节字典序**排列 key。要让 ID 的字典序等于时间序，必须用**大端序**（高位字节在前）。

我用一个例子来说明：

```
两个消息 ID：
  ID1: ms=1700000000000, seq=0
  ID2: ms=1700000000001, seq=0

小端序存储（低位字节在前）：
  ID1: [00 00 00 00 00 00 00 00 | 00 00 00 00 00 00 00 00]  ← ms 低字节在前
  ID2: [01 00 00 00 00 00 00 00 | 00 00 00 00 00 00 00 00]
  字典序：ID1 < ID2 ✅（碰巧正确，因为低字节也是 0 vs 1）

但如果 ms 更大：
  ID3: ms=256, seq=0  → 小端序: [00 01 00 00 00 00 00 00 | ...]
  ID4: ms=1,   seq=0  → 小端序: [01 00 00 00 00 00 00 00 | ...]
  字典序：ID3 > ID4 ❌（但时间上 ID3 > ID4，字典序应该也是 ID3 > ID4）
  等等，这里 ID3 的 ms=256 > ID4 的 ms=1，字典序 ID3 > ID4 是对的？
  
  不对！小端序 256 = [00 01 ...] 而 1 = [01 00 ...]
  字节比较：第一个字节 00 < 01，所以字典序 ID3 < ID4 ❌
  但时间上 ID3 的 ms=256 > ID4 的 ms=1，应该 ID3 > ID4
  → 字典序和时间序相反！
```

大端序就没有这个问题：

```c
// t_stream.c:362
void streamEncodeID(void *buf, streamID *id) {
    uint64_t e[2];
    e[0] = htonu64(id->ms);   // ★ ms 转大端序（host to network uint64）
    e[1] = htonu64(id->seq);  // ★ seq 转大端序
    memcpy(buf,e,sizeof(e));  // ★ 写入 16 字节缓冲区
}
```

大端序下，高位字节在前，字节字典序 = 数值大小序 = 时间序。

这样 `XRANGE`、`XREAD` 的范围查询就能直接用 Radix Tree 的字典序遍历实现，不需要额外的比较逻辑。

> **我踩的第二个坑**：我以为 `XRANGE mystream - +` 是全表扫描，性能很差。
>
> 实际上，`-` 和 `+` 分别是最小 ID 和最大 ID 的特殊符号。
> Radix Tree 的范围查询是 O(log N + M)（N=节点数，M=结果数），不是全表扫描。
> 而且因为消息按时间顺序存储，范围查询的局部性很好，CPU 缓存命中率高。

---

## 第二天：搞懂 Radix Tree——为什么不用普通哈希表？

### 我的第一个问题：为什么不用 dict？

Redis 的 Hash、Set 等数据类型都用 `dict`（哈希表）存储。为什么 Stream 要用 Radix Tree？

我推导了一下：

```
Stream 的核心操作：
  1. XADD：追加消息（按 ID 插入）
  2. XRANGE：按 ID 范围查询
  3. XREAD：从某个 ID 开始读取

dict（哈希表）的问题：
  - 哈希表不支持范围查询（O(N) 全表扫描）
  - 哈希表不保证顺序（需要额外排序）

Radix Tree 的优势：
  - 按 key 字典序存储（字典序 = 时间序）
  - 支持范围查询（O(log N + M)）
  - 前缀压缩（同一毫秒的消息 ID 前缀相同，节省内存）
```

**结论**：Stream 需要范围查询，所以用 Radix Tree 而不是哈希表。

### raxNode 的两种形态

Radix Tree 的节点有两种形态，这是我花了最长时间才搞懂的地方。

**普通 Trie 树**（每个字符一个节点）：

```
插入 "ANNIBALE" 和 "ANNIBAL"：
A → N → N → I → B → A → L → E
                          ↑
                          L（iskey=1）
```

这样每个字符都是一个节点，内存浪费严重。

**Radix Tree 的优化**：把只有单个子节点的连续节点压缩成一个节点：

```
压缩后：
[ANNIBALE]（iscompr=1, size=8）
```

这就是 `raxNode` 的 `iscompr` 标志的来源：

```c
// rax.h:98
typedef struct raxNode {
    uint32_t iskey:1;    // 该节点是否代表一个完整的 key
    uint32_t isnull:1;   // 关联的 value 是否为 NULL
    uint32_t iscompr:1;  // ★ 是否为压缩节点（单子节点链压缩）
    uint32_t size:29;    // 非压缩节点：子节点数；压缩节点：压缩字符串长度
    unsigned char data[]; // 变长数据区
} raxNode;
```

**`sizeof(raxNode) = 4 字节`**——只有一个 uint32_t header！

实际节点大小由 `raxNodeCurrentLength()` 动态计算，因为 `data[]` 是变长数组。

### data 区的内存布局

这是 raxNode 最难理解的部分。`data[]` 区的布局取决于 `iscompr`：

```
非压缩节点（iscompr=0，有 size 个子节点）：
┌────────┬──────────────────┬──────────────────┬──────────────┬──────────────┐
│ header │ chars[size]      │ padding          │ child_ptrs[] │ value_ptr?   │
│ 4字节  │ 每个子节点的边字符 │ 对齐到 sizeof(void*) │ size个指针   │ 可选         │
└────────┴──────────────────┴──────────────────┴──────────────┴──────────────┘

压缩节点（iscompr=1，只有 1 个子节点）：
┌────────┬──────────────────┬──────────────────┬──────────────┬──────────────┐
│ header │ string[size]     │ padding          │ child_ptr    │ value_ptr?   │
│ 4字节  │ 压缩的字符串      │ 对齐填充          │ 1个指针      │ 可选         │
└────────┴──────────────────┴──────────────────┴──────────────┴──────────────┘
```

**为什么需要 padding？**

子节点指针需要对齐到 `sizeof(void*)` 边界（64位系统是 8 字节）。

如果 `chars` 区域的字节数不是 8 的倍数，就需要填充字节让指针对齐。

```c
// rax.c:157 — 计算对齐填充字节数
#define raxPadding(nodesize) \
    ((sizeof(void*)-((nodesize+4) % sizeof(void*))) & (sizeof(void*)-1))
```

> **我踩的第三个坑**：我以为 `raxNode` 很大，结果发现 `sizeof(raxNode) = 4`。
>
> 我当时用 GDB 打印 `sizeof(raxNode)`，得到 4，以为是 GDB 出错了。
>
> 后来才明白：`raxNode` 只有 header（4字节），`data[]` 是 C99 的柔性数组成员，
> 不计入 `sizeof`。实际节点大小要用 `raxNodeCurrentLength(n)` 计算。

### Stream 中的 Radix Tree 结构

Stream 的消息存储在 `stream.rax` 里：

```
rax 树的 key：128bit 大端序消息 ID
rax 树的 value：listpack*（一批消息的紧凑列表）
```

为什么一个 rax key 对应多条消息（而不是一条）？

因为同一毫秒内的消息 ID 前缀相同（ms 部分相同），如果每条消息都是一个 rax key，会产生大量只有 seq 不同的 key，rax 树会很深。

把同一毫秒（或同一批次）的消息打包进一个 listpack，一个 rax key 对应一个 listpack，既节省了 rax 节点数，又利用了 listpack 的紧凑内存布局。

---

## 第三天：搞懂 listpack 双层存储——SAMEFIELDS 压缩是怎么工作的？

### listpack 的内部格式

每个 rax 节点的 value 是一个 listpack，里面存了多条消息。

listpack 的格式分两部分：

**master entry（字段名模板）**：

```
count | deleted | num-fields | field1 | field2 | ... | 0
```

- `count`：该 listpack 中有效消息数
- `deleted`：已删除消息数（XDEL 后标记删除，不立即释放空间）
- `num-fields`：字段数
- `field1, field2, ...`：字段名列表（模板）
- `0`：master entry 结束标记

**消息 entry**：

```
flags | ms-diff | seq-diff | [num-fields | field1 | value1 | ...] | lp-count
```

- `flags`：`STREAM_ITEM_FLAG_DELETED`（已删除）或 `STREAM_ITEM_FLAG_SAMEFIELDS`（字段与 master entry 相同）
- `ms-diff`：该消息 ms 与 master entry ms 的差值（不是完整 ms！）
- `seq-diff`：该消息 seq 与 master entry seq 的差值
- `num-fields | field1 | ...`：仅当 `SAMEFIELDS=0` 时存在（字段与 master entry 不同时才存字段名）
- `lp-count`：该 entry 占用的 listpack 元素数（用于反向遍历）

### SAMEFIELDS 压缩——我没想到的设计

我最开始以为每条消息都要存完整的字段名，比如：

```
消息1: {name: "Alice", age: "30", city: "Beijing"}
消息2: {name: "Bob",   age: "25", city: "Shanghai"}
消息3: {name: "Charlie", age: "35", city: "Guangzhou"}
```

每条消息都要存 `name`、`age`、`city` 这三个字段名——重复存储，浪费空间。

SAMEFIELDS 的优化：如果一批消息的字段名相同，只在 master entry 里存一次字段名，消息 entry 里只存值：

```
master entry: count=3 | deleted=0 | num-fields=3 | name | age | city | 0

消息1 entry: flags=SAMEFIELDS | ms-diff=0 | seq-diff=0 | Alice | 30 | Beijing | lp-count=6
消息2 entry: flags=SAMEFIELDS | ms-diff=0 | seq-diff=1 | Bob   | 25 | Shanghai | lp-count=6
消息3 entry: flags=SAMEFIELDS | ms-diff=0 | seq-diff=2 | Charlie | 35 | Guangzhou | lp-count=6
```

字段名 `name`、`age`、`city` 只存了一次！

**源码实现**（`t_stream.c:617`）：

```c
lp = lpAppendInteger(lp,flags);
lp = lpAppendInteger(lp,id.ms - master_id.ms);   // ★ 差值编码：只存 ms 差值
lp = lpAppendInteger(lp,id.seq - master_id.seq); // ★ 差值编码：只存 seq 差值
if (!(flags & STREAM_ITEM_FLAG_SAMEFIELDS))
    lp = lpAppendInteger(lp,numfields);           // 字段数（SAMEFIELDS 时省略）
for (int64_t i = 0; i < numfields; i++) {
    sds field = argv[i*2]->ptr, value = argv[i*2+1]->ptr;
    if (!(flags & STREAM_ITEM_FLAG_SAMEFIELDS))
        lp = lpAppend(lp,(unsigned char*)field,sdslen(field)); // 字段名（SAMEFIELDS 时省略）
    lp = lpAppend(lp,(unsigned char*)value,sdslen(value));     // ★ 值（始终写入）
}
```

**三级压缩**：

1. **rax 节点压缩**：前缀相同的 ID 共享 rax 节点（Radix Tree 的基本特性）
2. **差值编码**：消息 entry 只存 ms/seq 与 master entry 的差值（差值通常很小，listpack 整数编码用更少字节）
3. **SAMEFIELDS**：字段名相同时省略字段名，只存值

### 新建 listpack 节点的触发条件

什么时候会新建一个 listpack 节点（即新的 rax key）？

```c
// t_stream.c:530（streamAppendItem 内部）
if (lp_bytes + totelelen >= node_max_bytes) {
    new_node = 1;  // ★ 字节数超限（默认 4096 字节）
} else if (server.stream_node_max_entries) {
    int64_t count = ...;
    if (count >= server.stream_node_max_entries) new_node = 1; // ★ 条目数超限（默认 100 条）
}
```

两个触发条件：
- 字节数超过 `stream-node-max-bytes`（默认 4096）
- 条目数超过 `stream-node-max-entries`（默认 100）

满足任一条件就新建 listpack 节点。

> **我踩的第四个坑**：我以为 `XINFO STREAM mystream` 里的 `radix-tree-keys` 就是消息数。
>
> 实际上，`radix-tree-keys` 是 rax 树中的 key 数量，也就是 listpack 批次数。
> 每个 listpack 可以包含多条消息（最多 100 条）。
>
> 真正的消息数是 `length` 字段。
>
> 验证：
> ```bash
> $ redis-cli XADD mystream '*' name Alice  # 添加 3 条消息
> $ redis-cli XADD mystream '*' name Bob
> $ redis-cli XADD mystream '*' name Charlie
> $ redis-cli XINFO STREAM mystream
> → length: 3              ← 3 条消息
> → radix-tree-keys: 1     ← 1 个 listpack 节点（3 条消息在同一个 listpack 里）
> → radix-tree-nodes: 2    ← 2 个 rax 节点（根节点 + 1 个叶子节点）
> ```

---

## 第四天：搞懂消费者组——PEL 的双指针共享是怎么工作的？

### 消费者组的数据结构

```
stream
  └── cgroups (rax)
        └── "grp1" → streamCG
              ├── last_id: 最后投递的消息 ID
              ├── pel (rax): 全局 PEL（所有消费者的待确认消息）
              │     └── msg_id → streamNACK*
              └── consumers (rax): 消费者字典
                    └── "c1" → streamConsumer
                          ├── name: "c1"
                          ├── seen_time: 最后活跃时间
                          └── pel (rax): 消费者私有 PEL
                                └── msg_id → streamNACK*（同一个指针！）
```

**关键设计**：消费者组的 `pel` 和消费者的 `pel` 存储的是**同一个 `streamNACK*` 指针**。

我当时看到这里，第一反应是：为什么要共享指针？直接存两份不行吗？

### 为什么要共享 streamNACK 指针？

我推导了一下 XACK 的操作：

```
XACK mystream grp <msg_id>

需要做的事：
  1. 从 group.pel 中删除 msg_id 对应的 NACK
  2. 从 consumer.pel 中删除 msg_id 对应的 NACK
  3. 释放 NACK 内存

问题：步骤 2 需要知道"这条消息是哪个消费者持有的"
```

如果不共享指针，步骤 2 就需要遍历所有消费者，找到持有这条消息的消费者——O(消费者数)。

共享指针的设计：`streamNACK` 里有一个 `consumer` 字段，直接指向持有该消息的消费者：

```c
// stream.h:91
typedef struct streamNACK {
    mstime_t delivery_time;   // 最后一次投递时间
    uint64_t delivery_count;  // 投递次数（检测"毒药消息"）
    streamConsumer *consumer; // ★ 当前持有该消息的消费者（直接指针！）
} streamNACK;
```

XACK 的实现（`t_stream.c:2818`）：

```c
streamNACK *nack = raxFind(group->pel,buf,sizeof(buf));
if (nack != raxNotFound) {
    raxRemove(group->pel,buf,sizeof(buf),NULL);          // ★ 从组 PEL 删除
    raxRemove(nack->consumer->pel,buf,sizeof(buf),NULL); // ★ 通过 consumer 指针直接找到消费者 PEL
    streamFreeNACK(nack);                                // ★ 释放 NACK 内存（只释放一次！）
    acknowledged++;
}
```

**O(1) 完成双 PEL 删除**——不需要遍历消费者。

### XCLAIM 转移消息

`XCLAIM` 可以把一条消息从消费者 A 转移给消费者 B（比如 A 挂了，B 来接手）：

```bash
$ redis-cli XCLAIM mystream grp c2 0 <msg_id>
# 把 msg_id 从 c1 转移给 c2，最小空闲时间 0ms
```

转移时需要：
1. 从 c1 的 `pel` 中删除 msg_id
2. 把 msg_id 加入 c2 的 `pel`
3. 更新 `nack->consumer` 指向 c2
4. `nack->delivery_count++`（记录重新投递次数）

`delivery_count` 的作用：如果一条消息被投递了很多次都没有被确认，说明这条消息可能是"毒药消息"（消费者处理时总是崩溃）。可以通过 `XPENDING` 查看 `delivery_count`，手动处理这类消息。

### 消费者组的 `>` 符号

我最开始不理解 `XREADGROUP` 里的 `>` 是什么意思：

```bash
$ redis-cli XREADGROUP GROUP grp c1 COUNT 1 STREAMS mystream >
```

`>` 是一个特殊 ID，表示"读取从未投递给任何消费者的新消息"。

如果指定具体 ID（比如 `0`），则读取该消费者 PEL 中已投递但未确认的历史消息（重新投递）：

```bash
# 消费者重启后，重新处理未确认的消息
$ redis-cli XREADGROUP GROUP grp c1 COUNT 10 STREAMS mystream 0
```

> **我踩的第五个坑**：我以为 `XREADGROUP ... >` 和 `XREAD` 一样，只是读取消息。
>
> 实际上，`XREADGROUP ... >` 会把消息写入 PEL（标记为"已投递但未确认"）。
> 如果消费者不调用 `XACK`，这条消息会一直留在 PEL 里，下次用 `0` 可以重新读到。
>
> 这就是 Stream 的"至少一次投递"语义：消息不会因为消费者崩溃而丢失。

---

## 第五天：验证——用 redis-cli 把所有概念跑一遍

### 验证 Stream 基本操作

```bash
# 启动 Redis
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# === 验证 XADD 和消息 ID ===
$ ./src/redis-cli XADD mystream '*' name Alice age 30
→ "1700000000000-0"  ← 自动生成的消息 ID（ms-seq 格式）

$ ./src/redis-cli XADD mystream '*' name Bob age 25
→ "1700000000000-1"  ← 同一毫秒内，seq 自增

$ ./src/redis-cli XADD mystream '*' name Charlie age 35
→ "1700000000001-0"  ← 下一毫秒，seq 归零

# === 验证 XLEN 和 XINFO ===
$ ./src/redis-cli XLEN mystream
→ (integer) 3  ← 3 条消息

$ ./src/redis-cli XINFO STREAM mystream
→ length: 3
→ radix-tree-keys: 1    ← 1 个 listpack 节点（3 条消息在同一批次）
→ radix-tree-nodes: 2   ← 根节点 + 1 个叶子节点
✅ 验证：3 条消息在同一个 listpack 里（未超过 100 条限制）

# === 验证 XRANGE 范围查询 ===
$ ./src/redis-cli XRANGE mystream - +
→ 1) 1) "1700000000000-0"
     2) 1) "name"
        2) "Alice"
        3) "age"
        4) "30"
  2) 1) "1700000000000-1"
     ...
  3) 1) "1700000000001-0"
     ...
✅ 验证：消息按时间顺序返回

# === 验证手动指定 ID ===
$ ./src/redis-cli XADD mystream 9999-0 name Dave age 40
→ "9999-0"  ← 手动指定 ID

$ ./src/redis-cli XADD mystream 9998-0 name Eve age 28
→ -ERR The ID specified in XADD is equal or smaller than the target stream top item
✅ 验证：ID 必须单调递增，否则报错
```

### 验证消费者组

```bash
# === 创建消费者组 ===
$ ./src/redis-cli XGROUP CREATE mystream grp '$' MKSTREAM
→ OK  ← $ 表示从当前最新消息之后开始消费

# 添加新消息（消费者组创建后才能消费到）
$ ./src/redis-cli XADD mystream '*' name Frank age 45
→ "1700000000002-0"

# === 消费者1 读取消息 ===
$ ./src/redis-cli XREADGROUP GROUP grp c1 COUNT 1 STREAMS mystream '>'
→ 1) 1) "mystream"
     2) 1) 1) "1700000000002-0"
           2) 1) "name"
              2) "Frank"
              3) "age"
              4) "45"
✅ 验证：消费者1 读到了消息

# === 验证 PEL（待确认消息）===
$ ./src/redis-cli XPENDING mystream grp - + 10
→ 1) 1) "1700000000002-0"
     2) "c1"
     3) (integer) 12345  ← idle 时间（毫秒）
     4) (integer) 1      ← delivery_count=1（投递了1次）
✅ 验证：消息在 PEL 中，等待 XACK

# === 消费者2 尝试读取同一条消息 ===
$ ./src/redis-cli XREADGROUP GROUP grp c2 COUNT 1 STREAMS mystream '>'
→ (empty array)  ← 消息已被 c1 读取，c2 读不到
✅ 验证：同一消费者组内，消息不会被重复投递

# === XACK 确认消息 ===
$ ./src/redis-cli XACK mystream grp 1700000000002-0
→ (integer) 1  ← 成功确认 1 条消息

$ ./src/redis-cli XPENDING mystream grp - + 10
→ (empty array)  ← PEL 已清空
✅ 验证：XACK 后消息从 PEL 中删除

# === 验证消费者重启后重新处理未确认消息 ===
$ ./src/redis-cli XADD mystream '*' name Grace age 32
$ ./src/redis-cli XREADGROUP GROUP grp c1 COUNT 1 STREAMS mystream '>'
# 假设 c1 崩溃了，没有 XACK

# c1 重启后，用 0 读取未确认的历史消息
$ ./src/redis-cli XREADGROUP GROUP grp c1 COUNT 10 STREAMS mystream 0
→ 返回未确认的消息（Grace 那条）
✅ 验证：消费者重启后可以重新处理未确认消息（至少一次投递语义）

# === 验证 XCLAIM 转移消息 ===
$ ./src/redis-cli XCLAIM mystream grp c2 0 <grace_msg_id>
→ 返回消息详情
$ ./src/redis-cli XPENDING mystream grp - + 10
→ 消费者变为 c2，delivery_count=2
✅ 验证：XCLAIM 成功转移消息，delivery_count 递增

# === 验证 XDEL 惰性删除 ===
$ ./src/redis-cli XDEL mystream 1700000000000-0
→ (integer) 1

$ ./src/redis-cli XLEN mystream
→ (integer) N-1  ← length 减少

$ ./src/redis-cli XINFO STREAM mystream
→ radix-tree-keys: 1  ← rax 节点数不变（listpack 还在，只是标记删除）
✅ 验证：XDEL 是惰性删除，不立即释放 listpack 空间

# === 验证 MAXLEN 自动裁剪 ===
$ ./src/redis-cli XADD mystream MAXLEN 3 '*' name Henry age 28
→ 自动删除最旧的消息，保持 Stream 长度 ≤ 3
✅ 验证：MAXLEN 参数控制 Stream 最大长度
```

---

## 总结：三个最容易混淆的点

1. **`radix-tree-keys` ≠ 消息数**
   - `radix-tree-keys` 是 listpack 批次数（每批最多 100 条消息）
   - 真正的消息数是 `XLEN` 返回的 `length`
   - 3 条消息可能只有 1 个 `radix-tree-key`

2. **消费者组的 PEL 和消费者的 PEL 共享同一个 `streamNACK*` 指针**
   - 不是两份拷贝，是同一个对象的两个引用
   - `XACK` 时通过 `nack->consumer` 直接找到消费者 PEL，O(1) 完成双 PEL 删除
   - `XCLAIM` 转移消息时只需更新 `nack->consumer` 指针

3. **`XREADGROUP ... >` 会写入 PEL，`XREADGROUP ... 0` 只读 PEL**
   - `>` = 读取新消息，同时写入 PEL（标记为"已投递未确认"）
   - `0` = 重新读取 PEL 中已投递但未确认的历史消息（消费者重启后用）
   - 不调用 `XACK`，消息会一直留在 PEL 里

### 想深入看源码？

- Stream 完整分析（raxNode 内存布局 + SAMEFIELDS 压缩 + PEL 双指针 + 消费者组机制）→ [`Stream-Complete.md`](./Stream-Complete.md)
- Radix Tree 节点分裂算法（ALGO1/ALGO2）→ `Stream-Complete.md` 第 3.4 节
- listpack 紧凑列表 → `listpack/Listpack-HandWritten.md`
- Pub/Sub（另一种消息机制，无持久化）→ `pubsub/PubSub-HandWritten.md`
