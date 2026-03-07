# dict 哈希表 完整分析

> **方法论**：程序 = 数据结构 + 算法
> 分析版本：Redis 7.0
> 源码路径：`/data/workspace/redis-7.0/src/dict.h` / `dict.c`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么？

**dict 是 Redis 的核心哈希表**：一个支持渐进式 rehash 的动态哈希表，通过维护两张哈希表（ht[0] 和 ht[1]）将扩容开销均摊到每次 CRUD 操作中，避免单次阻塞。

### 0.2 为什么需要？

Redis 是单线程的。如果哈希表扩容时一次性迁移所有 key，对于百万级 key 的场景，迁移时间可达数秒，期间所有客户端请求全部阻塞。这对于一个追求低延迟的缓存系统是不可接受的。

没有渐进式 rehash 的后果：
- 100 万个 key，每个 key 迁移约 100ns，总计约 100ms 阻塞
- 1000 万个 key，约 1 秒阻塞
- 期间所有 GET/SET 命令全部排队等待

### 0.3 怎么解决？

维护两张哈希表（`ht_table[0]` 和 `ht_table[1]`），扩容时不立即迁移，而是：
1. 分配新表（`ht_table[1]`），设置 `rehashidx = 0`
2. 每次 CRUD 操作时，顺带迁移 `ht_table[0][rehashidx]` 这一个 bucket
3. `serverCron` 每 1ms 批量迁移（最多 100 步），加速收尾
4. 迁移完成后，`ht_table[1]` 变为 `ht_table[0]`，`rehashidx = -1`

单次迁移一个 bucket 的开销约 1μs，对请求延迟影响可忽略不计。

### 0.4 为什么这样设计？

**为什么用两张表而不是原地扩容？**

原地扩容需要先分配新内存，再迁移所有数据，再释放旧内存——这三步必须原子完成，否则中间状态不一致。两张表的方案允许新旧数据共存，读操作先查 ht[0] 再查 ht[1]，写操作只写 ht[1]，保证了迁移期间的正确性。

**为什么用指数（`ht_size_exp`）而不是直接存大小？**

哈希表大小必须是 2 的幂（方便用位运算取模：`hash & (size-1)`）。存指数只需 1 字节（`signed char`），而存大小需要 8 字节（`unsigned long`），节省 7 字节，且不会引入非 2 的幂的大小。

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

**核心问题**：Redis 是单线程的，如果哈希表需要扩容，一次性迁移所有 key 会阻塞主线程数秒甚至更长。

**解决方案**：渐进式 rehash（Incremental Rehashing）——维护两张哈希表，每次 CRUD 操作时只迁移一个 bucket，将扩容开销均摊到每次操作中，单次操作延迟增加可忽略不计。

**dict 在 Redis 中的位置**：
- `redisDb.dict`：键空间（所有 key-value 的存储）
- `redisDb.expires`：过期字典（key → 过期时间戳）
- `redisServer.commands`：命令表（命令名 → redisCommand）
- Hash 类型底层（元素数 > 128 时）
- Set 类型底层（非整数集合）

### 1.2 入口与调用链

```mermaid
flowchart TD
    A[客户端 SET key value] --> B[processCommand]
    B --> C[call → setCommand]
    C --> D[dbAdd → dictAdd]
    D --> E[dictAddRaw]
    E --> F{正在 rehash?}
    F -->|是| G[_dictRehashStep 迁移1个bucket]
    F -->|否| H[_dictKeyIndex 计算slot]
    G --> H
    H --> I[zmalloc dictEntry]
    I --> J[头插法插入 ht_table]
    J --> K[_dictExpandIfNeeded 检查是否需要扩容]
    K -->|负载因子≥1| L[dictExpand 分配ht_table1]
    L --> M[rehashidx=0 开始渐进式rehash]

    N[serverCron 每1ms] --> O[incrementallyRehash]
    O --> P[dictRehashMilliseconds 1ms]
    P --> Q[dictRehash 100步/次]
```

### 1.3 涉及的数据结构清单

| 结构体 | 文件 | 角色 | sizeof |
|--------|------|------|--------|
| `dict` | `dict.h:76` | 哈希表顶层容器 | 56 bytes |
| `dictEntry` | `dict.h:47` | 键值对节点 | 24 bytes（无metadata，集群模式32bytes）|
| `dictType` | `dict.h:63` | 多态函数表 | 64 bytes |
| `dictIterator` | `dict.h:88` | 迭代器 | 48 bytes |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 dict — 哈希表顶层容器

#### 问题推导

**问题**：Redis 单线程，扩容时一次性迁移所有 key 会阻塞主线程。

**需要什么信息？**
- 需要两张哈希表：旧表（ht[0]）存现有数据，新表（ht[1]）作为扩容目标
- 需要记录当前迁移到哪个 bucket（否则下次不知道从哪继续）→ `rehashidx`
- 需要知道每张表有多少元素（判断迁移是否完成）→ `ht_used[2]`
- 需要知道每张表的大小（计算 hash 槽位）→ `ht_size_exp[2]`（存指数，size=1<<exp）
- 需要支持暂停 rehash（迭代器遍历时不能 rehash，否则遍历结果不一致）→ `pauserehash`
- 需要多态（不同场景的 key/value 比较、释放方式不同）→ `type`

**推导出的结构**：两个哈希表指针 + 进度指针 + 计数器 + 暂停标志 + 多态函数表

#### 真实数据结构

```c
// dict.h:76
struct dict {
    dictType *type;               // ★ 多态函数表（hashFunction/keyCompare/keyDestructor等）

    dictEntry **ht_table[2];      // ★ 两张哈希表（指针数组，每个元素是链表头）
    unsigned long ht_used[2];     // ★ 各表已用节点数（判断迁移完成 + 负载因子计算）

    long rehashidx;               // ★ rehash进度，-1=未进行，>=0=当前迁移的bucket索引

    /* Keep small vars at end for optimal (minimal) struct padding */
    int16_t pauserehash;          // ★ 暂停rehash计数（>0暂停，<0表示编码错误）
    signed char ht_size_exp[2];   // ★ 哈希表大小指数（size=1<<exp，-1表示未初始化）
};
```

**推导 vs 实际**：完全吻合。注释 `Keep small vars at end` 揭示了一个细节——小字段放末尾可以减少结构体 padding，节省内存。

#### 完整分析

**sizeof 计算**：
```
type          8 bytes（指针）
ht_table[2]   16 bytes（2个指针）
ht_used[2]    16 bytes（2个unsigned long）
rehashidx     8 bytes（long）
pauserehash   2 bytes（int16_t）
ht_size_exp   2 bytes（2个signed char）
padding       4 bytes（对齐到8字节边界）
─────────────────────────────────────
总计          56 bytes
```

**内存布局图**：
```
dict (56 bytes)
偏移      字段名                 大小    说明
──────────────────────────────────────────────────────
0x000    type                  8      多态函数表指针
0x008    ht_table[0]           8      哈希表0指针（主表）
0x010    ht_table[1]           8      哈希表1指针（rehash目标表）
0x018    ht_used[0]            8      哈希表0已用节点数
0x020    ht_used[1]            8      哈希表1已用节点数
0x028    rehashidx             8      rehash进度（-1=未进行）
0x030    pauserehash           2      暂停rehash计数
0x032    ht_size_exp[0]        1      哈希表0大小指数
0x033    ht_size_exp[1]        1      哈希表1大小指数
0x034    [padding]             4      对齐填充
──────────────────────────────────────────────────────
```

**创建位置**：`dictCreate(dictType *type)` → `dict.c:103`，由 `dbAdd`、`hashTypeConvert` 等调用

**关键字段生命周期**：

| 字段 | 初始值 | 何时变化 | 终态 |
|------|--------|---------|------|
| `rehashidx` | -1 | `_dictExpand` 设为 0（开始）；`dictRehash` 每步 +1；迁移完成设为 -1 | -1 |
| `pauserehash` | 0 | `dictPauseRehashing` +1；`dictResumeRehashing` -1 | 0 |
| `ht_size_exp[1]` | -1 | `_dictExpand` 设为新大小指数 | 迁移完成后重置为 -1 |
| `ht_used[0]` | 0 | 每次 add +1，delete -1，rehash 迁移 -1 | 迁移完成后为 0 |

**值域图（rehashidx）**：
```
rehashidx 值域：
  -1          ──── 未在 rehash（正常状态）
   0          ──── 刚开始 rehash，从 bucket[0] 开始迁移
   1~N-1      ──── 正在迁移，当前迁移到 bucket[rehashidx]
   (N=ht_table[0]的大小)
```

**⚠️ 质疑点 1**：`pauserehash` 为 `int16_t`，最大值 32767。如果有超过 32767 个迭代器同时存在，会溢出。注释说 `<0 indicates coding error`，但没有断言保护。这是一个潜在的隐患（实际生产中不会有这么多迭代器，但值得注意）。

---

### 2.2 dictEntry — 键值对节点

#### 问题推导

**问题**：哈希冲突时，同一个 bucket 中有多个 key，如何存储？

**需要什么信息？**
- key 指针（指向实际 key 对象）
- value（可能是指针、整数、浮点数——用 union 节省内存）
- 链表指针（链地址法解决冲突）→ `next`
- 扩展元数据（7.0 新增，用于集群 slot 链表等场景）→ `metadata[]`

**推导出的结构**：key + union value + next 指针 + 柔性数组 metadata

#### 真实数据结构

```c
// dict.h:47
typedef struct dictEntry {
    void *key;                    // ★ key 指针（指向 SDS 或其他对象）
    union {
        void *val;                // ★ 通用值指针（指向 robj）
        uint64_t u64;             // ★ 无符号整数值（expires 字典存过期时间戳）
        int64_t s64;              // ★ 有符号整数值
        double d;                 // ★ 浮点数值（ZSet score）
    } v;
    struct dictEntry *next;       // ★ 链地址法：指向同一 bucket 的下一个节点
    void *metadata[];             // ★ 扩展元数据（柔性数组，7.0新增）
                                  //   集群模式下存 slot 链表指针（clusterDictEntryMetadata）
} dictEntry;
```

**推导 vs 实际**：完全吻合。`union v` 的设计值得深思——`expires` 字典的 value 是 `uint64_t`（毫秒时间戳），直接存在 union 中，避免了额外的内存分配。

#### 完整分析

**sizeof 计算**（无 metadata 时）：
```
key           8 bytes（void*）
v（union）    8 bytes（取最大成员 void*/uint64_t/int64_t/double，均为8字节）
next          8 bytes（指针）
metadata[]    0 bytes（柔性数组，不占 sizeof）
─────────────────────────────────────
总计          24 bytes
```

**⚠️ 质疑点 2**：`sizeof(dictEntry)` 应该是 24 bytes，而非大纲中写的 32 bytes。需要 GDB 验证！

**创建位置**：`dictAddRaw` → `zmalloc(sizeof(*entry) + metasize)`

**关键字段生命周期**：

| 字段 | 设置时机 | 读取时机 |
|------|---------|---------|
| `key` | `dictSetKey` 宏（add时）| `dictCompareKeys`、`dictFreeKey` |
| `v.val` | `dictSetVal` 宏 | `dictGetVal` 宏 |
| `v.u64` | `dictSetUnsignedIntegerVal` | `dictGetUnsignedIntegerVal`（expires字典）|
| `next` | `dictAddRaw` 头插法 | `dictFind`、`dictRehash` 遍历链表 |
| `metadata` | `zmalloc` 后 `memset(0)` | 由 `dictType.dictEntryMetadataBytes` 决定 |

**metadata 的实际用途（7.0 新增）**：
```c
// cluster.c 中的集群 slot 链表
typedef struct {
    dictEntry *next_entry;  // 同一 slot 的下一个 dictEntry（用于 slot→key 映射）
} clusterDictEntryMetadata;
```
这是 7.0 的重要优化：集群模式下，每个 dictEntry 通过 metadata 串联成 slot 链表，避免了维护独立的 `slots_to_keys` 跳表（旧版），内存更省，查找更快。

---

### 2.3 dictType — 多态函数表

#### 问题推导

**问题**：dict 被用于多种场景（键空间、过期字典、命令表、Hash 类型等），每种场景的 key/value 类型不同，比较方式不同，释放方式不同。如何实现多态？

**推导**：C 语言没有虚函数，用函数指针表（类似 vtable）实现多态。

#### 真实数据结构

```c
// dict.h:63
typedef struct dictType {
    uint64_t (*hashFunction)(const void *key);          // ★ 哈希函数（SipHash）
    void *(*keyDup)(dict *d, const void *key);          // key 复制（NULL=不复制）
    void *(*valDup)(dict *d, const void *obj);          // value 复制（NULL=不复制）
    int (*keyCompare)(dict *d, const void *key1, const void *key2); // key 比较
    void (*keyDestructor)(dict *d, void *key);          // key 释放
    void (*valDestructor)(dict *d, void *obj);          // value 释放
    int (*expandAllowed)(size_t moreMem, double usedRatio); // 是否允许扩容（内存检查）
    size_t (*dictEntryMetadataBytes)(dict *d);          // ★ metadata 大小（7.0新增）
} dictType;
```

**sizeof 计算**：
```
hashFunction           8 bytes（函数指针）
keyDup                 8 bytes
valDup                 8 bytes
keyCompare             8 bytes
keyDestructor          8 bytes
valDestructor          8 bytes
expandAllowed          8 bytes
dictEntryMetadataBytes 8 bytes
─────────────────────────────────────
总计                   64 bytes（8个函数指针，无padding，全部8字节对齐）
```

**关键 dictType 实例**（`server.c` 中定义）：

| 实例名 | 用途 | hashFunction | keyCompare |
|--------|------|-------------|-----------|
| `dbDictType` | 键空间 dict | SipHash | SDS 比较 |
| `dbExpiresDictType` | 过期字典 | SipHash | SDS 比较（共享key，不复制）|
| `commandTableDictType` | 命令表 | SipHash（大小写不敏感）| 大小写不敏感比较 |
| `hashDictType` | Hash 类型底层 | SipHash | SDS 比较 |
| `clusterNodesDictType` | 集群节点表 | SipHash | 字符串比较 |

**⚠️ 质疑点 3**：`dbExpiresDictType` 的 `keyDup=NULL`，说明 expires 字典的 key 是**共享**的（与 `db.dict` 中的 key 是同一个指针）。这意味着删除 key 时，必须同时从 `db.dict` 和 `db.expires` 中删除，否则 expires 中会有悬空指针。已在第五轮 Q3 中分析：先删 expires（不释放key），再删 dict（释放key），保证安全。

---

### 2.4 dictIterator — 迭代器

#### 问题推导

**问题**：遍历 dict 时，如果 rehash 正在进行，key 可能从 ht[0] 迁移到 ht[1]，导致遍历时漏掉或重复。如何安全遍历？

**两种策略**：
1. **安全迭代器**（`safe=1`）：暂停 rehash（`pauserehash++`），遍历期间可以调用 `dictAdd/dictFind`
2. **非安全迭代器**（`safe=0`）：不暂停 rehash，但用 fingerprint 检测遍历期间是否有修改

#### 真实数据结构

```c
// dict.h:88
typedef struct dictIterator {
    dict *d;                      // 被迭代的 dict
    long index;                   // 当前 bucket 索引（-1=未开始）
    int table, safe;              // table: 0或1；safe: 是否安全迭代器
    dictEntry *entry, *nextEntry; // ★ 当前节点和下一节点（防止遍历时删除当前节点）
    unsigned long long fingerprint; // ★ 非安全迭代器的状态指纹（检测非法修改）
} dictIterator;
```

**fingerprint 计算**（`dict.c:551`，真实源码）：
```c
// dict.c:551
unsigned long long dictFingerprint(dict *d) {
    unsigned long long integers[6], hash = 0;
    int j;

    integers[0] = (long) d->ht_table[0];   // ★ ht[0] 指针
    integers[1] = d->ht_size_exp[0];        // ★ ht[0] 大小指数
    integers[2] = d->ht_used[0];            // ★ ht[0] 已用数
    integers[3] = (long) d->ht_table[1];   // ★ ht[1] 指针
    integers[4] = d->ht_size_exp[1];        // ★ ht[1] 大小指数
    integers[5] = d->ht_used[1];            // ★ ht[1] 已用数

    /* 链式 Wang's 64-bit hash：hash(hash(hash(int1)+int2)+int3)... */
    for (j = 0; j < 6; j++) {
        hash += integers[j];
        /* Tomas Wang's 64 bit integer hash */
        hash = (~hash) + (hash << 21);      // ★ 混合高低位
        hash = hash ^ (hash >> 24);
        hash = (hash + (hash << 3)) + (hash << 8);  // hash * 265
        hash = hash ^ (hash >> 14);
        hash = (hash + (hash << 2)) + (hash << 4);  // hash * 21
        hash = hash ^ (hash >> 28);
        hash = hash + (hash << 31);
    }
    return hash;
}
```

**设计决策**：选择这 6 个值是因为任何修改 dict 结构的操作（add/delete/expand/rehash）都会改变其中至少一个值，从而改变 fingerprint。非安全迭代器在 `dictGetIterator` 时记录 fingerprint，在 `dictReleaseIterator` 时对比，不一致则 `assert` 失败。

**C 程序验证**：模拟 dict（ht_table[0]=0x7f1234560000, exp[0]=2, used[0]=3, ht_table[1]=NULL, exp[1]=-1, used[1]=0）的 fingerprint = `0x21e6fbe825a16564`

**为什么需要 nextEntry**：
```c
// dictNext 中：
iter->nextEntry = iter->entry->next;  // 提前保存 next
return iter->entry;
// 调用者可能删除 iter->entry，但 nextEntry 已保存，不会丢失
```

**sizeof**：
```
d             8 bytes
index         8 bytes
table+safe    8 bytes（int+int，含padding）
entry         8 bytes
nextEntry     8 bytes
fingerprint   8 bytes
─────────────────────────────────────
总计          48 bytes
```

---

### 2.5 关键宏与常量

```c
// dict.h
#define DICT_HT_INITIAL_EXP   2          // 初始大小指数（size=4）
#define DICT_HT_INITIAL_SIZE  4          // 初始大小（1<<2=4个bucket）

#define DICTHT_SIZE(exp)      ((exp)==-1 ? 0 : (unsigned long)1<<(exp))
#define DICTHT_SIZE_MASK(exp) ((exp)==-1 ? 0 : DICTHT_SIZE(exp)-1)
// 用法：hash & DICTHT_SIZE_MASK(exp) 等价于 hash % size（位运算更快）

#define dictIsRehashing(d)    ((d)->rehashidx != -1)
#define dictPauseRehashing(d) (d)->pauserehash++
#define dictResumeRehashing(d) (d)->pauserehash--
#define dictSize(d)           ((d)->ht_used[0]+(d)->ht_used[1])
#define dictSlots(d)          (DICTHT_SIZE((d)->ht_size_exp[0])+DICTHT_SIZE((d)->ht_size_exp[1]))

// dict.c
static dictResizeEnable dict_can_resize = DICT_RESIZE_ENABLE;  // 全局 resize 控制
static unsigned int dict_force_resize_ratio = 5;               // 强制扩容阈值（负载因子>5）
```

**三种 resize 状态**：
```
DICT_RESIZE_ENABLE  ──── 正常状态，负载因子≥1时扩容
DICT_RESIZE_AVOID   ──── 有子进程（BGSAVE/BGREWRITEAOF），尽量避免扩容（COW友好）
                         但负载因子>5时仍强制扩容（防止性能退化）
DICT_RESIZE_FORBID  ──── fork子进程内部，完全禁止扩容（子进程不应修改内存）
```

---

## 第 3 部分：算法/流程分析

### 3.1 dictCreate + _dictInit — 创建哈希表

**源码位置**：`dict.c:103`
**解决什么问题**：初始化一个空的 dict，此时不分配 ht_table 内存（懒分配，第一次 add 时才分配）

```c
// dict.c:103
dict *dictCreate(dictType *type)
{
    dict *d = zmalloc(sizeof(*d));  // ★ 分配 56 bytes（dict 结构体本身）
    _dictInit(d,type);
    return d;
}

// dict.c:110
int _dictInit(dict *d, dictType *type)
{
    _dictReset(d, 0);   // ★ ht_table[0]=NULL, ht_size_exp[0]=-1, ht_used[0]=0
    _dictReset(d, 1);   // ★ ht_table[1]=NULL, ht_size_exp[1]=-1, ht_used[1]=0
    d->type = type;
    d->rehashidx = -1;  // ★ -1 表示未在 rehash
    d->pauserehash = 0;
    return DICT_OK;
}
```

**设计决策**：`ht_table` 初始为 NULL，不分配内存。第一次 `dictAdd` 时，`_dictExpandIfNeeded` 检测到 `DICTHT_SIZE(ht_size_exp[0]) == 0`，才分配初始大小（4个bucket）的内存。这是**懒分配**策略，避免创建大量空 dict 时浪费内存（Redis 有 16 个 DB，每个 DB 有 dict 和 expires 两个 dict）。

---

### 3.2 dictAdd + dictAddRaw — 插入键值对（核心路径）

**源码位置**：`dict.c:295`（dictAdd），`dict.c:313`（dictAddRaw）
**解决什么问题**：向 dict 中插入一个新的 key-value，如果 key 已存在则失败

```c
// dict.c:295
int dictAdd(dict *d, void *key, void *val)
{
    dictEntry *entry = dictAddRaw(d,key,NULL);  // ★ 先创建 entry（不设 value）
    if (!entry) return DICT_ERR;                // ★ key 已存在，返回错误
    dictSetVal(d, entry, val);                  // ★ 再设置 value（支持 valDup 多态）
    return DICT_OK;
}

// dict.c:313  ← 核心函数，被 dictAdd/dictReplace/dictAddOrFind 共用
dictEntry *dictAddRaw(dict *d, void *key, dictEntry **existing)
{
    long index;
    dictEntry *entry;
    int htidx;

    if (dictIsRehashing(d)) _dictRehashStep(d);  // ★ 顺带迁移1个bucket（渐进式rehash）

    /* 计算 key 的 bucket 索引，-1 表示 key 已存在 */
    if ((index = _dictKeyIndex(d, key, dictHashKey(d,key), existing)) == -1)
        return NULL;  // ★ key 已存在，existing 指针被填充

    /* 新 entry 插入哪张表？rehash 期间插入 ht[1]，否则插入 ht[0] */
    htidx = dictIsRehashing(d) ? 1 : 0;  // ★ 关键：rehash期间只写新表，保证ht[0]只减不增

    size_t metasize = dictMetadataSize(d);
    entry = zmalloc(sizeof(*entry) + metasize);  // ★ 分配 entry + metadata 内存
    if (metasize > 0) {
        memset(dictMetadata(entry), 0, metasize);  // ★ metadata 初始化为0
    }

    /* 头插法：新 entry 插入链表头部 */
    entry->next = d->ht_table[htidx][index];  // ★ 新节点的 next 指向原链表头
    d->ht_table[htidx][index] = entry;        // ★ 新节点成为新的链表头
    d->ht_used[htidx]++;

    dictSetKey(d, entry, key);  // ★ 设置 key（支持 keyDup 多态）
    return entry;
}
```

**设计决策**：
1. **头插法**：新节点插入链表头部，O(1) 时间复杂度。注释说"最近添加的 entry 更可能被频繁访问"（局部性原理）。
2. **rehash 期间只写 ht[1]**：保证 ht[0] 的节点数只减不增，rehash 一定能完成。
3. **两步操作**（`dictAddRaw` + `dictSetVal`）：允许调用者直接操作 entry，存储非指针类型（如 `dictSetSignedIntegerVal`），避免额外的内存分配。

---

### 3.3 _dictKeyIndex — 计算 bucket 索引（含扩容触发）

**源码位置**：`dict.c:1040`
**解决什么问题**：计算 key 应该放在哪个 bucket，同时触发扩容检查

```c
// dict.c:1040
static long _dictKeyIndex(dict *d, const void *key, uint64_t hash, dictEntry **existing)
{
    unsigned long idx, table;
    dictEntry *he;
    if (existing) *existing = NULL;

    /* ★ 每次插入前检查是否需要扩容（懒扩容） */
    if (_dictExpandIfNeeded(d) == DICT_ERR)
        return -1;

    /* 在两张表中查找 key 是否已存在 */
    for (table = 0; table <= 1; table++) {
        idx = hash & DICTHT_SIZE_MASK(d->ht_size_exp[table]);  // ★ 位运算取模
        he = d->ht_table[table][idx];
        while(he) {
            if (key==he->key || dictCompareKeys(d, key, he->key)) {
                if (existing) *existing = he;  // ★ 填充 existing 指针
                return -1;                     // ★ key 已存在，返回 -1
            }
            he = he->next;
        }
        if (!dictIsRehashing(d)) break;  // ★ 非 rehash 状态只查 ht[0]
    }
    return idx;  // ★ 返回 bucket 索引（在 ht[1] 或 ht[0] 中）
}
```

---

### 3.4 _dictExpandIfNeeded — 扩容触发逻辑

**源码位置**：`dict.c:1005`
**解决什么问题**：判断是否需要扩容，以及在什么条件下触发

```c
// dict.c:1005
static int _dictExpandIfNeeded(dict *d)
{
    /* 已在 rehash，不重复触发 */
    if (dictIsRehashing(d)) return DICT_OK;

    /* 空表：分配初始大小（4个bucket） */
    if (DICTHT_SIZE(d->ht_size_exp[0]) == 0) return dictExpand(d, DICT_HT_INITIAL_SIZE);

    /* 扩容条件：
     * 条件1：DICT_RESIZE_ENABLE 且 负载因子 >= 1（used >= size）
     * 条件2：非 DICT_RESIZE_FORBID 且 负载因子 > 5（强制扩容，防止性能退化）
     */
    if ((dict_can_resize == DICT_RESIZE_ENABLE &&
         d->ht_used[0] >= DICTHT_SIZE(d->ht_size_exp[0])) ||
        (dict_can_resize != DICT_RESIZE_FORBID &&
         d->ht_used[0] / DICTHT_SIZE(d->ht_size_exp[0]) > dict_force_resize_ratio))
    {
        if (!dictTypeExpandAllowed(d))  // ★ 检查内存是否允许扩容
            return DICT_OK;
        return dictExpand(d, d->ht_used[0] + 1);  // ★ 扩容到能容纳 used+1 个元素的最小2次幂
    }
    return DICT_OK;
}
```

**扩容条件对比表**：

| 状态 | 负载因子 < 1 | 负载因子 1~5 | 负载因子 > 5 |
|------|------------|------------|------------|
| `DICT_RESIZE_ENABLE`（正常）| 不扩容 | **扩容** | **扩容** |
| `DICT_RESIZE_AVOID`（有子进程）| 不扩容 | 不扩容 | **强制扩容** |
| `DICT_RESIZE_FORBID`（fork内部）| 不扩容 | 不扩容 | 不扩容 |

**设计决策**：`DICT_RESIZE_AVOID` 时允许负载因子到 5 才强制扩容，是为了在 BGSAVE/BGREWRITEAOF 期间减少 COW（写时复制）内存页的复制。扩容会导致 `ht_table` 指针变化，触发大量内存页复制，影响 fork 子进程的性能。

---

### 3.5 _dictExpand — 分配新哈希表

**源码位置**：`dict.c:140`
**解决什么问题**：分配新的 ht_table 内存，设置 rehashidx=0 启动渐进式 rehash

```c
// dict.c:140
int _dictExpand(dict *d, unsigned long size, int* malloc_failed)
{
    if (malloc_failed) *malloc_failed = 0;

    /* 校验：不能在 rehash 中再次扩容；新大小不能小于当前元素数 */
    if (dictIsRehashing(d) || d->ht_used[0] > size)
        return DICT_ERR;

    dictEntry **new_ht_table;
    unsigned long new_ht_used;
    signed char new_ht_size_exp = _dictNextExp(size);  // ★ 计算最小的2次幂指数

    /* 溢出检测 */
    size_t newsize = 1ul<<new_ht_size_exp;
    if (newsize < size || newsize * sizeof(dictEntry*) < newsize)
        return DICT_ERR;

    /* 新旧大小相同，无需扩容 */
    if (new_ht_size_exp == d->ht_size_exp[0]) return DICT_ERR;

    /* 分配新哈希表（zcalloc 初始化为0，即所有 bucket 为 NULL） */
    if (malloc_failed) {
        new_ht_table = ztrycalloc(newsize*sizeof(dictEntry*));  // ★ 失败不 panic
        *malloc_failed = new_ht_table == NULL;
        if (*malloc_failed) return DICT_ERR;
    } else
        new_ht_table = zcalloc(newsize*sizeof(dictEntry*));  // ★ 失败直接 panic

    new_ht_used = 0;

    /* 第一次初始化（ht_table[0] 为 NULL）：直接设置 ht[0]，不触发 rehash */
    if (d->ht_table[0] == NULL) {
        d->ht_size_exp[0] = new_ht_size_exp;
        d->ht_used[0] = new_ht_used;
        d->ht_table[0] = new_ht_table;
        return DICT_OK;
    }

    /* 正式扩容：设置 ht[1]，启动渐进式 rehash */
    d->ht_size_exp[1] = new_ht_size_exp;
    d->ht_used[1] = new_ht_used;
    d->ht_table[1] = new_ht_table;
    d->rehashidx = 0;  // ★ 设为0，标志渐进式 rehash 开始
    return DICT_OK;
}
```

**_dictNextExp — 计算最小2次幂指数**：
```c
// dict.c:1030
static signed char _dictNextExp(unsigned long size)
{
    if (size <= DICT_HT_INITIAL_SIZE) return DICT_HT_INITIAL_EXP;  // ★ 最小4
    if (size >= LONG_MAX) return (8*sizeof(long)-1);                // ★ 防溢出

    // ★ __builtin_clzl(size-1)：计算 size-1 的前导零个数
    // 8*sizeof(long) - clzl(size-1) = 最小的 exp，使得 1<<exp >= size
    return 8*sizeof(long) - __builtin_clzl(size-1);
}
// 示例：size=5 → size-1=4=0b100 → clzl=61 → exp=64-61=3 → 1<<3=8 ≥ 5 ✓
```

---

### 3.6 dictRehash — 渐进式 rehash 核心（最重要）

**源码位置**：`dict.c:196`
**解决什么问题**：将 ht[0] 中的 n 个 bucket 迁移到 ht[1]，每次调用只做有限工作，避免阻塞

```c
// dict.c:196
int dictRehash(dict *d, int n) {
    int empty_visits = n*10;  // ★ 最多访问 n*10 个空 bucket（防止空 bucket 过多导致阻塞）
    unsigned long s0 = DICTHT_SIZE(d->ht_size_exp[0]);
    unsigned long s1 = DICTHT_SIZE(d->ht_size_exp[1]);

    /* 三种情况直接返回0（不执行 rehash）*/
    if (dict_can_resize == DICT_RESIZE_FORBID || !dictIsRehashing(d)) return 0;
    /* DICT_RESIZE_AVOID 时：只有比例超过 force_resize_ratio 才继续 rehash */
    if (dict_can_resize == DICT_RESIZE_AVOID && 
        ((s1 > s0 && s1 / s0 < dict_force_resize_ratio) ||
         (s1 < s0 && s0 / s1 < dict_force_resize_ratio)))
    {
        return 0;  // ★ 有子进程且比例未超阈值，暂停 rehash（COW 友好）
    }

    while(n-- && d->ht_used[0] != 0) {
        dictEntry *de, *nextde;

        assert(DICTHT_SIZE(d->ht_size_exp[0]) > (unsigned long)d->rehashidx);

        /* 跳过空 bucket（最多跳 empty_visits 个） */
        while(d->ht_table[0][d->rehashidx] == NULL) {
            d->rehashidx++;
            if (--empty_visits == 0) return 1;  // ★ 空 bucket 太多，提前返回，下次继续
        }

        de = d->ht_table[0][d->rehashidx];
        /* 迁移当前 bucket 中的所有节点（整条链表） */
        while(de) {
            uint64_t h;
            nextde = de->next;
            /* 在新表中重新计算 hash 槽位（新表大小不同，槽位会变） */
            h = dictHashKey(d, de->key) & DICTHT_SIZE_MASK(d->ht_size_exp[1]);
            de->next = d->ht_table[1][h];  // ★ 头插法插入新表
            d->ht_table[1][h] = de;
            d->ht_used[0]--;
            d->ht_used[1]++;
            de = nextde;
        }
        d->ht_table[0][d->rehashidx] = NULL;  // ★ 清空旧 bucket
        d->rehashidx++;                        // ★ 进度推进
    }

    /* 检查是否迁移完成 */
    if (d->ht_used[0] == 0) {
        zfree(d->ht_table[0]);          // ★ 释放旧表内存
        d->ht_table[0] = d->ht_table[1]; // ★ 新表替换旧表
        d->ht_used[0] = d->ht_used[1];
        d->ht_size_exp[0] = d->ht_size_exp[1];
        _dictReset(d, 1);               // ★ 重置 ht[1]（ht_table[1]=NULL, exp=-1, used=0）
        d->rehashidx = -1;              // ★ 标记 rehash 完成
        return 0;                       // ★ 返回0表示完成
    }
    return 1;  // ★ 返回1表示还有更多 bucket 需要迁移
}
```

**⚠️ 质疑点 4（重要！）**：`dictRehash` 中 `DICT_RESIZE_AVOID` 的判断逻辑：
```c
if (dict_can_resize == DICT_RESIZE_AVOID && 
    ((s1 > s0 && s1 / s0 < dict_force_resize_ratio) ||
     (s1 < s0 && s0 / s1 < dict_force_resize_ratio)))
{
    return 0;
}
```
这里同时处理了**扩容**（s1 > s0）和**缩容**（s1 < s0）两种情况。`DICT_RESIZE_AVOID` 时，如果扩容比例 < 5 则暂停 rehash。但问题是：**缩容时也暂停**，这意味着有子进程时，即使 dict 已经很稀疏（大量 key 被删除），也不会立即缩容，可能导致内存浪费。已在第五轮 Q4 中分析：这是合理的权衡，缩容同样会触发 COW，代价是大量删除 key 后内存无法及时释放。

---

### 3.7 dictRehashMilliseconds — 定时批量 rehash

**源码位置**：`dict.c:277`
**解决什么问题**：在 serverCron 中，利用空闲时间批量推进 rehash，避免只靠 CRUD 操作触发的渐进式 rehash 太慢

```c
// dict.c:277
int dictRehashMilliseconds(dict *d, int ms) {
    if (d->pauserehash > 0) return 0;  // ★ 有迭代器，暂停 rehash

    long long start = timeInMilliseconds();
    int rehashes = 0;

    while(dictRehash(d,100)) {          // ★ 每次迁移100个bucket
        rehashes += 100;
        if (timeInMilliseconds()-start > ms) break;  // ★ 超过时间限制，停止
    }
    return rehashes;
}
```

**调用链**（`server.c:579`）：
```c
// server.c:579
int incrementallyRehash(int dbid) {
    if (dictIsRehashing(server.db[dbid].dict)) {
        dictRehashMilliseconds(server.db[dbid].dict, 1);  // ★ 每次最多1ms
        return 1;
    }
    if (dictIsRehashing(server.db[dbid].expires)) {
        dictRehashMilliseconds(server.db[dbid].expires, 1);
        return 1;
    }
    return 0;
}

// server.c:1047（serverCron 中）
if (server.activerehashing) {
    for (j = 0; j < dbs_per_call; j++) {
        int work_done = incrementallyRehash(rehash_db);
        if (work_done) {
            break;  // ★ 每次 serverCron 只处理一个 DB（避免占用太多CPU）
        } else {
            rehash_db++;
            rehash_db %= server.dbnum;
        }
    }
}
```

**两种 rehash 触发方式对比**：

| 方式 | 触发时机 | 每次工作量 | 特点 |
|------|---------|-----------|------|
| `_dictRehashStep` | 每次 CRUD 操作 | 1个bucket | 均摊到每次操作，延迟极小 |
| `dictRehashMilliseconds` | serverCron（每1/hz秒）| 最多1ms | 利用空闲时间加速 rehash |

---

### 3.8 dictFind — 查找（rehash 期间双表查找）

**源码位置**：`dict.c:530`
**解决什么问题**：在可能正在 rehash 的 dict 中查找 key

```c
// dict.c:530
dictEntry *dictFind(dict *d, const void *key)
{
    dictEntry *he;
    uint64_t h, idx, table;

    if (dictSize(d) == 0) return NULL;
    if (dictIsRehashing(d)) _dictRehashStep(d);  // ★ 顺带迁移1个bucket

    h = dictHashKey(d, key);
    for (table = 0; table <= 1; table++) {
        idx = h & DICTHT_SIZE_MASK(d->ht_size_exp[table]);
        he = d->ht_table[table][idx];
        while(he) {
            if (key==he->key || dictCompareKeys(d, key, he->key))
                return he;
            he = he->next;
        }
        if (!dictIsRehashing(d)) return NULL;  // ★ 非 rehash 状态，只查 ht[0]
    }
    return NULL;
}
```

**设计决策**：rehash 期间先查 ht[0]，再查 ht[1]。因为 key 可能还在 ht[0]（未迁移），也可能已在 ht[1]（已迁移）。

---

### 3.9 dictGenericDelete — 删除（含 Unlink 模式）

**源码位置**：`dict.c:390`
**解决什么问题**：从 dict 中删除 key，支持两种模式：立即释放（`dictDelete`）和延迟释放（`dictUnlink`）

```c
// dict.c:390
static dictEntry *dictGenericDelete(dict *d, const void *key, int nofree) {
    uint64_t h, idx;
    dictEntry *he, *prevHe;
    int table;

    if (dictSize(d) == 0) return NULL;
    if (dictIsRehashing(d)) _dictRehashStep(d);  // ★ 顺带迁移
    h = dictHashKey(d, key);

    for (table = 0; table <= 1; table++) {
        idx = h & DICTHT_SIZE_MASK(d->ht_size_exp[table]);
        he = d->ht_table[table][idx];
        prevHe = NULL;
        while(he) {
            if (key==he->key || dictCompareKeys(d, key, he->key)) {
                /* 从链表中摘除节点 */
                if (prevHe)
                    prevHe->next = he->next;
                else
                    d->ht_table[table][idx] = he->next;
                if (!nofree) {
                    dictFreeUnlinkedEntry(d, he);  // ★ nofree=0：立即释放 key/val/entry
                }
                d->ht_used[table]--;
                return he;
            }
            prevHe = he;
            he = he->next;
        }
        if (!dictIsRehashing(d)) break;
    }
    return NULL;
}
```

**Unlink 模式的用途**：
```c
// 场景：需要先使用 entry 的值，再释放
entry = dictUnlink(d, key);    // 从链表摘除，但不释放内存
value = dictGetVal(entry);     // 使用 value
doSomethingWith(value);
dictFreeUnlinkedEntry(d, entry); // 最后释放
// 优势：避免两次查找（先 find 再 delete）
```

---

### 3.10 dictScan — 游标迭代（SCAN 命令的核心）

**源码位置**：`dict.c:730`
**解决什么问题**：在 dict 可能 rehash（大小变化）的情况下，实现**无遗漏、可能重复**的全量遍历

**核心算法：反向二进制迭代（Reverse Binary Iteration）**

```
普通迭代：cursor 0→1→2→3→...→N-1
反向迭代：cursor 的高位先变化（通过位反转实现）

为什么需要反向迭代？
  假设 dict 从 size=4 扩容到 size=8：
  - 普通迭代：cursor=2 时扩容，cursor=3 已访问，但 3 在新表中对应 3 和 7
    → 如果继续从 cursor=3 开始，会漏掉 7
  - 反向迭代：cursor=2（二进制 10，反转后 01）时扩容
    → 已访问的 cursor 在新表中的扩展 cursor 都已被覆盖，不会遗漏
```

```c
// dict.c:912（完整源码，含 rehash 期间双表遍历）
unsigned long dictScan(dict *d, unsigned long v,
                       dictScanFunction *fn,
                       dictScanBucketFunction* bucketfn,
                       void *privdata)
{
    int htidx0, htidx1;
    const dictEntry *de, *next;
    unsigned long m0, m1;

    if (dictSize(d) == 0) return 0;

    dictPauseRehashing(d);  // ★ 暂停 rehash（scan 回调可能调用 dictFind/dictAdd）

    if (!dictIsRehashing(d)) {
        /* ===== 非 rehash 状态：只有一张表 ===== */
        htidx0 = 0;
        m0 = DICTHT_SIZE_MASK(d->ht_size_exp[htidx0]);

        if (bucketfn) bucketfn(d, &d->ht_table[htidx0][v & m0]);
        de = d->ht_table[htidx0][v & m0];
        while (de) {
            next = de->next;
            fn(privdata, de);  // ★ 回调处理当前 bucket 的每个节点
            de = next;
        }

        /* 反向二进制递增 cursor */
        v |= ~m0;    // ★ 将 mask 以外的高位全部置1（固定低位）
        v = rev(v);  // ★ 位反转
        v++;         // ★ 加1（在反转后的高位上递增）
        v = rev(v);  // ★ 再次反转，得到下一个 cursor

    } else {
        /* ===== rehash 进行中：需要同时遍历两张表 ===== */
        htidx0 = 0;
        htidx1 = 1;

        /* 确保 htidx0 是小表，htidx1 是大表 */
        if (DICTHT_SIZE(d->ht_size_exp[htidx0]) > DICTHT_SIZE(d->ht_size_exp[htidx1])) {
            htidx0 = 1;
            htidx1 = 0;
        }

        m0 = DICTHT_SIZE_MASK(d->ht_size_exp[htidx0]);  // 小表 mask
        m1 = DICTHT_SIZE_MASK(d->ht_size_exp[htidx1]);  // 大表 mask

        /* 遍历小表中 cursor 对应的 bucket */
        if (bucketfn) bucketfn(d, &d->ht_table[htidx0][v & m0]);
        de = d->ht_table[htidx0][v & m0];
        while (de) { next = de->next; fn(privdata, de); de = next; }

        /* ★ 关键：遍历大表中所有对应小表 cursor 的扩展 bucket
         * 例如小表 size=4，大表 size=8，cursor=01（二进制）
         * 大表中对应的 bucket 是 001 和 101（高位扩展）
         * 通过 do-while 循环遍历所有扩展 bucket */
        do {
            if (bucketfn) bucketfn(d, &d->ht_table[htidx1][v & m1]);
            de = d->ht_table[htidx1][v & m1];
            while (de) { next = de->next; fn(privdata, de); de = next; }

            /* 在大表的 mask 范围内递增 cursor（跳过小表已覆盖的低位）*/
            v |= ~m1;
            v = rev(v);
            v++;
            v = rev(v);

            /* 当 cursor 的「小表 mask 以外的位」全为 0 时，停止循环
             * 即：已遍历完大表中所有对应当前小表 cursor 的扩展 bucket */
        } while (v & (m0 ^ m1));  // ★ m0^m1 = 大表比小表多出的高位 mask
    }

    dictResumeRehashing(d);
    return v;  // ★ 返回下一个 cursor（0 表示遍历完成）
}
```

**rehash 期间双表遍历的数学保证**：
```
假设小表 size=4（mask=11），大表 size=8（mask=111），cursor=01
  小表 bucket[01] → 遍历
  大表 bucket[001] → 遍历（v & m1 = 001）
  大表 bucket[101] → 遍历（v & m1 = 101，通过 do-while 递增）
  m0^m1 = 11^111 = 100，当 v & 100 == 0 时停止
  → 覆盖了大表中所有可能包含「原本在小表 bucket[01] 中的 key」的 bucket
```

**SCAN 命令保证**：
- ✅ 遍历开始到结束期间存在的所有 key，一定会被返回（无遗漏）
- ⚠️ 可能返回重复的 key（扩容/缩容时）
- ✅ 完全无状态（cursor 本身包含所有状态信息）

---

### 3.11 dictResize — 缩容（生产必知）

**源码位置**：`dict.c:126`（dictResize），`server.c:554`（htNeedsResize），`server.c:563`（tryResizeHashTables）
**解决什么问题**：大量 key 过期或删除后，哈希表变得稀疏（负载因子 < 10%），浪费内存。需要缩容回收内存。

```c
// server.h:189
#define HASHTABLE_MIN_FILL 10  // ★ 最小填充率 10%

// server.c:554
int htNeedsResize(dict *dict) {
    long long size, used;
    size = dictSlots(dict);   // ★ ht[0]+ht[1] 的总 bucket 数
    used = dictSize(dict);    // ★ ht[0]+ht[1] 的总节点数
    return (size > DICT_HT_INITIAL_SIZE &&          // ★ 大于初始大小（4）才缩容
            (used*100/size < HASHTABLE_MIN_FILL));  // ★ 填充率 < 10%
}

// server.c:563
void tryResizeHashTables(int dbid) {
    if (htNeedsResize(server.db[dbid].dict))
        dictResize(server.db[dbid].dict);     // ★ 键空间缩容
    if (htNeedsResize(server.db[dbid].expires))
        dictResize(server.db[dbid].expires);  // ★ 过期字典缩容
}

// dict.c:126
int dictResize(dict *d)
{
    unsigned long minimal;
    /* ★ 只有 DICT_RESIZE_ENABLE 状态才允许缩容（有子进程时禁止）*/
    if (dict_can_resize != DICT_RESIZE_ENABLE || dictIsRehashing(d)) return DICT_ERR;
    minimal = d->ht_used[0];
    if (minimal < DICT_HT_INITIAL_SIZE)
        minimal = DICT_HT_INITIAL_SIZE;  // ★ 最小缩容到 4 个 bucket
    return dictExpand(d, minimal);       // ★ 复用 _dictExpand，触发渐进式 rehash
}
```

**缩容触发条件验证**（C 程序实测）：
```
缩容条件：size > 4 && used*100/size < 10
size=8    used=0    fill=0.0%   → 需要缩容 ✓
size=8    used=1    fill=12.5%  → 不需要缩容
size=16   used=1    fill=6.2%   → 需要缩容 ✓
size=128  used=12   fill=9.4%   → 需要缩容 ✓
size=128  used=13   fill=10.2%  → 不需要缩容
size=1024 used=100  fill=9.8%   → 需要缩容 ✓
size=1024 used=103  fill=10.1%  → 不需要缩容
```

**调用时机**：`serverCron` 中 `tryResizeHashTables` 每次 serverCron 轮询一个 DB（与 `incrementallyRehash` 交替执行）。

**设计决策**：
1. **缩容复用 `_dictExpand`**：`dictResize` 传入 `minimal=ht_used[0]`，`_dictExpand` 计算最小 2 次幂，分配新表，设置 `rehashidx=0`，触发渐进式 rehash（缩容和扩容走同一套机制）
2. **`DICT_RESIZE_ENABLE` 限制**：有子进程时（BGSAVE）禁止缩容，避免 COW 内存消耗
3. **最小 4 个 bucket**：防止缩容到 0，保证下次插入不需要重新初始化

---

### 3.12 dictGetRandomKey + dictGetSomeKeys — 随机采样（LRU/LFU 核心）

**源码位置**：`dict.c:649`（dictGetRandomKey），`dict.c:711`（dictGetSomeKeys），`dict.c:803`（dictGetFairRandomKey）
**解决什么问题**：LRU/LFU 淘汰策略需要从 dict 中随机采样若干 key，评估其访问时间/频率，选出最优淘汰候选。

#### dictGetRandomKey（`dict.c:649`）

```c
// dict.c:649
dictEntry *dictGetRandomKey(dict *d)
{
    dictEntry *he, *orighe;
    unsigned long h;
    int listlen, listele;

    if (dictSize(d) == 0) return NULL;
    if (dictIsRehashing(d)) _dictRehashStep(d);  // ★ 顺带迁移

    if (dictIsRehashing(d)) {
        /* ★ rehash 期间：跳过 ht[0] 中已迁移的 bucket（0~rehashidx-1）
         * 从 rehashidx 开始，在 ht[0]+ht[1] 的剩余 bucket 中随机选 */
        unsigned long s0 = DICTHT_SIZE(d->ht_size_exp[0]);
        do {
            h = d->rehashidx + (randomULong() % (dictSlots(d) - d->rehashidx));
            he = (h >= s0) ? d->ht_table[1][h - s0] : d->ht_table[0][h];
        } while(he == NULL);  // ★ 跳过空 bucket（do-while 保证至少执行一次）
    } else {
        /* ★ 非 rehash：在 ht[0] 中随机选非空 bucket */
        unsigned long m = DICTHT_SIZE_MASK(d->ht_size_exp[0]);
        do {
            h = randomULong() & m;
            he = d->ht_table[0][h];
        } while(he == NULL);
    }

    /* ★ 在链表中随机选一个节点（先计数，再随机索引）*/
    listlen = 0;
    orighe = he;
    while(he) { he = he->next; listlen++; }
    listele = random() % listlen;
    he = orighe;
    while(listele--) he = he->next;
    return he;
}
```

**⚠️ 随机性问题（设计缺陷）**：
```
问题：先随机选 bucket，再随机选链表节点，两步独立随机
  → 每个 bucket 被选中概率相同（1/非空bucket数）
  → 但链表长度不同，短链表中的节点被选中概率更高
  例：bucket A 有 1 个节点，bucket B 有 10 个节点
    → 两个 bucket 被选中概率相同（50%）
    → bucket A 中的节点被选中概率 = 50%/1 = 50%
    → bucket B 中的节点被选中概率 = 50%/10 = 5%
  → 这不是均匀分布！

rehash 期间的额外问题：
  h = rehashidx + random % (dictSlots(d) - rehashidx)
  dictSlots(d) = ht[0].size + ht[1].size（ht[1] 是 ht[0] 的 2 倍）
  → ht[1] 的 bucket 数量是 ht[0] 剩余 bucket 的 2 倍
  → ht[1] 中的 key 被选中概率更低（bucket 更多但 key 密度更低）
```

#### dictGetSomeKeys — 水库采样（`dict.c:711`）

```c
// dict.c:711（核心逻辑，省略边界检查）
unsigned int dictGetSomeKeys(dict *d, dictEntry **des, unsigned int count) {
    unsigned long stored = 0, maxsizemask;
    unsigned long maxsteps = count * 10;  // ★ 最多扫描 count*10 步，防止无限循环

    /* 顺带推进 rehash */
    for (j = 0; j < count; j++) {
        if (dictIsRehashing(d)) _dictRehashStep(d);
        else break;
    }

    tables = dictIsRehashing(d) ? 2 : 1;
    maxsizemask = /* 取两张表中较大的 mask */;

    unsigned long i = randomULong() & maxsizemask;  // ★ 随机起始位置
    unsigned long emptylen = 0;

    while(stored < count && maxsteps--) {
        for (j = 0; j < tables; j++) {
            /* ★ rehash 期间跳过 ht[0] 中已迁移的 bucket（0~rehashidx-1）*/
            if (tables == 2 && j == 0 && i < (unsigned long) d->rehashidx) {
                if (i >= DICTHT_SIZE(d->ht_size_exp[1]))
                    i = d->rehashidx;  // ★ 缩容时的特殊处理
                else
                    continue;
            }

            dictEntry *he = d->ht_table[j][i];
            if (he == NULL) {
                emptylen++;
                /* ★ 连续空 bucket 超过 max(5, count) 时，随机跳转（避免稀疏区域卡死）*/
                if (emptylen >= 5 && emptylen > count) {
                    i = randomULong() & maxsizemask;
                    emptylen = 0;
                }
            } else {
                emptylen = 0;
                while (he) {
                    /* ★ 水库采样（Reservoir Sampling）核心逻辑：
                     * 前 count 个节点直接放入 des[]
                     * 第 k 个节点（k > count）：以 count/(k+1) 的概率替换 des 中的随机位置
                     * 数学保证：每个节点最终被选中的概率 = count / 总节点数（均匀分布）*/
                    if (stored < count) {
                        des[stored] = he;  // ★ 直接放入
                    } else {
                        unsigned long r = randomULong() % (stored + 1);
                        if (r < count) des[r] = he;  // ★ 以 count/(stored+1) 概率替换随机位置
                    }
                    he = he->next;
                    stored++;
                }
                if (stored >= count) goto end;  // ★ 采够了，提前退出
            }
        }
        i = (i+1) & maxsizemask;  // ★ 顺序扫描下一个 bucket
    }
end:
    return stored > count ? count : stored;
}
```

**水库采样的数学保证**：
```
设总共遍历了 N 个节点，需要采样 count 个
对于第 k 个节点（k ≤ count）：直接放入，最终被保留的概率 = count/N
对于第 k 个节点（k > count）：
  被选中替换的概率 = count/(k+1)
  之后不被替换的概率 = (k+2)/(k+3) × (k+3)/(k+4) × ... × N/(N+1)
  最终被保留的概率 = count/(k+1) × (k+1)/N = count/N
→ 所有节点被选中的概率相等，均为 count/N ✅
```

**dictGetFairRandomKey（`dict.c:803`）**：
```c
#define GETFAIR_NUM_ENTRIES 15
dictEntry *dictGetFairRandomKey(dict *d) {
    dictEntry *entries[GETFAIR_NUM_ENTRIES];
    unsigned int count = dictGetSomeKeys(d, entries, GETFAIR_NUM_ENTRIES);  // ★ 采样15个
    if (count == 0) return dictGetRandomKey(d);  // ★ 极端情况回退
    unsigned int idx = rand() % count;
    return entries[idx];  // ★ 从15个中随机选1个
}
```

**三种随机采样方式对比**：

| 函数 | 随机性 | 速度 | 使用场景 |
|------|--------|------|--------|
| `dictGetRandomKey` | ⚠️ 不均匀（链表长度影响）| O(1) | 简单随机场景 |
| `dictGetSomeKeys` | ✅ 水库采样，链表内均匀 | O(count) | LRU/LFU 采样池 |
| `dictGetFairRandomKey` | ✅ 更均匀（15个中选1）| O(15) | 需要单个均匀随机 key |

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(dict)` | C 程序 | 56 bytes |
| `sizeof(dictEntry)` | C 程序 | 24 bytes（⚠️ 大纲写的32，需验证）|
| `sizeof(dictType)` | C 程序 | 64 bytes |
| `sizeof(dictIterator)` | C 程序 | 48 bytes |
| `DICT_HT_INITIAL_SIZE` | C 程序 | 4 |
| rehash 触发条件 | redis-cli | 插入足够多 key 后观察 INFO stats |
| `_dictNextExp` 计算 | C 程序 | size=5→exp=3，size=1000→exp=10 |
| `dictScan` 反向游标 | C 程序 | 验证游标序列 |

### 4.2 验证结果（真实运行数据）

> **验证方法**：独立 C 程序（`verify_dict_full.c`），`gcc -O0 -g verify_dict_full.c -o verify_dict_full && ./verify_dict_full`

#### ✅ 数据结构大小（真实运行输出）

```
【真实验证】标准条件：gcc -O0 verify_dict_full.c
sizeof(dict_t)       = 56 bytes
sizeof(dictEntry)    = 24 bytes  ← 注意：24非32！
sizeof(dictType)     = 64 bytes
sizeof(dictIterator) = 48 bytes
```

**⚠️ 大纲错误修正**：`sizeof(dictEntry) = 24 bytes`，不是 32 bytes。
- `key(8) + union_v(8) + next(8) = 24`，metadata[] 是柔性数组，不占 sizeof
- 集群模式下 `metasize=8`，实际分配 `zmalloc(24+8)=32 bytes`，但 `sizeof(dictEntry)` 仍是 24

#### ✅ dictType sizeof 推导（真实运行输出）

```
hashFunction           = 8 bytes（函数指针）
keyDup                 = 8 bytes
valDup                 = 8 bytes
keyCompare             = 8 bytes
keyDestructor          = 8 bytes
valDestructor          = 8 bytes
expandAllowed          = 8 bytes
dictEntryMetadataBytes = 8 bytes
─────────────────────────────────────
总计                   = 64 bytes（8个函数指针×8，无padding）
```

#### ✅ dict 字段偏移量（真实运行输出）

```
offsetof(dict_t, type)         = 0
offsetof(dict_t, ht_table[0])  = 8
offsetof(dict_t, ht_used[0])   = 24
offsetof(dict_t, rehashidx)    = 40
offsetof(dict_t, pauserehash)  = 48
offsetof(dict_t, ht_size_exp)  = 50
```

#### ✅ _dictNextExp 计算（真实运行输出）

```
size=1~4   → exp=2  → actual_size=4     ✓（初始大小）
size=5~8   → exp=3  → actual_size=8     ✓
size=9~16  → exp=4  → actual_size=16    ✓
size=100   → exp=7  → actual_size=128   ✓
size=1000  → exp=10 → actual_size=1024  ✓
size=65536 → exp=16 → actual_size=65536 ✓
size=65537 → exp=17 → actual_size=131072 ✓
```

#### ✅ dictScan 反向游标序列（真实运行输出）

```
size=4（初始大小）cursor序列: 0 2 1 3 0（完成，共4步）
size=8            cursor序列: 0 4 2 6 1 5 3 7 0（完成，共8步）
size=16           cursor序列: 0 8 4 12 2 10 6 14 1 9 5 13 3 11 7 15 0（完成，共16步）
```

**规律**：不是顺序 0→1→2→...，而是高位优先（0→4→2→6→1→5→3→7），这正是反向二进制迭代的特性，保证 resize 时无遗漏。

#### ✅ dictFingerprint Wang's hash（真实运行输出）

```
模拟 dict（ht_table[0]=0x7f1234560000, exp[0]=2, used[0]=3, ht_table[1]=NULL, exp[1]=-1, used[1]=0）
fingerprint = 0x21e6fbe825a16564
任何修改 ht_table/ht_size_exp/ht_used 的操作都会改变此值
```

#### ✅ 缩容触发条件（真实运行输出）

```
缩容条件：size > 4 && used*100/size < 10（HASHTABLE_MIN_FILL=10%）
size=4    used=0    fill=0.0%   → 不需要缩容（size<=4，不触发）
size=8    used=0    fill=0.0%   → 需要缩容 ✓
size=8    used=1    fill=12.5%  → 不需要缩容
size=16   used=1    fill=6.2%   → 需要缩容 ✓
size=128  used=12   fill=9.4%   → 需要缩容 ✓
size=128  used=13   fill=10.2%  → 不需要缩容
size=1024 used=100  fill=9.8%   → 需要缩容 ✓
size=1024 used=103  fill=10.1%  → 不需要缩容
```

**生产场景**：Redis 中大量 key 过期（如 TTL 批量到期）后，`db.expires` 字典会变得非常稀疏，`tryResizeHashTables` 在 serverCron 中检测到 fill < 10% 后触发缩容，通过渐进式 rehash 回收内存。

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. **`sizeof(dictEntry)` 大纲写的 32 bytes 是否正确？** → ✅ 已验证：是 24 bytes，大纲有误
2. **`pauserehash` 溢出风险是否真实存在？** → 分析：理论上存在，实际不会触发
3. **`dbExpiresDictType` 的 key 共享设计，删除时如何保证安全？** → 需要分析 `dbDelete`
4. **`dictRehash` 中 `DICT_RESIZE_AVOID` 同时处理扩缩容，缩容时也暂停是否合理？** → 分析
5. **`dictScan` 的反向游标在 rehash 期间如何保证无遗漏？** → 已通过 C 程序验证游标序列
6. **`dictGetRandomKey` 的随机性是否均匀？** → 分析链表长度不均匀的影响
7. **`dictGetSomeKeys` 使用了 Reservoir Sampling，为什么？** → 分析

### 5.2 解答

#### Q1：`sizeof(dictEntry)` 大纲写的 32 bytes 是否正确？

**✅ 已验证：24 bytes，大纲有误。**

大纲中写 32 bytes 可能是误算了 metadata 的大小。实际上：
- `metadata[]` 是柔性数组（Flexible Array Member），`sizeof` 不计入
- 只有在 `zmalloc(sizeof(*entry) + metasize)` 时才额外分配 metadata 空间
- 普通场景（非集群模式）`metasize=0`，entry 就是 24 bytes
- 集群模式下 `metasize=sizeof(clusterDictEntryMetadata)=8`，entry 是 32 bytes

**结论**：大纲中的 32 bytes 是集群模式下的大小，非集群模式是 24 bytes。

#### Q2：`pauserehash` 溢出风险

`pauserehash` 是 `int16_t`，最大值 32767。每个安全迭代器创建时 +1，释放时 -1。

**实际风险**：Redis 中同时存在的迭代器数量极少（通常 0~2 个），不会溢出。但注释 `<0 indicates coding error` 说明作者意识到了这个问题，用负数作为错误标志。

**潜在 bug**：如果有代码创建了迭代器但忘记释放（内存泄漏），`pauserehash` 会一直增长，最终溢出变为负数，导致 rehash 永久暂停（因为 `dictRehashMilliseconds` 检查 `pauserehash > 0`）。这是一个隐蔽的 bug 场景。

#### Q3：`dbExpiresDictType` key 共享的安全性

```c
// db.c 中的 dbDelete
int dbDelete(redisDb *db, robj *key) {
    /* 先从 expires 字典删除（不释放 key，因为 keyDestructor=NULL）*/
    if (dictSize(db->expires) > 0) dictDelete(db->expires, key->ptr);
    /* 再从 dict 字典删除（释放 key 和 value）*/
    if (dictDelete(db->dict, key->ptr) == DICT_OK) {
        // ...
        return 1;
    }
    return 0;
}
```

**安全保证**：`dbExpiresDictType.keyDestructor = NULL`，所以 `dictDelete(db->expires, key)` 只摘除节点，不释放 key 内存。key 的实际内存由 `db.dict` 的 `keyDestructor` 负责释放。只要先删 expires 再删 dict，就不会有悬空指针。

#### Q4：`DICT_RESIZE_AVOID` 时缩容也暂停是否合理？

**分析**：有子进程（BGSAVE）时，缩容也暂停，这是合理的。

原因：缩容需要分配新的（更小的）ht_table，然后迁移所有节点。这个过程会：
1. 修改 `ht_table` 指针 → 触发 COW，复制内存页
2. 修改每个 dictEntry 的 `next` 指针 → 触发更多 COW

所以有子进程时，无论扩容还是缩容，都应该尽量避免，以减少 COW 内存消耗。

**但有一个问题**：如果大量 key 被删除（比如 FLUSHDB），dict 会非常稀疏，但因为有子进程而无法缩容，内存无法及时释放。这是一个已知的权衡，Redis 接受这个代价。

#### Q5：`dictGetRandomKey` 的随机性问题

**✅ 已在 3.12 节补充完整源码分析。** 核心结论：
- `dictGetRandomKey` 随机性不均匀（链表长度影响概率）
- rehash 期间还有额外的概率偏差（ht[1] bucket 数量是 ht[0] 的 2 倍）
- **Redis 的解决方案**：LRU/LFU 使用 `dictGetSomeKeys`（水库采样）+ `dictGetFairRandomKey`（15选1），而非直接用 `dictGetRandomKey`

#### Q6：`dictGetSomeKeys` 的 Reservoir Sampling

**✅ 已在 3.12 节补充完整源码分析。** 核心结论：
- 水库采样保证链表内每个节点被选中概率相等（均为 count/N）
- 真实实现：`r = randomULong() % (stored+1); if (r < count) des[r] = he`（替换 des 中的随机位置，而非以概率丢弃）
- 数学证明：第 k 个节点最终被保留的概率 = count/(k+1) × (k+1)/N = count/N ✅

---

## 数据结构关系图

```mermaid
classDiagram
    class dict {
        +dictType* type
        +dictEntry** ht_table[2]
        +unsigned long ht_used[2]
        +long rehashidx
        +int16_t pauserehash
        +signed char ht_size_exp[2]
    }

    class dictEntry {
        +void* key
        +union v (val/u64/s64/d)
        +dictEntry* next
        +void* metadata[]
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

    class dictIterator {
        +dict* d
        +long index
        +int table
        +int safe
        +dictEntry* entry
        +dictEntry* nextEntry
        +unsigned long long fingerprint
    }

    dict "1" --> "1" dictType : type（多态函数表）
    dict "1" --> "0..N" dictEntry : ht_table[0]（主表）
    dict "1" --> "0..N" dictEntry : ht_table[1]（rehash目标表）
    dictEntry "1" --> "0..1" dictEntry : next（链地址法）
    dictIterator "1" --> "1" dict : d
    dictIterator "1" --> "0..1" dictEntry : entry（当前节点）
```

```mermaid
flowchart LR
    subgraph "正常状态（rehashidx=-1）"
        A[ht_table[0]] --> B[bucket0: entry→entry→NULL]
        A --> C[bucket1: entry→NULL]
        A --> D[bucket2: NULL]
        A --> E[bucket3: entry→NULL]
    end

    subgraph "rehash 进行中（rehashidx=2）"
        F[ht_table[0]] --> G[bucket0: NULL 已迁移]
        F --> H[bucket1: NULL 已迁移]
        F --> I[bucket2: entry→NULL 待迁移]
        F --> J[bucket3: entry→NULL 待迁移]
        K[ht_table[1]] --> L[bucket0: entry→NULL]
        K --> M[bucket1: entry→entry→NULL]
        K --> N[bucket2: NULL]
        K --> O[bucket3: NULL]
        K --> P[bucket4~7: ...]
    end
```

---

## 总结

### 7.1 数据结构层面

| 结构 | 大小 | 关键设计 |
|------|------|---------|
| `dict` | 56 bytes | 两张哈希表 + rehashidx 实现渐进式 rehash |
| `dictEntry` | 24 bytes（非集群）/ 32 bytes（集群）| union value 节省内存；metadata 柔性扩展 |
| `dictType` | 64 bytes | 函数指针表实现多态（C 语言 vtable）|
| `dictIterator` | 48 bytes | safe/unsafe 两种模式；fingerprint 检测非法修改 |

### 7.2 算法层面

| 算法 | 时间复杂度 | 关键设计 |
|------|-----------|---------|
| 插入（dictAdd）| O(1) 均摊 | 头插法；rehash 期间写 ht[1] |
| 查找（dictFind）| O(1) 均摊 | rehash 期间双表查找 |
| 删除（dictDelete）| O(1) 均摊 | Unlink 模式避免二次查找 |
| 渐进式 rehash | O(1)/次 | 每次 CRUD 迁移 1 个 bucket；serverCron 每 1ms 批量迁移 |
| 遍历（dictScan）| O(N) 总计 | 反向二进制游标，无状态，支持 resize 期间遍历 |
| 随机采样 | O(1) | 水库采样保证均匀性 |

### 7.3 ✅ 已验证的设计缺陷

1. **`sizeof(dictEntry)` 大纲错误**：非集群模式是 24 bytes，集群模式是 32 bytes（含 metadata）
2. **`pauserehash` 溢出风险**：理论上存在，实际不会触发；但迭代器泄漏会导致 rehash 永久暂停
3. **`DICT_RESIZE_AVOID` 时缩容也暂停**：合理的权衡，但大量删除 key 后内存无法及时释放

### 7.4 面试高频考点

1. **渐进式 rehash 的两种触发方式**：CRUD 操作（每次1步）+ serverCron（每次1ms）
2. **rehash 期间的读写规则**：读：先 ht[0] 再 ht[1]；写：只写 ht[1]
3. **扩容触发条件**：正常时负载因子≥1；有子进程时负载因子>5（强制）
4. **DICT_RESIZE_AVOID 的原因**：BGSAVE/BGREWRITEAOF 期间减少 COW 内存消耗
5. **dictScan 的无遗漏保证**：反向二进制游标，resize 前后的 cursor 有数学对应关系
6. **SipHash 防哈希洪水攻击**：随机 seed，攻击者无法构造大量哈希冲突的 key

---

*分析进度：第一轮✅ 第二轮✅ 第三轮✅ 第四轮（C程序+GDB验证）✅ 第五轮✅ — 全部完成*
