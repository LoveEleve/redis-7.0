# Redis 六大数据类型底层实现完整分析

> **方法论**：程序 = 数据结构 + 算法
> **分析目标**：String / List / Hash / Set / ZSet / Stream 的底层编码、转换条件、核心算法
> **源码版本**：Redis 7.0

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么？

**Redis 六大数据类型底层实现的核心是双编码策略**：每种类型根据数据规模自动在两种编码间切换，小数据量用紧凑编码（listpack/intset）节省内存，大数据量用高效结构（dict/skiplist）保证性能。

### 0.2 为什么需要？

Redis 需要支持 6 种语义完全不同的数据类型，每种类型在不同数据规模下，内存效率和操作性能的最优底层结构是不同的。如果只用一种结构：
- 只用紧凑结构：小数据内存好，但大数据操作 O(N)，性能差
- 只用高效结构：大数据性能好，但小数据指针开销极大，内存浪费

### 0.3 怎么解决？

双编码策略：每种类型维护一个阈值（元素数量 + 元素大小），小于阈值时用紧凑编码，超过阈值时自动转换为高效结构。转换是单向的（紧凑 → 高效），不会回退。

### 0.4 为什么这样设计？

**为什么转换是单向的？**

小转大很简单：遍历紧凑结构所有元素，逐个插入高效结构。大转小则需要判断所有元素是否都满足紧凑编码的限制，且删除元素后可能需要回退的场景很少，实现复杂度高且收益小。

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

**问题**：Redis 需要支持 6 种语义完全不同的数据类型，每种类型在不同数据规模下，内存效率和操作性能的最优底层结构是不同的。

**核心矛盾**：
- 小数据量：紧凑内存布局（listpack/intset）→ 内存省，但操作 O(N)
- 大数据量：高效数据结构（dict/skiplist）→ 操作 O(1)/O(logN)，但内存开销大

**Redis 的解决方案**：**双编码策略** — 同一类型根据数据规模自动在两种编码间切换，用户无感知。

### 1.2 整体调用链（Mermaid）

```mermaid
graph TD
    Client["客户端命令 (HSET/ZADD/...)"] --> processCommand["processCommand()"]
    processCommand --> call["call() → 命令函数 proc(c)"]
    call --> lookupKeyWrite["lookupKeyWrite() → 获取 robj"]
    lookupKeyWrite --> robj["robj (type + encoding + ptr)"]
    robj --> |"encoding=LISTPACK"| listpack["listpack (紧凑数组，Hash/ZSet小编码)"]
    robj --> |"encoding=HT"| dict["dict (哈希表)"]
    robj --> |"encoding=SKIPLIST"| skiplist["skiplist + dict (双索引)"]
    robj --> |"encoding=QUICKLIST"| quicklist["quicklist (List唯一编码)"]
    robj --> |"encoding=INTSET"| intset["intset (有序整数数组)"]
    robj --> |"encoding=INT/EMBSTR/RAW"| sds["SDS / 直接存指针"]

    listpack --> |"超出阈值"| hashTypeConvert["hashTypeConvert() / zsetConvert()"]
    hashTypeConvert --> dict
    hashTypeConvert --> skiplist
```

### 1.3 涉及的数据结构清单

| 结构体 | 源码位置 | 角色 | sizeof |
|--------|---------|------|--------|
| `robj` | `server.h:854` | 万物皆对象，统一封装 | 16 bytes |
| `sdshdr8` | `sds.h:47` | String RAW/EMBSTR 底层 | 3 bytes (header) |
| `listpack` | `listpack.c` | Hash/ZSet 小编码 | 动态 |
| `quicklist` | `quicklist.h` | List 唯一编码 | 40 bytes |
| `quicklistNode` | `quicklist.h` | quicklist 节点 | 40 bytes |
| `dict` | `dict.h` | Hash/Set 大编码 | 56 bytes |
| `intset` | `intset.h` | Set 整数编码 | 动态 |
| `zset` | `server.h:1267` | ZSet 大编码容器 | 16 bytes |
| `zskiplist` | `server.h:1261` | ZSet 跳表 | 32 bytes |
| `zskiplistNode` | `server.h:1251` | 跳表节点 | 动态 |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 robj — 万物皆对象

#### 问题推导

**问题**：Redis 需要统一管理 6 种类型、11 种编码的对象，同时支持 LRU/LFU 淘汰和引用计数共享。

**需要什么信息？**
- 需要知道对象是什么类型（String/List/Hash/Set/ZSet/Stream）
- 需要知道底层用什么编码（listpack/dict/skiplist...）
- 需要知道最后访问时间（LRU）或访问频率（LFU）
- 需要引用计数（共享整数对象 0~9999）
- 需要一个指针指向实际数据

**推导出的结构**：5 个字段，用位域压缩 type+encoding+lru 到 32 bits。

#### 真实数据结构

```c
// server.h:854
typedef struct redisObject {
    unsigned type:4;        // ★ 对象类型（4位）：OBJ_STRING/LIST/SET/ZSET/HASH/STREAM
    unsigned encoding:4;    // ★ 编码方式（4位）：决定 ptr 指向什么
    unsigned lru:LRU_BITS;  // ★ LRU时钟（24位）或 LFU频率+时间（高16位时间，低8位频率）
    int refcount;           // 引用计数（共享对象机制）
    void *ptr;              // ★ 指向实际数据（或直接存整数值）
} robj;
// sizeof(robj) = 4(type+encoding+lru) + 4(refcount) + 8(ptr) = 16 bytes
```

**11 种编码常量**（`server.h:834`）：

| 常量 | 值 | 说明 |
|------|---|------|
| `OBJ_ENCODING_RAW` | 0 | SDS 字符串 |
| `OBJ_ENCODING_INT` | 1 | 整数直接存 ptr |
| `OBJ_ENCODING_HT` | 2 | dict 哈希表 |
| `OBJ_ENCODING_QUICKLIST` | 9 | quicklist |
| `OBJ_ENCODING_LISTPACK` | 11 | listpack |
| `OBJ_ENCODING_INTSET` | 6 | intset |
| `OBJ_ENCODING_SKIPLIST` | 7 | skiplist |
| `OBJ_ENCODING_EMBSTR` | 8 | 嵌入式 SDS |
| `OBJ_ENCODING_STREAM` | 10 | rax 基数树 |

**关键字段生命周期**：
- `lru`：创建时由 `LRU_CLOCK()` 或 `LFUGetTimeInMinutes()<<8|LFU_INIT_VAL` 初始化；每次访问时更新
- `refcount`：创建时为 1；共享整数对象为 `OBJ_SHARED_REFCOUNT=INT_MAX`（永不释放）
- `ptr`：INT 编码时直接存 `(void*)value`（指针即值，节省一次内存分配）

**⚠️ 设计缺陷**：`OBJ_ENCODING_INT` 时 `ptr` 存的是整数值而非指针，如果 `sizeof(long) < sizeof(void*)` 的平台会有问题（Redis 只支持 64 位平台，所以实际安全）。

### 2.2 listpack — 紧凑序列（7.0 核心底层结构）

#### 问题推导

**问题**：ziplist 的 `prevlen` 字段会引发连锁更新（最坏 O(N²)），如何彻底消除？

**需要什么信息？**
- 需要存储一系列元素（字符串或整数）
- 需要支持正向和反向遍历
- 不能存前节点长度（否则连锁更新）→ 只存自身长度（`backlen`）
- 需要整体大小和元素数量（快速判断是否需要转换）

**推导出的结构**：
```
<total-bytes 4B> <num-elements 2B> <entry1> <entry2> ... <0xFF>
每个 entry: <encoding+data> <backlen>
```

#### 真实内存布局

```
listpack 内存布局（listpack.c:LP_HDR_SIZE=6）：
┌──────────────────────────────────────────────────────────────┐
│ total-bytes (4B) │ num-elements (2B) │ entry... │ 0xFF (1B) │
└──────────────────────────────────────────────────────────────┘

每个 entry 的编码（listpack.c:60-110）：
┌─────────────────────────────────────────────────────────────────────┐
│ 7BIT_UINT:  0xxxxxxx (1B) + backlen(1B)  → 0~127 的整数            │
│ 6BIT_STR:   10xxxxxx (1B) + data + backlen → ≤63B 的字符串         │
│ 13BIT_INT:  110xxxxx xxxxxxxx (2B) + backlen → -4096~4095           │
│ 12BIT_STR:  1110xxxx xxxxxxxx (2B) + data + backlen → ≤4095B 字符串 │
│ 16BIT_INT:  11110001 + 2B data + backlen → int16                    │
│ 24BIT_INT:  11110010 + 3B data + backlen → int24                    │
│ 32BIT_INT:  11110011 + 4B data + backlen → int32                    │
│ 64BIT_INT:  11110100 + 8B data + backlen → int64                    │
│ 32BIT_STR:  11110000 + 4B len + data + backlen → 任意长度字符串     │
└─────────────────────────────────────────────────────────────────────┘
```

**关键设计**：`backlen` 存储 `encoding+data` 的总长度（1~5 字节可变长），反向遍历时通过 `backlen` 跳回上一个 entry，**不需要存前节点长度，彻底消除连锁更新**。

**sizeof**：动态大小，最小 7 bytes（空 listpack = 4+2+1）

**创建位置**：`lpNew(0)` → `createHashObject()`、`createZsetListpackObject()`

> ⚠️ **注意**：Redis 7.0 的 List **没有** listpack 小编码！List 直接使用 quicklist（`freeListObject` 中只有 `OBJ_ENCODING_QUICKLIST` 分支）。listpack 在 Redis 7.0 中只用于 Hash 和 ZSet 的小编码。

### 2.3 zskiplistNode + zskiplist + zset — 跳表三件套

#### 问题推导

**问题**：ZSet 需要同时支持：① 按 score 范围查询（ZRANGEBYSCORE）O(logN)；② 按 member 查找 score（ZSCORE）O(1)。单一数据结构无法同时满足。

**需要什么信息？**
- 按 score 排序 + 范围查询 → 跳表（有序，O(logN) 范围查询）
- 按 member 查找 → dict（O(1) 查找）
- 两者共享 member 的 SDS 字符串（节省内存）

**推导出的结构**：`zset = dict + zskiplist`，member SDS 在两者间共享。

#### 真实数据结构

```c
// server.h:1251
typedef struct zskiplistNode {
    sds ele;                    // ★ member 字符串（与 dict 共享同一个 SDS）
    double score;               // ★ 分值（排序依据）
    struct zskiplistNode *backward; // 反向指针（仅第0层，用于 ZREVRANGE）
    struct zskiplistLevel {
        struct zskiplistNode *forward; // ★ 前向指针
        unsigned long span;            // ★ 跨度（到下一节点跳过了多少节点，用于 ZRANK）
    } level[];                  // ★ 柔性数组，每个节点层数不同
} zskiplistNode;
// sizeof(zskiplistNode) = 8(ele) + 8(score) + 8(backward) + level[]
// level=1 时：8+8+8 + 1*(8+8) = 40 bytes

// server.h:1261
typedef struct zskiplist {
    struct zskiplistNode *header, *tail; // 头节点（哨兵，不存数据）和尾节点
    unsigned long length;   // ★ 节点总数（不含 header）
    int level;              // ★ 当前最大层数（动态增长，最大 ZSKIPLIST_MAXLEVEL=32）
} zskiplist;
// sizeof(zskiplist) = 8+8+8+4+4(padding) = 32 bytes

// server.h:1267
typedef struct zset {
    dict *dict;      // ★ member → score 映射（O(1) 查找）
    zskiplist *zsl;  // ★ 按 score 排序的跳表（O(logN) 范围查询）
} zset;
// sizeof(zset) = 8+8 = 16 bytes
```

**关键参数**（`server.h:482`）：
```c
#define ZSKIPLIST_MAXLEVEL 32  // 最大层数，支持 2^64 个元素
#define ZSKIPLIST_P 0.25       // 晋升概率 1/4（每层节点数约为下层的 1/4）
```

**span 字段的妙用**：`span` 记录从当前节点到 `forward` 节点之间跳过了多少节点。查找 rank 时，沿途累加 `span` 即可 O(logN) 得到排名，无需遍历。

**关键字段生命周期**：
- `ele`：`zslInsert` 时传入，`zslFreeNode` 时 `sdsfree(node->ele)` 释放（dict 不负责释放）
- `score`：`zslInsert` 时设置；`zslUpdateScore` 时可能删除重插
- `level`：`zslCreate` 时 header 固定 32 层；普通节点由 `zslRandomLevel()` 决定

### 2.4 quicklist + quicklistNode — List 唯一编码

#### 问题推导

**问题**：List 需要支持两端 O(1) push/pop，同时内存要紧凑。纯链表内存碎片多，纯 listpack 中间插入 O(N)。

**推导出的结构**：双向链表，每个节点是一个 listpack（小块紧凑内存），兼顾两端操作效率和内存紧凑性。

> ⚠️ **重要**：Redis 7.0 的 List **只有 quicklist 一种编码**，没有 listpack 小编码。`createQuicklistObject()` 是唯一的 List 创建函数。

```c
// quicklist.h（关键字段）
typedef struct quicklist {
    quicklistNode *head;    // ★ 头节点
    quicklistNode *tail;    // ★ 尾节点
    unsigned long count;    // 所有 listpack 中的元素总数
    unsigned long len;      // quicklistNode 节点数
    signed int fill : QL_FILL_BITS;      // ★ 每节点最大元素数（负数=字节限制）
    unsigned int compress : QL_COMP_BITS; // 两端不压缩的节点数（0=不压缩）
    unsigned int bookmark_count: QL_BM_BITS;
    quicklistBookmark bookmarks[];
} quicklist;
// sizeof(quicklist) = 40 bytes

typedef struct quicklistNode {
    struct quicklistNode *prev, *next; // 双向链表指针
    unsigned char *entry;   // ★ 指向 listpack（或 LZF 压缩后的数据）
    size_t sz;              // entry 的字节大小
    unsigned int count : 16; // listpack 中的元素数
    unsigned int encoding : 2; // QUICKLIST_NODE_ENCODING_RAW/LZF
    unsigned int container : 2; // QUICKLIST_NODE_CONTAINER_PLAIN/PACKED
    unsigned int recompress : 1; // 是否需要重新压缩
    unsigned int attempted_compress : 1;
    unsigned int dont_compress : 1;
    unsigned int extra : 9;
} quicklistNode;
// sizeof(quicklistNode) = 8+8+8+8+4 = 36 bytes（含 padding = 40 bytes）
```

**fill 参数**（`list-max-listpack-size`，默认 `-2`）：
- 正数：每节点最多 N 个元素
- `-1`：4KB；`-2`（默认）：8KB；`-3`：16KB；`-4`：32KB；`-5`：64KB

> ⚠️ **设计要点**：List 的 `list-max-listpack-size` 控制的是 **quicklist 每个节点内 listpack 的大小**，而不是整个 List 的编码转换阈值。List 始终是 quicklist，没有编码转换。

### 2.5 intset — Set 整数编码

```c
// intset.h
typedef struct intset {
    uint32_t encoding;  // ★ INTSET_ENC_INT16/INT32/INT64（自动升级）
                        // 初始化时为 INTSET_ENC_INT16（intset.c:98）
                        // ⚠️ 存储时用 intrev32ifbe() 做大端序转换（大端机器上字节序互换）
    uint32_t length;    // 元素数量
    int8_t contents[];  // ★ 有序整数数组（二分查找，O(logN)）
} intset;
// sizeof(intset header) = 8 bytes，总大小 = 8 + length * encoding_size
// encoding_size: INT16=2B, INT32=4B, INT64=8B
```

**自动升级**：插入超出当前编码范围的整数时，自动升级（INT16→INT32→INT64），**只升不降**。

---

## 第 3 部分：算法/流程分析

### 3.1 String 编码选择 — tryObjectEncoding

**源码位置**：`object.c:603`
**解决什么问题**：SET 命令写入字符串后，尝试用更紧凑的编码存储，节省内存。

```c
// object.c:603
robj *tryObjectEncoding(robj *o) {
    long value;
    sds s = o->ptr;
    size_t len;

    serverAssertWithInfo(NULL,o,o->type == OBJ_STRING);
    if (!sdsEncodedObject(o)) return o;  // ★ 非 RAW/EMBSTR 编码（已是INT），直接返回
    if (o->refcount > 1) return o;       // ★ 共享对象不能修改编码（多处引用）

    len = sdslen(s);
    // ★ 尝试 INT 编码：长度≤20 且能转为 long
    if (len <= 20 && string2l(s,len,&value)) {
        if ((server.maxmemory == 0 ||
            !(server.maxmemory_policy & MAXMEMORY_FLAG_NO_SHARED_INTEGERS)) &&
            value >= 0 &&
            value < OBJ_SHARED_INTEGERS)  // ★ OBJ_SHARED_INTEGERS = 10000（0~9999）
        {
            // ★ 0~9999：返回共享整数对象（全局预分配，refcount=INT_MAX，永不释放）
            decrRefCount(o);
            incrRefCount(shared.integers[value]);
            return shared.integers[value];
        } else {
            if (o->encoding == OBJ_ENCODING_RAW) {
                sdsfree(o->ptr);
                o->encoding = OBJ_ENCODING_INT;
                o->ptr = (void*) value;  // ★ 指针即值！节省一次内存分配
                return o;
            } else if (o->encoding == OBJ_ENCODING_EMBSTR) {
                // ★ EMBSTR 编码的整数：decrRefCount 旧对象，创建新的 INT 对象
                decrRefCount(o);
                return createStringObjectFromLongLongForValue(value);
            }
        }
    }

    // ★ 尝试 EMBSTR 编码：长度≤44 字节
    // 44 = 64(jemalloc arena) - 16(robj) - 3(sdshdr8 header) - 1(\0)
    if (len <= OBJ_ENCODING_EMBSTR_SIZE_LIMIT) {  // OBJ_ENCODING_EMBSTR_SIZE_LIMIT = 44
        robj *emb;
        if (o->encoding == OBJ_ENCODING_EMBSTR) return o;  // ★ 已是 EMBSTR，直接返回
        emb = createEmbeddedStringObject(s,sdslen(s));  // ★ robj+sdshdr8 连续内存，一次分配
        decrRefCount(o);
        return emb;
    }

    // ★ 无法优化：至少压缩 SDS 的空闲空间（>10% 时 trimStringObjectIfNeeded 才真正压缩）
    trimStringObjectIfNeeded(o);
    return o;
}
```

**三种编码对比**：

| 编码 | 条件 | 内存布局 | 优点 | 缺点 |
|------|------|---------|------|------|
| `INT` | 整数且在 long 范围内 | `ptr = (void*)value` | 零额外内存 | 只支持整数 |
| `EMBSTR` | 长度 ≤ 44 字节 | `robj + sdshdr8` 连续 | 一次分配，CPU 缓存友好 | 不可修改（修改时转 RAW）|
| `RAW` | 长度 > 44 字节 | `robj` + 独立 `SDS` | 可修改 | 两次内存分配 |

**⚠️ 设计细节**：EMBSTR 的 44 字节限制不是随意选的：
```
jemalloc 64 字节 arena
= 16(robj) + 3(sdshdr8 header: len+alloc+flags) + 44(data) + 1(\0)
= 64 bytes ✓
```
恰好放入 jemalloc 的 64 字节 arena，避免内存碎片。

### 3.2 createEmbeddedStringObject — EMBSTR 内存布局

**源码位置**：`object.c:85`

```c
// object.c:85
robj *createEmbeddedStringObject(const char *ptr, size_t len) {
    // ★ 一次分配：robj + sdshdr8 + data + \0 连续内存
    robj *o = zmalloc(sizeof(robj)+sizeof(struct sdshdr8)+len+1);
    struct sdshdr8 *sh = (void*)(o+1);  // ★ sdshdr8 紧跟在 robj 后面

    o->type = OBJ_STRING;
    o->encoding = OBJ_ENCODING_EMBSTR;
    o->ptr = sh+1;  // ★ ptr 指向 sdshdr8.buf[]（字符串数据）
    o->refcount = 1;
    // ★ lru 初始化：根据淘汰策略选择 LRU 时钟 或 LFU 频率+时间
    if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
        o->lru = (LFUGetTimeInMinutes()<<8) | LFU_INIT_VAL;  // ★ 高16位=分钟时间，低8位=初始频率
    } else {
        o->lru = LRU_CLOCK();  // ★ LRU 时钟（秒级精度，24位）
    }

    sh->len = len;
    sh->alloc = len;
    sh->flags = SDS_TYPE_8;
    // ★ 三种初始化方式：SDS_NOINIT（只写\0）/ ptr非空（memcpy）/ ptr为NULL（memset清零）
    if (ptr == SDS_NOINIT)
        sh->buf[len] = '\0';
    else if (ptr) {
        memcpy(sh->buf,ptr,len);
        sh->buf[len] = '\0';
    } else {
        memset(sh->buf,0,len+1);
    }
    return o;
}
```

**内存布局图**：
```
EMBSTR 内存布局（一块连续内存，共 16+3+len+1 字节）：
┌──────────────────────────────────────────────────────────────────┐
│  robj (16B)                │ sdshdr8 (3B) │ data (len B) │ \0   │
│  type:4 enc:4 lru:24       │ len alloc    │ "hello"      │      │
│  refcount=1                │ flags=SDS_8  │              │      │
│  ptr ──────────────────────────────────────────────────►│      │
└──────────────────────────────────────────────────────────────────┘
```

### 3.3 hashTypeSet — Hash 写入与编码转换

**源码位置**：`t_hash.c:190`
**解决什么问题**：HSET 命令写入字段时，根据当前编码选择不同路径，并在超出阈值时触发编码转换。

```c
// t_hash.c:190
int hashTypeSet(robj *o, sds field, sds value, int flags) {
    int update = 0;

    // ★ 先检查单个字段/值是否超出 listpack 限制（HINCRBY 场景）
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        if (sdslen(field) > server.hash_max_listpack_value ||
            sdslen(value) > server.hash_max_listpack_value)
            hashTypeConvert(o, OBJ_ENCODING_HT);  // ★ 提前转换
    }

    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        unsigned char *zl, *fptr, *vptr;
        zl = o->ptr;
        fptr = lpFirst(zl);
        if (fptr != NULL) {
            // ★ 在 listpack 中查找 field（skip=1 表示每隔1个元素比较，即只比较 key）
            fptr = lpFind(zl, fptr, (unsigned char*)field, sdslen(field), 1);
            if (fptr != NULL) {
                vptr = lpNext(zl, fptr);  // ★ field 的下一个元素就是 value
                serverAssert(vptr != NULL);
                update = 1;
                zl = lpReplace(zl, &vptr, (unsigned char*)value, sdslen(value));
            }
        }
        if (!update) {
            // ★ 新字段：追加到 listpack 末尾（field + value 两个元素）
            zl = lpAppend(zl, (unsigned char*)field, sdslen(field));
            zl = lpAppend(zl, (unsigned char*)value, sdslen(value));
        }
        o->ptr = zl;

        // ★ 检查元素数量是否超出阈值（hash_max_listpack_entries，默认512）
        if (hashTypeLength(o) > server.hash_max_listpack_entries)
            hashTypeConvert(o, OBJ_ENCODING_HT);
    } else if (o->encoding == OBJ_ENCODING_HT) {
        dictEntry *de = dictFind(o->ptr,field);
        if (de) {
            sdsfree(dictGetVal(de));
            dictGetVal(de) = (flags & HASH_SET_TAKE_VALUE) ? value : sdsdup(value);
            update = 1;
        } else {
            sds f = (flags & HASH_SET_TAKE_FIELD) ? field : sdsdup(field);
            sds v = (flags & HASH_SET_TAKE_VALUE) ? value : sdsdup(value);
            dictAdd(o->ptr,f,v);
        }
    }
    // ... 释放 TAKE 标志的字符串 ...
    return update;
}
```

**Hash 编码转换触发条件**（`hashTypeConvert` 在 `t_hash.c:489`，`hashTypeTryConversion` 在 `t_hash.c:40`）：

| 触发条件 | 方向 | 函数 |
|---------|------|------|
| 字段数 > `hash_max_listpack_entries`（默认**512**）| listpack → HT | `hashTypeConvert` |
| 任意字段或值长度 > `hash_max_listpack_value`（默认64）| listpack → HT | `hashTypeConvert` |
| **无缩容**（HT → listpack 不支持）| — | `serverPanic("Not implemented")` |

**⚠️ 设计缺陷**：Hash 只有升级（listpack→HT），没有降级（HT→listpack）。大量删除字段后，内存无法自动回收到 listpack 编码。

### 3.4 zslInsert — 跳表插入

**源码位置**：`t_zset.c:133`
**解决什么问题**：在有序跳表中插入新节点，同时维护 `span`（用于 O(logN) 计算 rank）。

```c
// t_zset.c:133
zskiplistNode *zslInsert(zskiplist *zsl, double score, sds ele) {
    zskiplistNode *update[ZSKIPLIST_MAXLEVEL], *x;
    unsigned long rank[ZSKIPLIST_MAXLEVEL];
    int i, level;

    serverAssert(!isnan(score));  // ★ 前置条件：score 不能是 NaN（NaN 无法比较大小，会破坏跳表有序性）
    x = zsl->header;
    // ★ 阶段1：从最高层向下，找到每层的插入前驱节点（update[]）和累计跨度（rank[]）
    for (i = zsl->level-1; i >= 0; i--) {
        rank[i] = i == (zsl->level-1) ? 0 : rank[i+1];  // ★ 继承上层的累计跨度
        while (x->level[i].forward &&
                (x->level[i].forward->score < score ||
                    (x->level[i].forward->score == score &&
                    sdscmp(x->level[i].forward->ele,ele) < 0)))
        {
            rank[i] += x->level[i].span;  // ★ 累加跨度
            x = x->level[i].forward;
        }
        update[i] = x;  // ★ 第 i 层的插入前驱
    }

    // ★ 阶段2：随机生成新节点的层数
    level = zslRandomLevel();
    if (level > zsl->level) {
        // ★ 新层数超过当前最大层：初始化新层的 update[] 为 header
        for (i = zsl->level; i < level; i++) {
            rank[i] = 0;
            update[i] = zsl->header;
            update[i]->level[i].span = zsl->length;  // ★ 新层 span = 整个链表长度
        }
        zsl->level = level;
    }

    // ★ 阶段3：创建节点，插入每一层
    x = zslCreateNode(level,score,ele);
    for (i = 0; i < level; i++) {
        x->level[i].forward = update[i]->level[i].forward;
        update[i]->level[i].forward = x;

        // ★ 更新 span：新节点的 span = 前驱的旧 span - (rank[0] - rank[i])
        // rank[0] - rank[i] = 从第 i 层前驱到第 0 层前驱之间的节点数
        x->level[i].span = update[i]->level[i].span - (rank[0] - rank[i]);
        update[i]->level[i].span = (rank[0] - rank[i]) + 1;  // ★ +1 是新节点本身
    }

    // ★ 阶段4：更新未触及层的 span（新节点插入后，这些层的 span 都要 +1）
    for (i = level; i < zsl->level; i++) {
        update[i]->level[i].span++;
    }

    // ★ 阶段5：维护第 0 层的反向指针（用于 ZREVRANGE）
    x->backward = (update[0] == zsl->header) ? NULL : update[0];
    if (x->level[0].forward)
        x->level[0].forward->backward = x;
    else
        zsl->tail = x;
    zsl->length++;
    return x;
}
```

**span 计算的数学推导**：
```
设新节点 x 插入在第 i 层的 update[i] 和 update[i].forward 之间：
  update[i].span（旧）= update[i] 到 update[i].forward 之间的节点数
  rank[0] = 第 0 层前驱到 header 的距离
  rank[i] = 第 i 层前驱到 header 的距离
  rank[0] - rank[i] = 第 i 层前驱到第 0 层前驱之间的节点数

  x.span[i] = update[i].span（旧）- (rank[0] - rank[i])
             = x 到 update[i].forward 之间的节点数 ✓
  update[i].span（新）= (rank[0] - rank[i]) + 1
             = update[i] 到 x 之间的节点数 + x 本身 ✓
```

### 3.5 zslRandomLevel — 跳表层数随机生成

**源码位置**：`t_zset.c:122`

```c
// t_zset.c:122
int zslRandomLevel(void) {
    static const int threshold = ZSKIPLIST_P*RAND_MAX;  // ★ 0.25 * RAND_MAX
    int level = 1;
    while (random() < threshold)  // ★ 每次以 25% 概率晋升一层
        level += 1;
    return (level<ZSKIPLIST_MAXLEVEL) ? level : ZSKIPLIST_MAXLEVEL;
}
```

**概率分析**：
```
P(level=1) = 75%
P(level=2) = 25% * 75% = 18.75%
P(level=3) = 25%² * 75% = 4.69%
P(level=k) = 0.25^(k-1) * 0.75

期望层数 = 1/(1-0.25) = 1.33 层
期望内存 = 每节点平均 1.33 个 level 指针
```

**为什么选 0.25 而不是 0.5？**
- 0.5：期望层数 2，内存更多，但查找更快
- 0.25：期望层数 1.33，内存更省，查找稍慢
- Redis 选 0.25：内存优先（Redis 是内存数据库）

### 3.6 zsetConvert — ZSet 编码转换

**源码位置**：`t_zset.c:1167`

```c
// t_zset.c:1167
void zsetConvert(robj *zobj, int encoding) {
    if (zobj->encoding == encoding) return;

    if (zobj->encoding == OBJ_ENCODING_LISTPACK) {
        // ★ listpack → skiplist：遍历 listpack，逐个插入跳表和 dict
        zset *zs = zmalloc(sizeof(*zs));
        zs->dict = dictCreate(&zsetDictType);
        zs->zsl = zslCreate();

        eptr = lpSeek(zl,0);  // ★ 第一个元素（member）
        sptr = lpNext(zl,eptr); // ★ 第二个元素（score）
        while (eptr != NULL) {
            score = zzlGetScore(sptr);
            // ... 读取 member ...
            node = zslInsert(zs->zsl,score,ele);
            // ★ dict 的 value 指向跳表节点的 score 字段（共享内存！）
            serverAssert(dictAdd(zs->dict,ele,&node->score) == DICT_OK);
            zzlNext(zl,&eptr,&sptr);
        }
        zfree(zobj->ptr);
        zobj->ptr = zs;
        zobj->encoding = OBJ_ENCODING_SKIPLIST;

    } else if (zobj->encoding == OBJ_ENCODING_SKIPLIST) {
        // ★ skiplist → listpack：遍历跳表第 0 层，逐个追加到 listpack
        unsigned char *zl = lpNew(0);
        zs = zobj->ptr;
        dictRelease(zs->dict);  // ★ 先释放 dict（ele 由跳表节点持有）
        node = zs->zsl->header->level[0].forward;
        zfree(zs->zsl->header);
        zfree(zs->zsl);
        while (node) {
            zl = zzlInsertAt(zl,NULL,node->ele,node->score);
            next = node->level[0].forward;
            zslFreeNode(node);  // ★ 释放跳表节点（包括 ele SDS）
            node = next;
        }
        zfree(zs);
        zobj->ptr = zl;
        zobj->encoding = OBJ_ENCODING_LISTPACK;
    }
}
```

**ZSet 编码转换触发条件**（`t_zset.c:1242`）：

| 触发条件 | 方向 | 函数 |
|---------|------|------|
| 元素数 > `zset_max_listpack_entries`（默认128）| listpack → skiplist | `zsetConvert` |
| 任意 member 长度 > `zset_max_listpack_value`（默认64）| listpack → skiplist | `zsetConvert` |
| 元素数 ≤ 阈值 **且** member 长度 ≤ 阈值 **且** `lpSafeToAdd(NULL, totelelen)` | skiplist → listpack | `zsetConvertToListpackIfNeeded` |

> ⚠️ **第三个条件**：`lpSafeToAdd(NULL, totelelen)` 检查所有 member 的总字节数是否安全（防止 listpack 过大）。这是文档中之前遗漏的条件。

**⚠️ 与 Hash 的区别**：ZSet **支持降级**（skiplist→listpack），Hash **不支持降级**（HT→listpack 未实现）。

---

## 第 4 部分：运行时验证

### 4.1 验证计划

1. 验证 `sizeof(robj)`、`sizeof(zskiplist)`、`sizeof(zset)` 等关键结构体大小
2. 验证 String 编码选择（INT/EMBSTR/RAW 的边界）
3. 验证 Hash 编码转换触发条件（listpack→HT）
4. 验证 ZSet 跳表层数分布（zslRandomLevel 的概率）

### 4.2 C 程序验证结果（真实运行）

```
【robj】
  sizeof(robj)           = 16 bytes ✅
  offsetof(refcount)     = 4
  offsetof(ptr)          = 8
  → type:4 + encoding:4 + lru:24 = 32 bits = 4 bytes ✅

【zskiplist】
  sizeof(zskiplist)      = 32 bytes ✅
  offsetof(header)=0, offsetof(tail)=8, offsetof(length)=16, offsetof(level)=24

【zset】
  sizeof(zset)           = 16 bytes ✅

【zskiplistNode (1层)】
  sizeof(zskiplistNode)  = 40 bytes
  sizeof(zskiplistLevel) = 16 bytes
  → ele(8) + score(8) + backward(8) + level[1](16) = 40 bytes ✅

【sdshdr8 (header only)】
  sizeof(sdshdr8)        = 3 bytes ✅

【EMBSTR 44字节边界】
  sizeof(robj)=16 + sizeof(sdshdr8)=3 + 44 + 1(\0) = 64 bytes
  → jemalloc 64字节 arena: ✅ 恰好64字节

【quicklist】
  sizeof(quicklist)      = 40 bytes

【quicklistNode】
  sizeof(quicklistNode)  = 40 bytes

【intset (header only)】
  sizeof(intset)         = 8 bytes ✅

【zslRandomLevel 概率分布（模拟100万次）】
  level=1: 750696 次 (75.07%)
  level=2: 186877 次 (18.69%)
  level=3: 46706  次 (4.67%)
  level=4: 11736  次 (1.17%)
  level=5: 2988   次 (0.30%)
  平均层数 ≈ 1.3265（理论值 1/(1-0.25) = 1.3333）✅

【listpack 最小大小（空 listpack）】
  LP_HDR_SIZE(6) + LP_EOF(1) = 7 bytes ✅
```

### 4.3 redis-cli 验证结果（真实运行）

```
=== String 编码验证 ===
SET int_key 12345        → OBJECT ENCODING = int     ✅
SET embstr_key "hello"   → OBJECT ENCODING = embstr  ✅
SET embstr44_key (44字节) → OBJECT ENCODING = embstr  ✅（44字节仍是embstr）
SET raw_key (45字节)      → OBJECT ENCODING = raw     ✅（45字节转为raw）

=== Hash 编码验证 ===
⚠️ 发现大纲错误：hash-max-listpack-entries 默认值是 512，不是 128！
512个字段时编码: listpack
513个字段时编码: hashtable  ✅（真实阈值是512，不是128）

=== ZSet 编码验证 ===
128个元素时编码: listpack
129个元素时编码: skiplist  ✅（真实阈值是128，与 zset-max-listpack-entries=128 一致）

=== Set 编码验证 ===
⚠️ 发现大纲错误：Redis 7.0 的 Set 没有 listpack 编码！
  - t_set.c 中完全没有 OBJ_ENCODING_LISTPACK 相关代码
  - Set 只有 intset（全整数）和 hashtable（其他）两种编码
  - 大纲中"Set 支持 listpack 编码（7.0新增）"是错误的
  - CONFIG GET set-max-listpack-entries 命令返回 ERR（该配置不存在）
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

| # | 问题 | 来源 |
|---|------|------|
| Q1 | Hash 的 `hash-max-listpack-entries` 默认值是 128 还是 512？ | 验证发现大纲错误 |
| Q2 | Set 在 Redis 7.0 中是否支持 listpack 编码？ | 验证发现大纲错误 |
| Q3 | EMBSTR 修改后为什么转为 RAW？ | 设计疑问 |
| Q4 | ZSet 的 dict 和 skiplist 如何共享 member SDS？ | 内存管理疑问 |
| Q5 | `tryObjectEncoding` 什么时候被调用？ | 调用时机疑问 |
| Q6 | Hash 为什么不支持 HT→listpack 降级？ | 设计决策疑问 |

### 5.2 解答

#### Q1：Hash 的 `hash-max-listpack-entries` 默认值

**✅ 已验证**：默认值是 **512**，不是 128。

```bash
CONFIG GET hash-max-listpack-entries → 512
CONFIG GET hash-max-listpack-value   → 64
```

大纲中写的 128 是 ZSet 的阈值（`zset-max-listpack-entries=128`），被错误地套用到了 Hash 上。

**修正后的编码转换阈值对比**：

| 类型 | 编码转换 | 元素数阈值 | 元素大小阈值 |
|------|---------|-----------|------------|
| Hash | listpack → HT | > 512 | > 64 bytes |
| ZSet | listpack → skiplist | > 128 | > 64 bytes |
| List | **无编码转换**（始终是 quicklist）| — | fill 控制节点内 listpack 大小 |
| Set | intset → HT | > 512（全整数）| 非整数立即转 |

#### Q2：Set 在 Redis 7.0 中是否支持 listpack 编码？

**✅ 已验证**：**不支持**。

通过源码检查（`t_set.c`）和 redis-cli 验证：
- `t_set.c` 中完全没有 `OBJ_ENCODING_LISTPACK` 相关代码
- `CONFIG GET set-max-listpack-entries` 返回 ERR（该配置不存在）
- Set 只有两种编码：`intset`（全整数）和 `hashtable`（其他）

**大纲中的错误来源**：可能混淆了 Redis 7.2 的特性（7.2 才为 Set 添加了 listpack 编码），Redis 7.0 中 Set 没有 listpack 编码。

#### Q3：EMBSTR 修改后为什么转为 RAW？

**原因**：EMBSTR 的 `robj` 和 `sdshdr8` 是一块连续内存，`sdshdr8.alloc == len`（没有预留空间）。任何追加操作都需要重新分配内存，而重新分配后就不再是连续内存了，所以直接转为 RAW。

```c
// object.c 中 EMBSTR 修改时的处理：
// 修改 EMBSTR 时，先 decrRefCount 旧对象，再创建新的 RAW 对象
// 这就是为什么 EMBSTR 被称为"不可修改"的编码
```

#### Q4：ZSet 的 dict 和 skiplist 如何共享 member SDS？

**关键设计**（`t_zset.c:50`）：
```
// 注释原文：
// Note that the SDS string representing the element is the same in both
// the hash table and skiplist in order to save memory. What we do in order
// to manage the shared SDS string more easily is to free the SDS string
// only in zslFreeNode(). The dictionary has no value free method set.
// So we should always remove an element from the dictionary, and later from
// the skiplist.
```

- `ele` SDS 由**跳表节点持有**，dict 只存指针（不负责释放）
- 删除时：**先从 dict 删除**（不释放 ele），**再从跳表删除**（`zslFreeNode` 释放 ele）
- `zsetConvert` 时：先 `dictRelease`（不释放 ele），再遍历跳表节点释放

#### Q5：`tryObjectEncoding` 什么时候被调用？

**✅ 已验证**（`t_string.c`）：在命令处理函数中**直接对 argv 调用**，而非 `dbAdd` 之后。

```c
// t_string.c:301（setCommand 中）
c->argv[2] = tryObjectEncoding(c->argv[2]);  // ★ 对 value 参数编码优化

// t_string.c:434（getsetCommand 中）
c->argv[2] = tryObjectEncoding(c->argv[2]);

// t_string.c:582（msetCommand 中，批量处理）
c->argv[j+1] = tryObjectEncoding(c->argv[j+1]);
```

**调用时机**：在命令函数执行时，**写入 DB 之前**，先对 value 参数进行编码优化（INT/EMBSTR/RAW），然后再调用 `dbAdd`/`dbOverwrite`。这样写入 DB 的对象已经是最优编码。

#### Q6：Hash 为什么不支持 HT→listpack 降级？

**源码证据**（`t_hash.c`）：
```c
void hashTypeConvert(robj *o, int enc) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        hashTypeConvertListpack(o, enc);
    } else if (o->encoding == OBJ_ENCODING_HT) {
        serverPanic("Not implemented");  // ★ 明确不支持！
    }
}
```

**设计原因**：
1. 降级需要遍历所有字段，O(N) 操作，可能阻塞主线程
2. 实际场景中，Hash 字段数量很少会从大变小（业务特性）
3. 如果需要节省内存，可以用 `OBJECT ENCODING` 检查后手动重建

---

## 数据结构关系图

```mermaid
classDiagram
    class robj {
        +unsigned type:4
        +unsigned encoding:4
        +unsigned lru:24
        +int refcount
        +void* ptr
    }

    class SDS {
        +uint8_t len
        +uint8_t alloc
        +unsigned char flags
        +char buf[]
    }

    class listpack {
        +uint32_t total_bytes
        +uint16_t num_elements
        +entry[] entries
        +0xFF EOF
    }

    class dict {
        +dictType* type
        +dictEntry** ht_table[2]
        +unsigned long ht_used[2]
        +long rehashidx
    }

    class quicklist {
        +quicklistNode* head
        +quicklistNode* tail
        +unsigned long count
        +signed int fill
    }

    class quicklistNode {
        +quicklistNode* prev
        +quicklistNode* next
        +unsigned char* entry
        +size_t sz
    }

    class zset {
        +dict* dict
        +zskiplist* zsl
    }

    class zskiplist {
        +zskiplistNode* header
        +zskiplistNode* tail
        +unsigned long length
        +int level
    }

    class zskiplistNode {
        +sds ele
        +double score
        +zskiplistNode* backward
        +zskiplistLevel level[]
    }

    class intset {
        +uint32_t encoding
        +uint32_t length
        +int8_t contents[]
    }

    robj --> SDS : STRING RAW/EMBSTR
    robj --> listpack : HASH(小)/ZSET(小)
    robj --> dict : HASH(大)/SET(大)
    robj --> quicklist : LIST(唯一编码)
    robj --> zset : ZSET(大)
    robj --> intset : SET(整数)
    quicklist --> quicklistNode : 双向链表
    quicklistNode --> listpack : entry指向
    zset --> dict : member→score
    zset --> zskiplist : score排序
    zskiplist --> zskiplistNode : 跳表节点
    zskiplistNode --> SDS : ele共享
    dict --> SDS : key共享(ZSet场景)
```

---

## 总结

### 7.1 数据结构层面

| 类型 | 小编码 | 大编码 | 关键阈值（默认値）|
|------|--------|--------|---------------|
| String | INT（整数）/ EMBSTR（≤44B）| RAW | 44 字节 |
| List | **无小编码** | quicklist（唯一编码）| fill=-2（8KB/节点）|
| Hash | listpack | dict | **512 元素** / 64 字节 |
| Set | intset（全整数）| dict | 512 元素（整数）|
| ZSet | listpack | skiplist+dict | 128 元素 / 64 字节 |
| Stream | — | rax+listpack | — |

**⚠️ 四处大纲错误（已验证修正）**：
1. Hash 的 `hash-max-listpack-entries` 默认値是 **512**，不是 128
2. Redis 7.0 的 Set **没有** listpack 编码（7.2 才有）
3. Redis 7.0 的 List **没有** listpack 小编码，只有 quicklist
4. `sizeof(dictEntry)` 在非集群模式是 **24 bytes**（第四章已修正）

### 7.2 算法层面

| 算法 | 核心思路 | 时间复杂度 |
|------|---------|----------|
| String 编码选择 | INT→EMBSTR→RAW 三级降级，jemalloc 64B 对齐 | O(1) |
| Hash 编码转换 | 超出阈值时 listpack→dict，**不支持降级** | O(N) |
| ZSet 跳表插入 | update[]+rank[] 双数组维护 span，O(logN) 插入 | O(logN) |
| ZSet 层数随机 | P=0.25 几何分布，期望 1.33 层，内存优先 | O(1) |
| ZSet 编码转换 | **支持双向转换**（listpack⇔skiplist），Hash 只支持单向 | O(N) |
| List 编码 | **只有 quicklist**，没有编码转换，fill 控制节点内 listpack 大小 | O(1) push/pop |

### 7.3 面试高频考点

1. **EMBSTR 为什么是 44 字节**：jemalloc 64B arena = 16(robj) + 3(sdshdr8) + 44 + 1(\0)
2. **ZSet 为什么用跳表不用红黑树**：实现简单、范围查询天然支持、内存局部性好
3. **ZSet 的双索引设计**：skiplist 按 score 排序（范围查询），dict 按 member 查找（O(1) ZSCORE）
4. **Hash 默认阈值是 512 不是 128**：面试常见陷阱，ZSet 才是 128
5. **Redis 7.0 的 Set 没有 listpack**：7.2 才引入，7.0 只有 intset 和 hashtable
6. **Redis 7.0 的 List 只有 quicklist**：没有 listpack 小编码，fill 参数控制节点内 listpack 大小
7. **ZSet 降级有第三个条件**：`lpSafeToAdd(NULL, totelelen)` 检查总字节数安全性

---

> 📅 **分析完成时间**：2026-03-03
> 📁 **文档路径**：`src/md/types/types-Complete.md`
> 🔗 **验证程序**：`src/md/types/tmp-file/verify_types.c`
