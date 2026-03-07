
# Redis 8.0 核心变化对比分析

> **分析基准**：`remotes/github/7.0`（Redis 7.0.15）vs `unstable`（Redis 8.0 开发主干）  
> **分析方法**：`git diff remotes/github/7.0 unstable`，所有结论来自本地源码  
> **聚焦原则**：只讲最核心的架构级变化，不讲细枝末节

---

## 目录

1. [变化全景图](#一变化全景图)
2. [核心变化一：keyspace 分片化（kvstore）](#二核心变化一keyspace-分片化kvstore)
3. [核心变化二：kvobj — key 内嵌到 value 对象](#三核心变化二kvobj--key-内嵌到-value-对象)
4. [核心变化三：Hash Field Expiration（HFE）](#四核心变化三hash-field-expirationhfe)
5. [核心变化四：IO 线程架构重构](#五核心变化四io-线程架构重构)
6. [核心变化五：dict 回调体系扩展](#六核心变化五dict-回调体系扩展)
7. [数据结构关系图](#七数据结构关系图)
8. [总结](#八总结)

---

## 一、变化全景图

### 1.1 新增文件（架构级）

| 文件 | 作用 | 影响范围 |
|------|------|---------|
| `kvstore.c/h` | keyspace 分片存储（dict 数组） | `redisDb.keys`、`redisDb.expires` 全面替换 |
| `ebuckets.c/h` | 基于 rax-tree 的过期时间桶 | HFE 核心数据结构 |
| `estore.c/h` | 基于 ebuckets 的过期存储（支持分片） | `redisDb.subexpires`（HFE 全局索引） |
| `mstr.c/h` | 不可变字符串 + 可选元数据 | Hash 字段存储（替代 sds） |
| `fwtree.c/h` | Fenwick 树（树状数组） | estore 中高效统计非空桶 |
| `iothread.c` | IO 线程完整事件循环 | 网络 IO 多线程架构 |
| `memory_prefetch.c/h` | 批量命令内存预取 | 主线程命令处理性能优化 |
| `threads_mngr.c/h` | 线程管理器 | IO 线程生命周期管理 |
| `eventnotifier.c/h` | 线程间事件通知 | IO 线程 ↔ 主线程通信 |

### 1.2 核心结构变化对比

```
Redis 7.0                          Redis 8.0 (unstable)
─────────────────────────────────  ──────────────────────────────────────
redisDb {                          redisDb {
  dict *dict;          ──────────►   kvstore *keys;       ← 分片化
  dict *expires;       ──────────►   kvstore *expires;    ← 分片化
                                     estore *subexpires;  ← 新增（HFE）
  ...                                ...
}                                  }

redisObject {                      redisObject {
  unsigned type:4;                   unsigned type:4;
  unsigned encoding:4;               unsigned encoding:4;
  unsigned lru:LRU_BITS;             unsigned lru:LRU_BITS;
  int refcount;        ──────────►   unsigned iskvobj:1;  ← 新增
  void *ptr;                         unsigned expirable:1;← 新增
}                                    unsigned refcount:OBJ_REFCOUNT_BITS;
                                     void *ptr;
                                   }

Hash 字段存储（7.0）               Hash 字段存储（8.0）
  sds key → sds value              mstr key（可附加 TTL 元数据）→ sds value
  无字段级 TTL                     字段级 TTL（HFE）

IO 线程（7.0）                     IO 线程（8.0）
  主线程 epoll                     每个 IOThread 有独立 aeEventLoop
  IO 线程只做读写                  IO 线程完整处理网络 IO
  无独立事件循环                   最多 128 个 IO 线程
```

---

## 二、核心变化一：keyspace 分片化（kvstore）

### 2.1 解决什么问题

**Redis 7.0 的问题**：`redisDb.dict` 是单个哈希表，在集群模式下，所有 key 混在一起，无法高效地按 slot 访问。要找某个 slot 的所有 key，必须全表扫描。

**Redis 8.0 的解法**：引入 `kvstore`——一个 **dict 数组**，每个 dict 对应一个 slot（或一组 slot），可以直接按 slot 索引访问。

### 2.2 redisDb 结构对比

**Redis 7.0**（`remotes/github/7.0:src/server.h:922`）：
```c
typedef struct redisDb {
    dict *dict;                 /* The keyspace for this DB */
    dict *expires;              /* Timeout of keys with a timeout set */
    dict *blocking_keys;
    dict *ready_keys;
    dict *watched_keys;
    int id;
    long long avg_ttl;
    unsigned long expires_cursor;
    list *defrag_later;
    clusterSlotToKeyMapping *slots_to_keys; /* ★ 集群模式下额外维护 slot→key 映射 */
} redisDb;
```

**Redis 8.0**（`unstable:src/server.h:1112`）：
```c
typedef struct redisDb {
    kvstore *keys;              /* The keyspace for this DB. As metadata, holds keysizes histogram */
    kvstore *expires;           /* Timeout of keys with a timeout set */
    estore *subexpires;         /* Timeout of sub-keys with a timeout set. (Currently only used for hashes) */
    dict *blocking_keys;
    dict *blocking_keys_unblock_on_nokey;  /* ★ 新增：XREADGROUP 场景 */
    dict *ready_keys;
    dict *watched_keys;
    int id;
    long long avg_ttl;
    unsigned long expires_cursor;
    /* ★ 注意：defrag_later 和 slots_to_keys 都消失了！
     * slots_to_keys 的功能被 kvstore 本身承担 */
} redisDb;
```

**关键变化**：
- `dict *dict` → `kvstore *keys`：keyspace 从单 dict 变为 dict 数组
- `dict *expires` → `kvstore *expires`：过期表同样分片
- `clusterSlotToKeyMapping *slots_to_keys` **消失**：slot→key 映射由 kvstore 内置
- 新增 `estore *subexpires`：HFE 全局索引（见第四节）

### 2.3 kvstore 结构

**`kvstore.h`**（`unstable:src/kvstore.h`）：

```c
/* kvstore 是 dict 数组的封装
 * 在集群模式下，每个 slot 对应一个 dict
 * 在单机模式下，只有一个 dict（兼容旧行为） */
typedef struct _kvstore kvstore;

/* 创建 kvstore
 * num_dicts_bits: dict 数量的 log2（0 = 1个dict，14 = 16384个dict）
 * flags: KVSTORE_ALLOCATE_DICTS_ON_DEMAND | KVSTORE_FREE_EMPTY_DICTS */
kvstore *kvstoreCreate(dictType *type, int num_dicts_bits, int flags);

/* 按 dict 索引访问 */
dict *kvstoreGetDict(kvstore *kvs, int didx);

/* 按 key 查找所在的 dict 索引 */
int kvstoreFindDictIndexByKeyIndex(kvstore *kvs, unsigned long target);
```

**设计亮点**：
- `KVSTORE_ALLOCATE_DICTS_ON_DEMAND`：按需分配 dict，空 slot 不占内存
- `KVSTORE_FREE_EMPTY_DICTS`：dict 变空后自动释放
- 内置 `keysizes_hist`：key 大小直方图，用于统计分析

### 2.4 架构影响

```mermaid
graph LR
    subgraph Redis 7.0
        DB7[redisDb] --> D7[dict *dict\n所有key混在一起]
        DB7 --> E7[dict *expires]
        DB7 --> S7[clusterSlotToKeyMapping\n额外维护slot→key]
    end
    subgraph Redis 8.0
        DB8[redisDb] --> KV8[kvstore *keys\ndict数组，按slot分片]
        DB8 --> KVE8[kvstore *expires]
        DB8 --> ES8[estore *subexpires\nHFE全局索引]
        KV8 --> D0[dict slot-0]
        KV8 --> D1[dict slot-1]
        KV8 --> DN[dict slot-N]
    end
```

---

## 三、核心变化二：kvobj — key 内嵌到 value 对象

### 3.1 解决什么问题

**Redis 7.0 的问题**：每个 key-value 对需要两次独立内存分配：
1. `dictEntry`（存 key 指针 + value 指针）
2. `robj`（value 对象）

key 和 value 分散在内存中，CPU cache miss 严重。

**Redis 8.0 的解法**：引入 `kvobj`——将 key 直接内嵌到 value 对象的内存布局中，一次分配搞定。

### 3.2 redisObject 结构变化

**Redis 7.0**（`remotes/github/7.0:src/server.h`）：
```c
struct redisObject {
    unsigned type:4;
    unsigned encoding:4;
    unsigned lru:LRU_BITS;
    int refcount;
    void *ptr;
};
/* sizeof = 16 bytes */
```

**Redis 8.0**（`unstable:src/server.h:1041`）：
```c
struct redisObject {
    unsigned type:4;
    unsigned encoding:4;
    unsigned lru:LRU_BITS;
    unsigned iskvobj : 1;    /* ★ 新增：1 表示此对象是 kvobj（key 内嵌） */
    unsigned expirable : 1;  /* ★ 新增：1 表示有过期时间附加（kvobj 专用） */
    unsigned refcount : OBJ_REFCOUNT_BITS;
    void *ptr;
};
```

### 3.3 kvobj 内存布局

`kvobj` 本质上是 `robj` 的别名（`typedef struct redisObject kvobj`），但其内存布局在 `robj` 之前/之后附加了额外数据：

```
带过期时间的 kvobj（key="mykey"）：
┌──────────────┬──────────────┬──────────────┬────────────────────┐
│ serverObject │ Expiry Time  │ key-hdr-size │ sdshdr5 "mykey" \0 │
│   16 bytes   │   8 bytes    │   1 byte     │  1 + 5 + 1 bytes   │
└──────────────┴──────────────┴──────────────┴────────────────────┘
                                              ↑
                              kvobj 指针指向这里（robj 头部）

带内嵌 value 的 kvobj（key="mykey", value="myvalue"）：
┌──────────────┬──────────────┬────────────────────┬──────────────────────┐
│ serverObject │ key-hdr-size │ sdshdr5 "mykey" \0 │ sdshdr8 "myvalue" \0 │
│   16 bytes   │   1 byte     │  1 + 5 + 1 bytes   │  3 + 7 + 1 bytes     │
└──────────────┴──────────────┴────────────────────┴──────────────────────┘
```

**设计决策**：
- key 内嵌减少了一次 `malloc`，提升 cache locality
- `iskvobj` 标志位让代码可以安全地区分普通 `robj` 和 `kvobj`
- `expirable` 标志位避免了每次都要检查过期时间是否存在

---

## 四、核心变化三：Hash Field Expiration（HFE）

### 4.1 解决什么问题

**Redis 7.0 的问题**：TTL 只能设置在 key 级别，无法对 Hash 的某个字段单独设置过期时间。常见场景（如 session 中某个字段过期）只能用 Lua 脚本模拟，性能差。

**Redis 8.0 的解法**：引入 **Hash Field Expiration（HFE）**，支持对 Hash 的单个字段设置 TTL。新增命令：`HEXPIRE`、`HPEXPIRE`、`HEXPIREAT`、`HPEXPIREAT`、`HTTL`、`HPTTL`、`HPERSIST`、`HEXPIRETIME`、`HPEXPIRETIME`。

### 4.2 HFE 数据结构体系

HFE 引入了一套全新的数据结构，层次如下：

```mermaid
graph TD
    subgraph 全局层
        DB[redisDb] --> ES[estore *subexpires\n全局HFE索引\n每个有HFE的hash注册最早过期时间]
    end
    subgraph Hash实例层
        HASH[Hash Object] --> DICT[dict\n字段存储\ndictType=mstrHashDictTypeWithHFE]
        DICT --> META[dict metadata\nebuckets实例\n存储本hash所有字段的过期时间]
    end
    subgraph 字段层
        FIELD[hfield\n= mstr字符串\n可选附加ExpireMeta]
    end
    ES --> HASH
    META --> FIELD
```

### 4.3 mstr — 不可变字符串 + 可选元数据

**`mstr.h`**（`unstable:src/mstr.h`）：

`mstr`（M-String）是专为 HFE 设计的不可变字符串，可以在字符串头部之前附加任意元数据（如 TTL）。

```
无元数据的 mstr（mstrhdr8）：
┌──────────────────────────────────────────────────────┐
│ mstrhdr8                       │ c-string │          │
├────────┬────────┬────────┬─────┼──────────┼──────────┤
│ 8b Len │ 2b Type│m-bit=0 │5b   │ ?bytes   │ \0       │
└──────────────────────────────────────────────────────┘
                                  ↑
                    mstrNew() 返回指向这里

带元数据的 mstr（m-bit=1，附加 ExpireMeta）：
┌──────────────────────────────────────────────────────────────────────┐
│ ExpireMeta    │ mflags │ mstrhdr8                   │ c-string │     │
├───────────────┼────────┼────────┬────────┬──────────┼──────────┼─────┤
│ ?bytes        │ 16b    │ 8b Len │ 2b Type│m-bit=1   │ ?bytes   │ \0  │
└──────────────────────────────────────────────────────────────────────┘
                                                       ↑
                                     mstrNewWithMeta() 返回指向这里
```

**关键设计**：
- `m-bit`（metadata bit）：标志位，1 表示有元数据附加
- `mflags`（16 bits）：每个 bit 对应一种元数据类型，按需附加
- 元数据在字符串头部**之前**，通过负偏移访问
- 与 `sds` 的区别：`mstr` 是**不可变**的，没有 `append`/`split` 等修改 API

### 4.4 ebuckets — 基于 rax-tree 的过期时间桶

**`ebuckets.h`**（`unstable:src/ebuckets.h`）：

`ebuckets` 是 HFE 的核心索引结构，用过期时间作为 key，将字段组织成时间桶。

```
ebuckets 结构（rax-tree 模式）：

BUCKETS（rax-tree，key=过期时间下界）
  [ 00-10ms ] → Segment0（最多 EB_SEG_MAX_ITEMS 个字段，循环链表）
  [ 11-36ms ] → Segment1
  [ 37-76ms ] → Segment2

当 Segment 满时自动分裂（split）：
  [ 11-76ms ] → Segment1(16个字段)
       ↓ 插入新字段触发分裂
  [ 11-36ms ] → Segment1(9个字段)
  [ 37-76ms ] → Segment2(7个字段)
```

**设计亮点**：
- 小数据量时退化为链表（避免 rax-tree 开销）
- 每个 Segment 是循环链表，支持 O(1) 中间删除
- 过期时间作为 rax-tree 的 key，范围查询高效

### 4.5 HFE 两级过期机制

```mermaid
sequenceDiagram
    participant AE as activeExpireCycle()
    participant ES as estore *subexpires（全局）
    participant HASH as Hash Instance
    participant EB as ebuckets（字段级）

    AE->>ES: 查找最早过期的 hash
    ES->>AE: 返回 hash 对象
    AE->>HASH: 触发字段级过期扫描
    HASH->>EB: ebExpire() 扫描过期字段
    EB->>HASH: 删除过期字段
    HASH->>ES: 更新全局索引（新的最早过期时间）
```

**两级设计的原因**：
- 全局 `estore` 只存每个 hash 的**最早**字段过期时间，不存所有字段
- 避免全局索引过大（一个 hash 可能有数万字段）
- 主动过期时先找到"有字段要过期的 hash"，再进入该 hash 做字段级扫描

### 4.6 dictType 升级

**Redis 7.0** Hash 字段存储：
```c
/* t_hash.c */
dictType hashDictType = {
    dictSdsHash,          /* hash function */
    NULL,                 /* key dup */
    NULL,                 /* val dup */
    dictSdsKeyCompare,    /* key compare */
    dictSdsDestructor,    /* key destructor */
    dictSdsDestructor,    /* val destructor */
    NULL                  /* allow to resize */
};
/* 字段 key 类型：sds */
```

**Redis 8.0** Hash 字段存储（`unstable:src/t_hash.c:64`）：
```c
/* 普通 Hash（无 HFE）*/
dictType mstrHashDictType = {
    dictSdsHash,                    /* lookup hash function（用 sds 查找）*/
    NULL,
    NULL,
    dictSdsMstrKeyCompare,          /* ★ 支持 sds 查找 mstr key */
    dictHfieldDestructor,           /* ★ 字段析构（释放 mstr）*/
    dictSdsDestructor,
    .storedHashFunction = dictMstrHash,      /* ★ 存储时用 mstr hash */
    .storedKeyCompare = dictHfieldKeyCompare,/* ★ 存储时用 mstr compare */
};

/* 带 HFE 的 Hash（有字段过期时间）*/
dictType mstrHashDictTypeWithHFE = {
    /* ... 同上 ... */
    .dictMetadataBytes = hashDictWithExpireMetadataBytes, /* ★ dict 附加 ebuckets 元数据 */
    .onDictRelease = hashDictWithExpireOnRelease,         /* ★ 释放时清理 ebuckets */
};
```

**关键设计**：
- 普通 Hash 用 `mstrHashDictType`，字段是 `mstr`（无元数据）
- 一旦有字段设置了 TTL，**整个 dict 的 dictType 切换**为 `mstrHashDictTypeWithHFE`
- `dictMetadataBytes` 让 dict 自带 `ebuckets` 实例（字段级过期索引）

---

## 五、核心变化四：IO 线程架构重构

### 5.1 Redis 7.0 的 IO 线程（旧架构）

**`io-threads` 模式**（`src/networking.c`）：
- IO 线程只负责**读取请求**和**发送响应**
- 命令解析和执行仍在主线程
- 主线程通过全局数组 `io_threads_list[]` 分发任务
- IO 线程没有独立的事件循环，靠主线程轮询激活

```
Redis 7.0 IO 线程模型：
主线程 epoll → 读取数据 → 分发给 IO 线程 → IO 线程解析 → 主线程执行命令 → IO 线程发送响应
```

### 5.2 Redis 8.0 的 IO 线程（新架构）

**`iothread.c`**（`unstable:src/iothread.c`）：

每个 IO 线程有**完整的事件循环**，独立处理网络 IO：

```c
/* unstable:src/server.h:1472 */
typedef struct __attribute__((aligned(CACHE_LINE_SIZE))) {
    uint8_t id;                                 /* IO 线程 ID */
    pthread_t tid;                              /* pthread ID */
    redisAtomic int paused;                     /* 暂停状态（主线程可暂停 IO 线程）*/
    redisAtomic int running;                    /* 运行状态 */
    aeEventLoop *el;                            /* ★ 独立的事件循环！*/
    list *pending_clients;                      /* 待写客户端列表 */
    list *processing_clients;                   /* 正在处理的客户端 */
    eventNotifier *pending_clients_notifier;    /* ★ 线程间通知机制 */
    pthread_mutex_t pending_clients_mutex;
    list *pending_clients_to_main_thread;       /* 待交还主线程的客户端 */
    list *clients;                              /* IO 线程管理的客户端列表 */
} IOThread;
```

### 5.3 新旧架构对比

| 维度 | Redis 7.0 | Redis 8.0 |
|------|-----------|-----------|
| IO 线程事件循环 | ❌ 无，靠主线程轮询 | ✅ 每个 IO 线程有独立 `aeEventLoop` |
| 最大 IO 线程数 | 128（`IO_THREADS_MAX_NUM`）| 128（`IO_THREADS_MAX_NUM`）|
| 客户端绑定 | 动态分配 | 客户端绑定到固定 IO 线程（`client.tid`）|
| 线程间通信 | 全局数组 + 自旋等待 | `eventNotifier`（管道/eventfd）|
| 暂停机制 | 无 | `pauseIOThread()`/`resumeIOThread()` |
| 命令执行 | 主线程 | 主线程（IO 线程只做网络 IO）|

### 5.4 client 结构变化

**Redis 8.0 新增字段**（`unstable:src/server.h:1329`）：
```c
typedef struct client {
    /* ... */
    uint8_t tid;            /* ★ 绑定的 IO 线程 ID */
    uint8_t running_tid;    /* ★ 当前运行在哪个线程（用于安全检查）*/
    /* ... */
    listNode *io_thread_client_list_node; /* ★ 在 IO 线程客户端列表中的节点 */
    /* ... */
} client;
```

### 5.5 内存预取优化（memory_prefetch）

**`memory_prefetch.c`**（`unstable:src/memory_prefetch.c`）：

主线程在处理一批命令前，先**批量预取**所有命令涉及的 key 的内存，利用 CPU 预取指令（`__builtin_prefetch`）隐藏内存延迟：

```c
/* 预取状态机（5个状态）*/
typedef enum {
    PREFETCH_BUCKET,   /* 预取 dict bucket */
    PREFETCH_ENTRY,    /* 预取 dictEntry */
    PREFETCH_KVOBJ,    /* 预取 kvobj */
    PREFETCH_VALDATA,  /* 预取 value 数据 */
    PREFETCH_DONE      /* 完成 */
} PrefetchState;
```

**设计思路**：
- 一批命令（batch）的 key 同时进入预取状态机
- 每个 key 独立推进状态机，互不阻塞
- 当所有 key 都到达 `PREFETCH_DONE` 后，再统一执行命令
- 效果：将串行的"查找→等待内存→查找→等待内存"变为"批量预取→批量执行"

---

## 六、核心变化五：dict 回调体系扩展

### 6.1 新增回调

**Redis 7.0 `dictType`**（`remotes/github/7.0:src/dict.h`）：
```c
typedef struct dictType {
    uint64_t (*hashFunction)(const void *key);
    void *(*keyDup)(dict *d, const void *key);
    void *(*valDup)(dict *d, const void *obj);
    int (*keyCompare)(const void *key1, const void *key2);
    void (*keyDestructor)(dict *d, void *key);
    void (*valDestructor)(dict *d, void *obj);
    int (*resizeAllowed)(size_t moreMem, double usedRatio);
    size_t (*dictMetadataBytes)(dict *d);
    void *userdata;
    unsigned int no_value:1;
    unsigned int keys_are_odd:1;
} dictType;
```

**Redis 8.0 `dictType`**（`unstable:src/dict.h:53`）：
```c
typedef struct dictType {
    uint64_t (*hashFunction)(const void *key);
    void *(*keyDup)(dict *d, const void *key);
    void *(*valDup)(dict *d, const void *obj);
    int (*keyCompare)(dictCmpCache *cache, const void *key1, const void *key2); /* ★ 新增 cache 参数 */
    void (*keyDestructor)(dict *d, void *key);
    void (*valDestructor)(dict *d, void *obj);
    int (*resizeAllowed)(size_t moreMem, double usedRatio);
    void (*rehashingStarted)(dict *d);    /* ★ 新增：rehash 开始回调 */
    void (*rehashingCompleted)(dict *d);  /* ★ 新增：rehash 完成回调 */
    void (*bucketChanged)(dict *d, long long delta); /* ★ 新增：bucket 数量变化回调 */
    size_t (*dictMetadataBytes)(dict *d);
    void *userdata;
    unsigned int no_value:1;
    unsigned int keys_are_odd:1;
    unsigned int force_full_rehash:1;     /* ★ 新增：强制全量 rehash */
    /* ★ 新增：支持两套 hash/compare 函数（lookup key vs stored key）*/
    uint64_t (*storedHashFunction)(const void *key);
    int (*storedKeyCompare)(dictCmpCache *cache, const void *key1, const void *key2);
    void (*onDictRelease)(dict *d);       /* ★ 新增：dict 释放回调 */
} dictType;
```

### 6.2 新增回调的用途

| 新增回调 | 用途 | 使用场景 |
|---------|------|---------|
| `rehashingStarted` | rehash 开始时通知 kvstore 更新内部状态 | kvstore 需要知道哪个 dict 在 rehash |
| `rehashingCompleted` | rehash 完成时通知 kvstore | kvstore 更新非空 dict 计数 |
| `bucketChanged` | bucket 数量变化时更新 Fenwick 树 | estore 中用 Fenwick 树统计 bucket 数 |
| `force_full_rehash` | 强制一次性完成 rehash（不渐进）| 某些场景需要立即完成 rehash |
| `storedHashFunction` | 存储时用不同的 hash 函数 | mstr key 存储用 mstr hash，查找用 sds hash |
| `storedKeyCompare` | 存储时用不同的比较函数 | mstr key 存储比较，sds 查找比较 |
| `onDictRelease` | dict 释放时清理附加资源 | HFE dict 释放时清理 ebuckets |
| `keyCompare` 新增 `dictCmpCache` | 缓存比较中间结果，避免重复计算 | 字符串比较时缓存 hash 值 |

### 6.3 storedHashFunction / storedKeyCompare 设计

这是 8.0 中 `dict` 最精妙的扩展之一：

**问题**：Hash 字段从 `sds` 改为 `mstr` 后，存储时用 `mstr` 的 hash 函数，但查找时用户传入的是 `sds`（C 字符串），两者 hash 函数不同，无法直接查找。

**解法**：`dictType` 支持两套 hash/compare 函数：
- `hashFunction` / `keyCompare`：**查找时**使用（key 是 sds）
- `storedHashFunction` / `storedKeyCompare`：**存储时**使用（key 是 mstr）

通过 `dictUseStoredKeyApi(1)` 切换到存储模式，`dictUseStoredKeyApi(0)` 切回查找模式。

---

## 七、数据结构关系图

```mermaid
classDiagram
    class redisDb {
        +kvstore *keys
        +kvstore *expires
        +estore *subexpires
        +dict *blocking_keys
        +dict *watched_keys
    }

    class kvstore {
        +dict** dicts
        +int num_dicts_bits
        +int flags
        +kvstoreMetadata *metadata
    }

    class estore {
        +ebuckets[] ebArray
        +fwtree buckets_sizes
        +EbucketsType *bucket_type
    }

    class ebuckets {
        +rax *rax_tree
        +listpack *list
    }

    class dict {
        +dictType *type
        +dictEntry** ht_table[2]
        +long ht_used[2]
        +long rehashidx
    }

    class dictType {
        +hashFunction()
        +rehashingStarted()
        +rehashingCompleted()
        +bucketChanged()
        +storedHashFunction()
        +onDictRelease()
        +force_full_rehash
    }

    class redisObject_kvobj {
        +unsigned type:4
        +unsigned encoding:4
        +unsigned lru:LRU_BITS
        +unsigned iskvobj:1
        +unsigned expirable:1
        +unsigned refcount
        +void *ptr
        +[embedded key: mstr/sds]
        +[optional: expiry time]
    }

    class mstr {
        +[optional metadata]
        +[optional mflags]
        +mstrhdr8 header
        +char buf[]
    }

    class ExpireMeta {
        +uint64_t expireTime
        +eItem next
    }

    class IOThread {
        +uint8_t id
        +aeEventLoop *el
        +list *clients
        +eventNotifier *notifier
        +redisAtomic int paused
    }

    redisDb --> kvstore : keys/expires
    redisDb --> estore : subexpires
    kvstore --> dict : dicts[]
    estore --> ebuckets : ebArray[]
    dict --> dictType : type
    dict --> mstr : hash fields (HFE)
    mstr --> ExpireMeta : optional metadata
    ebuckets --> ExpireMeta : indexed by expireTime
    redisObject_kvobj --> mstr : embedded key
```

---

## 八、总结

### 8.1 数据结构层面

| 变化 | 7.0 | 8.0 | 核心收益 |
|------|-----|-----|---------|
| keyspace 存储 | `dict *dict` | `kvstore *keys`（dict 数组）| 集群模式按 slot 直接访问，无需全表扫描 |
| 过期存储 | `dict *expires` | `kvstore *expires` + `estore *subexpires` | 支持字段级 TTL（HFE）|
| Hash 字段类型 | `sds` | `mstr`（可附加元数据）| 字段可携带 TTL，无需额外内存分配 |
| 过期索引 | 无字段级 | `ebuckets`（rax-tree 时间桶）| O(log n) 范围查询过期字段 |
| robj 结构 | 16 bytes | 16 bytes + `iskvobj`/`expirable` 标志 | key 可内嵌到 value，减少内存分配 |
| dict 回调 | 6 个 | 12 个（新增 6 个）| 支持 kvstore/estore/HFE 的生命周期通知 |

### 8.2 算法层面

| 变化 | 7.0 | 8.0 | 核心收益 |
|------|-----|-----|---------|
| IO 线程模型 | 无独立事件循环，靠主线程轮询 | 每个 IO 线程有独立 `aeEventLoop` | 真正的多线程网络 IO |
| 命令内存预取 | 无 | `memory_prefetch`（批量预取状态机）| 隐藏内存延迟，提升吞吐 |
| HFE 主动过期 | 无 | 两级过期（全局 estore → 字段级 ebuckets）| 高效的字段级过期扫描 |
| dict 查找/存储 | 单套 hash/compare | 双套（lookup key vs stored key）| mstr 字段支持 sds 直接查找 |
| rehash 通知 | 无回调 | `rehashingStarted/Completed` 回调 | kvstore 可感知 dict rehash 状态 |
