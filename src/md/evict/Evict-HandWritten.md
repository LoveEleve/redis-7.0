# Redis 内存淘汰手写笔记

> 这不是教程，是我自己啃 Redis 内存淘汰源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——`maxmemory` 满了之后，Redis 到底删哪个 key？

### 我最开始的问题

我第一次配置 Redis 的时候，设了一个 `maxmemory 100mb`，然后就没管了。

直到有一天，业务报了一个奇怪的错误：

```
OOM command not allowed when used memory > 'maxmemory'
```

我才意识到：**内存满了，Redis 拒绝写入了**。

我当时的第一反应是：Redis 应该自动删一些旧的 key 腾出空间啊，为什么直接报错？

然后我去查了一下，发现 Redis 有 8 种淘汰策略，默认是 `noeviction`（不淘汰，直接报错）。

> **我踩的第一个坑**：以为 Redis 会自动淘汰，结果默认策略是"不淘汰，报错"。

### 8 种淘汰策略

我把 8 种策略整理了一下，发现它们可以按两个维度分类：

**维度一：淘汰范围**
- `allkeys-*`：从所有 key 中选
- `volatile-*`：只从有过期时间的 key 中选

**维度二：选择算法**
- `lru`：最近最少使用（Least Recently Used）
- `lfu`：最不常用（Least Frequently Used）
- `random`：随机
- `ttl`：TTL 最小的（最快过期的）
- `noeviction`：不淘汰，报错

```
8 种策略：
  noeviction          → 不淘汰，直接报错（默认）
  allkeys-lru         → 所有 key 中，淘汰最近最少使用的
  allkeys-lfu         → 所有 key 中，淘汰最不常用的
  allkeys-random      → 所有 key 中，随机淘汰
  volatile-lru        → 有过期时间的 key 中，淘汰最近最少使用的
  volatile-lfu        → 有过期时间的 key 中，淘汰最不常用的
  volatile-random     → 有过期时间的 key 中，随机淘汰
  volatile-ttl        → 有过期时间的 key 中，淘汰 TTL 最小的
```

### 我推导出来的问题

看完这 8 种策略，我立刻有了一个问题：

> **LRU 是怎么实现的？**

我以为 LRU 的标准实现是：维护一个双向链表，每次访问把 key 移到链表头，淘汰时删链表尾。

结果我去看源码，发现 Redis 完全没有用这个方案。

**为什么不用标准 LRU？**

```
标准 LRU 的问题：
  → 需要维护一个双向链表（每个 key 都要有 prev/next 指针）
  → 每次访问都要移动链表节点（O(1) 但常数大）
  → 链表本身占内存：每个节点 2 个指针 = 16 字节
  → Redis 有几百万个 key，光链表指针就要几十 MB
  → 不可接受
```

**Redis 的选择：近似 LRU（Approximate LRU）**

```
不维护链表，只在每个 value 对象里存一个 24 位的时间戳
→ 每次访问更新这个时间戳（O(1)，只写一个整数）
→ 淘汰时随机采样 5 个 key，选时间戳最老的那个
→ 不是精确 LRU，但足够好（误差在可接受范围内）
→ 内存开销：每个 key 只多 3 字节（24 位 = 3 字节）
```

---

## 第一天：搞懂 LRU 时间戳——`robj.lru` 是怎么工作的？

### 我以为 lru 字段存的是毫秒时间戳

我最开始以为，`robj.lru` 存的就是 `mstime()`（当前毫秒时间戳）。

结果我去看源码，发现完全不是这么回事。

### `robj.lru` 的真实格式

```c
// server.h:993
#define LRU_BITS 24
#define LRU_CLOCK_MAX ((1<<LRU_BITS)-1)  /* = 16777215 */
#define LRU_CLOCK_RESOLUTION 1000        /* 精度：1000ms = 1秒 */

// server.h:1003
// robj 结构体中的 lru 字段：
unsigned lru:LRU_BITS;  /* LRU 时间（相对于全局 lru_clock）
                         * 或 LFU 数据（高 16 位 = 上次衰减时间，低 8 位 = 频率计数） */
```

**关键设计：不存毫秒时间戳，存"秒级时钟值"**

```
LRU 时钟 = mstime() / 1000（秒级精度）
         & LRU_CLOCK_MAX（取低 24 位，防止溢出）

24 位能表示的最大值 = 16777215 秒 ≈ 194 天
→ 每 194 天时钟归零（wrap around）
→ estimateObjectIdleTime() 处理了 wrap around 的情况
```

**为什么用秒级精度而不是毫秒？**

```
毫秒时间戳需要 41 位（2^41 ms ≈ 69 年）
24 位只能存 16777215 ms ≈ 4.6 小时（太短了！）

秒级时间戳：
24 位能存 16777215 秒 ≈ 194 天（足够了）
而且 LRU 淘汰不需要毫秒精度，秒级完全够用
```

### 源码：`getLRUClock()` 和 `LRU_CLOCK()`（`evict.c:68`）

```c
// evict.c:68
// 解决什么问题：获取当前 LRU 时钟值（秒级精度，24 位）
unsigned int getLRUClock(void) {
    return (mstime()/LRU_CLOCK_RESOLUTION) & LRU_CLOCK_MAX;
    // ★ mstime() / 1000 = 秒级时间戳
    // ★ & LRU_CLOCK_MAX = 取低 24 位（防止溢出，实现 wrap around）
}

// evict.c:76
// 解决什么问题：获取 LRU 时钟，优先用缓存值（server.lruclock）避免系统调用
unsigned int LRU_CLOCK(void) {
    unsigned int lruclock;
    if (1000/server.hz <= LRU_CLOCK_RESOLUTION) {
        /* ★ 快速路径：serverCron 更新频率（1000/hz ms）≤ LRU 精度（1000ms）
         *   说明 server.lruclock 足够新，直接用缓存值，避免系统调用 */
        atomicGet(server.lruclock,lruclock);
    } else {
        /* ★ 慢速路径：serverCron 更新太慢，需要实时调用 getLRUClock() */
        lruclock = getLRUClock();
    }
    return lruclock;
}
```

### 源码：`estimateObjectIdleTime()`（`evict.c:86`）

```c
// evict.c:86
// 解决什么问题：计算一个 key 的"空闲时间"（多久没被访问），单位毫秒
unsigned long long estimateObjectIdleTime(robj *o) {
    unsigned long long lruclock = LRU_CLOCK();
    if (lruclock >= o->lru) {
        /* ★ 正常情况：当前时钟 >= 对象时钟，直接相减 */
        return (lruclock - o->lru) * LRU_CLOCK_RESOLUTION;
    } else {
        /* ★ Wrap around 情况：时钟归零了（每 194 天一次）
         *   正确计算：(LRU_CLOCK_MAX - o->lru + lruclock) * 精度 */
        return (lruclock + (LRU_CLOCK_MAX - o->lru)) *
                    LRU_CLOCK_RESOLUTION;
    }
}
```

### 我踩的坑：LFU 模式下 `lru` 字段的含义完全不同

我以为 `robj.lru` 在 LRU 和 LFU 模式下存的是同一种东西。

结果我发现：**LFU 模式下，`lru` 字段被拆成两部分**：

```
LRU 模式（24 位全用）：
  [23:0] = LRU 时钟值（秒级时间戳，24 位）

LFU 模式（24 位拆分）：
  [23:8] = LDT（Last Decrement Time，上次衰减时间，16 位，分钟精度）
  [7:0]  = LOG_C（对数频率计数器，8 位，0~255）

例如：
  lru = 0x1A2B05
  → LDT = 0x1A2B（高 16 位）= 6699 分钟
  → LOG_C = 0x05（低 8 位）= 5（频率计数）
```

**为什么要复用同一个字段？**

```
如果 LFU 单独加字段：
  → robj 结构体变大（每个 key 多 3 字节）
  → 几百万个 key = 几 MB 额外内存
  → 不划算

复用 lru 字段：
  → robj 大小不变
  → LRU 和 LFU 模式互斥（不会同时用）
  → 零额外内存开销
```

---

## 第二天：搞懂 LFU——对数计数器是怎么工作的？

### 我以为 LFU 就是计数访问次数

我最开始以为，LFU 就是：每次访问 key，计数器 +1；淘汰时删计数器最小的。

结果我发现这个方案有两个致命问题：

**问题一：计数器只增不减，历史热点永远不会被淘汰**

```
key A：1 小时前被访问了 1000 次，现在完全没人用
key B：刚刚被访问了 10 次，现在很热

如果计数器只增不减：
  key A 的计数 = 1000（远大于 key B 的 10）
  → 淘汰时选 key B（计数小）
  → 但 key B 才是热点！
  → 完全错误
```

**问题二：8 位计数器最多只能存 255，很快就溢出**

```
如果每次访问 +1：
  255 次访问后计数器饱和
  → 所有热点 key 计数都是 255
  → 无法区分"访问了 256 次"和"访问了 10000 次"
```

**Redis 的解法：对数计数 + 时间衰减**

```
对数计数（解决溢出问题）：
  不是每次访问都 +1
  而是以概率 p = 1/(counter * lfu_log_factor + 1) 递增
  → counter 越大，递增概率越小
  → 实际上是对数增长：counter ≈ log(访问次数)
  → 255 可以表示非常大的访问频率

时间衰减（解决历史热点问题）：
  每隔 lfu_decay_time 分钟，counter 减 1
  → 长时间不访问的 key，counter 会慢慢降低
  → 历史热点最终会被淘汰
```

### 源码：`LFULogIncr()`（`evict.c:252`）

```c
// evict.c:252
// 解决什么问题：对数递增 LFU 计数器（访问时调用）
// 越大的计数器，递增概率越小，实现对数增长
uint8_t LFULogIncr(uint8_t counter) {
    if (counter == 255) return 255;  // ★ 已饱和，不再递增

    double r = (double)rand()/RAND_MAX;  // ★ 随机数 [0, 1)
    double baseval = counter - LFU_INIT_VAL;  // ★ LFU_INIT_VAL = 5（新 key 初始值）
    if (baseval < 0) baseval = 0;
    double p = 1.0/(baseval*server.lfu_log_factor+1);
    // ★ 递增概率 p = 1 / (baseval * lfu_log_factor + 1)
    // ★ counter 越大，p 越小，递增越难
    // ★ lfu_log_factor 默认 10：factor 越大，增长越慢（需要更多访问才能到 255）
    if (r < p) counter++;  // ★ 以概率 p 递增
    return counter;
}
```

**对数增长的直觉**：

```
lfu_log_factor = 10 时，counter 达到各值需要的访问次数（近似）：
  counter = 10  → 约 100 次访问
  counter = 20  → 约 1000 次访问
  counter = 50  → 约 10 万次访问
  counter = 100 → 约 1000 万次访问
  counter = 255 → 约 10^17 次访问（几乎不可能饱和）
```

### 源码：`LFUDecrAndReturn()`（`evict.c:278`）

```c
// evict.c:278
// 解决什么问题：读取 LFU 计数器，同时根据时间衰减降低计数
// 注意：只在"扫描候选 key"时调用，不修改 robj.lru（只返回衰减后的值）
unsigned long LFUDecrAndReturn(robj *o) {
    unsigned long ldt = o->lru >> 8;      // ★ 高 16 位 = LDT（上次衰减时间，分钟）
    unsigned long counter = o->lru & 255; // ★ 低 8 位 = LOG_C（频率计数）

    /* ★ 计算衰减量：经过了多少个 lfu_decay_time 周期
     *   lfu_decay_time 默认 1（分钟），即每分钟衰减 1 */
    unsigned long num_periods = server.lfu_decay_time ?
        LFUTimeElapsed(ldt) / server.lfu_decay_time : 0;

    if (num_periods)
        /* ★ 衰减：减去经过的周期数，最小为 0 */
        counter = (num_periods > counter) ? 0 : counter - num_periods;

    return counter;
    // ★ 注意：只返回衰减后的值，不修改 o->lru
    // ★ 真正的 lru 更新在 lookupKey() 中（访问时才更新）
}
```

### 我没想到的：新 key 的初始计数不是 0

我以为新 key 的 LFU 计数器从 0 开始。

结果我发现初始值是 `LFU_INIT_VAL = 5`。

**为什么不从 0 开始？**

```
如果从 0 开始：
  新 key 刚创建，计数 = 0
  → 立刻成为"最不常用"的 key
  → 可能在第一次访问之前就被淘汰了！
  → 新 key 根本没机会被使用

从 LFU_INIT_VAL = 5 开始：
  新 key 有一定的"保护期"
  → 在被访问几次之前不会被淘汰
  → 给新 key 一个公平的机会
```

---

## 第三天：搞懂候选池——`EvictionPoolLRU` 是怎么工作的？

### 我以为每次淘汰就随机采样 5 个 key，选最老的

我最开始以为，每次需要淘汰时：
1. 随机采样 5 个 key
2. 选 idle time 最大的那个
3. 删掉

结果我发现这个方案有个问题：

```
每次只看 5 个 key，样本太少
→ 可能错过真正"最老"的 key
→ 淘汰精度低

如果增大采样数量（比如 100 个）：
→ 每次淘汰都要采样 100 个 key
→ 开销大
```

**Redis 的解法：候选池（Eviction Pool）**

```
维护一个全局候选池（EvictionPoolLRU），大小 16
→ 每次淘汰时，采样 5 个 key，把"足够老"的加入候选池
→ 候选池按 idle time 升序排列（右端 = 最老 = 最优候选）
→ 从候选池右端选 key 淘汰
→ 候选池跨多次 performEvictions() 调用保留（不清空）

效果：
→ 每次只采样 5 个，但候选池积累了历史上最老的 16 个
→ 淘汰精度远高于每次只看 5 个
→ 随着时间推移，候选池越来越"精准"
```

### 数据结构：`evictionPoolEntry`（`evict.c:55`）

```c
// evict.c:55
// 解决什么问题：候选池中的一个槽位，存储一个候选淘汰 key 的信息
#define EVPOOL_SIZE 16              // ★ 候选池大小：16 个槽位
#define EVPOOL_CACHED_SDS_SIZE 255  // ★ 预分配的 key 缓冲区大小

struct evictionPoolEntry {
    unsigned long long idle;  // ★ 空闲时间（LRU）或反向频率（LFU）
                              //   值越大 = 越适合淘汰
    sds key;                  // ★ key 名称（指向 cached 或独立分配的 SDS）
    sds cached;               // ★ 预分配的 255 字节 SDS 缓冲区
                              //   key 名 ≤ 255 字节时直接用 cached，避免 malloc
    int dbid;                 // ★ key 所在的 DB 编号
};

static struct evictionPoolEntry *EvictionPoolLRU;  // ★ 全局候选池（进程生命周期）
```

**候选池的排列方式**：

```
pool[0]  → idle 最小（最不适合淘汰）
pool[1]  → idle 次小
...
pool[15] → idle 最大（最适合淘汰）← 每次从这里选

插入时保持升序：
  新 key 的 idle > pool[k].idle → 插入到 k 右边
  新 key 的 idle < pool[0].idle 且池满 → 丢弃（不够老）
```

### 源码：`evictionPoolPopulate()`（`evict.c:143`）

```c
// evict.c:143
// 解决什么问题：采样 maxmemory_samples 个 key，把"足够老"的插入候选池
void evictionPoolPopulate(int dbid, dict *sampledict, dict *keydict,
                          struct evictionPoolEntry *pool) {
    int j, k, count;
    dictEntry *samples[server.maxmemory_samples];  // ★ 默认采样 5 个

    /* ★ 随机采样 maxmemory_samples 个 key */
    count = dictGetSomeKeys(sampledict, samples, server.maxmemory_samples);

    for (j = 0; j < count; j++) {
        unsigned long long idle;
        /* ★ 计算 idle 值（根据策略不同，含义不同）：
         *   LRU：idle = estimateObjectIdleTime(o)（空闲毫秒数）
         *   LFU：idle = 255 - LFUDecrAndReturn(o)（反向频率，越大越不常用）
         *   TTL：idle = ULLONG_MAX - 过期时间戳（TTL 越小，idle 越大）*/
        if (server.maxmemory_policy & MAXMEMORY_FLAG_LRU) {
            idle = estimateObjectIdleTime(o);
        } else if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
            idle = 255-LFUDecrAndReturn(o);  // ★ 反转：频率低 → idle 大 → 优先淘汰
        } else if (server.maxmemory_policy == MAXMEMORY_VOLATILE_TTL) {
            idle = ULLONG_MAX - (long)dictGetVal(de);  // ★ TTL 越小 → idle 越大
        }

        /* ★ 二分查找插入位置：找到第一个 idle >= 新 key 的位置 k */
        k = 0;
        while (k < EVPOOL_SIZE && pool[k].key && pool[k].idle < idle) k++;

        /* ★ 三种情况：
         *   1. k==0 且池满：新 key 比所有候选都"年轻"，丢弃
         *   2. pool[k].key==NULL：空槽，直接插入
         *   3. 中间插入：右移或左移腾出位置 */
        if (k == 0 && pool[EVPOOL_SIZE-1].key != NULL) {
            continue;  // ★ 情况1：丢弃
        } else if (k < EVPOOL_SIZE && pool[k].key == NULL) {
            /* ★ 情况2：空槽，直接插入（无需移动） */
        } else {
            /* ★ 情况3：中间插入 */
            if (pool[EVPOOL_SIZE-1].key == NULL) {
                /* ★ 右边有空位：右移腾出 k 位置 */
                sds cached = pool[EVPOOL_SIZE-1].cached;
                memmove(pool+k+1, pool+k, sizeof(pool[0])*(EVPOOL_SIZE-k-1));
                pool[k].cached = cached;
            } else {
                /* ★ 右边没空位：左移，丢弃 pool[0]（最年轻的候选） */
                k--;
                sds cached = pool[0].cached;
                if (pool[0].key != pool[0].cached) sdsfree(pool[0].key);
                memmove(pool, pool+1, sizeof(pool[0])*k);
                pool[k].cached = cached;
            }
        }

        /* ★ 写入候选池：优先复用 cached 缓冲区，避免 malloc */
        int klen = sdslen(key);
        if (klen > EVPOOL_CACHED_SDS_SIZE) {
            pool[k].key = sdsdup(key);  // ★ key 太长，单独分配
        } else {
            memcpy(pool[k].cached, key, klen+1);
            sdssetlen(pool[k].cached, klen);
            pool[k].key = pool[k].cached;  // ★ 复用 cached，零 malloc
        }
        pool[k].idle = idle;
        pool[k].dbid = dbid;
    }
}
```

---

## 第四天：把所有东西串起来——一次完整的淘汰流程

### 我想搞清楚的问题

我想知道：从客户端执行 `SET key value` 触发内存超限，到某个 key 被删除，Redis 内部到底发生了什么？

### 完整时间线

```
客户端执行 SET key value：
  → processCommand()
  → performEvictions()（在命令执行前检查内存）
  ↓
performEvictions() 内部：
  Step 1：isSafeToPerformEvictions()
    → 检查：是否在执行长命令？是否在加载数据？是否是从节点？
    → 不安全 → 直接返回 EVICT_OK（跳过淘汰）
  ↓
  Step 2：getMaxmemoryState()
    → 计算实际内存使用量（排除 AOF 缓冲区和复制缓冲区）
    → 内存 ≤ maxmemory → 返回 EVICT_OK（不需要淘汰）
    → 内存 > maxmemory → 计算需要释放的量 mem_tofree
  ↓
  Step 3：进入淘汰循环（while mem_freed < mem_tofree）
    ↓
    [LRU/LFU/TTL 策略]：
      → 遍历所有 DB，调用 evictionPoolPopulate() 填充候选池
      → 从候选池右端（idle 最大）向左找第一个存在的 key
      → bestkey = 找到的 key
    ↓
    [random 策略]：
      → 轮询 DB，dictGetRandomKey() 随机选一个
      → bestkey = 随机 key
  ↓
  Step 4：删除 bestkey
    → lazyfree_lazy_eviction=yes → dbAsyncDelete()（后台线程删）
    → lazyfree_lazy_eviction=no  → dbSyncDelete()（主线程同步删）
    → 传播 DEL 给从节点和 AOF
    → 触发 keyspace 通知（evicted 事件）
    → mem_freed += 释放的内存量
  ↓
  Step 5：每删 16 个 key 检查一次
    → 超时（evictionTimeLimitUs）→ startEvictionTimeProc()（异步继续）→ break
    → lazyfree 模式下检查内存是否已达标 → 提前退出
  ↓
  Step 6：循环结束
    → mem_freed >= mem_tofree → EVICT_OK
    → 超时退出 → EVICT_RUNNING（异步定时器继续）
    → 没有可淘汰的 key → EVICT_FAIL
  ↓
回到 processCommand()：
  → EVICT_OK → 继续执行 SET 命令
  → EVICT_RUNNING → 继续执行（异步淘汰中）
  → EVICT_FAIL → 拒绝命令，返回 OOM 错误
```

### 我没想到的：AOF 缓冲区不计入内存使用

我以为 `getMaxmemoryState()` 就是直接读 `zmalloc_used_memory()`。

结果我发现它会**减去 AOF 缓冲区和复制缓冲区**：

```c
// evict.c:310（freeMemoryGetNotCountedMemory）
// 解决什么问题：计算不应该计入 maxmemory 的内存（AOF 缓冲区 + 复制缓冲区）
// 原因：如果把这些缓冲区计入内存，淘汰 key 会产生 DEL 命令，
//       DEL 命令写入 AOF/复制缓冲区，缓冲区变大，触发更多淘汰，形成雪崩！
size_t freeMemoryGetNotCountedMemory(void) {
    size_t overhead = 0;
    // ★ 复制缓冲区超出 repl_backlog_size 的部分不计入
    if ((long long)server.repl_buffer_mem > server.repl_backlog_size) {
        // ...
        overhead += (server.repl_buffer_mem - counted_mem);
    }
    // ★ AOF 缓冲区不计入
    if (server.aof_state != AOF_OFF) {
        overhead += sdsAllocSize(server.aof_buf);
    }
    return overhead;
}
```

**为什么要排除这些缓冲区？**

```
如果把 AOF 缓冲区计入内存：
  内存超限 → 淘汰 key → 产生 DEL 命令 → 写入 AOF 缓冲区
  → AOF 缓冲区变大 → 内存超限更严重 → 淘汰更多 key
  → 产生更多 DEL → AOF 缓冲区继续变大
  → 雪崩！所有 key 都被淘汰

排除 AOF 缓冲区：
  淘汰 key 不会导致"内存超限更严重"
  → 淘汰循环能正常退出
```

### 验证：用 redis-cli 观察淘汰行为

```bash
# 启动 Redis，设置 maxmemory 和淘汰策略
$ ./src/redis-server --port 6379 --save "" \
    --maxmemory 3mb \
    --maxmemory-policy allkeys-lru \
    --daemonize yes

# 写入大量 key
$ for i in $(seq 1 30000); do
    ./src/redis-cli -p 6379 SET "key:$i" "value:$i" > /dev/null
  done

# 查看淘汰统计
$ ./src/redis-cli -p 6379 INFO stats | grep evicted
# evicted_keys:17470    ← 已淘汰的 key 总数

# 查看当前内存
$ ./src/redis-cli -p 6379 INFO memory | grep used_memory_human
# used_memory_human:2.98M    ← 精确控制在 3MB 以内

# 验证 LFU 策略：频繁访问的 key 不会被淘汰
$ ./src/redis-server --port 6380 --save "" \
    --maxmemory 1mb \
    --maxmemory-policy allkeys-lfu \
    --daemonize yes
$ ./src/redis-cli -p 6380 SET hotkey "important"
$ for i in $(seq 1 1000); do
    ./src/redis-cli -p 6380 GET hotkey > /dev/null  # 频繁访问
  done
$ for i in $(seq 1 10000); do
    ./src/redis-cli -p 6380 SET "coldkey:$i" "value" > /dev/null
  done
$ ./src/redis-cli -p 6380 GET hotkey
# "important"    ← hotkey 没有被淘汰（因为访问频率高）
```

---

## 总结：三个最重要的设计决策

| 决策 | 原因 | 源码位置 |
|------|------|---------|
| 近似 LRU（24 位时间戳）而非精确 LRU（双向链表） | 精确 LRU 每个 key 需要 16 字节指针，百万 key = 几十 MB；近似 LRU 只需 3 字节 | `server.h LRU_BITS` + `evict.c getLRUClock` |
| LFU 对数计数 + 时间衰减 | 线性计数会溢出（8 位最多 255）；历史热点不衰减会永远不被淘汰 | `evict.c LFULogIncr` + `LFUDecrAndReturn` |
| 候选池跨调用保留（不每次清空） | 每次只采样 5 个 key 精度低；候选池积累历史最优候选，淘汰精度随时间提升 | `evict.c EvictionPoolLRU` + `evictionPoolPopulate` |

### 两个最容易忽略的细节

1. **AOF/复制缓冲区不计入 maxmemory**：防止"淘汰 → 产生 DEL → 缓冲区变大 → 触发更多淘汰"的雪崩效应（`freeMemoryGetNotCountedMemory()`）
2. **LFU 新 key 初始值是 5 而不是 0**：防止新 key 在第一次访问前就被淘汰，给新 key 一个公平的机会（`LFU_INIT_VAL = 5`）

### 想深入看源码？

- 完整数据结构字段分析（6 项标准）→ [`Evict-Complete.md`](./Evict-Complete.md) 第 1 部分
- `performEvictions()` 完整流程分析 → `Evict-Complete.md` 第 2.5 节
- GDB 验证数据（候选池结构 + 淘汰循环）→ `Evict-Complete.md` 第 3 部分
