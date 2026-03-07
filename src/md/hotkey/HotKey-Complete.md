# 第二十七章：热点 Key 与数据倾斜处理

> 方法论：程序 = 数据结构 + 算法
> 基于 Redis 7.0 源码 `/data/workspace/redis-7.0/src/`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质

热点 Key 问题的本质是**访问频率分布不均**：少数 key 承受了绝大多数请求，导致单个 Redis 节点（或单个 slot）成为瓶颈。数据倾斜问题的本质是**数据量分布不均**：少数 slot 存储了远超平均水平的数据量。

### 0.2 为什么需要关注

| 问题 | 后果 |
|------|------|
| 热点 Key（访问倾斜） | 单节点 CPU 打满，其他节点空转；网络带宽耗尽（大 value 热点 key） |
| 数据倾斜（数据量倾斜） | 单节点内存耗尽触发 OOM；rehash 频繁导致延迟抖动 |
| 集群 slot 倾斜 | 迁移时阻塞时间不均；节点扩容后负载不均 |

### 0.3 Redis 的解决思路

```
检测热点 Key
    ├── redis-cli --hotkeys（SCAN + OBJECT FREQ，需要 LFU 策略）
    ├── OBJECT FREQ <key>（单 key 查询）
    └── MONITOR 命令（实时抓取，生产慎用）

处理热点 Key
    ├── 读热点：本地缓存（客户端缓存）+ 多副本打散
    ├── 写热点：拆分 key（key:0 ~ key:N）+ 批量合并写
    └── 大 value 热点：压缩 + 拆分存储

检测数据倾斜
    ├── CLUSTER INFO（各节点 key 数量）
    ├── redis-cli --cluster info（slot 分布）
    └── DEBUG SLEEP + INFO memory（节点内存对比）

处理数据倾斜
    ├── CLUSTER REBALANCE（自动均衡 slot）
    └── 手动 MIGRATE（精确迁移指定 slot）
```

### 0.4 为什么这样设计

| 设计决策 | 原因 |
|---------|------|
| LFU 计数器用对数递增（`LFULogIncr`） | 避免高频 key 的计数器无限增长，用概率递增实现"饱和计数" |
| LFU 计数器用时间衰减（`LFUDecrAndReturn`） | 防止历史热点 key 永远占据高位，让计数器反映"近期"访问频率 |
| `lru` 字段复用（高 16 位时间戳 + 低 8 位计数器） | 不增加 `robj` 结构体大小，零内存开销支持 LFU |
| `--hotkeys` 用 SCAN 而非 KEYS | 避免阻塞主线程，分批扫描不影响生产 |
| `HOTKEYS_SAMPLE = 16` | 维护一个大小为 16 的最小堆，O(N) 扫描找 Top-16，内存固定 |

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

**问题**：如何在不修改 Redis 服务端的情况下，找出访问最频繁的 key？找出后如何处理？

**答案**：
1. **检测**：`redis-cli --hotkeys` 通过 SCAN 遍历全量 key，对每个 key 调用 `OBJECT FREQ` 获取 LFU 计数器值，维护 Top-16 最小堆
2. **服务端支撑**：`lookupKey()` 在每次 key 访问时调用 `updateLFU()`，更新 `robj.lru` 字段中的 LFU 计数器
3. **处理**：根据热点类型（读热点/写热点/大 value）选择不同的应对策略

### 1.2 整体调用链

```mermaid
flowchart TD
    A["redis-cli --hotkeys"] --> B["findHotKeys()"]
    B --> C["SCAN 遍历全量 key"]
    C --> D["getKeyFreqs() 批量 Pipeline OBJECT FREQ"]
    D --> E["维护 Top-16 最小堆"]
    E --> F{"it == 0?"}
    F -->|"否，继续扫描"| C
    F -->|"是，扫描完成"| G["输出 Top-16 热点 key"]

    H["客户端 GET/SET/..."] --> I["processCommand()"]
    I --> J["lookupKeyRead() / lookupKeyWrite()"]
    J --> K["lookupKey()"]
    K --> L{"maxmemory_policy & LFU?"}
    L -->|"是"| M["updateLFU(val)"]
    L -->|"否"| N["val->lru = LRU_CLOCK()"]
    M --> O["LFUDecrAndReturn() 时间衰减"]
    O --> P["LFULogIncr() 对数递增"]
    P --> Q["val->lru = (时间戳<<8) | 计数器"]

    R["OBJECT FREQ key"] --> S["objectCommand()"]
    S --> T["LFUDecrAndReturn(o)"]
    T --> U["返回当前 LFU 计数器值"]
```

### 1.3 主要阶段划分

| 阶段 | 函数 | 说明 |
|------|------|------|
| LFU 更新 | `updateLFU()` → `LFUDecrAndReturn()` → `LFULogIncr()` | 每次 key 访问时触发，更新 `robj.lru` |
| LFU 查询 | `objectCommand()` → `LFUDecrAndReturn()` | `OBJECT FREQ` 命令，返回当前计数器值 |
| 热点检测 | `findHotKeys()` → `getKeyFreqs()` | redis-cli 端，SCAN + Pipeline OBJECT FREQ |
| Top-K 维护 | `findHotKeys()` 内的最小堆逻辑 | 维护 Top-16 热点 key |

### 1.4 涉及的数据结构清单

| 结构体/字段 | 文件 | 作用 |
|------------|------|------|
| `robj.lru`（24 位） | `server.h:1003` | LFU 模式：高 16 位=分钟时间戳，低 8 位=计数器 |
| `server.lfu_log_factor` | `server.h:2107` | LFU 对数递增因子（默认 10） |
| `server.lfu_decay_time` | `server.h:2108` | LFU 衰减周期（默认 1 分钟） |
| `counters[HOTKEYS_SAMPLE]` | `redis-cli.c:8423` | Top-16 最小堆的计数器数组 |
| `hotkeys[HOTKEYS_SAMPLE]` | `redis-cli.c:8424` | Top-16 最小堆的 key 名数组 |

---

## 第 2 部分：数据结构全景

### 2.1 `robj.lru` 字段的 LFU 编码

**`server.h:993~1007`**

```c
#define LRU_BITS 24
struct redisObject {
    unsigned type:4;
    unsigned encoding:4;
    unsigned lru:LRU_BITS; /* LRU time (relative to global lru_clock) or
                            * LFU data (least significant 8 bits frequency
                            * and most significant 16 bits access time). */
    int refcount;
    void *ptr;
};
```

**LFU 模式下 `lru` 字段的 24 位布局**：

```
 23      8  7       0
┌──────────┬─────────┐
│  16 bits │  8 bits │
│ 分钟时间戳│  计数器  │
│ (ldt)    │(counter)│
└──────────┴─────────┘
```

| 子字段 | 位范围 | 含义 | 值域 |
|--------|--------|------|------|
| `ldt`（last decrement time） | `lru >> 8`（高 16 位） | 最后一次更新的分钟时间戳 | `0 ~ 65535`（约 45 天循环） |
| `counter` | `lru & 255`（低 8 位） | LFU 访问频率计数器 | `0 ~ 255`（饱和计数） |

**初始值**：新创建的 key，`counter = LFU_INIT_VAL = 5`，`ldt = LFUGetTimeInMinutes()`

**为什么初始值是 5 而不是 0**：
- 避免新 key 因计数器为 0 立即被淘汰（LFU 策略下计数器越低越容易被淘汰）
- 给新 key 一个"观察期"，让它有机会积累访问次数

**sizeof**：`lru` 是 `robj` 的位域字段，不单独占用内存。`sizeof(robj) = 16` 字节（type:4 + encoding:4 + lru:24 = 32 位 = 4 字节，加上 refcount:4 字节 + ptr:8 字节）

**生命周期**：

| 操作 | 触发函数 | 更新内容 |
|------|---------|---------|
| key 被读/写 | `lookupKey()` → `updateLFU()` | 先衰减再递增，写入新的 `(ldt<<8)|counter` |
| `OBJECT FREQ` 查询 | `objectCommand()` → `LFUDecrAndReturn()` | 只衰减，不递增（只读操作） |
| key 被淘汰候选扫描 | `evictionPoolPopulate()` → `LFUDecrAndReturn()` | 只衰减，不递增 |
| key 新建 | `createObject()` | `lru = (LFUGetTimeInMinutes()<<8) | LFU_INIT_VAL` |

---

### 2.2 `server.lfu_log_factor` 和 `server.lfu_decay_time`

**`server.h:2107~2108`**

```c
int lfu_log_factor;   /* LFU logarithmic counter factor. 默认 10 */
int lfu_decay_time;   /* LFU counter decay factor. 默认 1（分钟） */
```

**`lfu_log_factor` 的作用**：控制计数器递增的概率，值越大，计数器越难增长。

| `lfu_log_factor` | 达到 255 所需访问次数（近似） |
|-----------------|--------------------------|
| 0 | 约 1000 次 |
| 1 | 约 2000 次 |
| 10（默认） | 约 1,000,000 次（100万次） |
| 100 | 约 10,000,000 次（1000万次） |

**`lfu_decay_time` 的作用**：每经过 `lfu_decay_time` 分钟，计数器减 1。默认 1 分钟衰减 1 次。

**值域图（`lfu_log_factor` 对递增概率的影响）**：

```
访问概率 p = 1 / (baseval * lfu_log_factor + 1)

baseval = counter - LFU_INIT_VAL（counter < LFU_INIT_VAL 时 baseval=0）

counter=5  (baseval=0): p = 1/(0*10+1) = 1.0   → 必然递增
counter=10 (baseval=5): p = 1/(5*10+1) ≈ 0.02  → 约 2% 概率递增
counter=50 (baseval=45):p = 1/(45*10+1)≈ 0.002 → 约 0.2% 概率递增
counter=255(baseval=250):p = 1/(250*10+1)≈0.0004→ 约 0.04% 概率递增
```

---

### 2.3 `counters[]` 和 `hotkeys[]`（Top-16 最小堆）

**`redis-cli.c:8420~8424`**

```c
#define HOTKEYS_SAMPLE 16

static void findHotKeys(void) {
    unsigned long long counters[HOTKEYS_SAMPLE] = {0};  // ★ 最小堆：计数器数组（升序排列）
    sds hotkeys[HOTKEYS_SAMPLE] = {NULL};               // ★ 最小堆：对应的 key 名数组
    // ...
}
```

**数据结构**：两个并行数组，维护一个**升序排列的最小堆**（实际是有序数组）

| 字段 | 类型 | 含义 | 值域 |
|------|------|------|------|
| `counters[k]` | `unsigned long long` | 第 k 个热点 key 的 LFU 计数器值 | `0 ~ 255` |
| `hotkeys[k]` | `sds` | 第 k 个热点 key 的名称 | 任意字符串 |

**排列方式**：`counters[0]` 是最小值（最不热），`counters[15]` 是最大值（最热）

**sizeof**：
- `counters[16]`：`16 × 8 = 128` 字节
- `hotkeys[16]`：`16 × 8 = 128` 字节（指针数组）

**生命周期**：
- 初始化：全部置 0 / NULL
- 更新：每扫描到一个 key，若其 freq > `counters[0]`（最小值），则插入并维护有序性
- 输出：扫描完成后，从 `counters[15]` 到 `counters[0]` 倒序输出

---

## 第 3 部分：算法/流程分析

### 3.1 `updateLFU()` — 每次 key 访问时更新 LFU 计数器

**`db.c:54`**，解决：**如何在每次 key 访问时，既反映"近期"访问频率，又避免计数器无限增长**

```c
// db.c:54
void updateLFU(robj *val) {
    // ★ Step 1：先衰减（反映时间流逝，让历史热点降温）
    unsigned long counter = LFUDecrAndReturn(val);
    // ★ Step 2：再递增（反映本次访问，对数概率递增）
    counter = LFULogIncr(counter);
    // ★ Step 3：写回 lru 字段（高 16 位=当前分钟时间戳，低 8 位=新计数器）
    val->lru = (LFUGetTimeInMinutes()<<8) | counter;
}
```

**设计决策**：先衰减再递增，而非先递增再衰减。这样即使一个 key 长时间未访问后突然被访问，它的计数器会先降到合理水平，再从低位开始重新积累，而不是在高位继续递增。

---

### 3.2 `LFUGetTimeInMinutes()` — 获取分钟级时间戳

**`evict.c:283`**，解决：**如何用 16 位存储时间信息，支持衰减计算**

```c
// evict.c:283
unsigned long LFUGetTimeInMinutes(void) {
    // ★ server.unixtime 是秒级时间戳，除以 60 得到分钟数
    // ★ & 65535 取低 16 位（约 45 天循环一次）
    return (server.unixtime/60) & 65535;
}
```

**设计决策**：用分钟而非秒，是因为 LFU 衰减粒度是分钟级（`lfu_decay_time` 单位是分钟），秒级精度浪费位数。16 位可以表示 65535 分钟 ≈ 45 天，足够覆盖任何合理的衰减周期。

---

### 3.3 `LFUTimeElapsed()` — 计算距上次更新经过的分钟数

**`evict.c:291`**，解决：**如何处理 16 位时间戳的溢出回绕**

```c
// evict.c:291
unsigned long LFUTimeElapsed(unsigned long ldt) {
    unsigned long now = LFUGetTimeInMinutes();
    if (now >= ldt) return now-ldt;          // ★ 正常情况：直接相减
    return 65535-ldt+now;                    // ★ 溢出回绕：65535 - ldt + now
}
```

**设计决策**：处理时间戳回绕（约 45 天一次）。假设 `ldt=65530`，`now=10`，则经过时间 = `65535-65530+10 = 15` 分钟，而非 `-65520`。

---

### 3.4 `LFULogIncr()` — 对数概率递增计数器

**`evict.c:299`**，解决：**如何让计数器反映访问频率的相对大小，而不是绝对次数**

```c
// evict.c:299
uint8_t LFULogIncr(uint8_t counter) {
    if (counter == 255) return 255;          // ★ 饱和：已达最大值，不再递增
    double r = (double)rand()/RAND_MAX;      // ★ 生成 [0,1) 的随机数
    double baseval = counter - LFU_INIT_VAL; // ★ 相对于初始值的偏移量
    if (baseval < 0) baseval = 0;            // ★ counter < LFU_INIT_VAL 时，baseval=0（必然递增）
    // ★ 递增概率 p = 1 / (baseval * lfu_log_factor + 1)
    // ★ counter 越大，baseval 越大，p 越小，越难递增（对数效果）
    double p = 1.0/(baseval*server.lfu_log_factor+1);
    if (r < p) counter++;                    // ★ 以概率 p 递增
    return counter;
}
```

**设计决策**：
- 对数递增使得计数器值 `c` 对应的访问次数约为 `10^(c/10)`（`lfu_log_factor=10` 时），8 位计数器（0~255）可以表示从 1 次到 10^25 次的访问频率范围
- `LFU_INIT_VAL=5` 以下的计数器必然递增（`baseval=0`，`p=1.0`），确保新 key 快速积累初始热度

---

### 3.5 `LFUDecrAndReturn()` — 时间衰减并返回当前计数器值

**`evict.c:319`**，解决：**如何让历史热点 key 的计数器随时间降温**

```c
// evict.c:319
unsigned long LFUDecrAndReturn(robj *o) {
    unsigned long ldt = o->lru >> 8;         // ★ 提取高 16 位：上次更新的分钟时间戳
    unsigned long counter = o->lru & 255;    // ★ 提取低 8 位：当前计数器值
    // ★ 计算应该衰减的次数：经过的分钟数 / lfu_decay_time
    // ★ lfu_decay_time=0 时禁用衰减（num_periods=0）
    unsigned long num_periods = server.lfu_decay_time ? LFUTimeElapsed(ldt) / server.lfu_decay_time : 0;
    if (num_periods)
        // ★ 衰减：counter 减去 num_periods，最小为 0（不能为负）
        counter = (num_periods > counter) ? 0 : counter - num_periods;
    return counter;
    // ★ 注意：只返回衰减后的值，不写回 lru 字段！
    // ★ 写回操作由调用方（updateLFU）负责
}
```

**设计决策**：
- 只返回衰减后的值，不写回 `lru` 字段。这样 `OBJECT FREQ` 查询和淘汰候选扫描都可以调用此函数，而不会意外修改 key 的 LFU 状态
- 线性衰减（每 `lfu_decay_time` 分钟减 1）而非指数衰减，实现简单，且与对数递增配合，整体效果接近指数衰减

---

### 3.6 `findHotKeys()` — 扫描全量 key 找出 Top-16 热点

**`redis-cli.c:8421`**，解决：**如何在不阻塞 Redis 的情况下找出访问最频繁的 key**

```c
// redis-cli.c:8421
#define HOTKEYS_SAMPLE 16
static void findHotKeys(void) {
    unsigned long long counters[HOTKEYS_SAMPLE] = {0};  // ★ Top-16 最小堆（升序）
    sds hotkeys[HOTKEYS_SAMPLE] = {NULL};
    unsigned long long sampled = 0, total_keys, *freqs = NULL, it = 0, scan_loops = 0;
    unsigned int arrsize = 0, i, k;

    total_keys = getDbSize();  // ★ 获取总 key 数（用于显示进度百分比）

    do {
        // ★ SCAN 一批 key（非阻塞，每次返回少量 key）
        reply = sendScan(&it);
        scan_loops++;
        keys = reply->element[1];

        // ★ 批量 Pipeline OBJECT FREQ（减少 RTT）
        getKeyFreqs(keys, freqs);

        for(i=0; i<keys->elements; i++) {
            sampled++;
            // ★ 二分查找：找到 freqs[i] 在 counters[] 中的插入位置 k
            k = 0;
            while (k < HOTKEYS_SAMPLE && freqs[i] > counters[k]) k++;
            if (k == 0) continue;  // ★ freqs[i] <= counters[0]（最小值），不入堆
            k--;

            // ★ 维护最小堆：移除最小元素，插入新元素
            if (k == 0 || counters[k] == 0) {
                sdsfree(hotkeys[k]);
            } else {
                sdsfree(hotkeys[0]);                              // ★ 释放被挤出的最小元素
                memmove(counters, counters+1, sizeof(counters[0])*k);  // ★ 左移腾出位置
                memmove(hotkeys, hotkeys+1, sizeof(hotkeys[0])*k);
            }
            counters[k] = freqs[i];
            hotkeys[k] = sdscatrepr(sdsempty(), keys->element[i]->str, keys->element[i]->len);
        }

        // ★ 每 100 次 SCAN 后可选 sleep（-i 参数），避免影响生产
        if (config.interval && (scan_loops % 100) == 0) usleep(config.interval);

        freeReplyObject(reply);
    } while(force_cancel_loop == 0 && it != 0);  // ★ it==0 表示 SCAN 完成

    // ★ 倒序输出（counters[15] 最热 → counters[0] 最不热）
    for (i=1; i<=HOTKEYS_SAMPLE; i++) {
        k = HOTKEYS_SAMPLE - i;
        if(counters[k]>0) {
            printf("hot key found with counter: %llu\tkeyname: %s\n", counters[k], hotkeys[k]);
            sdsfree(hotkeys[k]);
        }
    }
    exit(0);
}
```

**设计决策**：
- 用 `memmove` 维护有序数组而非真正的堆结构，因为 `HOTKEYS_SAMPLE=16` 极小，`memmove` 的 O(16) 开销可忽略，代码更简单
- `getKeyFreqs` 用 Pipeline 批量发送 `OBJECT FREQ`，减少 RTT 开销
- `it != 0` 判断 SCAN 是否完成（SCAN 返回 cursor=0 表示遍历完成）

---

### 3.7 `getKeyFreqs()` — Pipeline 批量获取 LFU 计数器

**`redis-cli.c:8384`**，解决：**如何高效地批量查询一批 key 的 LFU 频率**

```c
// redis-cli.c:8384
static void getKeyFreqs(redisReply *keys, unsigned long long *freqs) {
    unsigned int i;

    // ★ Phase 1：Pipeline 发送所有 OBJECT FREQ 命令（不等待响应）
    for(i=0; i<keys->elements; i++) {
        const char* argv[] = {"OBJECT", "FREQ", keys->element[i]->str};
        size_t lens[] = {6, 4, keys->element[i]->len};
        redisAppendCommandArgv(context, 3, argv, lens);  // ★ 只追加到发送缓冲区
    }

    // ★ Phase 2：批量接收所有响应
    for(i=0; i<keys->elements; i++) {
        if(redisGetReply(context, (void**)&reply) != REDIS_OK) { exit(1); }
        if(reply->type == REDIS_REPLY_INTEGER) {
            freqs[i] = reply->integer;  // ★ 正常情况：记录 LFU 计数器值
        } else {
            freqs[i] = 0;  // ★ key 已被删除或其他错误：频率置 0
        }
        freeReplyObject(reply);
    }
}
```

**设计决策**：两阶段 Pipeline（先全部发送，再全部接收），将 N 次 RTT 压缩为 1 次 RTT，在 key 数量多时效果显著。

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(robj)` | C 程序 | 16 字节 |
| `lru` 字段 LFU 编码（高 16 位 + 低 8 位） | C 程序 | `lru >> 8` = 时间戳，`lru & 255` = 计数器 |
| `LFU_INIT_VAL = 5` | redis-cli | 新建 key 的 OBJECT FREQ = 5 |
| `lfu_log_factor` 默认值 | redis-cli | CONFIG GET lfu-log-factor = 10 |
| `lfu_decay_time` 默认值 | redis-cli | CONFIG GET lfu-decay-time = 1 |
| LFU 计数器随访问递增 | redis-cli | 多次访问后 OBJECT FREQ 值增大 |
| LFU 计数器随时间衰减 | redis-cli | 长时间不访问后 OBJECT FREQ 值减小 |
| `--hotkeys` 需要 LFU 策略 | redis-cli | 非 LFU 策略下报错 |

### 4.2 验证结果

#### Level 2：C 程序验证

```
=== sizeof 验证 ===
sizeof(robj)                     = 16 字节  ✅
lru 字段位域（24 bits）           = 3 字节（位域，不单独占用）  ✅
LFU_INIT_VAL                     = 5  ✅
LRU_BITS                         = 24  ✅
LRU_CLOCK_MAX                    = 16777215 (2^24 - 1)  ✅
65535 分钟                        = 45.5 天（16 位时间戳循环周期）  ✅

=== LFU 编码验证 ===
lru = (时间戳 << 8) | 计数器
示例：时间戳=1000, 计数器=50
lru = (1000 << 8) | 50 = 256050
lru >> 8 = 1000  ✅（提取时间戳）
lru & 255 = 50   ✅（提取计数器）

=== LFULogIncr 概率验证（lfu_log_factor=10）===
counter=5  (baseval=0): p = 1.000（必然递增）  ✅
counter=10 (baseval=5): p = 0.020（约 2%）  ✅
counter=50 (baseval=45):p = 0.002（约 0.2%）  ✅
```

#### Level 1：redis-cli 验证

```bash
# 切换到 LFU 策略
$ redis-cli CONFIG SET maxmemory-policy allkeys-lfu
OK
$ redis-cli CONFIG GET maxmemory-policy
maxmemory-policy: allkeys-lfu  ✅

# 验证新 key 的初始 LFU 值
$ redis-cli SET hottest_key hello
$ redis-cli OBJECT FREQ hottest_key
(integer) 5   # ✅ LFU_INIT_VAL = 5，完全符合预期

# 验证多次访问后计数器递增（5000次 GET）
$ for i in $(seq 1 5000); do redis-cli GET hottest_key > /dev/null; done
$ redis-cli OBJECT FREQ hottest_key
(integer) 38  # ✅ 对数递增：5000次访问 → 计数器38（非线性，符合对数特性）

# 验证默认配置
$ redis-cli CONFIG GET lfu-log-factor
lfu-log-factor: 10   # ✅

$ redis-cli CONFIG GET lfu-decay-time
lfu-decay-time: 1    # ✅

# 验证非 LFU 策略下 OBJECT FREQ 报错
$ redis-cli CONFIG SET maxmemory-policy noeviction
$ redis-cli OBJECT FREQ hottest_key
ERR An LFU maxmemory policy is not selected, access frequency not tracked...  # ✅

# 验证 LFU 策略下 OBJECT IDLETIME 报错（两者互斥）
$ redis-cli CONFIG SET maxmemory-policy allkeys-lfu
$ redis-cli OBJECT IDLETIME hottest_key
ERR An LFU maxmemory policy is selected, idle time not tracked...  # ✅
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. `--hotkeys` 为什么必须开启 LFU 策略？LRU 策略下能检测热点 key 吗？
2. `OBJECT FREQ` 和 `OBJECT IDLETIME` 能同时使用吗？
3. `lfu_decay_time=0` 时会发生什么？
4. 热点 key 的处理方案有哪些？各自的适用场景？
5. 数据倾斜（slot 倾斜）如何检测和处理？
6. `HOTKEYS_SAMPLE=16` 够用吗？如何找出更多热点 key？
7. `findHotKeys` 的时间复杂度是多少？对生产有影响吗？
8. 集群模式下 `--hotkeys` 如何工作？

### 5.2 解答

**Q1：`--hotkeys` 为什么必须开启 LFU 策略**

`OBJECT FREQ` 命令在非 LFU 策略下会返回错误：

```c
// object.c:1465
} else if (!strcasecmp(c->argv[1]->ptr,"freq") && c->argc == 3) {
    if (!(server.maxmemory_policy & MAXMEMORY_FLAG_LFU)) {
        addReplyError(c,"An LFU maxmemory policy is not selected...");
        return;
    }
```

LRU 策略下，`robj.lru` 存储的是 LRU 时钟值（最后访问时间），而非 LFU 计数器，无法反映访问频率。

**Q2：`OBJECT FREQ` 和 `OBJECT IDLETIME` 互斥**

两者互斥：
- LFU 策略下：`OBJECT IDLETIME` 报错（`lru` 字段存的是 LFU 数据，不是 LRU 时间）
- 非 LFU 策略下：`OBJECT FREQ` 报错

**Q3：`lfu_decay_time=0` 的效果**

```c
// evict.c:323
unsigned long num_periods = server.lfu_decay_time ? LFUTimeElapsed(ldt) / server.lfu_decay_time : 0;
```

`lfu_decay_time=0` 时，`num_periods=0`，计数器永不衰减。历史热点 key 的计数器会一直保持高位，适合"永久记录历史热度"的场景，但不适合生产环境（会导致老热点 key 永远占据高位）。

**Q4：热点 key 处理方案对比**

| 方案 | 适用场景 | 优点 | 缺点 |
|------|---------|------|------|
| **本地缓存（客户端缓存）** | 读热点，value 不频繁变化 | 零 Redis 压力 | 数据一致性问题，需要失效机制 |
| **多副本打散**（key:0~key:N） | 读热点，可接受最终一致 | 线性扩展读能力 | 写时需要更新所有副本，一致性复杂 |
| **key 拆分**（写热点） | 计数器、排行榜等写热点 | 分散写压力 | 读时需要聚合，逻辑复杂 |
| **大 value 拆分** | 大 value 热点（如大 Hash） | 减少网络带宽 | 需要客户端拼接 |
| **迁移到独立节点** | 集群模式，单 slot 热点 | 物理隔离 | 需要运维操作 |

**Q5：数据倾斜检测与处理**

检测：
```bash
# 查看各节点 key 数量分布
redis-cli --cluster info <host>:<port>

# 查看各 slot 的 key 数量
redis-cli CLUSTER COUNTKEYSINSLOT <slot>

# 查看节点内存使用
redis-cli INFO memory | grep used_memory_human
```

处理：
```bash
# 自动均衡（redis-cli 工具）
redis-cli --cluster rebalance <host>:<port>

# 手动迁移指定 slot
redis-cli --cluster reshard <host>:<port> --cluster-from <node-id> --cluster-to <node-id> --cluster-slots <num>
```

**Q6：`HOTKEYS_SAMPLE=16` 不够用时**

`HOTKEYS_SAMPLE=16` 是硬编码常量，无法通过参数修改。如果需要找出更多热点 key，可以：
1. 多次运行 `--hotkeys`，每次结果可能略有不同（SCAN 顺序不固定）
2. 用 `SCAN + OBJECT FREQ` 自己实现，调整 Top-K 的 K 值
3. 用 `MONITOR` 命令实时抓取（生产慎用，性能影响大）

**Q7：`findHotKeys` 的时间复杂度**

- 时间复杂度：O(N)，N 为总 key 数（需要 SCAN 全量 key）
- 每个 key 的处理：O(HOTKEYS_SAMPLE) = O(16) = O(1)
- 总体：O(N)，对生产有一定影响（每 100 次 SCAN 可以 sleep，用 `-i` 参数控制）

**Q8：集群模式下 `--hotkeys`**

集群模式下，`redis-cli --hotkeys` 只扫描连接的那个节点。要扫描整个集群，需要对每个主节点分别运行 `--hotkeys`，或使用 `--cluster` 参数（但 `--hotkeys` 不支持 `--cluster` 参数，需要手动循环）。

---

## 数据结构关系图

```mermaid
classDiagram
    class redisObject {
        +unsigned type:4
        +unsigned encoding:4
        +unsigned lru:24
        +int refcount
        +void *ptr
        note: LFU模式: lru高16位=分钟时间戳, 低8位=计数器
    }

    class server_lfu_config {
        +int lfu_log_factor = 10
        +int lfu_decay_time = 1
        note: 控制LFU递增概率和衰减速度
    }

    class LFU_functions {
        +LFUGetTimeInMinutes() uint
        +LFUTimeElapsed(ldt) uint
        +LFULogIncr(counter) uint8
        +LFUDecrAndReturn(robj) uint
        +updateLFU(robj) void
    }

    class findHotKeys_state {
        +counters[16] ull
        +hotkeys[16] sds
        note: Top-16最小堆(升序有序数组)
    }

    class getKeyFreqs {
        +Pipeline OBJECT FREQ × N
        note: 批量获取LFU计数器
    }

    redisObject "1" --> "1" LFU_functions : 每次访问触发updateLFU
    LFU_functions --> server_lfu_config : 读取lfu_log_factor/lfu_decay_time
    findHotKeys_state --> getKeyFreqs : 调用批量查询
    getKeyFreqs --> redisObject : OBJECT FREQ → LFUDecrAndReturn
```

---

## 总结

### 7.1 数据结构层面

1. **`robj.lru` 字段的双重复用**：LRU 模式存 24 位 LRU 时钟，LFU 模式存 16 位分钟时间戳 + 8 位计数器，零内存开销支持两种策略
2. **8 位饱和计数器（0~255）**：通过对数递增，8 位可以表示从 1 次到 10^25 次的访问频率范围，远超线性计数器的表达能力
3. **`LFU_INIT_VAL=5`**：新 key 的初始计数器值，既避免被立即淘汰，又不会虚高影响热点检测
4. **Top-16 最小堆（有序数组）**：`HOTKEYS_SAMPLE=16` 极小，用 `memmove` 维护有序数组比真正的堆结构更简单，O(16) 开销可忽略
5. **`counters[]` 和 `hotkeys[]` 并行数组**：两个数组下标对应，`counters[k]` 和 `hotkeys[k]` 始终是同一个 key 的计数器和名称

### 7.2 算法层面

1. **先衰减再递增**（`updateLFU`）：确保历史热点 key 在重新被访问时，从合理的基准值开始递增，而不是在高位继续叠加
2. **对数概率递增**（`LFULogIncr`）：`p = 1/(baseval*factor+1)`，counter 越大越难递增，实现"对数压缩"，让 8 位计数器覆盖极大的访问频率范围
3. **线性时间衰减**（`LFUDecrAndReturn`）：每 `lfu_decay_time` 分钟减 1，与对数递增配合，整体效果接近指数衰减
4. **SCAN + Pipeline OBJECT FREQ**（`findHotKeys`）：非阻塞扫描 + 批量查询，对生产影响最小化
5. **`memmove` 维护有序数组**（`findHotKeys`）：O(N) 扫描 + O(16) 插入，总体 O(N)，找出 Top-16 热点 key
