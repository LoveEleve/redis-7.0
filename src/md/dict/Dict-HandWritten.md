# Redis Dict 手写笔记

> 这不是教程，是我自己啃 Redis Dict 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——为什么 Redis 要自己实现哈希表？

### 我最开始的问题

我第一次看 Redis 源码的时候，发现它有一个叫 `dict` 的东西，专门用来存 key-value。

我当时的第一反应是：

> **C 语言没有内置哈希表，所以 Redis 自己实现了一个——这有什么好说的？**

但我很快发现，这个问题问错了。真正有趣的问题是：

> **Redis 的哈希表和普通哈希表有什么不同？为什么要不同？**

### 普通哈希表的致命问题

我先想了一下最朴素的哈希表：一个数组，每个槽是一个链表（拉链法）。

```
ht[0] → [key1→val1] → [key2→val2]
ht[1] → [key3→val3]
ht[2] → NULL
...
```

当 key 越来越多，链表越来越长，查找退化为 O(N)。必须**扩容**——分配更大的数组，把所有 key 重新哈希到新位置。

**问题来了**：Redis 是单线程的。如果有 100 万个 key，扩容时一次性迁移所有 key：

```
100万个key × 每个key迁移约100ns = 约100ms 阻塞
1000万个key → 约1秒阻塞
```

期间所有客户端请求全部排队等待。这对于一个追求低延迟的缓存系统是**不可接受的**。

### 我推导出来的解法

既然不能一次性迁移，那就**把迁移工作分散到每次 CRUD 操作中**：

```
扩容时：
  1. 分配新的大数组（ht[1]），设置 rehashidx = 0
  2. 每次 GET/SET/DEL 操作时，顺带迁移 ht[0][rehashidx] 这一个 bucket
  3. rehashidx++，下次迁移下一个 bucket
  4. 全部迁移完成后，ht[1] 变成 ht[0]，rehashidx = -1
```

单次迁移一个 bucket 的开销约 1μs，对请求延迟影响可忽略不计。

这就是 Redis dict 最核心的设计——**两张哈希表 + 渐进式迁移**。

我当时觉得这个思路很优雅，但马上有了新问题：**两张表的数据结构长什么样？**

---

## 第一天：搞懂两张表——数据结构是怎么设计的？

### 我以为一张表就够了

我最开始以为，Redis 就是用了一个普通的哈希表结构，加了个 `rehashidx` 字段记录进度。

直到我打开 `dict.h`，看到了 `ht_table[2]`——两个数组指针。

我当时的反应是：**为什么要两个？一个不够吗？**

### 先推导，再看源码

既然要维护两张表，我需要什么字段？

```
推导过程：
  需要两张表 → 用数组 ht_table[2] 存
  每张表需要：数组指针 + 数组大小 + 已用槽数
  数组大小必须是 2 的幂（方便位运算取模）→ 存指数比存大小更省空间
  需要知道当前在迁移哪个 bucket → rehashidx
  需要知道是否在迁移中 → rehashidx == -1 表示未在迁移
```

现在看源码验证：

```c
// dict.h:76
// 解决什么问题：哈希表的顶层容器，维护两张表实现渐进式 rehash
typedef struct dict {
    dictType *type;          /* ★ 多态函数表：哈希函数、键比较、键值复制/释放
                              *   为什么用函数指针？Redis 的 dict 被多个模块复用
                              *   （主数据库、过期时间表、集群节点表等），
                              *   不同场景的 key 类型不同，需要不同的哈希/比较函数 */

    dictEntry **ht_table[2]; /* ★ 核心：两张哈希表的数组指针
                              *   ht_table[0]：当前使用的表
                              *   ht_table[1]：rehash 时的目标表
                              *   平时 ht_table[1] = NULL */

    unsigned long ht_used[2];/* ★ 两张表各自已存储的 entry 数量
                              *   ht_used[0] + ht_used[1] = 总 key 数 */

    long rehashidx;          /* ★ 渐进式 rehash 的进度指针
                              *   -1 = 未在 rehash
                              *   0,1,2,... = 正在迁移第 rehashidx 个 bucket */

    /* ★ 暂停 rehash 的计数器（正数=暂停，0=正常）
     *   场景：迭代器遍历时不能 rehash（会导致遍历结果不一致） */
    int16_t pauserehash;

    signed char ht_size_exp[2]; /* ★ 两张表的大小指数（size = 1 << exp）
                                 *   为什么存指数而不是大小？
                                 *   大小必须是 2 的幂，存指数只需 1 字节
                                 *   而存大小需要 8 字节（unsigned long） */
} dict;
```

**sizeof(dict) = 56 字节**（GDB 验证）。

### `dictEntry`：键值对节点

```c
// dict.h:47
// 解决什么问题：存储一个键值对，并通过 next 指针形成链表（拉链法解决哈希冲突）
typedef struct dictEntry {
    void *key;               /* ★ 键指针（指向 SDS 或其他对象） */

    union {
        void *val;           /* ★ 值指针（最常用） */
        uint64_t u64;        /* ★ 无符号整数值（过期时间用这个，避免额外分配内存） */
        int64_t s64;         /* ★ 有符号整数值 */
        double d;            /* ★ 浮点数值 */
    } v;                     /* ★ 联合体：4 种值类型共用 8 字节，节省内存 */

    struct dictEntry *next;  /* ★ 拉链法：指向同一 bucket 的下一个 entry */

    /* ★ metadata[]：可选的额外数据（大小由 dictType.dictEntryMetadataBytes 决定）
     *   集群模式下用于存储 LRU 信息，普通模式下大小为 0 */
    void *metadata[];
} dictEntry;
```

**sizeof(dictEntry) = 24 字节**（无 metadata）。

### 我当时没想到的：为什么 `v` 用联合体？

我最开始以为 `v` 就是一个 `void *val`，后来发现是联合体，有点困惑。

后来我明白了：Redis 的过期时间表（`db->expires`）存的是 key → 过期时间戳（uint64_t）。如果用 `void *val`，还要额外 malloc 一个 uint64_t，浪费内存。用联合体，直接把 uint64_t 塞进 `v.u64`，零额外分配。

### 一张图看清楚整体结构

```mermaid
classDiagram
    class dict {
        +dictType* type
        +dictEntry** ht_table[2]
        +unsigned long ht_used[2]
        +long rehashidx: -1=未rehash
        +int16_t pauserehash
        +signed char ht_size_exp[2]
        sizeof = 56字节
    }

    class dictEntry {
        +void* key
        +union v: val/u64/s64/d
        +dictEntry* next
        +void* metadata[]
        sizeof = 24字节(无metadata)
    }

    class dictType {
        +hashFunction()
        +keyDup()
        +valDup()
        +keyCompare()
        +keyDestructor()
        +valDestructor()
        +expandAllowed()
        +dictEntryMetadataBytes()
    }

    dict "1" --> "1" dictType : type
    dict "1" --> "N" dictEntry : ht_table[0][i]
    dict "1" --> "N" dictEntry : ht_table[1][i]
    dictEntry "1" --> "0..1" dictEntry : next链表
```

---

## 第二天：搞懂扩容触发——什么时候开始 rehash？

### 我以为负载因子超过 1 就扩容

我最开始以为，负载因子（`ht_used / ht_size`）超过 1 就扩容，很简单。

结果我去看 `_dictExpandIfNeeded()` 的源码，发现有两个阈值，而且还跟 BGSAVE 有关。

我当时完全没想到 BGSAVE 会影响扩容。

### 为什么 BGSAVE 期间阈值要提高到 5？

BGSAVE 会 fork 子进程，Linux 的 COW（写时复制）机制下，父进程修改内存会触发页面复制。

如果此时 rehash，大量内存页被修改，COW 开销剧增，可能导致内存使用量翻倍。

所以 BGSAVE 期间尽量不 rehash，阈值提高到 5——宁可链表长一点，也不要内存翻倍。

### 源码：`_dictExpandIfNeeded()`（`dict.c:1095`）

```c
// dict.c:1095
// 解决什么问题：每次插入后检查是否需要扩容，决定是否启动 rehash
static int _dictExpandIfNeeded(dict *d) {
    /* ★ 正在 rehash 中：不重复触发 */
    if (dictIsRehashing(d)) return DICT_OK;

    /* ★ 空表：初始化为最小大小（4个槽） */
    if (DICTHT_SIZE(d->ht_size_exp[0]) == 0)
        return dictExpand(d, DICT_HT_INITIAL_SIZE);  // ★ DICT_HT_INITIAL_SIZE = 4

    /* ★ 负载因子检查：
     *   条件1：ht_used[0] >= ht_size[0]（负载因子 >= 1）
     *   条件2：dict_can_resize（没有 BGSAVE/BGREWRITEAOF）
     *          OR 负载因子 >= dict_force_resize_ratio（= 5）
     *   设计决策：两个条件是 OR 关系，任一满足就扩容
     *   为什么 >= 1 就扩容？Redis 追求 O(1) 查找，负载因子 > 1 意味着平均链表长度 > 1 */
    if ((dict_can_resize == DICT_RESIZE_ENABLE &&
         d->ht_used[0] >= DICTHT_SIZE(d->ht_size_exp[0])) ||
        (dict_can_resize != DICT_RESIZE_FORBID &&
         d->ht_used[0] / DICTHT_SIZE(d->ht_size_exp[0]) > dict_force_resize_ratio))
    {
        /* ★ 扩容到 ht_used[0] * 2（下一个 >= 这个值的 2 的幂）
         *   为什么是 2 倍？均摊分析：每次扩容后，下次扩容前至少要插入 N/2 个 key
         *   这样每个 key 平均只触发 O(1) 次 rehash */
        if (dictTypeExpandAllowed(d))
            return dictExpand(d, d->ht_used[0] + 1);
    }
    return DICT_OK;
}
```

触发条件总结：

| 条件 | 触发动作 |
|------|---------|
| 负载因子 ≥ 1（且没有 BGSAVE/BGREWRITEAOF） | 扩容到 ht_used[0] * 2 |
| 负载因子 ≥ 5（有 BGSAVE/BGREWRITEAOF 时） | 强制扩容（避免内存过度浪费） |
| 负载因子 ≤ 0.1 | 缩容 |

---

## 第三天：搞懂渐进式迁移——`dictRehash()` 到底做了什么？

### 我踩的坑：以为迁移很简单

我第一次看 `dictRehash()` 的时候，以为就是：
1. 取 `ht_table[0][rehashidx]` 这个 bucket
2. 把链表里的每个 entry 重新哈希到 `ht_table[1]`
3. `rehashidx++`

结果我去看源码，发现有一个 `empty_visits = n * 10` 的限制，我完全没想到。

### 为什么需要 `empty_visits` 限制？

如果 `ht_table[0]` 很稀疏（大量空 bucket），不加限制的话，`dictRehash()` 可能要扫描几千个空 bucket 才能找到一个非空的，这段时间是纯 CPU 浪费，会阻塞请求。

`empty_visits = n * 10` 的意思是：最多访问 `n * 10` 个空 bucket 就返回，下次再继续。

### 源码：`dictRehash()`（`dict.c:195`）

```c
// dict.c:195
// 解决什么问题：将 ht_table[0] 中的 bucket 逐步迁移到 ht_table[1]
// 参数 n：本次最多迁移多少个非空 bucket
int dictRehash(dict *d, int n) {
    /* ★ 防止空 bucket 过多导致阻塞：最多访问 n*10 个空 bucket 就返回
     *   场景：如果 ht_table[0] 很稀疏（大量空 bucket），不加限制会扫描很久 */
    int empty_visits = n * 10;

    if (!dictIsRehashing(d)) return 0;  // ★ 未在 rehash，直接返回

    while (n-- && d->ht_used[0] != 0) {
        dictEntry *de, *nextde;

        /* ★ 跳过空 bucket：rehashidx 指向的 bucket 可能是 NULL */
        assert(DICTHT_SIZE(d->ht_size_exp[0]) > (unsigned long)d->rehashidx);
        while (d->ht_table[0][d->rehashidx] == NULL) {
            d->rehashidx++;
            if (--empty_visits == 0) return 1;  // ★ 空 bucket 太多，提前返回
        }

        /* ★ 迁移当前 bucket 的整条链表 */
        de = d->ht_table[0][d->rehashidx];
        while (de) {
            uint64_t h;
            nextde = de->next;

            /* ★ 重新计算在 ht_table[1] 中的位置
             *   为什么要重新计算？ht_table[1] 的大小不同，hash & (size-1) 结果不同 */
            h = dictHashKey(d, de->key) & DICTHT_SIZE_MASK(d->ht_size_exp[1]);

            /* ★ 头插法插入 ht_table[1]
             *   为什么用头插法？O(1)，不需要遍历链表找尾部 */
            de->next = d->ht_table[1][h];
            d->ht_table[1][h] = de;

            d->ht_used[0]--;
            d->ht_used[1]++;
            de = nextde;
        }
        d->ht_table[0][d->rehashidx] = NULL;  // ★ 清空已迁移的 bucket
        d->rehashidx++;                         // ★ 移动到下一个 bucket
    }

    /* ★ 检查是否迁移完成 */
    if (d->ht_used[0] == 0) {
        /* ★ 迁移完成：释放 ht_table[0]，ht_table[1] 升级为 ht_table[0] */
        zfree(d->ht_table[0]);
        d->ht_table[0] = d->ht_table[1];
        d->ht_used[0] = d->ht_used[1];
        d->ht_size_exp[0] = d->ht_size_exp[1];

        /* ★ 重置 ht_table[1] */
        d->ht_table[1] = NULL;
        d->ht_used[1] = 0;
        d->ht_size_exp[1] = -1;
        d->rehashidx = -1;  // ★ 标记 rehash 完成
        return 0;           // ★ 返回 0 表示迁移完成
    }

    return 1;  // ★ 返回 1 表示还有 bucket 未迁移
}
```

### 谁来调用 `dictRehash()`？两个触发点

这是我当时没想到的：`dictRehash()` 有两个调用方，不是只有 CRUD 操作。

```mermaid
flowchart LR
    A["每次 CRUD 操作\n（dictAdd/dictFind/dictDelete）"] --> B["_dictRehashStep(d, 1)\n迁移 1 个 bucket"]
    C["serverCron 每 1ms\nincrementallyRehash()"] --> D["dictRehashMilliseconds(d, 1ms)\n最多迁移 100 步"]
    B --> E["dictRehash(d, 1)"]
    D --> E
    E --> F{"ht_used[0] == 0?"}
    F -->|是| G["rehash 完成\nrehashidx = -1"]
    F -->|否| H["继续等待下次触发"]
```

**为什么需要两个触发点？**

- **CRUD 触发**：保证每次操作都推进 rehash，不会无限期拖延
- **serverCron 触发**：如果某段时间没有 CRUD（比如凌晨低峰期），serverCron 会主动推进，避免 rehash 永远完不成

我当时想：如果只有 CRUD 触发，那凌晨没有请求的时候，rehash 就永远卡在那里了。serverCron 的存在就是为了解决这个问题。

---

## 第四天：搞懂查找和插入——rehash 期间怎么操作两张表？

### 我以为查找只查一张表

我最开始以为，rehash 期间查找只查 `ht_table[0]`，因为新数据还没迁移完。

结果我去看 `dictFind()` 的源码，发现它查了两张表。

我当时的反应是：**为什么要查两张表？**

### 查找：先查 ht_table[0]，再查 ht_table[1]

rehash 期间，key 可能在 `ht_table[0]`（还没迁移），也可能在 `ht_table[1]`（已迁移）。

**规则**：先查 `ht_table[0]`，找不到再查 `ht_table[1]`。

```c
// dict.c:560
// 解决什么问题：在哈希表中查找 key，rehash 期间需要查两张表
dictEntry *dictFind(dict *d, const void *key) {
    dictEntry *he;
    uint64_t h, idx, table;

    if (dictSize(d) == 0) return NULL;  // ★ 空表直接返回

    /* ★ 如果正在 rehash，顺带迁移 1 个 bucket（均摊 rehash 开销） */
    if (dictIsRehashing(d)) _dictRehashStep(d);

    h = dictHashKey(d, key);  // ★ 计算哈希值

    /* ★ 查两张表：table=0 先查 ht_table[0]，table=1 再查 ht_table[1]
     *   如果未在 rehash，ht_table[1] 为空，table=1 的循环立即结束 */
    for (table = 0; table <= 1; table++) {
        idx = h & DICTHT_SIZE_MASK(d->ht_size_exp[table]);  // ★ 位运算取模
        he = d->ht_table[table][idx];

        /* ★ 遍历链表（拉链法） */
        while (he) {
            if (key == he->key || dictCompareKeys(d, key, he->key))
                return he;  // ★ 找到了
            he = he->next;
        }

        /* ★ 关键优化：如果未在 rehash，不需要查 ht_table[1]
         *   因为 ht_table[1] 此时为空（或未初始化） */
        if (!dictIsRehashing(d)) return NULL;
    }
    return NULL;
}
```

**我当时觉得最妙的一行**：`if (!dictIsRehashing(d)) return NULL;`

非 rehash 状态下，查完 `ht_table[0]` 就直接返回，不会去访问 `ht_table[1]`（NULL 指针）。这个判断让非 rehash 路径零额外开销。

### 插入：rehash 期间新 key 直接写 ht_table[1]

这是我当时没想到的设计。

如果新 key 写入 `ht_table[0]`，这个 key 之后还要被迁移到 `ht_table[1]`，多此一举。

**规则**：rehash 期间，新 key 直接写入 `ht_table[1]`。这样这个 key 就不需要再迁移了。

```c
// dict.c:1120
// 解决什么问题：找到 key 应该插入的 bucket 下标，同时检查 key 是否已存在
static long _dictKeyIndex(dict *d, const void *key, uint64_t hash, dictEntry **existing) {
    unsigned long idx, table;
    dictEntry *he;
    if (existing) *existing = NULL;

    /* ★ 检查是否需要扩容 */
    if (_dictExpandIfNeeded(d) == DICT_ERR) return -1;

    for (table = 0; table <= 1; table++) {
        idx = hash & DICTHT_SIZE_MASK(d->ht_size_exp[table]);

        /* ★ 检查 key 是否已存在（遍历链表） */
        he = d->ht_table[table][idx];
        while (he) {
            if (key == he->key || dictCompareKeys(d, key, he->key)) {
                if (existing) *existing = he;
                return -1;  // ★ key 已存在，返回 -1
            }
            he = he->next;
        }
        if (!dictIsRehashing(d)) break;  // ★ 未在 rehash：只查 ht_table[0]
    }

    /* ★ 关键：返回哪张表的下标？
     *   如果在 rehash：返回 ht_table[1] 的下标（新 key 直接写入目标表）
     *   如果未在 rehash：返回 ht_table[0] 的下标 */
    table = dictIsRehashing(d) ? 1 : 0;
    idx = hash & DICTHT_SIZE_MASK(d->ht_size_exp[table]);
    return idx;
}
```

---

## 第五天：把所有东西串起来——一次 SET 的完整旅程

### 我想搞清楚的问题

我想知道：当我执行 `SET mykey myvalue` 的时候，Redis 内部到底发生了什么？

### 完整流程

```
客户端发送 SET mykey myvalue

Step 1: processCommand → setCommand → dbAdd → dictAdd
        ↓
Step 2: dictAdd 调用 dictAddRaw(d, key, NULL)
        ↓
Step 3: dictAddRaw 内部：
        → 如果正在 rehash：_dictRehashStep(d) 迁移 1 个 bucket
        → 调用 _dictKeyIndex 找到插入位置
          - 如果在 rehash：返回 ht_table[1] 的下标
          - 如果未在 rehash：返回 ht_table[0] 的下标
        ↓
Step 4: zmalloc(sizeof(dictEntry)) 分配新节点
        → 头插法插入对应 bucket 的链表头部
        → ht_used[table]++
        ↓
Step 5: _dictExpandIfNeeded 检查负载因子
        → 如果 ht_used[0] >= ht_size[0]：
          dictExpand(d, ht_used[0] + 1)
          → 分配 ht_table[1]（大小 = 下一个 >= ht_used[0]*2 的 2 的幂）
          → rehashidx = 0（开始渐进式 rehash）
        ↓
Step 6: 返回，客户端收到 +OK

后台：
  每次 CRUD → _dictRehashStep → dictRehash(d, 1) → 迁移 1 个 bucket
  serverCron 每 1ms → dictRehashMilliseconds(d, 1) → 最多迁移 100 步
  直到 ht_used[0] == 0 → rehash 完成
```

### 验证：用 GDB 观察 rehashidx 变化

```gdb
# src/md/tmp-file/dict/verify_dict.gdb
break dictRehash
commands
  printf "rehashidx before = %ld, ht_used[0] = %lu\n", $rdi->rehashidx, $rdi->ht_used[0]
  continue
end
```

**验证结论**：
- rehash 未触发时：`rehashidx = -1`
- rehash 进行中：`rehashidx` 从 0 单调递增
- rehash 完成后：`rehashidx = -1`，`ht_used[1] = 0`

**sizeof 验证**：

```c
// 验证结果（GDB 实测）：
// sizeof(dict)      = 56 bytes  ✅
// sizeof(dictEntry) = 24 bytes  ✅（无 metadata）
// sizeof(dictType)  = 64 bytes  ✅
```

---

## 总结：三个最重要的设计决策

| 决策 | 原因 | 源码位置 |
|------|------|---------|
| 两张表 + rehashidx | 将扩容开销均摊到每次 CRUD，避免单次阻塞 | `dict.h:76` |
| rehash 期间新 key 写 ht_table[1] | 避免新 key 被重复迁移 | `_dictKeyIndex()` |
| BGSAVE 时阈值提高到 5 | 避免 COW 导致内存使用量翻倍 | `_dictExpandIfNeeded()` |

### 两个最容易忽略的细节

1. **`empty_visits = n * 10`**：防止稀疏哈希表中空 bucket 过多导致 `dictRehash()` 扫描时间过长
2. **`pauserehash`**：迭代器遍历时暂停 rehash，防止遍历结果不一致（漏 key 或重复 key）

### 想深入看源码？

- 完整数据结构字段分析（6项标准）→ [`dict-Complete.md`](./dict-Complete.md) 第2部分
- `dictScan()` 的 reverse binary iteration 算法 → `dict-Complete.md` 第3.4节
- GDB 验证数据（sizeof/offset/运行时 rehashidx）→ `dict-Complete.md` 第4部分
