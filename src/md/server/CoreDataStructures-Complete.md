# 第一章 + 第二章：全局架构与核心数据结构 完整分析

> **方法论**：程序 = 数据结构 + 算法。先问题推导，再引出结构，最后分析算法。
>
> **文档路径**：`src/md/server/CoreDataStructures-Complete.md`
>
> **覆盖章节**：第一章（项目全局架构与源码地图）+ 第二章（核心数据结构）

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么？

**Redis 是一个单线程事件驱动的内存数据库**。理解它的入口是三个核心数据结构：`redisObject`（统一封装所有数据）、`redisDb`（存储所有 key-value）、`redisServer`（全局控制中心）。

### 0.2 为什么需要？

Redis 支持 6 种数据类型和多种底层编码，如果没有统一的封装层，每种类型都需要单独的内存管理、序列化、过期处理逻辑，代码重复且难维护。`redisObject` 的存在就是为了解决这个问题。

### 0.3 怎么解决？

- `redisObject`：统一封装层，用 `type`（逻辑类型）+ `encoding`（底层编码）+ `ptr`（指向实际数据）封装所有数据
- `redisDb`：用两张 dict（键空间 + 过期字典）存储所有 key-value
- `redisServer`：全局单例，包含所有配置、状态、统计信息

### 0.4 为什么这样设计？

**为什么 `redisObject` 用 `encoding` 字段而不是直接存实际类型？**

同一逻辑类型（如 Hash）可以有多种底层编码（listpack 或 dict）。将编码与类型分离，使得编码切换对上层透明，不需要修改任何上层代码。

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

Redis 是一个**单线程事件驱动的内存数据库**。要理解它，必须先搞清楚三个问题：

1. **数据怎么存**：所有 key-value 都是 `robj`（redisObject），统一封装类型和编码
2. **数据存在哪**：`redisDb`，每个 DB 是两张 dict（键空间 + 过期字典）
3. **谁来操作数据**：`client`（客户端状态机）+ `redisServer`（全局控制中心）

### 1.2 整体调用链（Mermaid）

```mermaid
flowchart TD
    A["main()\nserver.c:6856"] --> B["initServerConfig()\n加载默认配置"]
    B --> C["loadServerConfig()\n解析 redis.conf"]
    C --> D["initServer()\nserver.c:2448\n创建 redisDb 数组\n创建事件循环 el\n注册 TCP 监听"]
    D --> E["createSharedObjects()\nserver.c:1716\n预分配 0~9999 共享整数\n预分配常用响应字符串"]
    E --> F["aeMain()\n事件循环主入口"]
    F --> G["aeProcessEvents()\n处理文件事件+时间事件"]
    G --> H["readQueryFromClient()\n读取客户端数据"]
    H --> I["processCommand()\n命令分发"]
    I --> J["call()\n执行命令函数"]
    J --> K["addReply()\n写入输出缓冲区"]
    K --> L["writeToClient()\n发送响应"]

    style D fill:#ff9999
    style E fill:#ffcc99
    style F fill:#99ccff
```

### 1.3 Redis 启动阶段划分（Mermaid）

```mermaid
flowchart LR
    subgraph 阶段1["① 配置阶段"]
        A1["initServerConfig()\n加载默认配置"]
        A2["loadServerConfig()\n解析 redis.conf"]
    end
    subgraph 阶段2["② 初始化阶段"]
        B1["initServer()\n创建 DB/事件循环/监听"]
        B2["createSharedObjects()\n预分配共享对象"]
        B3["loadDataFromDisk()\n加载 RDB/AOF"]
    end
    subgraph 阶段3["③ 运行阶段（无限循环）"]
        C1["aeProcessEvents()\n事件循环"]
        C2["beforesleep()\n写回复/AOF flush"]
        C3["epoll_wait()\n等待 IO 事件"]
        C4["processCommand()\n命令执行"]
        C5["serverCron()\n定时任务（10次/秒）"]
    end
    阶段1 --> 阶段2 --> 阶段3
    C1 --> C2 --> C3 --> C4
    C5 -.->|"每 100ms"| C1
```

### 1.4 涉及的数据结构清单

| 结构体 | 文件:行号 | 角色 | sizeof |
|--------|----------|------|--------|
| `robj`（redisObject）| `server.h:854` | 万物皆对象，统一封装 | **16 bytes** |
| `redisDb` | `server.h:922` | 单个数据库（键空间+过期字典）| **80 bytes** |
| `client` | `server.h:1089` | 客户端状态机 | **744 bytes** |
| `redisServer` | `server.h:1455` | 全局控制中心（492行！）| **4368 bytes** |
| `multiState` | `server.h:956` | MULTI/EXEC 事务状态 | 32 bytes |
| `blockingState` | `server.h:971` | 阻塞操作状态（BLPOP等）| 88 bytes |

> 【GDB 验证】标准条件：`redis-server --save "" --loglevel warning`
> ```
> sizeof(robj)        = 16 bytes   ✅
> sizeof(redisDb)     = 80 bytes   ✅
> sizeof(client)      = 744 bytes  ✅
> sizeof(redisServer) = 4368 bytes ✅
> ```

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 `robj`（redisObject）— 万物皆对象

#### 问题推导

**问题**：Redis 支持 String/List/Hash/Set/ZSet/Stream 六种类型，每种类型还有多种底层编码（如 Hash 可以是 listpack 或 hashtable）。如何用统一的方式管理这些对象？

**需要什么信息？**
- 需要知道对象是什么**类型**（String/List/...）→ `type` 字段
- 需要知道底层用什么**编码**（listpack/hashtable/...）→ `encoding` 字段
- 需要支持**内存淘汰**（LRU/LFU）→ `lru` 字段（复用 24 位）
- 需要支持**对象共享**（小整数共享，避免重复分配）→ `refcount` 字段
- 需要指向**实际数据**（SDS/dict/quicklist/...）→ `ptr` 字段

**推导出的结构**：5 个字段，总共 16 bytes（位域压缩 type+encoding+lru 到 4 bytes）

#### 真实数据结构

```c
// server.h:854
typedef struct redisObject {
    unsigned type:4;      // ★ 对象类型（4位，0~6）
    unsigned encoding:4;  // ★ 编码方式（4位，0~11）
    unsigned lru:LRU_BITS;// ★ LRU时钟 或 LFU数据（24位）
    int refcount;         // ★ 引用计数（共享对象机制）
    void *ptr;            // ★ 指向实际数据（或直接存整数值）
} robj;
```

**内存布局**（16 bytes，64位系统）：

```
偏移    字段                  大小    说明
──────────────────────────────────────────────────────
0x00   type:4 + encoding:4   1 byte  位域，共享第一个字节
0x01   lru:24                3 bytes 位域，紧跟 type/encoding
0x04   refcount              4 bytes int，引用计数
0x08   ptr                   8 bytes void*，指向实际数据
──────────────────────────────────────────────────────
total                        16 bytes
```

#### 字段详解

**① `type`（4位）— 对象类型**

```c
// server.h:646
#define OBJ_STRING 0    /* String object. */
#define OBJ_LIST   1    /* List object. */
#define OBJ_SET    2    /* Set object. */
#define OBJ_ZSET   3    /* Sorted set object. */
#define OBJ_HASH   4    /* Hash object. */
#define OBJ_MODULE 5    /* Module object. */
#define OBJ_STREAM 6    /* Stream object. */
```

**② `encoding`（4位）— 底层编码**

```c
// server.h:834
#define OBJ_ENCODING_RAW       0  // 原始 SDS（长字符串）
#define OBJ_ENCODING_INT       1  // 整数（ptr 直接存值）
#define OBJ_ENCODING_HT        2  // 哈希表（dict）
#define OBJ_ENCODING_ZIPMAP    3  // 已废弃
#define OBJ_ENCODING_LINKEDLIST 4 // 已废弃
#define OBJ_ENCODING_ZIPLIST   5  // 已废弃（7.0 全面替换为 listpack）
#define OBJ_ENCODING_INTSET    6  // 整数集合
#define OBJ_ENCODING_SKIPLIST  7  // 跳表（ZSet 大编码）
#define OBJ_ENCODING_EMBSTR    8  // 嵌入式 SDS（≤44字节，与 robj 连续分配）
#define OBJ_ENCODING_QUICKLIST 9  // quicklist（List 唯一编码）
#define OBJ_ENCODING_STREAM    10 // 基数树（Stream）
#define OBJ_ENCODING_LISTPACK  11 // listpack（Hash/ZSet 小编码）
```

**type × encoding 合法组合**：

| type | encoding | 触发条件 |
|------|----------|---------|
| STRING | INT | 整数且在 long 范围内 |
| STRING | EMBSTR | 字符串长度 ≤ 44 字节 |
| STRING | RAW | 字符串长度 > 44 字节 |
| LIST | QUICKLIST | **始终**（Redis 7.0 List 只有此编码）|
| HASH | LISTPACK | 字段数 ≤ 512 且每个值 ≤ 64 字节 |
| HASH | HT | 超出上述限制 |
| SET | INTSET | 全为整数且元素数 ≤ 512 |
| SET | HT | 非整数或超出 intset 限制 |
| ZSET | LISTPACK | 元素数 ≤ 128 且每个元素 ≤ 64 字节 |
| ZSET | SKIPLIST | 超出上述限制 |
| STREAM | STREAM | 始终 |

**③ `lru`（24位）— LRU时钟 或 LFU数据**

这是 Redis 最精妙的设计之一：**同一个 24 位字段，根据淘汰策略复用为两种含义**。

```
LRU 模式（maxmemory-policy 含 lru）：
┌─────────────────────────────────────┐
│         24位 LRU 时钟戳              │
│  精度：1秒，最大 194.2 天后溢出       │
└─────────────────────────────────────┘

LFU 模式（maxmemory-policy 含 lfu）：
┌──────────────────┬──────────────────┐
│  高16位：衰减时间  │  低8位：访问频率  │
│  分钟精度，45.5天  │  0~255，对数增长  │
└──────────────────┴──────────────────┘
```

```c
// evict.c:80  LRU_CLOCK() — 获取当前 LRU 时钟
unsigned int LRU_CLOCK(void) {
    unsigned int lruclock;
    if (1000/server.hz <= LRU_CLOCK_RESOLUTION) {
        atomicGet(server.lruclock, lruclock); // ★ 高频场景：直接读缓存值（避免系统调用）
    } else {
        lruclock = getLRUClock();             // ★ 低频场景：调用 mstime() 实时计算
    }
    return lruclock;
}

// evict.c:92  estimateObjectIdleTime() — 计算对象空闲时间（毫秒）
unsigned long long estimateObjectIdleTime(robj *o) {
    unsigned long long lruclock = LRU_CLOCK();
    if (lruclock >= o->lru) {
        return (lruclock - o->lru) * LRU_CLOCK_RESOLUTION;  // ★ 正常情况
    } else {
        return (lruclock + (LRU_CLOCK_MAX - o->lru)) *      // ★ 溢出情况（194天后）
                    LRU_CLOCK_RESOLUTION;
    }
}

// evict.c:283  LFUGetTimeInMinutes() — 获取当前分钟时间（低16位）
unsigned long LFUGetTimeInMinutes(void) {
    return (server.unixtime/60) & 65535;  // ★ 只取低16位，45.5天溢出
}

// evict.c:299  LFULogIncr() — 对数增长访问频率
uint8_t LFULogIncr(uint8_t counter) {
    if (counter == 255) return 255;       // ★ 饱和值，不再增长
    double r = (double)rand()/RAND_MAX;
    double baseval = counter - LFU_INIT_VAL;
    if (baseval < 0) baseval = 0;
    double p = 1.0/(baseval*server.lfu_log_factor+1); // ★ counter 越大，增长概率越小
    if (r < p) counter++;
    return counter;
}

// evict.c:319  LFUDecrAndReturn() — 衰减并返回当前频率
unsigned long LFUDecrAndReturn(robj *o) {
    unsigned long ldt = o->lru >> 8;      // ★ 高16位：最后衰减时间
    unsigned long counter = o->lru & 255; // ★ 低8位：当前频率
    unsigned long num_periods = server.lfu_decay_time ?
        LFUTimeElapsed(ldt) / server.lfu_decay_time : 0;
    if (num_periods)
        counter = (num_periods > counter) ? 0 : counter - num_periods; // ★ 线性衰减
    return counter;
}
```

**④ `refcount`（int）— 引用计数**

```c
// server.h:851
#define OBJ_SHARED_REFCOUNT INT_MAX      // 2147483647：全局共享对象，永不释放
#define OBJ_STATIC_REFCOUNT (INT_MAX-1)  // 2147483646：栈上分配的对象
#define OBJ_FIRST_SPECIAL_REFCOUNT OBJ_STATIC_REFCOUNT

// object.c:358  incrRefCount() — 增加引用计数
void incrRefCount(robj *o) {
    if (o->refcount < OBJ_FIRST_SPECIAL_REFCOUNT) {
        o->refcount++;                    // ★ 普通对象：直接 +1
    } else {
        if (o->refcount == OBJ_SHARED_REFCOUNT) {
            /* Nothing to do: this refcount is immutable. */  // ★ 共享对象：不操作
        } else if (o->refcount == OBJ_STATIC_REFCOUNT) {
            serverPanic("You tried to retain an object allocated in the stack");
        }
    }
}

// object.c:370  decrRefCount() — 减少引用计数，归零时释放
void decrRefCount(robj *o) {
    if (o->refcount == 1) {
        switch(o->type) {                 // ★ 引用计数归零：按类型释放底层数据
        case OBJ_STRING: freeStringObject(o); break;
        case OBJ_LIST:   freeListObject(o);   break;
        case OBJ_SET:    freeSetObject(o);    break;
        case OBJ_ZSET:   freeZsetObject(o);   break;
        case OBJ_HASH:   freeHashObject(o);   break;
        // ...
        }
        zfree(o);                         // ★ 释放 robj 本身
    } else {
        if (o->refcount != OBJ_SHARED_REFCOUNT) o->refcount--;
    }
}
```

**⑤ `ptr`（void*）— 指向实际数据**

特殊情况：当 `encoding == OBJ_ENCODING_INT` 时，`ptr` **不是指针**，而是直接存储整数值：

```c
// object.c（tryObjectEncoding 中）
o->ptr = (void*)((long)value);  // ★ 指针位宽存整数，节省一次内存分配
```

#### 创建位置与生命周期

```c
// object.c:42  createObject() — 所有 robj 的统一创建入口
robj *createObject(int type, void *ptr) {
    robj *o = zmalloc(sizeof(*o));  // ★ 分配 16 bytes
    o->type = type;
    o->encoding = OBJ_ENCODING_RAW;
    o->ptr = ptr;
    o->refcount = 1;
    // ★ 关键：根据淘汰策略初始化 lru 字段
    if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
        o->lru = (LFUGetTimeInMinutes()<<8) | LFU_INIT_VAL; // LFU: 时间<<8 | 初始频率5
    } else {
        o->lru = LRU_CLOCK();  // LRU: 当前时钟戳
    }
    return o;
}
```

> ⚠️ **设计决策**：`LFU_INIT_VAL = 5`（`server.h:3265`），新 key 初始频率不为 0，避免刚创建就被淘汰。

#### 共享整数对象（0~9999）

```c
// server.c:1860  createSharedObjects() 中的整数预分配
for (j = 0; j < OBJ_SHARED_INTEGERS; j++) {  // OBJ_SHARED_INTEGERS = 10000
    shared.integers[j] =
        makeObjectShared(createObject(OBJ_STRING,(void*)(long)j));
    shared.integers[j]->encoding = OBJ_ENCODING_INT;
    // ★ makeObjectShared 将 refcount 设为 INT_MAX，永不释放
}
```

**使用时机**（`object.c:160`）：

```c
// 当整数值在 0~9999 范围内，直接返回共享对象，不分配新内存
if (value >= 0 && value < OBJ_SHARED_INTEGERS && valueobj == 0) {
    incrRefCount(shared.integers[value]);
    o = shared.integers[value];
}
```

---

### 2.2 `redisDb` — 数据库结构

#### 问题推导

**问题**：Redis 支持 16 个数据库（默认），每个数据库需要独立存储 key-value 和过期时间。如何设计？

**需要什么信息？**
- 需要存储所有 key-value → `dict *dict`（键空间）
- 需要存储过期时间（独立字典，避免污染键空间）→ `dict *expires`
- 需要支持 BLPOP 等阻塞命令 → `dict *blocking_keys` + `dict *ready_keys`
- 需要支持 WATCH/MULTI/EXEC CAS → `dict *watched_keys`
- 需要知道自己是第几号 DB → `int id`
- 需要统计平均 TTL（INFO 命令用）→ `long long avg_ttl`
- 需要主动过期扫描的游标 → `unsigned long expires_cursor`
- 需要碎片整理的 key 列表 → `list *defrag_later`
- 集群模式下需要 slot→key 映射 → `clusterSlotToKeyMapping *slots_to_keys`

#### 真实数据结构

```c
// server.h:922
typedef struct redisDb {
    dict *dict;                 // ★ 键空间（所有 key-value）
    dict *expires;              // ★ 过期字典（key → 过期时间戳 ms）
    dict *blocking_keys;        // 阻塞等待的 key（BLPOP/BRPOP/XREAD 等）
    dict *ready_keys;           // 收到数据的阻塞 key（signalKeyAsReady 触发）
    dict *watched_keys;         // WATCH 监视的 key（MULTI/EXEC CAS）
    int id;                     // DB 编号（0~15）
    long long avg_ttl;          // 平均 TTL（统计用，INFO keyspace 显示）
    unsigned long expires_cursor; // 主动过期扫描游标（serverCron 中使用）
    list *defrag_later;         // 碎片整理待处理 key 列表
    clusterSlotToKeyMapping *slots_to_keys; // 集群 slot→key 映射（仅 DB 0）
} redisDb;
```

**内存布局**（80 bytes）：

```
偏移    字段                  大小    说明
──────────────────────────────────────────────────────
0x00   dict                  8      void* → 键空间 dict
0x08   expires               8      void* → 过期字典 dict
0x10   blocking_keys         8      void* → 阻塞 key dict
0x18   ready_keys            8      void* → 就绪 key dict
0x20   watched_keys          8      void* → WATCH key dict
0x28   id                    4      int，DB 编号
0x2C   (padding)             4      对齐 long long（编译器自动插入）
0x30   avg_ttl               8      long long，平均 TTL（offset=48）
0x38   expires_cursor        8      unsigned long，扫描游标（offset=56）
0x40   defrag_later          8      void* → list（offset=64）
0x48   slots_to_keys         8      void* → 集群映射（offset=72）
──────────────────────────────────────────────────────
total                        80 bytes
```

#### 关键字段生命周期

**`dict`（键空间）**：
- 创建：`initServer()` → `server.db[j].dict = dictCreate(&dbDictType)`
- 写入：`dbAdd()` → `dictAddRaw(db->dict, copy, NULL)` + `dictSetVal()`
- 读取：`lookupKey()` → `dictFind(db->dict, key->ptr)`
- 删除：`dbSyncDelete()` → `dictDelete(db->dict, key->ptr)`

**`expires`（过期字典）**：
- 写入：`setExpire()` → `dictAdd(db->expires, key, ...)`（存储 Unix 时间戳 ms）
- 读取：`expireIfNeeded()` → `dictFind(db->expires, key->ptr)` → 比较当前时间
- 删除：`removeExpire()` → `dictDelete(db->expires, key->ptr)`

> ⚠️ **设计决策**：为什么 `expires` 是独立字典而不是 `dict` 的 value 的一部分？
> - 大多数 key 没有过期时间，合并会浪费内存
> - 独立字典使过期扫描更高效（只遍历有过期时间的 key）

#### 创建位置

```c
// server.c:2448  initServer() 中
server.db = zmalloc(sizeof(redisDb)*server.dbnum);  // 分配 16 个 redisDb
for (j = 0; j < server.dbnum; j++) {
    server.db[j].dict = dictCreate(&dbDictType);
    server.db[j].expires = dictCreate(&dbExpiresDictType);
    server.db[j].expires_cursor = 0;
    server.db[j].blocking_keys = dictCreate(&keylistDictType);
    server.db[j].ready_keys = dictCreate(&objectKeyPointerValueDictType);
    server.db[j].watched_keys = dictCreate(&keylistDictType);
    server.db[j].id = j;
    server.db[j].avg_ttl = 0;
    server.db[j].defrag_later = listCreate();
    listSetFreeMethod(server.db[j].defrag_later,(void (*)(void*))sdsfree);
}
```

#### `lookupKey()` — 读取时的 LRU/LFU 更新

```c
// db.c:87  lookupKey() — 所有读写操作的统一入口
robj *lookupKey(redisDb *db, robj *key, int flags) {
    dictEntry *de = dictFind(db->dict, key->ptr);  // ★ 在键空间中查找
    robj *val = NULL;
    if (de) {
        val = dictGetVal(de);
        // ★ 惰性过期检查：每次访问都检查是否过期
        if (expireIfNeeded(db, key, expire_flags)) {
            val = NULL;  // 已过期，返回 NULL
        }
    }
    if (val) {
        // ★ 更新访问时间（LRU/LFU）
        if (!hasActiveChildProcess() && !(flags & LOOKUP_NOTOUCH)) {
            if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
                updateLFU(val);       // LFU：更新频率和时间
            } else {
                val->lru = LRU_CLOCK(); // LRU：更新时钟戳
            }
        }
        server.stat_keyspace_hits++;
    } else {
        server.stat_keyspace_misses++;
    }
    return val;
}
```

---

### 2.3 `client` — 客户端状态机

#### 问题推导

**问题**：Redis 需要同时处理数千个客户端连接，每个客户端有独立的状态（正在执行什么命令、输入缓冲区、输出缓冲区、事务状态、阻塞状态...）。如何管理？

**需要什么信息？**
- 网络连接 → `connection *conn`
- 输入缓冲区（接收客户端数据）→ `sds querybuf`
- 解析后的命令参数 → `robj **argv` + `int argc`
- 输出缓冲区（小响应）→ `char *buf`（16KB 固定缓冲区）
- 输出链表（大响应）→ `list *reply`
- 当前选中的 DB → `redisDb *db`
- 事务状态 → `multiState mstate`
- 阻塞状态 → `blockingState bpop`
- 复制状态 → `int replstate`
- 权限信息 → `user *user`
- 标志位（44个状态）→ `uint64_t flags`

#### 真实数据结构（关键字段）

```c
// server.h:1089  sizeof(client) = 744 bytes
typedef struct client {
    uint64_t id;            // ★ 客户端唯一 ID（原子递增，server.next_client_id）
    uint64_t flags;         // ★ 客户端标志位（CLIENT_SLAVE/MASTER/MULTI/BLOCKED 等）
    connection *conn;       // ★ 网络连接（TCP/TLS/Unix socket）
    int resp;               // RESP 协议版本（2 或 3）
    redisDb *db;            // ★ 当前选中的 DB（默认 DB 0）
    robj *name;             // 客户端名称（CLIENT SETNAME 设置）
    sds querybuf;           // ★ 输入缓冲区（SDS，动态扩容）
    size_t qb_pos;          // querybuf 已读取位置
    int argc;               // ★ 当前命令参数数量
    robj **argv;            // ★ 当前命令参数数组
    struct redisCommand *cmd; // ★ 当前执行的命令
    user *user;             // ACL 用户（NULL = 管理员权限）
    list *reply;            // ★ 输出链表（大响应，超过 16KB 时使用）
    unsigned long long reply_bytes; // reply 链表总字节数
    size_t sentlen;         // 当前正在发送的对象已发送字节数
    time_t ctime;           // 客户端创建时间
    time_t lastinteraction; // 最后交互时间（用于超时检测）
    int replstate;          // ★ 复制状态（REPL_STATE_*）
    long long reploff;      // 复制偏移量（作为 master 时）
    multiState mstate;      // ★ MULTI/EXEC 事务状态
    blockingState bpop;     // ★ 阻塞操作状态（BLPOP/BRPOP/XREAD 等）
    list *watched_keys;     // WATCH 监视的 key 列表
    listNode *ref_repl_buf_node; // ★ 指向全局复制缓冲区节点（7.0 新架构）
    size_t ref_block_pos;   // 复制缓冲区节点的读取位置
    int bufpos;             // ★ buf 已使用字节数
    size_t buf_usable_size; // buf 可用大小
    char *buf;              // ★ 固定输出缓冲区（16KB，小响应直接写这里）
} client;
```

#### 关键字段详解

**① `flags`（uint64_t）— 44个状态标志**

```c
// server.h:311（部分关键标志）
#define CLIENT_SLAVE          (1<<0)   // 这是一个从节点连接
#define CLIENT_MASTER         (1<<1)   // 这是主节点连接（从节点视角）
#define CLIENT_MULTI          (1<<3)   // 客户端在 MULTI 事务中
#define CLIENT_BLOCKED        (1<<4)   // 客户端在阻塞操作中（BLPOP等）
#define CLIENT_DIRTY_CAS      (1<<5)   // WATCH 的 key 被修改，EXEC 将失败
#define CLIENT_CLOSE_AFTER_REPLY (1<<6) // 发送完响应后关闭连接
#define CLIENT_PUBSUB         (1<<18)  // 客户端在 Pub/Sub 模式
```

**② 输出缓冲区双层设计**

```
小响应（< 16KB）：直接写入 buf（char*，16KB 固定缓冲区）
                  → PROTO_REPLY_CHUNK_BYTES = 16*1024（server.h:165）

大响应（≥ 16KB）：写入 reply 链表（list，每个节点是 clientReplyBlock）
                  → reply_bytes 记录总大小
```

> ⚠️ **设计决策**：为什么要双层缓冲区？
> - 大多数响应很小（如 "+OK\r\n"），固定缓冲区避免动态分配
> - 大响应（如 LRANGE 返回大量元素）用链表避免大块内存分配

**③ `mstate`（multiState）— 事务状态**

```c
// server.h:956
typedef struct multiState {
    multiCmd *commands;   // ★ 事务命令数组（QUEUED 的命令）
    int count;            // 已入队命令数
    int cmd_flags;        // 所有命令 flags 的 OR（用于检查是否有写命令）
    int cmd_inv_flags;    // 所有命令 ~flags 的 OR
    size_t argv_len_sums; // 所有命令参数的总内存
    int alloc_count;      // commands 数组已分配的槽位数
} multiState;
```

**④ `bpop`（blockingState）— 阻塞状态**

```c
// server.h:971
typedef struct blockingState {
    long count;           // BLMPOP/BZMPOP 的 count 参数（-1 表示未指定）
    mstime_t timeout;     // 阻塞超时时间（Unix 时间戳 ms）
    dict *keys;           // ★ 等待的 key 集合（BLPOP 等待的 key）
    robj *target;         // BLMOVE 的目标 key
    // XREAD 相关字段...
    int numreplicas;      // WAIT 命令等待的从节点数
    long long reploffset; // WAIT 命令等待的复制偏移量
} blockingState;
```

**⑤ `ref_repl_buf_node`（7.0 新架构）**

Redis 7.0 重构了复制缓冲区：从每个从节点独立缓冲区改为**全局共享缓冲区**。

```
旧版（< 7.0）：每个从节点 client 有独立的 reply 链表
              → 10 个从节点 × 1MB 缓冲区 = 10MB

新版（7.0）：全局 server.repl_buffer_blocks 链表（replBufBlock）
            → 每个从节点 client 只存一个指针 ref_repl_buf_node
            → 10 个从节点共享同一份数据 = ~1MB
```

#### 创建位置

```c
// networking.c:120  createClient() — 新连接到来时创建
client *createClient(connection *conn) {
    client *c = zmalloc(sizeof(client));  // ★ 分配 744 bytes
    if (conn) {
        connEnableTcpNoDelay(conn);
        connSetReadHandler(conn, readQueryFromClient);  // ★ 注册读事件回调
        connSetPrivateData(conn, c);
    }
    c->buf = zmalloc_usable(PROTO_REPLY_CHUNK_BYTES, &c->buf_usable_size); // ★ 分配 16KB 输出缓冲区
    selectDb(c, 0);  // ★ 默认选择 DB 0
    atomicGetIncr(server.next_client_id, client_id, 1);  // ★ 原子递增 ID
    c->id = client_id;
    c->resp = 2;     // ★ 默认 RESP2 协议
    // ... 初始化所有字段为零值
    return c;
}
```

---

### 2.4 `redisServer` — 全局控制中心

#### 问题推导

**问题**：Redis 是一个完整的服务器进程，需要管理网络、数据库、持久化、复制、集群、内存淘汰、统计等所有子系统。如何组织全局状态？

**答案**：`redisServer` 是一个**超级全局结构体**（493行，4368 bytes），包含所有子系统的状态。

#### 结构体分组概览

```c
// server.h:1455  struct redisServer（493行，4368 bytes）
struct redisServer {
    /* ===== 基础信息 ===== */
    pid_t pid;                    // 主进程 PID
    pthread_t main_thread_id;     // 主线程 ID
    int hz;                       // serverCron 每秒执行次数（默认10）
    int dynamic_hz;               // 是否根据客户端数量动态调整 hz

    /* ===== 数据库 ===== */
    redisDb *db;                  // ★ redisDb 数组（默认 16 个）
    int dbnum;                    // DB 数量（默认 16）
    dict *commands;               // ★ 命令表（命令名 → redisCommand）

    /* ===== 事件循环 ===== */
    aeEventLoop *el;              // ★ 事件循环（ae.c）

    /* ===== 网络 ===== */
    int port;                     // TCP 监听端口
    list *clients;                // ★ 所有活跃客户端链表
    list *clients_pending_write;  // 待写客户端（IO 多线程）
    list *clients_pending_read;   // 待读客户端（IO 多线程）
    client *current_client;       // 当前正在执行命令的客户端
    int io_threads_num;           // IO 线程数
    int io_threads_active;        // IO 线程是否激活

    /* ===== 持久化 ===== */
    int aof_state;                // AOF 状态（AOF_ON/OFF/WAIT_REWRITE）
    sds aof_buf;                  // AOF 写入缓冲区
    aofManifest *aof_manifest;    // Multi-Part AOF 清单（7.0 新增）
    long long dirty;              // 上次 RDB 保存后的修改次数

    /* ===== 复制 ===== */
    char replid[41];              // ★ 当前复制 ID
    char replid2[41];             // 上一个复制 ID（故障转移后保留）
    long long master_repl_offset; // 当前复制偏移量
    replBacklog *repl_backlog;    // 复制积压缓冲区
    list *repl_buffer_blocks;     // ★ 全局共享复制缓冲区（7.0 新架构）

    /* ===== 内存管理 ===== */
    unsigned long long maxmemory; // 最大内存限制
    int maxmemory_policy;         // 淘汰策略（8种）
    int maxmemory_samples;        // LRU/LFU 采样数（默认5）
    redisAtomic unsigned int lruclock; // ★ 全局 LRU 时钟（serverCron 每秒更新）

    /* ===== 统计 ===== */
    long long stat_numcommands;   // 已处理命令总数
    long long stat_keyspace_hits; // 键命中次数
    long long stat_keyspace_misses; // 键未命中次数
    long long stat_evictedkeys;   // 已淘汰 key 数

    /* ===== 编码阈值配置 ===== */
    size_t hash_max_listpack_entries; // Hash listpack 最大字段数（默认512）
    size_t hash_max_listpack_value;   // Hash listpack 最大值长度（默认64）
    size_t zset_max_listpack_entries; // ZSet listpack 最大元素数（默认128）
    size_t zset_max_listpack_value;   // ZSet listpack 最大元素长度（默认64）
    size_t set_max_intset_entries;    // Set intset 最大元素数（默认512）
    int list_max_listpack_size;       // quicklist 节点最大大小（默认-2=8KB）
    int list_compress_depth;          // quicklist 两端不压缩节点数（默认0）
    // ...
};
```

#### 关键字段生命周期

**`lruclock`（全局 LRU 时钟）**：
- 初始化：`initServer()` → `updateCachedTime(0)` → `getLRUClock()`
- 更新：`serverCron()` 每次执行时更新（1秒精度）
- 读取：`LRU_CLOCK()` → 优先读缓存值（避免系统调用）

**`commands`（命令表）**：
- 初始化：`initServerConfig()` → `server.commands = dictCreate(&commandTableDictType)` → `populateCommandTable()`
- 读取：`lookupCommand()` → `dictFetchValue(server.commands, name)`

**`dirty`（脏数据计数）**：
- 增加：每次写命令执行后 `server.dirty++`
- 重置：`BGSAVE` 成功后 `server.dirty = 0`
- 用途：判断是否需要触发 RDB 保存（`save 900 1` 等配置）

---

## 第 3 部分：算法/流程分析

### 3.1 `createObject()` — 对象创建流程

**解决什么问题**：统一创建 robj，根据淘汰策略初始化 lru 字段。

```c
// object.c:42
robj *createObject(int type, void *ptr) {
    robj *o = zmalloc(sizeof(*o));  // ★ 分配 16 bytes（jemalloc）
    o->type = type;                 // ★ 设置类型
    o->encoding = OBJ_ENCODING_RAW; // ★ 默认 RAW 编码（后续可能被 tryObjectEncoding 转换）
    o->ptr = ptr;                   // ★ 指向底层数据
    o->refcount = 1;                // ★ 初始引用计数为 1

    /* 根据淘汰策略初始化 lru 字段 */
    if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
        // LFU 模式：高16位存当前分钟时间，低8位存初始频率 5
        o->lru = (LFUGetTimeInMinutes()<<8) | LFU_INIT_VAL;
    } else {
        // LRU 模式：存当前 LRU 时钟戳
        o->lru = LRU_CLOCK();
    }
    return o;
}
```

**设计决策**：
- 为什么 `LFU_INIT_VAL = 5`？新 key 初始频率不为 0，给它一个"热身"机会，避免刚创建就被淘汰
- 为什么 `encoding` 默认是 `RAW`？创建时不知道最终编码，由调用方（如 `tryObjectEncoding`）后续转换

### 3.2 `dbAdd()` — 写入键空间

**解决什么问题**：将 key-value 写入数据库，同时处理集群 slot 映射和键空间通知。

```c
// db.c:188
void dbAdd(redisDb *db, robj *key, robj *val) {
    sds copy = sdsdup(key->ptr);  // ★ 复制 key 的 SDS（键空间持有独立副本）
    dictEntry *de = dictAddRaw(db->dict, copy, NULL);  // ★ 插入键空间 dict
    serverAssertWithInfo(NULL, key, de != NULL);  // key 不应已存在
    dictSetVal(db->dict, de, val);  // ★ 设置 value（robj*）
    signalKeyAsReady(db, key, val->type);  // ★ 通知阻塞在此 key 上的客户端（BLPOP）
    if (server.cluster_enabled) slotToKeyAddEntry(de, db);  // 集群：更新 slot→key 映射
    notifyKeyspaceEvent(NOTIFY_NEW, "new", key, db->id);  // 键空间通知
}
```

**设计决策**：
- 为什么要 `sdsdup(key->ptr)`？键空间需要持有 key 的独立副本，避免客户端 argv 释放后 key 悬空
- 为什么 `signalKeyAsReady` 在 `dictSetVal` 之后？确保 value 已写入，阻塞客户端可以立即读取

### 3.3 `lookupKey()` — 读取键空间（含惰性过期）

**解决什么问题**：统一的 key 查找入口，同时处理惰性过期和 LRU/LFU 更新。

```c
// db.c:87
robj *lookupKey(redisDb *db, robj *key, int flags) {
    dictEntry *de = dictFind(db->dict, key->ptr);  // ★ O(1) 哈希查找
    robj *val = NULL;
    if (de) {
        val = dictGetVal(de);
        // ★ 惰性过期：根据 flags 决定是否强制删除
        int is_ro_replica = server.masterhost && server.repl_slave_ro;
        int expire_flags = 0;
        if (flags & LOOKUP_WRITE && !is_ro_replica)
            expire_flags |= EXPIRE_FORCE_DELETE_EXPIRED; // ★ 写操作：强制删除过期 key
        if (flags & LOOKUP_NOEXPIRE)
            expire_flags |= EXPIRE_AVOID_DELETE_EXPIRED; // ★ 只读副本：不删除，只返回 NULL
        if (expireIfNeeded(db, key, expire_flags)) {
            val = NULL;  // ★ 已过期，返回 NULL
        }
    }
    if (val) {
        // ★ 更新访问时间（仅在没有子进程时，避免 COW 内存膨胀）
        if (!hasActiveChildProcess() && !(flags & LOOKUP_NOTOUCH)) {
            if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
                updateLFU(val);         // LFU：对数增长频率 + 更新时间
            } else {
                val->lru = LRU_CLOCK(); // LRU：更新时钟戳
            }
        }
        server.stat_keyspace_hits++;
    } else {
        server.stat_keyspace_misses++;
    }
    return val;
}
```

**设计决策**：
- 为什么 `hasActiveChildProcess()` 时不更新 lru？BGSAVE/BGREWRITEAOF 期间，修改 lru 会触发 COW（写时复制），导致内存膨胀
- 为什么惰性过期而不是只靠定期扫描？定期扫描有延迟，惰性过期确保读到的 key 一定是有效的

---

## 第 4 部分：运行时验证

### 4.1 验证计划

```gdb
# src/md/tmp-file/server/verify_sizeof.gdb
set pagination off
file /data/workspace/redis-7.0/src/redis-server

break initServer
commands
  silent
  printf "sizeof(robj)        = %lu bytes\n", sizeof(robj)
  printf "sizeof(redisDb)     = %lu bytes\n", sizeof(redisDb)
  printf "sizeof(client)      = %lu bytes\n", sizeof(client)
  printf "sizeof(redisServer) = %lu bytes\n", sizeof(struct redisServer)
  quit
end

run --save "" --loglevel warning --port 7380
```

### 4.2 验证结果（真实运行输出）

**方法一：引入真实 Redis 头文件编译 C 程序**

```
编译命令：gcc -o verify_redis_structs verify_redis_structs.c \
    -I src/ -I deps/hdr_histogram/ -I deps/jemalloc/include/ \
    -DUSE_JEMALLOC -DHAVE_EPOLL -DREDIS_STATIC='' -lpthread -lm

===== 真实 Redis 源码 sizeof 验证 =====
sizeof(robj)        = 16 bytes    ✅
sizeof(redisDb)     = 80 bytes    ✅
sizeof(client)      = 744 bytes   ✅
sizeof(redisServer) = 4368 bytes  ✅

===== robj 字段偏移 =====
offsetof(refcount)  = 4           ✅（位域 type:4+encoding:4+lru:24 = 4 bytes）
offsetof(ptr)       = 8           ✅

===== redisDb 字段偏移 =====
offsetof(id)             = 40     ✅（5个指针×8=40）
offsetof(avg_ttl)        = 48     ✅（id=4bytes + padding=4bytes）
offsetof(expires_cursor) = 56     ✅
offsetof(defrag_later)   = 64     ✅
offsetof(slots_to_keys)  = 72     ✅

===== 关键常量 =====
OBJ_SHARED_REFCOUNT  = 2147483647  ✅（INT_MAX）
OBJ_STATIC_REFCOUNT  = 2147483646  ✅（INT_MAX-1）
OBJ_SHARED_INTEGERS  = 10000       ✅
LFU_INIT_VAL         = 5           ✅
LRU_CLOCK_MAX        = 16777215    ✅（(1<<24)-1，≈194.2天）
LRU_CLOCK_RESOLUTION = 1000 ms     ✅（1秒精度）
PROTO_REPLY_CHUNK_BYTES = 16384 bytes (16 KB)  ✅
```

**方法二：redis-cli 实际运行验证**

```
启动：redis-server --save "" --loglevel warning --port 7399

--- 共享整数 0~9999：refcount = INT_MAX ---
SET k_int_100 100
OBJECT REFCOUNT k_int_100 → 2147483647  ✅（OBJ_SHARED_REFCOUNT）

--- 非共享整数 10000：refcount = 1 ---
SET k_int_10000 10000
OBJECT REFCOUNT k_int_10000 → 1         ✅（不共享）

--- INT 编码 ---
SET k_enc_int 12345
OBJECT ENCODING k_enc_int → int         ✅

--- EMBSTR 编码（≤44字节）---
SET k_enc_embstr "hello"
OBJECT ENCODING k_enc_embstr → embstr   ✅

--- EMBSTR 边界：44字节 ---
SET k_enc_44 "xxxx...x"（44个x）
OBJECT ENCODING k_enc_44 → embstr       ✅（44字节仍是embstr）

--- RAW 编码（>44字节）---
SET k_enc_raw "xxxx...x"（45个x）
OBJECT ENCODING k_enc_raw → raw         ✅（45字节转为raw）

--- Hash listpack 编码（小 Hash）---
HSET k_hash f1 v1 f2 v2
OBJECT ENCODING k_hash → listpack       ✅

--- List quicklist 编码（Redis 7.0 始终是 quicklist）---
RPUSH k_list a b c
OBJECT ENCODING k_list → quicklist      ✅（无 listpack 编码）

--- ZSet listpack 编码（小 ZSet）---
ZADD k_zset 1.0 a 2.0 b
OBJECT ENCODING k_zset → listpack       ✅

--- Set intset 编码（全整数小 Set）---
SADD k_set 1 2 3 4 5
OBJECT ENCODING k_set → intset          ✅
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单与解答

**Q1：`robj.ptr` 在 INT 编码时存的是什么？**

存的是整数值本身，强制转换为 `void*`：
```c
o->ptr = (void*)((long)value);  // 指针位宽（8字节）直接存整数
```
读取时：`(long)o->ptr` 即可得到整数值。这样避免了为小整数分配 SDS 的开销。

**Q2：为什么 `redisServer.lruclock` 用 `redisAtomic`？**

IO 多线程（6.0+）中，IO 线程可能并发读取 `lruclock`（在 `lookupKey` 中更新 lru 字段时）。使用原子变量避免数据竞争，同时避免加锁开销。

**Q3：`client.buf` 和 `client.reply` 什么时候切换？**

```c
// networking.c: addReply 系列函数
// 优先写 buf（固定 16KB）
// buf 满了才写 reply 链表
// 发送时先发 buf，再发 reply 链表
```

**Q4：`redisDb.blocking_keys` 和 `ready_keys` 的关系？**

- `blocking_keys`：key → 等待该 key 的 client 列表（BLPOP 注册时写入）
- `ready_keys`：当某个 key 有新数据时（LPUSH 等），调用 `signalKeyAsReady()` 将 key 加入 `ready_keys`
- 在 `beforeSleep()` 中处理 `ready_keys`，唤醒阻塞的客户端

**Q5：`OBJ_STATIC_REFCOUNT` 的使用场景？**

栈上分配的临时 robj（如命令参数解析时），不需要引用计数管理：
```c
// server.h:873
#define initStaticStringObject(_var,_ptr) do { \
    _var.refcount = OBJ_STATIC_REFCOUNT; \
    _var.type = OBJ_STRING; \
    _var.encoding = OBJ_ENCODING_RAW; \
    _var.ptr = _ptr; \
} while(0)
```

**Q6：`redisServer` 为什么这么大（4368 bytes）？**

Redis 是单进程架构，所有子系统（网络、持久化、复制、集群、内存管理...）的状态都集中在一个全局结构体中。这是**单体架构**的典型特征：简单直接，无需跨模块通信，但结构体庞大。

---

## 数据结构关系图

```mermaid
graph TD
    RS["redisServer\n4368 bytes\nserver.h:1455"]
    DB["redisDb × 16\n80 bytes each\nserver.h:922"]
    CL["client\n744 bytes\nserver.h:1089"]
    RO["robj\n16 bytes\nserver.h:854"]
    DI["dict\n键空间/过期字典"]
    EL["aeEventLoop\n事件循环"]
    MS["multiState\n事务状态"]
    BS["blockingState\n阻塞状态"]

    RS -->|"db[0..15]"| DB
    RS -->|"clients 链表"| CL
    RS -->|"el"| EL
    DB -->|"dict（键空间）"| DI
    DB -->|"expires（过期字典）"| DI
    DI -->|"value"| RO
    CL -->|"db"| DB
    CL -->|"argv[]"| RO
    CL -->|"mstate"| MS
    CL -->|"bpop"| BS

    RO -->|"ptr（RAW/EMBSTR）"| SDS["SDS\n动态字符串"]
    RO -->|"ptr（HT）"| DI
    RO -->|"ptr（QUICKLIST）"| QL["quicklist\nList 唯一编码"]
    RO -->|"ptr（LISTPACK）"| LP["listpack\nHash/ZSet 小编码"]
    RO -->|"ptr（SKIPLIST）"| SK["skiplist+dict\nZSet 大编码"]
    RO -->|"ptr（INTSET）"| IS["intset\nSet 整数编码"]

    style RS fill:#ff9999
    style DB fill:#ffcc99
    style CL fill:#99ff99
    style RO fill:#99ccff
```

---

## 总结

### 7.1 数据结构层面

| 结构体 | 核心设计 | 关键数字 |
|--------|---------|---------|
| `robj` | 位域压缩（type+encoding+lru=32位），lru 字段 LRU/LFU 复用 | 16 bytes，0~9999 共享整数 |
| `redisDb` | 键空间和过期字典分离，惰性过期+主动扫描双机制 | 80 bytes，默认 16 个 DB |
| `client` | 双层输出缓冲区（16KB 固定 + 链表），7.0 共享复制缓冲区 | 744 bytes |
| `redisServer` | 单体全局状态，所有子系统集中管理 | 4368 bytes，492 行 |

### 7.2 算法层面

| 算法 | 核心思路 | 时间复杂度 |
|------|---------|-----------|
| `createObject` | 统一创建入口，LRU/LFU 分支初始化 | O(1) |
| `lookupKey` | 哈希查找 + 惰性过期 + LRU/LFU 更新 | O(1) |
| `dbAdd` | 复制 key + 插入 dict + 通知阻塞客户端 | O(1) |
| `incrRefCount/decrRefCount` | 引用计数，特殊值（INT_MAX/INT_MAX-1）跳过操作 | O(1) |
| `LFULogIncr` | 对数增长，counter 越大增长概率越小（1/counter×factor+1）| O(1) |

### 7.3 发现的潜在问题

> ⚠️ **大纲原文错误（已修正）**：
> - 大纲 2.1 节写 `redisObject` 在 `server.h` 第 854 行 → **正确**（`typedef struct redisObject` 在 854 行）
> - 大纲 2.2 节写 `redisDb` 在 `server.h` 第 920 行 → **实际是 922 行**
> - 大纲 2.3 节写 `client` 在 `server.h` 第 1080 行 → **实际是 1089 行**
> - 大纲 2.4 节写 `redisServer` 在 `server.h` 第 1470 行 → **实际是 1455 行**

