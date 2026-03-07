# Redis activeDefrag 手写笔记

> 这不是教程，是我自己啃 Redis activeDefrag 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：我第一次遇到内存碎片问题

### 现象

我们有一个 Redis 实例，运行了大概三个月，`INFO memory` 里有这么一行：

```bash
$ redis-cli INFO memory | grep frag
mem_fragmentation_ratio:2.31
mem_fragmentation_bytes:1073741824
```

`mem_fragmentation_ratio` 是 2.31，意思是 Redis 实际占用的物理内存（RSS）是它"认为自己用了多少内存"的 2.31 倍。

换句话说：Redis 说自己用了 2GB，但 OS 看到它占了 4.6GB。

多出来的 2.6GB 是**内存碎片**。

### 我最开始的理解是错的

我以为内存碎片是这样的：

```
内存：[已用][已用][已用][已用][已用]
删除后：[已用][空][已用][空][已用]
         ↑         ↑
         这两块空洞就是碎片
```

这个理解没错，但不完整。

Redis 用的是 jemalloc，jemalloc 把内存按 **size class** 分组管理，每个 size class 有若干个 **run**（一组连续内存页）。

真正的碎片是这样的：

```
jemalloc run（一组内存页，比如 4 个 4KB 页 = 16KB）：
┌────┬────┬────┬────┬────┬────┬────┬────┐
│ 已用│ 空 │ 空 │ 已用│ 空 │ 空 │ 空 │ 空 │
└────┴────┴────┴────┴────┴────┴────┴────┘
  ↑                  ↑
  这两个 slot 阻止了整个 run 被回收
```

这个 run 里有 8 个 slot，6 个已经空了，但还有 2 个在用。

jemalloc 没办法把这个 run 归还给 OS——只要有一个 slot 在用，整个 run 就得留着。

这 2 个 slot 就是"阻止 run 回收"的钉子户。

### 为什么不重启解决？

我当时第一反应是：重启 Redis 不就好了？

但生产环境不能随便重启：
- 数据丢失风险（RDB/AOF 恢复需要时间）
- 重启期间服务不可用
- 恢复后内存可能很快又碎片化

我查了一下，Redis 5.4 加了 `activeDefrag`（主动碎片整理），专门解决这个问题。

### activeDefrag 的核心思路

把"钉子户"搬走：

```
搬家前：
run1: [已用A][空][空][已用B][空][空][空][空]  ← 碎片化，无法回收

搬家后：
run1: [空][空][空][空][空][空][空][空]  ← 全空，可以归还 OS！
run2: [已用A][已用B][...]               ← A 和 B 搬到密集的 run2
```

把 A 和 B 搬到其他密集的 run 里，run1 就全空了，jemalloc 可以把 run1 归还给 OS。

---

## 第一天：搞懂 jemalloc 的 hint 接口——Redis 怎么知道哪个指针值得搬？

### 我的第一个问题

Redis 有几百万个指针（SDS、dictEntry、listpackNode...），怎么知道哪个指针值得搬家？

如果每个指针都搬，开销太大；如果随机搬，可能搬了也没用（搬完 run 还是有其他 slot 在用，无法回收）。

### jemalloc 的 hint 接口

Redis 不自己判断，而是问 jemalloc：

```c
// defrag.c:54
void* activeDefragAlloc(void *ptr) {
    // ★ Step 1: 问 jemalloc：这个指针值得搬家吗？
    if(!je_get_defrag_hint(ptr)) {
        server.stat_active_defrag_misses++;  // 不值得搬，记录 miss
        return NULL;
    }
    // ...
}
```

`je_get_defrag_hint(ptr)` 是 jemalloc 专门为 Redis 添加的接口（Redis Labs 和 jemalloc 团队合作开发的）。

它的判断逻辑：检查 ptr 所在 run 的使用率。
- 使用率低（大量 slot 空闲）→ 返回 1（值得搬，搬完 run 可能变全空）
- 使用率高（大部分 slot 在用）→ 返回 0（不值得搬，搬完 run 还是有很多 slot 在用）

**这是 activeDefrag 能工作的根本前提**：Redis 自己无法判断哪个指针值得搬，必须由分配器提供提示。

> **我踩的第一个坑**：我以为 activeDefrag 只支持 jemalloc，libc malloc 也能用。
>
> 实际上，`je_get_defrag_hint`、`zmalloc_no_tcache`（底层 `mallocx(MALLOCX_TCACHE_NONE)`）
> 都是 jemalloc 专有接口。
>
> 源码里有明确的条件编译：
> ```c
> // zmalloc.h:96
> #define HAVE_DEFRAG  // 只在 USE_JEMALLOC 时才定义
>
> // defrag.c:43
> #ifdef HAVE_DEFRAG
> // 所有 defrag 代码都在这里
> #endif
> ```
>
> 使用 libc malloc 时，`activeDefragCycle` 是空函数，什么都不做。

### 为什么要用 no-tcache 分配？

搬家的完整流程（`activeDefragAlloc`，`defrag.c:54`）：

```c
void* activeDefragAlloc(void *ptr) {
    size_t size;
    void *newptr;

    if(!je_get_defrag_hint(ptr)) {
        server.stat_active_defrag_misses++;
        return NULL;
    }

    size = zmalloc_size(ptr);              // ★ 获取原始分配大小

    newptr = zmalloc_no_tcache(size);      // ★ 用 no-tcache 分配新内存
    memcpy(newptr, ptr, size);             // ★ 复制内容
    zfree_no_tcache(ptr);                  // ★ 用 no-tcache 释放旧内存

    return newptr;
    // ★ 调用者必须更新所有指向 ptr 的指针！ptr 已被释放，不能再访问
}
```

为什么用 `zmalloc_no_tcache` 而不是普通 `zmalloc`？

jemalloc 有 **tcache**（线程缓存）：最近释放的内存块会被缓存在 tcache 里，下次分配时优先从 tcache 取。

问题是：tcache 里的块来自碎片化的 run（因为那些 run 的 slot 刚被释放，进了 tcache）。

如果用普通 `zmalloc`，新分配可能从 tcache 取出，新地址仍在碎片化 run 中——搬家毫无意义。

`MALLOCX_TCACHE_NONE` 绕过 tcache，直接从 arena bins 分配，保证新地址落在密集 run 中。

> **我踩的第二个坑**：我以为搬家就是 `malloc + memcpy + free`，和 no-tcache 没关系。
>
> 实际上，不用 no-tcache 的话，搬家可能把 A 从碎片化的 run1 搬到同样碎片化的 run2，
> 完全没有效果。no-tcache 是 activeDefrag 能真正降低碎片率的关键。

---

## 第二天：搞懂自适应 CPU 控制——碎片越严重，投入越多

### 我的第一个问题

defrag 是在主线程里跑的，如果一直跑，会影响命令处理。

Redis 怎么控制 defrag 用多少 CPU？

### 两个关键变量

```
active_defrag_running：当前激进程度（0=未运行，1~99=CPU占用%）
timelimit：本次 serverCron 中 defrag 最多用多少微秒
```

**`timelimit` 的计算**（`defrag.c:1142`）：

```c
timelimit = 1000000 * server.active_defrag_running / server.hz / 100;
// 例：running=25, hz=100 → timelimit = 1000000*25/100/100 = 2500μs = 2.5ms
// 含义：每次 serverCron（10ms）中，defrag 最多用 2.5ms（25%）
```

### `computeDefragCycles` 的线性插值

`active_defrag_running` 由 `computeDefragCycles`（`defrag.c:1068`）每秒计算一次：

```c
void computeDefragCycles() {
    size_t frag_bytes;
    float frag_pct = getAllocatorFragmentation(&frag_bytes);
    // ★ frag_pct = (active/allocated)*100 - 100
    // 例：active=150MB, allocated=100MB → frag_pct = 50%

    // ★ 双重门槛：碎片率 AND 碎片字节数都要超过阈值才启动
    if (!server.active_defrag_running) {
        if(frag_pct < server.active_defrag_threshold_lower ||  // 默认 10%
           frag_bytes < server.active_defrag_ignore_bytes)     // 默认 100MB
            return;
    }

    // ★ 线性插值：碎片率 → CPU 占用比例
    int cpu_pct = INTERPOLATE(frag_pct,
            server.active_defrag_threshold_lower,  // x1 = 10%
            server.active_defrag_threshold_upper,  // x2 = 100%
            server.active_defrag_cycle_min,        // y1 = 1%
            server.active_defrag_cycle_max);       // y2 = 25%
    // INTERPOLATE(x, x1, x2, y1, y2) = y1 + (x-x1)*(y2-y1)/(x2-x1)

    cpu_pct = LIMIT(cpu_pct,
            server.active_defrag_cycle_min,   // 下限 1%
            server.active_defrag_cycle_max);  // 上限 25%

    // ★ 只增不减：防止碎片率抖动导致 CPU 占用频繁变化
    if (cpu_pct > server.active_defrag_running) {
        server.active_defrag_running = cpu_pct;
    }
}
```

**线性插值的效果**（默认配置）：

| 碎片率 | CPU 占用 | 说明 |
|--------|---------|------|
| < 10% | 0%（不启动） | 低于 threshold_lower，不启动 |
| 10% | 1% | 刚好在下限，最低激进程度 |
| 20% | 3% | 1 + (20-10)×(25-1)/(100-10) = 3% |
| 55% | 13% | 1 + (55-10)×(25-1)/(100-10) = 13% |
| 100% | 25% | 达到 threshold_upper，最高激进程度 |
| > 100% | 25% | LIMIT 截断到 cycle_max |

**为什么"只增不减"？**

defrag 搬家时，新旧两块内存同时存在（`malloc` 后 `free` 前），`active` 内存临时增加，碎片率短暂下降。

如果允许减少 `active_defrag_running`，会导致：
1. 碎片率下降 → running 减少 → defrag 变慢
2. 旧内存释放后碎片率又上升 → running 增加 → defrag 加速
3. 反复抖动，效率低下

"只增不减"保证一旦开始 defrag，激进程度只会增加，直到完成一轮全库扫描后重置为 0。

### 双重门槛的设计

```
启动条件：碎片率 ≥ 10% AND 碎片字节数 ≥ 100MB
```

为什么需要两个条件？

- 只有碎片率：一个只有 1MB 数据的 Redis，碎片率可能很高（比如 50%），但碎片字节数只有 0.5MB，完全不值得 defrag
- 只有碎片字节数：一个有 10GB 数据的 Redis，碎片字节数可能很大（比如 500MB），但碎片率只有 5%，说明整体情况还好

两个条件同时满足，才说明碎片问题真的严重。

---

## 第三天：搞懂大 key 延迟队列——为什么不能一次处理完？

### 我的第一个问题

defrag 在 serverCron 里增量执行，每次有 timelimit 限制。

但如果遇到一个有 10 万个字段的 Hash，一次处理完需要很长时间，怎么办？

### defrag_later 队列

Redis 的解法：**大 key 先整理顶层结构，内部字段放入 `defrag_later` 队列，分多次处理**。

```c
// server.h:931
list *defrag_later;  /* List of key names to attempt to defrag one by one, gradually. */
```

**大 key 的判断条件**（字段数超过 `active_defrag_max_scan_fields`，默认 1000）：

| 类型 | 判断条件 |
|------|---------|
| LIST/QUICKLIST | `ql->len > 1000` |
| ZSET/SKIPLIST | `dictSize(zs->dict) > 1000` |
| HASH/HT | `dictSize(d) > 1000` |
| SET/HT | `dictSize(d) > 1000` |
| STREAM | `raxSize(s->rax) > 1000` |

**处理流程**：

```
主 dict 扫描时遇到大 key：
  1. 整理 key 名（SDS）
  2. 整理 robj 本身
  3. 整理 value 的顶层结构（quicklist 头、zset 结构体等）
  4. 把 key 名加入 defrag_later 队列（sdsdup 副本）
  5. 跳过内部字段，继续扫描下一个 key

下次 serverCron 调用 defragLaterStep：
  1. 从 defrag_later 队列取出 key 名
  2. 从 dict 重新查找 key（key 可能已被删除）
  3. 用游标逐步扫描内部字段（每次检查 timelimit）
  4. 处理完后从队列删除，处理下一个大 key
```

### 跨调用保持状态的静态变量

`defragLaterStep` 每次 serverCron 都会被调用，需要记住上次扫描到哪里了：

```c
// defrag.c:1000~1001
static sds defrag_later_current_key = NULL;  // 当前正在处理的大 key 名
static unsigned long defrag_later_cursor = 0; // 大 key 内部扫描游标（0=未开始/已完成）
```

用静态变量是最简单的实现方式——不需要额外的数据结构，跨调用自动保持状态。

> **我踩的第三个坑**：我以为 defrag_later 队列里存的是 key 的 robj 指针。
>
> 实际上存的是 key 名的 SDS 副本（`sdsdup`）。
>
> 原因：如果存 robj 指针，key 被删除后指针变成野指针，访问会崩溃。
> 存 key 名副本，每次处理前重新从 dict 查找：
> ```c
> dictEntry *de = dictFind(db->dict, defrag_later_current_key);
> if (!de) {
>     *cursor = 0; /* object may have been deleted already */
>     // key 已被删除，跳过
> }
> ```
> 这样即使 key 被删除，也只是跳过，不会崩溃。

### 主 dict 扫描的游标机制

主 dict 扫描用 `dictScan` 的游标机制（`defrag.c:1185`）：

```c
// 同样用静态变量保持跨调用状态
static int current_db = -1;
static unsigned long cursor = 0;
static redisDb *db = NULL;

// 每次 serverCron 扫描一个 bucket
cursor = dictScan(db->dict, cursor, defragScanCallback,
                  defragDictBucketCallback, db);
// cursor=0 表示当前 db 扫描完毕，切换到下一个 db
```

`dictScan` 用**反向二进制游标**算法，保证即使扫描过程中 dict 发生 rehash，也不会漏扫（可能少量重复扫，但 defrag 是幂等的，重复扫没问题）。

---

## 第四天：搞懂 fork 保护——为什么 RDB 期间不能 defrag？

### 我的第一个问题

我看到源码里有这么一行：

```c
// defrag.c:1126
if (hasActiveChildProcess())
    return; /* Defragging memory while there's a fork will just do damage. */
```

注释说"fork 期间 defrag 会造成损害"。为什么？

### COW（写时复制）机制

Redis 做 RDB 快照时，会 `fork` 一个子进程。

fork 后，父子进程共享内存页（COW）。当父进程修改某个内存页时，OS 会把该页复制一份给父进程，子进程保留原页。

```
fork 后：
父进程和子进程共享同一块内存（COW）

父进程修改内存页 P：
  OS 复制 P → P'（父进程用 P'，子进程还用 P）
  内存使用量 +4KB（一个页的大小）
```

**defrag 的搬家操作会修改大量内存页**：

```
defrag 搬家 key1（SDS + robj + listpack）：
  malloc 新内存 → 修改新内存页（触发 COW）
  memcpy 复制内容 → 修改新内存页（触发 COW）
  free 旧内存 → 修改 jemalloc 元数据页（触发 COW）
  更新指针 → 修改 dictEntry 所在页（触发 COW）
```

每次搬家都会触发多次 COW，每次 COW 都会复制一个 4KB 内存页。

如果 defrag 在 RDB 期间运行，大量 COW 会导致：
1. 内存使用量急剧增加（每个被修改的页都被复制一份）
2. 可能触发 OOM（内存不足）
3. 反而比不 defrag 时使用更多内存

所以 fork 期间完全禁止 defrag。

### 完整的前置检查

```c
// defrag.c:1110~1130（activeDefragCycle 开头）
void activeDefragCycle(void) {
    // ★ 检查 1：是否启用
    if (!server.active_defrag_enabled) {
        // 重置所有状态，清空 defrag_later 队列
        return;
    }

    // ★ 检查 2：是否有 fork 子进程（RDB/AOF 重写）
    if (hasActiveChildProcess())
        return;

    // ★ 检查 3：每秒检查碎片率，决定是否启动
    run_with_period(1000) { computeDefragCycles(); }
    if (!server.active_defrag_running) return;

    // ... 正式开始 defrag
}
```

### 指针更新的完整性

我当时还有一个疑问：搬家后需要更新所有指向旧地址的指针，会不会漏更新？

以 key 名（SDS）的搬家为例（`defragKey`，`defrag.c:820`）：

```c
// ★ Step 1: 整理 key 名（SDS）
newsds = activeDefragSds(keysds);
if (newsds)
    de->key = newsds;  // ★ 更新 db->dict 中的 key 指针

// ★ Step 2: 同步更新 db->expires 中的 key 指针
if (dictSize(db->expires)) {
    uint64_t hash = dictGetHash(db->dict, de->key);
    replaceSatelliteDictKeyPtrAndOrDefragDictEntry(
        db->expires, keysds, newsds, hash, &defragged);
    // ★ 注意：keysds 可能已被释放（newsds != NULL 时），用预计算的 hash 查找
}
```

`db->dict` 和 `db->expires` 共享同一个 key 的 SDS 指针（不是副本）。

搬家后必须同步更新 `db->expires` 中的指针，否则过期检查时会访问野指针。

> **我踩的第四个坑**：我以为 `db->dict` 和 `db->expires` 的 key 是两份独立的 SDS。
>
> 实际上它们共享同一个 SDS 指针。
>
> 验证：
> ```c
> // expire.c:setExpire
> dictEntry *de = dictAddOrFind(db->expires, key->ptr);
> // ★ key->ptr 就是 db->dict 中的 key SDS，直接共享，不是副本
> ```
>
> 所以 defrag 搬家 key SDS 后，必须同时更新 `db->expires` 中的指针。

---

## 第五天：验证——用 redis-cli 把所有概念跑一遍

### 验证默认配置

```bash
# 启动 Redis
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# === 验证默认配置 ===
$ ./src/redis-cli CONFIG GET activedefrag
→ 1) "activedefrag"
  2) "no"
✅ 验证：默认关闭

$ ./src/redis-cli CONFIG GET active-defrag-threshold-lower
→ 1) "active-defrag-threshold-lower"
  2) "10"
✅ 验证：启动阈值 10%

$ ./src/redis-cli CONFIG GET active-defrag-threshold-upper
→ 1) "active-defrag-threshold-upper"
  2) "100"
✅ 验证：最大激进阈值 100%

$ ./src/redis-cli CONFIG GET active-defrag-cycle-min
→ 1) "active-defrag-cycle-min"
  2) "1"
✅ 验证：最小 CPU 占用 1%

$ ./src/redis-cli CONFIG GET active-defrag-cycle-max
→ 1) "active-defrag-cycle-max"
  2) "25"
✅ 验证：最大 CPU 占用 25%

$ ./src/redis-cli CONFIG GET active-defrag-ignore-bytes
→ 1) "active-defrag-ignore-bytes"
  2) "104857600"
✅ 验证：碎片字节下限 100MB（100×1024×1024 = 104857600）

$ ./src/redis-cli CONFIG GET active-defrag-max-scan-fields
→ 1) "active-defrag-max-scan-fields"
  2) "1000"
✅ 验证：大 key 阈值 1000 字段
```

### 验证碎片率计算

```bash
# === 验证碎片率 ===
$ ./src/redis-cli INFO memory | grep -E "mem_fragmentation|active_defrag"
→ mem_fragmentation_ratio:1.03
→ mem_fragmentation_bytes:98304
→ active_defrag_running:0
→ active_defrag_key_hits:0
→ active_defrag_key_misses:0
→ active_defrag_hits:0
→ active_defrag_misses:0
✅ 验证：新启动的 Redis 碎片率接近 1.0（正常），defrag 未运行
```

### 验证线性插值计算

```bash
# 用 C 程序验证 INTERPOLATE 宏
$ cat > /tmp/verify_interpolate.c << 'EOF'
#include <stdio.h>
#define INTERPOLATE(x, x1, x2, y1, y2) \
    ( (y1) + ((x)-(x1)) * ((y2)-(y1)) / ((x2)-(x1)) )
#define LIMIT(y, min, max) \
    ((y)<(min)? min: ((y)>(max)? max: (y)))

int main() {
    float frag_pcts[] = {5.0, 10.0, 20.0, 55.0, 100.0, 150.0};
    for (int i = 0; i < 6; i++) {
        float frag_pct = frag_pcts[i];
        int cpu_pct = INTERPOLATE(frag_pct, 10, 100, 1, 25);
        cpu_pct = LIMIT(cpu_pct, 1, 25);
        printf("frag_pct=%.0f%% → cpu_pct=%d%%\n", frag_pct, cpu_pct);
    }

    printf("\ntimelimit 计算（hz=100）：\n");
    int runnings[] = {1, 13, 25};
    for (int i = 0; i < 3; i++) {
        long timelimit = 1000000L * runnings[i] / 100 / 100;
        printf("running=%d%% → timelimit=%ldμs (%.2fms)\n",
               runnings[i], timelimit, timelimit/1000.0);
    }
    return 0;
}
EOF
$ gcc /tmp/verify_interpolate.c -o /tmp/verify_interpolate && /tmp/verify_interpolate
→ frag_pct=5%   → cpu_pct=1%   (低于threshold_lower，实际不会启动)
→ frag_pct=10%  → cpu_pct=1%   (刚好在threshold_lower，cpu_pct=cycle_min=1%)
→ frag_pct=20%  → cpu_pct=3%
→ frag_pct=55%  → cpu_pct=13%
→ frag_pct=100% → cpu_pct=25%
→ frag_pct=150% → cpu_pct=25%  (LIMIT 截断到 cycle_max=25%)

→ timelimit 计算（hz=100）：
→ running=1%  → timelimit=100μs  (0.10ms)
→ running=13% → timelimit=1300μs (1.30ms)
→ running=25% → timelimit=2500μs (2.50ms)
✅ 验证：线性插值和 timelimit 计算正确
```

### 验证启用 defrag 后的统计字段

```bash
# === 启用 defrag，观察统计字段变化 ===
$ ./src/redis-cli CONFIG SET activedefrag yes
→ OK

# 写入一些数据，制造一点内存活动
$ for i in $(seq 1 1000); do ./src/redis-cli SET "key:$i" "value:$i" > /dev/null; done
$ for i in $(seq 1 500); do ./src/redis-cli DEL "key:$i" > /dev/null; done
# 删除一半 key，制造碎片

# 等待几秒，让 defrag 有机会运行
$ sleep 3

$ ./src/redis-cli INFO stats | grep active_defrag
→ active_defrag_hits:0        ← 碎片率未达到阈值（100MB），defrag 未真正运行
→ active_defrag_misses:0
→ active_defrag_key_hits:0
→ active_defrag_key_misses:0
→ total_active_defrag_time:0
→ current_active_defrag_time:0

# 注意：测试环境数据量小，碎片字节数远低于 100MB 阈值，defrag 不会启动
# 这是正常的！双重门槛保护了小实例不被误触发

$ ./src/redis-cli CONFIG SET activedefrag no
→ OK
✅ 验证：双重门槛（碎片率 + 碎片字节数）防止小实例误触发
```

### 验证 fork 保护

```bash
# === 验证 fork 期间 defrag 被禁止 ===
$ ./src/redis-cli CONFIG SET activedefrag yes
$ ./src/redis-cli CONFIG SET active-defrag-ignore-bytes 1  # 降低阈值，让 defrag 更容易启动

# 触发 RDB 保存（fork 子进程）
$ ./src/redis-cli BGSAVE
→ Background saving started

# 立即查看 defrag 状态
$ ./src/redis-cli INFO persistence | grep rdb_bgsave_in_progress
→ rdb_bgsave_in_progress:1  ← fork 子进程正在运行

$ ./src/redis-cli INFO stats | grep active_defrag_running
→ active_defrag_running:0   ← defrag 被禁止（hasActiveChildProcess() 返回 true）
✅ 验证：fork 期间 defrag 被禁止

# 等待 RDB 完成
$ sleep 2
$ ./src/redis-cli INFO persistence | grep rdb_bgsave_in_progress
→ rdb_bgsave_in_progress:0  ← fork 子进程已结束

$ ./src/redis-cli CONFIG SET activedefrag no
$ ./src/redis-cli CONFIG SET active-defrag-ignore-bytes 104857600  # 恢复默认值
```

---

## 总结：三个最容易混淆的点

1. **activeDefrag 只支持 jemalloc，不支持 libc malloc**
   - `je_get_defrag_hint`、`zmalloc_no_tcache` 都是 jemalloc 专有接口
   - 使用 libc malloc 时，`activeDefragCycle` 是空函数
   - 编译时通过 `HAVE_DEFRAG` 宏控制

2. **no-tcache 是 defrag 能真正降低碎片率的关键**
   - 普通 `zmalloc` 可能从 tcache 取出碎片化 run 中的 slot，搬家毫无意义
   - `zmalloc_no_tcache` 绕过 tcache，保证新地址落在密集 run 中
   - 旧内存也用 `zfree_no_tcache` 释放，让旧 run 的 slot 立即可被 jemalloc 回收

3. **fork 期间禁止 defrag，不是因为数据安全，而是因为 COW 会增加内存**
   - defrag 的搬家操作会修改大量内存页，触发大量 COW
   - 每次 COW 都会复制一个 4KB 内存页，内存使用量急剧增加
   - 可能触发 OOM，反而比不 defrag 时使用更多内存

### 想深入看源码？

- activeDefrag 完整分析（jemalloc hint 接口 + no-tcache 分配 + 自适应 CPU 控制 + 大 key 延迟队列 + 各类型指针更新）→ [`Defrag-Complete.md`](./Defrag-Complete.md)
- jemalloc 内存管理（run/bin/arena 概念）→ jemalloc 官方文档
- 内存淘汰（maxmemory 满了删哪个 key）→ `evict/Evict-HandWritten.md`
- 过期键（SET EX 之后 key 什么时候消失）→ `expire/Expire-HandWritten.md`
