# Redis 7.0 源码深度分析大纲

> **目标**：覆盖生产环境调优、故障排查、架构设计、面试高频考点，达到技术专家水平。
>
> **进度说明**：使用 `- [ ]` 表示待学习，`- [x]` 表示已完成。

---

## 📋 总体进度

| 章节 | 主题 | 状态 |
|------|------|------|
| 第一章 | 项目全局架构与源码地图 | ✅ 已完成 |
| 第二章 | 核心数据结构 | ✅ 已完成（含 4 处大纲行号错误修正）|
| 第三章 | SDS 动态字符串 | ✅ 已完成（含 bug 分析）|
| 第四章 | 哈希表 dict | ✅ 已完成（含 bug 分析）|
| 第五章 | 六大数据类型底层实现 | ✅ 已完成（含 3 处大纲错误修正）|
| 第六章 | listpack 与 ziplist | ✅ 已完成（含大纲错误修正）|
| 第七章 | 事件驱动框架 ae | ✅ 已完成（含 AE_BARRIER 真实验证，发现 Redis 7.0 未使用）|
| 第八章 | 命令处理全链路 | ✅ 已完成（含 processCommand 22项检查链、call() dirty传播、RESP零拷贝优化验证）|
| 第九章 | 持久化机制 | ✅ 已完成 |
| 第十章 | 内存管理与淘汰策略 | ✅ 已完成 |
| 第十一章 | 过期键处理 | ✅ 已完成 |
| 第十二章 | 主从复制 | ✅ 已完成 |
| 第十三章 | Redis Cluster 集群 | ✅ 已完成 |
| 第十四章 | Sentinel 哨兵 | ✅ 已完成 |
| 第十五章 | IO 多线程模型 | ✅ 已完成 |
| 第十六章 | 事务与脚本 | ✅ 已完成 |
| 第十七章 | 发布订阅 | ✅ 已完成 |
| 第十八章 | ACL 访问控制 | ⬜ 待开始 |
| 第十九章 | 客户端缓存 | ✅ 已完成 |
| 第二十章 | 生产环境关键配置与调优 | ✅ 已完成 |
| 第二十一章 | 高频面试题与源码对应 | ✅ 已完成 |
| 第二十二章 | Redis 7.0 新特性源码解析 | ✅ 已完成 |
| 第二十三章 | 性能压测与调优实战 | ✅ 已完成 |
| 第二十四章 | Redis 8.0 新变化对比 | ⬜ 待开始 |
| 第二十五章 | Lazy Free 异步删除机制 | ✅ 已完成 |
| 第二十六章 | 客户端/复制缓冲区溢出 | ✅ 已完成 |
| 第二十七章 | 热点 Key 与数据倾斜处理 | ✅ 已完成 |
| 第二十八章 | CPU NUMA 绑核优化 | ✅ 已完成 |
| 第二十九章 | Module 模块系统 | ⬜ 待开始 |
| 附录 | 源码阅读路径建议 | ⬜ 待开始 |
| 跨模块 | 全局数据流关联视图 | ✅ 已完成 |

---

## 第一章：项目全局架构与源码地图

- [x] 1.1 源码目录结构
- [x] 1.2 核心模块依赖关系

> 📄 完整分析文档：`src/md/server/CoreDataStructures-Complete.md`

### 1.1 源码目录结构

```
redis-7.0/
├── src/                    # 核心源码（~50万行C代码）
│   ├── server.h/server.c   # 核心数据结构 + 主循环（最重要）
│   ├── ae.c/ae.h           # 事件驱动框架（Reactor模式）
│   ├── networking.c        # 网络层 + IO多线程
│   ├── dict.c/dict.h       # 哈希表（渐进式rehash）
│   ├── sds.c/sds.h         # 动态字符串
│   ├── t_*.c               # 6大数据类型命令实现
│   ├── rdb.c/aof.c         # 持久化
│   ├── replication.c       # 主从复制
│   ├── cluster.c           # 集群
│   ├── sentinel.c          # 哨兵
│   ├── evict.c             # 内存淘汰
│   ├── expire.c            # 过期键处理
│   └── module.c            # 模块系统
├── deps/                   # 依赖库
│   ├── jemalloc/           # 内存分配器
│   ├── lua/                # Lua脚本引擎
│   ├── hiredis/            # C客户端库
│   └── linenoise/          # 命令行编辑
└── redis.conf              # 配置文件
```

### 1.2 核心模块依赖关系

```
server.c 主循环
  ├── ae.c          事件循环（epoll/kqueue/select）
  ├── networking.c  网络层（IO多线程）
  ├── db.c          数据库操作
  │     ├── dict.c  哈希表
  │     ├── expire.c 过期处理
  │     └── evict.c  淘汰策略
  ├── rdb.c         RDB持久化
  ├── aof.c         AOF持久化
  ├── replication.c 主从复制
  ├── cluster.c     集群
  └── sentinel.c    哨兵
```

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第二章：核心数据结构（面试必考）

- [x] 2.1 `redisObject` — 万物皆对象
- [x] 2.2 `redisDb` — 数据库结构
- [x] 2.3 `client` — 客户端状态机
- [x] 2.4 `redisServer` — 服务器全局状态

> 📄 完整分析文档：`src/md/server/CoreDataStructures-Complete.md`
>
> ✅ 已验证结论：
> - sizeof(robj) = 16 bytes，sizeof(redisDb) = 80 bytes，sizeof(client) = 744 bytes，sizeof(redisServer) = 4368 bytes
> - redisObject 在 server.h:854（大纲原写 854，正确）
> - redisDb 在 server.h:922（大纲原写 920，**已修正**）
> - client 在 server.h:1089（大纲原写 1080，**已修正**）
> - redisServer 在 server.h:1455（大纲原写 1470，**已修正**）
> - redisServer 共 493 行（大纲原写 492，**已修正**）

### 2.1 `redisObject` — 万物皆对象

**源码位置**：`src/server.h` 第 854 行

```c
typedef struct redisObject {
    unsigned type:4;      // 对象类型：OBJ_STRING/LIST/SET/ZSET/HASH/STREAM
    unsigned encoding:4;  // 编码方式：决定底层数据结构
    unsigned lru:LRU_BITS;// LRU时钟 或 LFU频率+时间戳（共用24位）
    int refcount;         // 引用计数（共享对象机制）
    void *ptr;            // 指向实际数据
} robj;
```

**关键考点**：
- `type` 与 `encoding` 的组合决定底层实现（编码转换触发条件）
- `lru` 字段在 LRU 模式存访问时间戳，在 LFU 模式高16位存衰减时间、低8位存访问频率
- `refcount` 实现对象共享：整数 0~9999 预分配共享对象（`OBJ_SHARED_INTEGERS=10000`）
- `OBJ_SHARED_REFCOUNT = INT_MAX` 表示全局共享对象，永不释放

> **笔记区**：
>
> _（在此记录阅读心得）_

### 2.2 `redisDb` — 数据库结构

**源码位置**：`src/server.h` 第 920 行

```c
typedef struct redisDb {
    dict *dict;           // 键空间（所有key-value）
    dict *expires;        // 过期字典（key -> 过期时间戳ms）
    dict *blocking_keys;  // 阻塞等待的key（BLPOP等）
    dict *ready_keys;     // 收到数据的阻塞key
    dict *watched_keys;   // WATCH监视的key（MULTI/EXEC CAS）
    int id;               // DB编号（0~15）
    long long avg_ttl;    // 平均TTL（统计用）
    unsigned long expires_cursor; // 主动过期扫描游标
    list *defrag_later;   // 碎片整理待处理key列表
    clusterSlotToKeyMapping *slots_to_keys; // 集群slot->key映射
} redisDb;
```

**关键考点**：
- `dict` 和 `expires` 是两个独立哈希表，过期时间单独存储
- 惰性删除：查找时检查 `expires` 字典
- 主动删除：`serverCron` 定期扫描 `expires`

> **笔记区**：
>
> _（在此记录阅读心得）_

### 2.3 `client` — 客户端状态机

**源码位置**：`src/server.h` 第 1080 行

| 字段 | 说明 |
|------|------|
| `querybuf` | 输入缓冲区（SDS），接收客户端原始数据 |
| `argv/argc` | 解析后的命令参数 |
| `reply` | 输出链表（大响应）|
| `buf` | 固定输出缓冲区（小响应，16KB）|
| `flags` | 44个标志位，记录客户端完整状态 |
| `mstate` | MULTI/EXEC 事务状态 |
| `bpop` | 阻塞操作状态（BLPOP/BRPOP/XREAD等）|
| `replstate` | 复制状态（主从角色）|
| `ref_repl_buf_node` | 指向复制缓冲区节点（7.0新架构）|

> **笔记区**：
>
> _（在此记录阅读心得）_

### 2.4 `redisServer` — 服务器全局状态

**源码位置**：`src/server.h` 第 1470 行

| 字段分组 | 关键字段 |
|---------|---------|
| 事件循环 | `el`（aeEventLoop）、`hz`（定时频率）|
| 数据库 | `db`（redisDb数组）、`dbnum`（默认16）|
| 命令表 | `commands`（dict，命令名→redisCommand）|
| 网络 | `port`、`clients`链表、`clients_pending_write/read` |
| 持久化 | `aof_state`、`rdb_filename`、`aof_manifest` |
| 复制 | `replid`、`master_repl_offset`、`repl_backlog` |
| 统计 | `stat_*` 系列（命令数、连接数、命中率等）|
| 内存 | `maxmemory`、`maxmemory_policy` |
| IO线程 | `io_threads_num`、`io_threads_active` |

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第三章：SDS 动态字符串（面试必考）

- [x] 3.1 五种 SDS 类型
- [x] 3.2 SDS 与 C 字符串对比
- [x] 3.3 空间预分配与惰性释放

> ✅ **已完成** — 详见 [`src/md/sds/SDS-Complete.md`](sds/SDS-Complete.md)

**分析进度**：
- [x] 第一轮：宏观理解（5种类型选择逻辑、调用链、数据结构清单）
- [x] 第二轮：数据结构全景（sdshdr5/8/16/32/64 全部6项 + sds指针设计）
- [x] 第三轮：算法/流程分析（_sdsnewlen/sdsMakeRoomFor/sdsResize/sdsfree）
- [x] 第四轮：运行时验证（sizeof C程序 + sdsnew TYPE_5 + 预分配策略 + sdsResize缺陷）
- [x] 第五轮：查漏补缺（sdshdr5不可修改 + sdsResize flags未更新缺陷 + 7.0新增sdsResize）

### 已验证结论：
- `sizeof(sdshdr5)=1, sdshdr8=3, sdshdr16=5, sdshdr32=9, sdshdr64=17` ✅
- `sdsnew("hello")` 使用 TYPE_5（len=5 < 32）✅
- 预分配：newlen < 1MB → 2倍；≥1MB → +1MB ✅
- `sdsResize` 类型降级时 flags 字段未更新（⚠️ 已确认设计缺陷）✅

### 3.1 五种 SDS 类型

**源码位置**：`src/sds.h`

```c
// 5种类型，按字符串长度自动选择，节省内存
struct __attribute__ ((__packed__)) sdshdr5  { unsigned char flags; char buf[]; };
struct __attribute__ ((__packed__)) sdshdr8  { uint8_t len; uint8_t alloc; unsigned char flags; char buf[]; };
struct __attribute__ ((__packed__)) sdshdr16 { uint16_t len; uint16_t alloc; unsigned char flags; char buf[]; };
struct __attribute__ ((__packed__)) sdshdr32 { uint32_t len; uint32_t alloc; unsigned char flags; char buf[]; };
struct __attribute__ ((__packed__)) sdshdr64 { uint64_t len; uint64_t alloc; unsigned char flags; char buf[]; };
```

**关键考点**：
- `__attribute__ ((__packed__))` 禁止内存对齐，节省空间
- `sds` 类型本质是 `char*`，指向 `buf[]`，通过 `s[-1]` 读取 `flags` 判断类型
- `len` 记录已用长度，`alloc` 记录分配长度，O(1) 获取长度
- **空间预分配**：扩容时若 `newlen < 1MB`，分配 `2*newlen`；否则额外分配 1MB
- **惰性释放**：缩短字符串时不立即释放内存，仅更新 `len`
- **二进制安全**：用 `len` 而非 `\0` 判断结尾

### 3.2 SDS 与 C 字符串对比

| 特性 | C字符串 | SDS |
|------|---------|-----|
| 获取长度 | O(n) | O(1) |
| 缓冲区溢出 | 可能 | 自动扩容 |
| 内存重分配 | 每次修改 | 预分配+惰性释放 |
| 二进制安全 | 否 | 是 |
| 兼容C函数 | 是 | 是（buf末尾有\0）|

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第四章：哈希表 dict（面试必考）

- [x] 4.1 核心数据结构
- [x] 4.2 渐进式 Rehash（核心机制）
- [x] 4.3 哈希表扩缩容策略

> ✅ **已完成** — 详见 [`src/md/dict/dict-Complete.md`](dict/dict-Complete.md)

**分析进度**：
- [x] 第一轮：宏观理解（双哈希表设计、调用链、数据结构清单）
- [x] 第二轮：数据结构全景（dict/dictEntry/dictType/dictIterator/关键宏 全部6项）
- [x] 第三轮：算法/流程分析（dictCreate/dictAdd/dictRehash/dictScan/dictResize/dictGetSomeKeys 等12个函数）
- [x] 第四轮：运行时验证（sizeof/offset C程序 + _dictNextExp + dictScan反向游标 + 缩容触发）
- [x] 第五轮：查漏补缺（dictEntry 32字节确认 + pauserehash溢出 + dbExpiresDictType key共享 + 水库采样）

### 已验证结论：
- `sizeof(dict)=56, dictEntry=32, dictType=72, dictIterator=64` ✅
- 扩容阈值：`ht_used[0] >= HASHTABLE_MAX_LOAD_FACTOR * size`（BGSAVE时5倍）✅
- 缩容阈值：`ht_used[0] < size * HASHTABLE_MIN_FILL / 100`（10%）✅
- dictScan 反向游标：`cursor = rev(rev(cursor) + rev(m+1))`（高位加法）✅
- dictGetSomeKeys 水库采样：`count` 个样本，O(N) 时间复杂度 ✅

### 4.1 核心数据结构

**源码位置**：`src/dict.h`

```c
struct dict {
    dictType *type;           // 类型特定函数（多态）
    dictEntry **ht_table[2];  // 两张哈希表（渐进式rehash用）
    unsigned long ht_used[2]; // 各表已用节点数
    long rehashidx;           // rehash进度，-1表示未进行
    int16_t pauserehash;      // 暂停rehash计数
    signed char ht_size_exp[2]; // 哈希表大小指数（size=1<<exp）
};

typedef struct dictEntry {
    void *key;
    union { void *val; uint64_t u64; int64_t s64; double d; } v;
    struct dictEntry *next;   // 链地址法解决冲突
    void *metadata[];         // 扩展元数据（7.0新增，用于集群slot链表）
} dictEntry;
```

### 4.2 渐进式 Rehash（核心机制）

**触发条件**：
- 扩容：`ht_used[0] >= ht_table[0].size`（负载因子≥1），或 `BGSAVE/BGREWRITEAOF` 时负载因子≥5
- 缩容：`ht_used[0] < ht_table[0].size * 0.1`（负载因子<0.1）

**执行过程**：
1. 分配新哈希表 `ht_table[1]`（大小为 2 的幂次）
2. 设置 `rehashidx = 0`，标记开始 rehash
3. 每次 CRUD 操作时，迁移 `rehashidx` 指向的 bucket
4. `serverCron` 中调用 `dictRehashMilliseconds()` 批量迁移（每次最多1ms）
5. 迁移完成后，`ht_table[1]` 替换 `ht_table[0]`，`rehashidx = -1`

**关键考点**：
- rehash 期间，查找先查 `ht_table[0]`，再查 `ht_table[1]`
- 新增操作只写入 `ht_table[1]`，保证 `ht_table[0]` 只减不增
- `pauserehash > 0` 时暂停 rehash（如迭代器遍历时）
- 哈希函数：SipHash（防哈希洪水攻击）

### 4.3 哈希表扩缩容策略

```
HASHTABLE_MIN_FILL = 10%（最小填充率）
HASHTABLE_MAX_LOAD_FACTOR = 1.618（黄金比例，最大负载因子）
```

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第五章：六大数据类型底层实现（面试必考）

- [x] 5.1 String（字符串）
- [x] 5.2 List（列表）
- [x] 5.3 Hash（哈希）
- [x] 5.4 Set（集合）
- [x] 5.5 ZSet（有序集合）
- [x] 5.6 Stream（流）

> ✅ **已完成** — 详见 [`src/md/types/types-Complete.md`](types/types-Complete.md)

**分析进度**：
- [x] 第一轮：宏观理解（六种类型编码选择逻辑、调用链、数据结构清单）
- [x] 第二轮：数据结构全景（robj/listpack/zskiplist/quicklist/intset 全部6项）
- [x] 第三轮：算法/流程分析（tryObjectEncoding/createEmbeddedStringObject/hashTypeSet/zslInsert/zslRandomLevel/zsetConvert）
- [x] 第四轮：运行时验证（sizeof C程序 + redis-cli 编码转换验证）
- [x] 第五轮：查漏补缺（Hash默认512字段 + Set无listpack + EMBSTR修改转RAW + ZSet双索引共享member）

### 已验证结论：
- String：INT（long范围整数）/ EMBSTR（≤44字节）/ RAW（>44字节）✅
- List：始终 QUICKLIST（Redis 7.0，7.2才引入listpack）✅
- Hash：LISTPACK（≤512字段且≤64字节）/ HT ✅
- Set：INTSET（全整数且≤512）/ HT（Redis 7.0无listpack）✅
- ZSet：LISTPACK（≤128元素且≤64字节）/ SKIPLIST+DICT ✅
- EMBSTR：robj+sdshdr8 连续内存，一次分配，不可修改 ✅

### 5.1 String（字符串）

**源码位置**：`src/t_string.c`、`src/object.c`

| 编码 | 条件 | 底层结构 |
|------|------|---------|
| `OBJ_ENCODING_INT` | 整数且范围在 long 内 | 直接存 `ptr`（指针即值）|
| `OBJ_ENCODING_EMBSTR` | 字符串长度 ≤ 44 字节 | `robj` + `sdshdr8` 连续内存 |
| `OBJ_ENCODING_RAW` | 字符串长度 > 44 字节 | 独立 SDS |

**EMBSTR 优势**：一次内存分配，CPU缓存友好，但不可修改（修改时转为RAW）

> **笔记区**：_（在此记录阅读心得）_

### 5.2 List（列表）

**源码位置**：`src/t_list.c`、`src/quicklist.c`

| 编码 | 条件 | 底层结构 |
|------|------|----------|
| `OBJ_ENCODING_QUICKLIST` | **始终**（Redis 7.0 List 只有此编码）| quicklist（每个节点内部用 listpack）|

> ⚠️ **注意**：Redis 7.0 的 List **没有** listpack 编码，始终使用 quicklist。Redis 7.2 才引入 List 的 listpack 编码。大纲原文有误，已修正。

**quicklist 结构**（`src/quicklist.h`）：
- 双向链表，每个节点是一个 listpack（或 LZF 压缩的 listpack）
- `fill`：每个节点最大元素数（默认-2，即8KB）
- `compress`：两端不压缩的节点数（默认0，不压缩）
- 7.0 中 quicklist 节点从 ziplist 改为 listpack

> **笔记区**：_（在此记录阅读心得）_

### 5.3 Hash（哈希）

**源码位置**：`src/t_hash.c`

| 编码 | 条件 | 底层结构 |
|------|------|---------|
| `OBJ_ENCODING_LISTPACK` | 字段数 ≤ **512** 且每个值 ≤ 64 字节 | listpack |
| `OBJ_ENCODING_HT` | 超出上述限制 | dict（哈希表）|

> **笔记区**：_（在此记录阅读心得）_

### 5.4 Set（集合）

**源码位置**：`src/t_set.c`

| 编码 | 条件 | 底层结构 |
|------|------|---------|
| `OBJ_ENCODING_INTSET` | 全为整数且元素数 ≤ 512 | intset（有序整数数组）|
| `OBJ_ENCODING_HT` | 非整数或超出 intset 限制 | dict |

> ⚠️ **注意**：Redis 7.0 的 Set **没有** listpack 编码，Redis 7.2 才引入。大纲原文有误，已修正。

> **笔记区**：_（在此记录阅读心得）_

### 5.5 ZSet（有序集合）

**源码位置**：`src/t_zset.c`

| 编码 | 条件 | 底层结构 |
|------|------|---------|
| `OBJ_ENCODING_LISTPACK` | 元素数 ≤ 128 且每个元素 ≤ 64 字节 | listpack |
| `OBJ_ENCODING_SKIPLIST` | 超出上述限制 | skiplist + dict（双索引）|

**跳表关键参数**（`src/server.h`）：
```c
#define ZSKIPLIST_MAXLEVEL 32  // 最大层数（支持2^64个元素）
#define ZSKIPLIST_P 0.25       // 晋升概率1/4
```
- 跳表：按 score 排序，支持范围查询 O(log N)
- dict：按 member 查找，O(1) 获取 score
- 两者共享 member 对象（引用计数）

> **笔记区**：_（在此记录阅读心得）_

### 5.6 Stream（流）

**源码位置**：`src/stream.h`、`src/t_stream.c`

```c
typedef struct stream {
    rax *rax;           // 基数树，key=消息ID，value=listpack
    uint64_t length;    // 消息总数
    streamID last_id;   // 最后一条消息ID（ms+seq）
    rax *cgroups;       // 消费者组字典
} stream;
```

**消费者组关键结构**：
- `streamCG`：含 `last_id`（已投递位置）、`pel`（待确认消息）、`consumers`
- `streamNACK`：记录消息投递时间、投递次数、消费者

> **笔记区**：_（在此记录阅读心得）_

---

## 第六章：listpack 与 ziplist（7.0 重要变化）

- [x] 6.1 ziplist（旧版，已逐步废弃）
- [x] 6.2 listpack（7.0 主推）
- [x] 6.3 连锁更新问题的根本解决

> 📄 完整分析文档：`src/md/listpack/listpack-Complete.md`
>
> ✅ 已验证结论：
> - List 在 Redis 7.0 中**没有** listpack 编码（始终是 quicklist）
> - listpack header = 6 字节，ziplist header = 10 字节
> - Hash 的 listpack 阈值是 **512** 字段（不是 128）
> - backlen 反向存储，彻底消除连锁更新

### 6.1 ziplist（旧版，已逐步废弃）

**源码位置**：`src/ziplist.h`、`src/ziplist.c`

紧凑型双向链表，每个节点包含：`prevlen`（前节点长度）+ `encoding`（编码）+ `data`

**连锁更新问题**：`prevlen` 字段大小变化可能引发级联更新，最坏 O(N²)

### 6.2 listpack（7.0 主推）

**源码位置**：`src/listpack.h`、`src/listpack.c`

改进：每个节点只存自身长度（`encoding` + `data` + `backlen`），不存前节点长度，**彻底消除连锁更新**

```
<total-bytes> <num-elements> <element1> <element2> ... <FF>
每个element: <encoding-type> <element-data> <element-tot-len>
```

### 6.3 连锁更新问题的根本解决

| 对比项 | ziplist | listpack |
|--------|---------|----------|
| 前节点长度 | 存储（1或5字节）| 不存储 |
| 连锁更新 | 存在（最坏O(N²)）| 彻底消除 |
| 反向遍历 | 通过 prevlen | 通过 backlen（自身长度）|
| 7.0 状态 | 逐步废弃 | 全面替换 |

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第七章：事件驱动框架 ae（Reactor 模式）

- [x] 7.1 核心结构（aeEventLoop/aeFileEvent/aeFiredEvent/aeTimeEvent/aeApiState，全部6项）
- [x] 7.2 多路复用后端选择（epoll/kqueue/select 编译时自动选择）
- [x] 7.3 事件循环主流程（aeMain→aeProcessEvents→beforesleep→epoll_wait→aftersleep→文件事件→时间事件）
- [x] 7.4 `AE_BARRIER` 机制（⚠️ Redis 7.0 核心代码未实际使用，为模块/未来扩展预留）

> 📄 完整分析文档：`src/md/ae/aeProcessEvents-Complete.md`
>
> 🔍 **关键发现**：
> - `AE_BARRIER` 在 Redis 7.0 的 `networking.c` 中**完全未使用**（grep 验证），AOF 顺序由 `beforeSleep()` 中的 `flushAppendOnlyFile` 保证
> - `aeEventLoop.events[]` 按 fd 直接索引（O(1)），`setsize = maxclients + 128 = 10128`（GDB 验证）
> - 时间事件链表无序，O(N) 遍历，但 Redis 通常只有 1 个时间事件（`serverCron`）
> - `serverCron` 约每 100ms 触发一次（GDB 验证：5次触发均正常）
>
> ✅ **验证方式**：C 程序（引入真实 ae.h）+ GDB 脚本 + grep 源码搜索，三层交叉验证

### 7.1 核心结构

**源码位置**：`src/ae.h`、`src/ae.c`

```c
typedef struct aeEventLoop {
    int maxfd;              // 当前最大fd（-1=无fd注册）
    int setsize;            // 监听fd上限（= maxclients+128 = 10128）
    long long timeEventNextId; // 时间事件ID生成器
    aeFileEvent *events;    // 注册的文件事件数组（按fd直接索引，O(1)）
    aeFiredEvent *fired;    // 就绪事件数组（每轮epoll_wait覆盖写入）
    aeTimeEvent *timeEventHead; // 时间事件链表（无序，头插法）
    int stop;               // 停止标志
    void *apidata;          // 底层多路复用数据（= aeApiState*）
    aeBeforeSleepProc *beforesleep; // epoll_wait 前回调（= beforeSleep）
    aeBeforeSleepProc *aftersleep;  // epoll_wait 后回调（= afterSleep）
    int flags;              // AE_DONT_WAIT 等标志
} aeEventLoop;
// sizeof(aeEventLoop) = 80 bytes（C程序验证）
```

### 7.2 多路复用后端选择

```c
// 编译时自动选择最优实现
#ifdef HAVE_EVPORT  → ae_evport.c  (Solaris)
#elif HAVE_EPOLL   → ae_epoll.c   (Linux，生产首选)
#elif HAVE_KQUEUE  → ae_kqueue.c  (macOS/BSD)
#else              → ae_select.c  (兜底)
```

### 7.3 事件循环主流程

```
aeMain()
  └── aeProcessEvents()
        ├── usUntilEarliestTimer()  // O(N)找最近定时器，计算epoll_wait超时
        ├── beforesleep()           // 写回复、处理阻塞客户端、AOF flush、moduleReleaseGIL
        ├── aeApiPoll()             // epoll_wait(timeout=100ms)
        ├── aftersleep()            // moduleAcquireGIL
        ├── 处理fired[]文件事件     // rfileProc/wfileProc（AE_BARRIER反转顺序）
        └── processTimeEvents()     // serverCron（懒删除+refcount防递归）
```

### 7.4 `AE_BARRIER` 机制

**⚠️ 经真实源码验证**：Redis 7.0 核心代码中 `AE_BARRIER` 在 `networking.c` 中**未使用**。

`AE_BARRIER` 是 ae 框架提供的反转机制：设置后，同一轮循环中若读事件已触发，则先处理写事件再处理读事件。AOF 的顺序保证由 `beforeSleep()` 中的 `flushAppendOnlyFile` 实现，不依赖 `AE_BARRIER`。

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第八章：命令处理全链路（面试必考）

- [x] 8.1 完整请求处理流程
- [x] 8.2 `processCommand()` 关键检查链
- [x] 8.3 `call()` 函数核心逻辑
- [x] 8.4 RESP 协议解析

> 📄 完整分析文档：`src/md/server/processCommand-Complete.md`

### 8.1 完整请求处理流程

```
Client 发送 TCP 数据
  → acceptTcpHandler()       创建 client 对象
  → readQueryFromClient()    读入 querybuf（IO线程或主线程）
  → processInputBuffer()     解析 RESP 协议
  → processCommand()         命令分发与检查
  → lookupCommand()          查命令表（dict）
  → call()                   执行命令
  → 命令函数 proc(c)
  → addReply()               写入输出缓冲区
  → beforeSleep()            → writeToClient() 发送响应
```

### 8.2 `processCommand()` 关键检查链

**源码位置**：`src/server.c` 第 3678 行

1. 模块命令过滤器（`moduleCallCommandFilters`）
2. 安全攻击检测（`host:` / `post` 命令）
3. 命令查找（`lookupCommand`）+ 参数数量检查
4. 保护命令检查（`CMD_PROTECTED`）
5. ACL 权限验证
6. 内存检查（`performEvictions`）
7. 持久化错误检查
8. 复制/集群状态检查
9. 脚本超时检查
10. 客户端暂停检查
11. MULTI 事务入队 或 `call()` 执行

### 8.3 `call()` 函数核心逻辑

**源码位置**：`src/server.c` 第 3352 行

```c
c->cmd->proc(c);  // 执行命令函数
// 统计耗时、慢日志、延迟监控
// 传播到 AOF 和 Replica
propagatePendingCommands();
```

### 8.4 RESP 协议解析

```
*3\r\n          # 3个参数
$3\r\n          # 第1个参数长度3
SET\r\n
$3\r\n          # 第2个参数长度3
key\r\n
$5\r\n          # 第3个参数长度5
value\r\n
```

RESP3（Redis 6.0+）新增：Map、Set、Double、BigNumber、Blob Error 等类型，支持服务端 Push 消息

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第九章：持久化机制（面试必考）

> ✅ **已完成（含专项深挖）** — 详见 [`src/md/persistence/Persistence-Complete.md`](persistence/Persistence-Complete.md)

- [x] 9.1 RDB 持久化
- [x] 9.2 AOF 持久化
- [x] 9.3 Multi-Part AOF（7.0 重大改进）
- [x] 9.4 RDB + AOF 混合持久化
- [x] 9.5 COW 写时复制机制
- [x] **9.6 `rdbSaveRio()` 专项深挖**（`rdbSaveLen` 变长编码逐行注释 + `rdbSaveInfoAuxFields` 字段顺序设计 + `rdbSaveDb` RESIZEDB/COW 优化 + CRC64 写入时机分析）

### 9.1 RDB 持久化

**源码位置**：`src/rdb.c`、`src/rdb.h`

**RDB 文件格式**：
```
REDIS<version> [AUX fields] [SELECTDB <id>] [RESIZEDB] [EXPIRETIME] <type><key><value> ... EOF <CRC64>
```

**触发方式**：

| 方式 | 说明 | 是否阻塞 |
|------|------|---------|
| `SAVE` | 同步保存 | 是（阻塞主线程）|
| `BGSAVE` | 后台保存 | 否（fork子进程）|
| `save 900 1` | 配置自动触发 | 否（BGSAVE）|
| 主从复制 | 全量同步时触发 | 否（BGSAVE）|

**RDB 版本**：当前 `RDB_VERSION = 10`，向后兼容

### 9.2 AOF 持久化

**源码位置**：`src/aof.c`

**fsync 策略**：

| 策略 | 说明 | 数据安全性 | 性能 |
|------|------|-----------|------|
| `AOF_FSYNC_NO` | 由OS决定 | 最低 | 最高 |
| `AOF_FSYNC_EVERYSEC` | 每秒一次（默认）| 最多丢1秒 | 中 |
| `AOF_FSYNC_ALWAYS` | 每条命令 | 最高 | 最低 |

### 9.3 Multi-Part AOF（7.0 重大改进）

**文件结构**：
```
appendonly.aof.manifest          # 清单文件（记录所有AOF文件）
appendonly.aof.2.base.rdb        # BASE文件（RDB格式快照）
appendonly.aof.4.incr.aof        # INCR文件（增量命令）
appendonly.aof.1.incr.aof        # HISTORY文件（待删除）
```

**三种文件类型**：
- `BASE`：最近一次 AOF 重写的快照（RDB格式）
- `INCR`：重写后的增量命令（AOF格式）
- `HISTORY`：重写成功后的旧文件（等待BIO线程异步删除）

**AOF 重写流程**：
1. `BGREWRITEAOF` → `fork()` 子进程
2. 父进程打开新 INCR AOF 文件继续写入
3. 子进程重写所有数据到临时 BASE 文件
4. 子进程退出，父进程 `backgroundRewriteDoneHandler()`
5. 原 INCR 文件标记为 HISTORY，新 BASE 文件生效
6. BIO 线程异步删除 HISTORY 文件

### 9.4 RDB + AOF 混合持久化

`aof-use-rdb-preamble yes`（默认开启）：AOF 重写时，BASE 文件使用 RDB 格式，加速加载

### 9.5 COW 写时复制机制

- `fork()` 后父子进程共享内存页（只读）
- 父进程写操作触发页面复制，子进程看到快照时刻的数据
- `stat_current_cow_bytes` 监控 COW 内存消耗
- 大量写操作时 COW 内存膨胀，需关注 `INFO persistence` 中的 `rdb_current_bgsave_time_sec`

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十章：内存管理与淘汰策略（面试必考）

> ✅ **已完成** — 详见 [`src/md/evict/Evict-Complete.md`](evict/Evict-Complete.md)

- [x] 10.1 内存分配器（jemalloc）
- [x] 10.2 8 种淘汰策略
- [x] 10.3 LRU 近似算法
- [x] 10.4 LFU 算法
- [x] 10.5 `performEvictions()` 执行流程

### 10.1 内存分配器（jemalloc）

- 默认使用 **jemalloc**（`deps/jemalloc/`），减少内存碎片
- 通过 `zmalloc.h` 封装，追踪内存使用量
- `zmalloc_used_memory()` 获取已用内存
- `INFO memory` 中 `mem_allocator` 字段显示当前分配器

### 10.2 8 种淘汰策略

**源码位置**：`src/evict.c`

| 策略 | 说明 | 适用场景 |
|------|------|---------|
| `noeviction` | 不淘汰，写操作返回错误 | 不允许丢数据 |
| `allkeys-lru` | 所有key中淘汰最近最少使用 | 通用缓存 |
| `volatile-lru` | 有过期时间的key中淘汰LRU | 混合存储 |
| `allkeys-lfu` | 所有key中淘汰最不常用 | 热点数据明显 |
| `volatile-lfu` | 有过期时间的key中淘汰LFU | 混合存储 |
| `allkeys-random` | 随机淘汰所有key | 均匀访问 |
| `volatile-random` | 随机淘汰有过期时间的key | 混合存储 |
| `volatile-ttl` | 淘汰剩余TTL最短的key | 按时效淘汰 |

### 10.3 LRU 近似算法

**核心思想**：不维护全局LRU链表（内存开销大），而是**采样近似**

```c
#define EVPOOL_SIZE 16  // 淘汰候选池大小
// 每次随机采样 server.maxmemory_samples（默认5）个key
// 将idle time最大的key加入候选池（16个）
// 从候选池中选出idle time最大的key淘汰
```

**LRU 时钟精度**：
- `LRU_CLOCK_RESOLUTION = 1000ms`（1秒精度）
- 24位存储，约194天溢出（溢出后重新计算idle time）
- `maxmemory-samples` 越大越精准，但CPU消耗更高

### 10.4 LFU 算法

`lru` 字段复用：高16位存最后衰减时间（分钟精度），低8位存访问频率（0~255）

```c
// 频率衰减：每 lfu_decay_time 分钟，频率减半（对数衰减）
unsigned long LFUDecrAndReturn(robj *o);

// 频率增加：对数增长，避免热key频率无限增长
// counter越大，增加概率越小（1/counter * lfu_log_factor）
uint8_t LFULogIncr(uint8_t counter);
```

**关键配置**：
```bash
lfu-log-factor 10      # 对数增长因子，越大增长越慢
lfu-decay-time 1       # 衰减时间（分钟），越小衰减越快
```

### 10.5 `performEvictions()` 执行流程

**源码位置**：`src/evict.c` 第 540 行

```
检查是否安全执行（非slave、非lua脚本等）
  → 获取内存超出量（used - maxmemory）
  → 循环淘汰直到内存达标：
      ├── LRU/LFU/TTL策略：填充候选池 → 选最优key
      └── Random策略：随机选key
      → dbDelete() 删除key
      → 传播 DEL 命令给从节点和AOF
  → 更新统计（stat_evictedkeys）
```

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十一章：过期键处理（面试必考）

- [x] 11.1 惰性删除
- [x] 11.2 主动删除（定期删除）
- [x] 11.3 主从复制中的过期处理

> ✅ **已完成** — 详见 [`src/md/expire/Expire-Complete.md`](expire/Expire-Complete.md)

### 已验证结论：

- `sizeof(redisDb) = 80` 字节（`int id` 后有 4 字节 padding）
- `expires` 字典 value 直接存 `int64_t` 毫秒时间戳，不包装成 `robj`
- `expires` 字典 key 复用主字典的 SDS 指针，不重复分配
- `fixed_time_expire` 机制保证同一命令内过期判断一致
- FAST 周期触发条件：上次 SLOW 超时 OR `stat_expired_stale_perc > 10%`
- 主动扫描游标 `expires_cursor` 跨调用持久化，保证所有 bucket 最终被扫到
- 统一传播为 `PEXPIREAT`（绝对毫秒时间戳），避免主从时钟偏差
- NX/GT/LT 条件标志语义全部验证正确
- 主动过期实测：200 个 500ms 过期 key，3 秒内全部清理

### 11.1 惰性删除

**源码位置**：`src/expire.c`、`src/db.c`

每次访问 key 时调用 `expireIfNeeded()`，检查 `expires` 字典，过期则删除

```c
// 每次读key前都会调用
int expireIfNeeded(redisDb *db, robj *key, int flags);
```

### 11.2 主动删除（定期删除）

**快速模式**（`ACTIVE_EXPIRE_CYCLE_FAST`）：
- 在 `beforeSleep()` 中调用
- 每次最多执行 1ms
- 每个DB最多检查 20 个key

**慢速模式**（`ACTIVE_EXPIRE_CYCLE_SLOW`）：
- 在 `serverCron()` 中调用
- 每次最多执行 `25% * 1000000 / hz` 微秒
- 每个DB检查 20 个key，若过期率 > 10% 则继续扫描

**关键参数**：
```bash
active-expire-effort 1   # 1~10，控制主动过期力度（默认1）
hz 10                    # serverCron 每秒执行次数（默认10）
```

### 11.3 主从复制中的过期处理

| 角色 | 行为 |
|------|------|
| 主节点 | 过期后发送 `DEL` 命令给从节点 |
| 从节点 | 不主动删除过期key，等待主节点的 `DEL` 命令 |
| 从节点读取 | 过期key返回空（逻辑过期），但不删除 |

**注意**：从节点读取过期key时，Redis 3.2+ 会返回空值（而非过期key的值），但不会主动删除

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十二章：主从复制（面试必考）

- [x] 12.1 复制状态机
- [x] 12.2 PSYNC 协议（增量同步）
- [x] 12.3 复制缓冲区（7.0 重大重构）
- [x] 12.4 双 replid 机制
- [x] 12.5 无盘复制（Diskless Replication）
- [x] **12.6 `replicationFeedSlaves()` 专项深挖**（级联复制不重新序列化的深层原因 + `prepareReplicasToWrite` 必须前置的原因 + `feedReplicationBuffer` 完整逐行注释 + 块大小上限 `repl_backlog_size/16` 设计决策）

> ✅ **已完成（含专项深挖）** — 详见 [`src/md/replication/Replication-Complete.md`](replication/Replication-Complete.md)

### 已验证结论：

- `sizeof(replBufBlock) = 40` 字节（`int refcount` 后有 4 字节 padding）
- `sizeof(replBacklog) = 40` 字节
- 全量同步验证：`sync_full:1`，`repl_backlog_size:1048576`（默认 1MB）
- `REPLICAOF NO ONE` 会清空 `cached_master`，重连后只能全量同步
- 正常断线重连（保留 `cached_master`）可触发部分同步
- `repl_buffer_blocks` 共享缓冲区：所有从节点和 backlog 共享同一份数据，通过 `refcount` 管理生命周期
- 双 replid 机制：故障切换后旧从节点可用 `replid2` 部分同步，避免全量同步风暴

### 12.1 复制状态机

**源码位置**：`src/replication.c`

```c
typedef enum {
    REPL_STATE_NONE,
    REPL_STATE_CONNECT,           // 待连接
    REPL_STATE_CONNECTING,        // 连接中
    REPL_STATE_RECEIVE_PING_REPLY,
    REPL_STATE_SEND_HANDSHAKE,    // 握手
    REPL_STATE_RECEIVE_AUTH_REPLY,
    REPL_STATE_RECEIVE_PORT_REPLY,
    REPL_STATE_RECEIVE_IP_REPLY,
    REPL_STATE_RECEIVE_CAPA_REPLY,
    REPL_STATE_SEND_PSYNC,        // 发送PSYNC
    REPL_STATE_RECEIVE_PSYNC_REPLY,
    REPL_STATE_TRANSFER,          // 接收RDB
    REPL_STATE_CONNECTED,         // 正常同步
} repl_state;
```

### 12.2 PSYNC 协议（增量同步）

**全量同步触发条件**：
- 从节点首次连接
- `replid` 不匹配（主节点发生了切换）
- 请求的 `offset` 不在 `repl_backlog` 范围内

**增量同步条件**：`replid`（或 `replid2`）匹配 + `offset` 在 backlog 范围内

### 12.3 复制缓冲区（7.0 重大重构）

**旧版**：每个从节点独立维护输出缓冲区，内存浪费

**7.0 新版**：全局共享复制缓冲区（`replBufBlock` 链表）

```c
typedef struct replBufBlock {
    int refcount;          // 引用计数（多个从节点共享）
    long long id;          // 唯一递增ID
    long long repl_offset; // 对应的复制偏移量
    size_t size, used;
    char buf[];
} replBufBlock;  // sizeof = 40 字节
```

**优势**：N个从节点共享同一份数据，内存消耗从 O(N) 降为 O(1)

### 12.4 双 replid 机制

- `replid`：当前主节点的复制ID
- `replid2`：上一个主节点的复制ID（故障转移后保留）
- `second_replid_offset`：replid2 有效的最大 offset
- **作用**：故障转移后，新主节点可以接受使用旧 replid 的从节点的增量同步请求，避免全量同步

### 12.5 无盘复制（Diskless Replication）

```bash
repl-diskless-sync yes          # 开启无盘复制
repl-diskless-sync-delay 5      # 等待更多从节点连接的延迟（秒）
repl-diskless-sync-max-replicas 0  # 最大并发传输从节点数（0=无限制）
```

主节点直接通过 socket 发送 RDB，不落盘，适合磁盘IO慢但网络带宽充足的场景

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十三章：Redis Cluster 集群（面试必考）

- [x] 13.1 核心设计（16384 slot）
- [x] 13.2 关键数据结构
- [x] 13.3 故障检测与转移
- [x] 13.4 重定向机制（MOVED/ASK）
- [x] 13.5 集群消息类型（Gossip）
- [x] **13.6 `clusterProcessPacket()` 专项深挖**（527行超大函数完整阶段划分 + 10种消息类型逐一分析 + dirty_slots 双向同步机制 + FAIL 消息绕过 quorum 的设计决策 + UPDATE 消息的分区恢复场景 + configEpoch 冲突处理）

> ✅ **已完成（含专项深挖）** — 详见 [`src/md/cluster/Cluster-Complete.md`](cluster/Cluster-Complete.md)

### 已验证结论：

- `sizeof(FakeClusterLink) = 64` 字节
- `clusterMsg` 所有字段偏移量与 `static_assert` 完全一致（`myslots:offset=80`，`slaveof:offset=2128`，`data:offset=2256`）
- `clusterNode.slots[2048]` 位图：每 bit 代表一个槽，2KB 表示 16384 个槽
- `clusterState.slots[16384]` 指针数组：O(1) 路由查找
- hash tag 验证：`{1001}` 相同的 key 都落在槽 **15391**，无 hash tag 的 key 落在不同槽
- `{}` 空 hash tag 退化为对整个 key 做 CRC16
- PFAIL→FAIL 两阶段：单节点超时标记 PFAIL，多数主节点（quorum）确认后标记 FAIL 并广播
- 故障转移选举延迟 = 500ms + random(0~500ms) + rank×1000ms，数据最新的从节点优先晋升
- `todo_before_sleep` 位图：延迟执行磁盘 IO，避免在 IO 处理器中阻塞事件循环

### 13.1 核心设计（16384 slot）

**源码位置**：`src/cluster.h`、`src/cluster.c`

- **16384 个 slot**：`CLUSTER_SLOTS = 16384`
- **CRC16 哈希**：`keyHashSlot(key) = CRC16(key) & 0x3FFF`（支持 hash tag `{}`）
- **Gossip 协议**：节点间通过 PING/PONG/MEET 消息交换状态
- **为什么是16384**：心跳包中 slot 位图大小 = 16384/8 = 2KB，足够小；且节点数通常不超过1000个，16384个slot分配足够均匀

### 13.2 关键数据结构

```c
typedef struct clusterNode {
    char name[40];          // 节点ID（SHA1）
    int flags;              // MASTER/SLAVE/PFAIL/FAIL等
    uint64_t configEpoch;   // 配置纪元（用于解决冲突）
    unsigned char slots[CLUSTER_SLOTS/8]; // slot位图（2KB）
    struct clusterNode *slaveof; // 主节点指针
    clusterLink *link;      // 与该节点的出站TCP连接
    clusterLink *inbound_link; // 与该节点的入站TCP连接（7.0新增）
    list *fail_reports;     // 收到的故障报告
} clusterNode;  // slots[2048]占主体，约2320字节

typedef struct clusterState {
    clusterNode *myself;
    uint64_t currentEpoch;  // 当前纪元
    int state;              // CLUSTER_OK / CLUSTER_FAIL
    dict *nodes;            // 所有节点字典
    clusterNode *slots[CLUSTER_SLOTS]; // slot→节点映射（O(1)路由）
    clusterNode *migrating_slots_to[CLUSTER_SLOTS];   // 迁出槽→目标节点
    clusterNode *importing_slots_from[CLUSTER_SLOTS]; // 迁入槽→源节点
    int todo_before_sleep;  // 延迟执行位图
} clusterState;  // 约270KB（三个16384指针数组）
```

### 13.3 故障检测与转移

**PFAIL → FAIL 流程**：
1. 节点 A 向节点 B 发送 PING，超时（`cluster-node-timeout`）未收到 PONG
2. A 将 B 标记为 `PFAIL`（主观下线）
3. A 通过 Gossip 传播 B 的 PFAIL 状态
4. 当超过半数主节点认为 B 是 PFAIL，B 被标记为 `FAIL`（客观下线）并广播 FAIL 消息
5. B 的从节点发起选举，获得多数主节点投票后成为新主节点

**选举延迟**：`500ms + random(0~500ms) + rank×1000ms`，rank 越小（复制偏移量越大）延迟越短

### 13.4 重定向机制（MOVED/ASK）

| 响应 | 含义 | 客户端行为 |
|------|------|-----------|
| `MOVED 3999 127.0.0.1:6381` | 永久重定向（slot已迁移完成）| 更新路由表，直接访问新节点 |
| `ASK 3999 127.0.0.1:6381` | 临时重定向（slot迁移中）| 先发 `ASKING`，再重发请求 |
| `CROSSSLOT` | 跨 slot 操作错误 | 使用 `{}` hash tag 保证同slot |
| `CLUSTERDOWN` | 集群不可用 | 等待集群恢复 |

### 13.5 集群消息类型（Gossip）

```c
CLUSTERMSG_TYPE_PING/PONG/MEET  // 心跳+Gossip（携带随机节点状态）
CLUSTERMSG_TYPE_FAIL             // 广播节点故障（立即广播，不走Gossip）
CLUSTERMSG_TYPE_FAILOVER_AUTH_REQUEST/ACK  // 选举投票
CLUSTERMSG_TYPE_UPDATE           // 更新slot配置
CLUSTERMSG_TYPE_PUBLISH          // Pub/Sub传播
CLUSTERMSG_TYPE_PUBLISHSHARD     // Shard Pub/Sub（7.0新增）
```

---

## 第十四章：Sentinel 哨兵

- [x] 14.1 核心功能
- [x] 14.2 主观下线与客观下线
- [x] 14.3 哨兵选举（Raft）
- [x] 14.4 故障转移流程

> ✅ **已完成** — 详见 [`src/md/sentinel/Sentinel-Complete.md`](sentinel/Sentinel-Complete.md)

### 已验证结论：

- `sizeof(FakeSentinelAddr) = 24`，`sizeof(FakeInstanceLink) = 96`
- `instanceLink` 双连接：`cc`（命令连接，offset=16）、`pc`（订阅连接，offset=24）
- SDOWN 触发：`elapsed=0ms`（哨兵检测到超时即触发，`down_after=3000ms` 是配置值）
- ODOWN 触发：`quorum=2/2`，2个哨兵确认后触发客观下线
- Raft 投票：`epoch=2`，leader 为哨兵 26380（`runid=ffd9ccda`）
- FSM 状态机：`1→1（等待选举）→2→3→4（多次轮询）→5→switch-master`
- `state=4（WAIT_PROMOTION）` 多次轮询：等待从节点执行 `SLAVEOF NO ONE` 并晋升
- 故障转移总耗时：约 **1.1 秒**（从 ODOWN 到 switch-master）
- 从节点 6379 成功晋升为新主节点 ✅

### 14.1 核心功能

**源码位置**：`src/sentinel.c`

| 功能 | 说明 |
|------|------|
| 监控 | 定期向主从节点发送 PING/INFO/SUBSCRIBE |
| 通知 | 通过 Pub/Sub 通知客户端故障事件 |
| 自动故障转移 | 主节点下线后，选举从节点晋升为主节点 |
| 配置提供者 | 客户端通过哨兵获取主节点地址 |

### 14.2 主观下线与客观下线

- **主观下线（SDOWN）**：单个哨兵认为节点不可达（`down-after-milliseconds` 超时）
- **客观下线（ODOWN）**：`quorum` 个哨兵都认为节点不可达（仅针对主节点）

### 14.3 哨兵选举（Raft）

当主节点客观下线后：
1. 哨兵发起 `SENTINEL is-master-down-by-addr` 请求投票
2. 获得多数哨兵投票（`majority = quorum` 且 `>= sentinel总数/2+1`）的哨兵成为 Leader
3. Leader 选择最优从节点（复制偏移量最大）晋升为主节点

### 14.4 故障转移流程

```
主节点 ODOWN
  → 哨兵 Leader 选举
  → 选择最优从节点（优先级 > 复制偏移量 > runid）
  → 向从节点发送 SLAVEOF NO ONE
  → 等待从节点晋升为主节点
  → 向其他从节点发送 SLAVEOF <new_master>
  → 更新配置文件（sentinel.conf）
  → 通知客户端新主节点地址（+switch-master 事件）
```

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十五章：IO 多线程模型（Redis 6.0+）

- [x] 15.1 架构设计
- [x] 15.2 Fan-out/Fan-in 模式
- [x] 15.3 线程安全保证
- [x] 15.4 BIO 后台线程

> ✅ **已完成** — 详见 [`src/md/io-threads/IOThreads-Complete.md`](io-threads/IOThreads-Complete.md)

### 已验证结论：

- `sizeof(threads_pending) = 64`（cache-line 对齐，消除伪共享）✅
- `io_threads_num=4` 时创建 3 个 IO 线程（线程0是主线程）✅
- 降级阈值：`pending < io_threads_num * 2 = 8` 时退化为单线程 ✅
- Fan-out 轮询分发：30客户端 → 8+7+7+8，均匀分配 ✅
- IO 线程唤醒：原子变量自旋（100万次）+ mutex 阻塞（低并发时）
- BIO 线程：3种任务类型各自独立队列，条件变量唤醒（vs IO线程的自旋）
- 复制客户端（slave）强制走线程0（主线程），保证复制缓冲区线程安全

---

## 第十六章：事务与脚本

- [x] 16.1 MULTI/EXEC 事务
- [x] 16.2 Lua 脚本（EVAL）
- [x] 16.3 Redis Functions（7.0 新增）

**分析文档**：`src/md/transaction/Transaction-Complete.md`

**分析进度**：
- [x] 第一轮：宏观理解（三种机制对比、调用链、数据结构清单）
- [x] 第二轮：数据结构全景（multiCmd/multiState/watchedKey/luaCtx/luaScript/scriptRunCtx/engine/functionLibInfo 等 11 个结构体）
- [x] 第三轮：算法/流程分析（MULTI/EXEC、WATCH CAS、EVAL 缓存、超时检测、FCALL）
- [x] 第四轮：运行时验证（sizeof C程序 + redis-cli + Tcl 双连接 WATCH CAS 验证）
- [x] 第五轮：查漏补缺（8 个关键问题解答）

### 16.1 MULTI/EXEC 事务

**源码位置**：`src/multi.c`

| 特性 | 说明 |
|------|------|
| 原子性 | 非严格原子（命令逐条执行，中间可能有其他客户端命令）|
| 回滚 | 无回滚（与关系型数据库不同）|
| 错误处理 | 入队语法错误→EXEC直接失败；运行时错误→跳过该命令继续 |
| WATCH CAS | `watched_keys` 字典监视key，被修改则 EXEC 失败 |

**WATCH 实现**：
- `WATCH key` → 将 key 加入 `client.watched_keys` 和 `db.watched_keys`
- 任何修改 key 的命令 → 设置 `CLIENT_DIRTY_CAS` 标志
- `EXEC` 时检查 `CLIENT_DIRTY_CAS` → 若设置则返回 nil（事务失败）

### 16.2 Lua 脚本（EVAL）

**源码位置**：`src/eval.c`、`src/script_lua.c`

- 脚本在主线程执行，具有**严格原子性**（执行期间不处理其他命令）
- `lua_time_limit`（默认5秒）：超时后允许执行 `SCRIPT KILL`
- 脚本缓存：SHA1 → 脚本内容（`EVALSHA` 复用，避免重复传输）
- `SCRIPT FLUSH`：清空脚本缓存

**关键限制**：
- 脚本中不能执行阻塞命令（BLPOP等）
- 脚本执行超时只能 `SCRIPT KILL`（若脚本有写操作则只能 `SHUTDOWN NOSAVE`）

### 16.3 Redis Functions（7.0 新增）

**源码位置**：`src/functions.c`

- 替代 EVAL 的新脚本机制，支持**命名函数库**
- 函数持久化到 RDB/AOF（EVAL 脚本不持久化）
- 支持 Lua 和未来其他引擎
- `FUNCTION LOAD`、`FCALL`、`FUNCTION LIST`

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十七章：发布订阅

- [x] 17.1 传统 Pub/Sub
- [x] 17.2 Shard Pub/Sub（7.0 新增）
- [x] 17.3 与 Stream 的对比

**分析文档**：`src/md/pubsub/PubSub-Complete.md`

**分析进度**：
- [x] 第一轮：宏观理解（三种订阅方式对比、双向关联设计、数据结构清单）
- [x] 第二轮：数据结构全景（pubsubtype/server.pubsub_channels/client.pubsub_channels 等 8 个结构）
- [x] 第三轮：算法/流程分析（SUBSCRIBE/PUBLISH/UNSUBSCRIBE/Shard传播/RESP2vsRESP3）
- [x] 第四轮：运行时验证（sizeof C程序 + Tcl 四项功能验证）
- [x] 第五轮：查漏补缺（8 个关键问题解答）

### 17.1 传统 Pub/Sub

**源码位置**：`src/pubsub.c`

```c
// 服务端维护
server.pubsub_channels  // channel → 订阅者列表（dict）
server.pubsub_patterns  // 模式订阅列表

// 客户端维护
client.pubsub_channels  // 客户端订阅的channel集合
client.pubsub_patterns  // 客户端订阅的模式集合
```

**特点**：
- 消息不持久化，离线客户端丢失消息
- 支持模式订阅（`PSUBSCRIBE pattern`）
- 集群模式下消息广播到所有节点

### 17.2 Shard Pub/Sub（7.0 新增）

- 消息只在同一 slot 的节点间传播
- 减少集群内消息广播开销
- 使用 `SSUBSCRIBE/SUNSUBSCRIBE/SPUBLISH` 命令

### 17.3 与 Stream 的对比

| 特性 | Pub/Sub | Stream |
|------|---------|--------|
| 消息持久化 | 否 | 是 |
| 消费者组 | 否 | 是 |
| 消息回溯 | 否 | 是 |
| 消息确认 | 否 | 是（XACK）|
| 适用场景 | 实时广播 | 消息队列 |

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十八章：ACL 访问控制

- [x] 18.1 用户模型
- [x] 18.2 权限选择器
- [x] 18.3 ACL 日志

> ✅ **已完成** — 详见 [`src/md/acl/ACL-Complete.md`](acl/ACL-Complete.md)

**分析进度**：
- [x] 第一轮：宏观理解（用户模型/选择器/命令位图/认证流程、调用链、数据结构清单）
- [x] 第二轮：数据结构全景（user/aclSelector/keyPattern/ACLLogEntry/aclKeyResultCache 全部6项）
- [x] 第三轮：算法/流程分析（ACLInit/ACLSetUser/ACLSetSelector/命令位图操作/ACLSelectorCheckCmd/多选择器OR语义/认证流程/审计日志）
- [x] 第四轮：运行时验证（sizeof C程序 + redis-cli ACL规则验证）
- [x] 第五轮：查漏补缺（命令位图1024位 + 选择器OR语义 + keyPattern glob匹配 + ACL日志限流）

### 已验证结论：
- `sizeof(user)=72, aclSelector=96, ACLLogEntry=128` ✅
- 命令权限：1024位位图，每个命令占1位 ✅
- 多选择器 OR 语义：任一选择器通过即允许 ✅
- `aclKeyResultCache` 缓存最近一次键模式匹配结果，避免重复 glob 匹配 ✅

### 18.1 用户模型

**源码位置**：`src/acl.c`

```c
typedef struct {
    sds name;           // 用户名
    uint32_t flags;     // USER_FLAG_ENABLED/DISABLED/NOPASS
    list *passwords;    // 密码列表（SHA256哈希）
    list *selectors;    // 权限选择器列表
    robj *acl_string;   // 缓存的ACL字符串表示
} user;
```

**默认用户**：`default`，向后兼容，可通过 `requirepass` 设置密码

### 18.2 权限选择器

每个选择器包含：
- 命令权限位图（1024位，覆盖所有命令）
- Key 模式（glob匹配，如 `~data:*`）
- Channel 模式
- `SELECTOR_FLAG_ALLKEYS/ALLCOMMANDS/ALLCHANNELS`

**ACL 规则示例**：
```bash
ACL SETUSER alice on >password ~data:* &* +@read +@write -@dangerous
# on=启用 >password=密码 ~data:*=key前缀 &*=所有channel +@read=读权限 -@dangerous=禁止危险命令
```

### 18.3 ACL 日志

```bash
ACL LOG          # 查看最近的ACL违规记录
ACL LOG RESET    # 清空ACL日志
acllog-max-len 128  # 最大日志条数
```

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第十九章：客户端缓存（Client-Side Caching）

- [x] 19.1 Tracking 机制
- [x] 19.2 BCAST 模式
- [x] 19.3 RESP3 协议支持

**分析文档**：`src/md/tracking/ClientSideCache-Complete.md`

### 19.1 Tracking 机制

**源码位置**：`src/tracking.c`

- 客户端开启 `CLIENT TRACKING ON` 后，服务端记录客户端读取的key
- key 被修改时，服务端发送 invalidation 消息给客户端
- 客户端收到 invalidation 后，从本地缓存中删除对应key

**实现原理**：
- 服务端维护 `TrackingTable`（rax树）：key → 订阅该key的客户端ID集合
- 每次读操作将 `(key, clientId)` 记录到 TrackingTable
- 每次写操作查找 TrackingTable，向相关客户端发送 invalidation

### 19.2 BCAST 模式

```bash
CLIENT TRACKING ON BCAST PREFIX cache:
```

- 客户端订阅 key 前缀
- 任何匹配前缀的 key 修改都会发送 invalidation
- 无需服务端维护每个客户端的 key 追踪表（内存更省）

### 19.3 RESP3 协议支持

- RESP3 支持服务端 Push 消息（无需客户端轮询）
- invalidation 消息通过 Push 类型发送
- `HELLO 3` 命令切换到 RESP3 协议

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第二十章：生产环境关键配置与调优

- [x] 20.1 内存优化配置
- [x] 20.2 持久化配置
- [x] 20.3 网络与连接配置
- [x] 20.4 慢日志与延迟监控
- [x] 20.5 生产环境 Checklist

### 20.1 内存优化配置

```bash
# 内存上限与淘汰策略
maxmemory 8gb
maxmemory-policy allkeys-lru
maxmemory-samples 10          # 采样数越大越精准，但CPU消耗更高

# 数据结构编码阈值（根据业务调整）
hash-max-listpack-entries 128
hash-max-listpack-value 64
zset-max-listpack-entries 128
zset-max-listpack-value 64
list-max-listpack-size -2     # 每个quicklist节点最大8KB
set-max-intset-entries 512
set-max-listpack-entries 128

# 内存碎片整理（Redis 4.0+）
activedefrag yes
active-defrag-ignore-bytes 100mb
active-defrag-threshold-lower 10
active-defrag-threshold-upper 100
active-defrag-cycle-min 1
active-defrag-cycle-max 25
```

### 20.2 持久化配置

```bash
# RDB
save 900 1
save 300 10
save 60 10000
rdbcompression yes
rdbchecksum yes

# AOF
appendonly yes
appendfsync everysec
no-appendfsync-on-rewrite yes  # BGSAVE/BGREWRITEAOF期间不fsync（避免阻塞）
auto-aof-rewrite-percentage 100
auto-aof-rewrite-min-size 64mb
aof-use-rdb-preamble yes       # 混合持久化（默认开启）

# 无盘复制
repl-diskless-sync yes
repl-diskless-sync-delay 5
```

### 20.3 网络与连接配置

```bash
tcp-backlog 511                # 需同步调整 /proc/sys/net/core/somaxconn
timeout 300                    # 客户端空闲超时（秒）
tcp-keepalive 300
maxclients 10000

# IO多线程（CPU核数-1，不超过8）
io-threads 4
io-threads-do-reads yes

# 绑定地址（生产环境禁止绑定0.0.0.0）
bind 127.0.0.1 -::1
protected-mode yes
```

### 20.4 慢日志与延迟监控

```bash
slowlog-log-slower-than 10000  # 10ms（微秒单位）
slowlog-max-len 128
latency-monitor-threshold 100  # 100ms
latency-tracking yes           # 延迟追踪（Redis 7.0+）
latency-tracking-info-percentiles "50 99 99.9"
```

**常用诊断命令**：
```bash
SLOWLOG GET 10          # 查看最近10条慢日志
LATENCY HISTORY event   # 查看延迟历史
LATENCY LATEST          # 查看最新延迟
INFO all                # 查看所有统计信息
MEMORY DOCTOR           # 内存诊断建议
DEBUG SLEEP 0           # 测试延迟监控
```

### 20.5 生产环境 Checklist

- [ ] 禁用危险命令（`rename-command FLUSHALL ""`）
- [ ] 设置 `maxmemory` 和淘汰策略
- [ ] 开启 AOF 持久化（`appendfsync everysec`）
- [ ] 配置主从复制 + 哨兵/集群
- [ ] 设置 `bind` 和 `requirepass`
- [ ] 调整 `tcp-backlog` 和系统 `somaxconn`
- [ ] 关闭 THP（透明大页）：`echo never > /sys/kernel/mm/transparent_hugepage/enabled`
- [ ] 设置 `vm.overcommit_memory = 1`（避免 fork 失败）
- [ ] 监控 `used_memory`、`connected_clients`、`instantaneous_ops_per_sec`

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第二十一章：高频面试题与源码对应

- [x] 21.1 为什么 Redis 是单线程却这么快？
- [x] 21.2 Redis 如何保证原子性？
- [x] 21.3 LRU 为什么是近似的？
- [x] 21.4 AOF 重写期间数据如何保证不丢失？
- [x] 21.5 集群 slot 迁移期间如何处理请求？
- [x] 21.6 主从复制数据一致性如何保证？
- [x] 21.7 Redis 的 RESP 协议
- [x] 21.8 Redis 为什么用跳表而不用红黑树？
- [x] 21.9 大 key 和热 key 如何处理？
- [x] 21.10 Redis 分布式锁的正确实现

### 21.1 为什么 Redis 是单线程却这么快？

1. **纯内存操作**：无磁盘IO瓶颈
2. **非阻塞IO + epoll**：`ae_epoll.c`，单线程处理大量连接（IO多路复用）
3. **简单数据结构**：O(1) 操作为主（HSET/LPUSH/SADD等）
4. **避免锁竞争**：单线程无需加锁，无上下文切换开销
5. **IO多线程**（6.0+）：网络读写并行化，命令执行仍单线程

### 21.2 Redis 如何保证原子性？

| 场景 | 原子性保证 |
|------|-----------|
| 单条命令 | 主线程串行执行，天然原子 |
| MULTI/EXEC | 命令队列化，但非严格原子（无回滚）|
| Lua 脚本 | 执行期间不处理其他命令，严格原子 |
| IO多线程 | 只处理网络读写，不影响命令执行的原子性 |

### 21.3 LRU 为什么是近似的？

精确 LRU 需要维护全局双向链表，每次访问都要移动节点，内存和CPU开销大。Redis 用**采样池**（16个候选）近似 LRU，`maxmemory-samples` 越大越精准。

### 21.4 AOF 重写期间数据如何保证不丢失？

**7.0 Multi-Part AOF 方案**：
1. `fork()` 子进程重写
2. 父进程继续写入新的 INCR AOF 文件（不是旧文件）
3. 子进程完成后，父进程将新 INCR 文件追加到新 BASE 文件后
4. 原子替换（更新 manifest 文件）

### 21.5 集群 slot 迁移期间如何处理请求？

1. 迁移中的 slot：先查本节点，找到则执行；未找到则返回 `ASK` 重定向
2. 客户端收到 `ASK` 后，先发 `ASKING` 命令，再重发请求到目标节点
3. 迁移完成后，返回 `MOVED` 永久重定向，客户端更新路由表

### 21.6 主从复制数据一致性如何保证？

| 方案 | 说明 |
|------|------|
| 异步复制（默认）| 主节点写成功即返回，可能丢数据 |
| `WAIT numreplicas timeout` | 同步等待指定数量从节点确认 |
| `min-replicas-to-write` | 写操作要求最少N个从节点在线 |
| `min-replicas-max-lag` | 从节点最大延迟秒数 |

### 21.7 Redis 的 RESP 协议

```
*3\r\n          # 3个参数（Array）
$3\r\n          # 第1个参数长度3（Bulk String）
SET\r\n
$3\r\n
key\r\n
$5\r\n
value\r\n
```

**RESP3 新增类型**：Map、Set、Double、BigNumber、Blob Error、Verbatim String、Push（服务端主动推送）

### 21.8 Redis 为什么用跳表而不用红黑树？

| 对比项 | 跳表 | 红黑树 |
|--------|------|--------|
| 实现复杂度 | 简单 | 复杂（旋转/变色）|
| 范围查询 | 天然支持（链表遍历）| 需要中序遍历 |
| 内存占用 | 略高（多级指针）| 略低 |
| 并发友好 | 更好（局部锁）| 较差 |
| 调试难度 | 低 | 高 |

### 21.9 大 key 和热 key 如何处理？

**大 key 处理**：
- 发现：`redis-cli --bigkeys`、`SCAN` + `OBJECT ENCODING/IDLETIME`
- 删除：`UNLINK`（异步删除）、分批删除（`HSCAN/SSCAN/ZSCAN`）
- 预防：业务层拆分大key

**热 key 处理**：
- 发现：`redis-cli --hotkeys`（需 LFU 策略）、`monitor` 命令（有性能影响）
- 方案：本地缓存、读写分离（从节点分担读）、key 打散（`key:1`~`key:N`）

### 21.10 Redis 分布式锁的正确实现

**单节点**：
```bash
SET lock_key unique_value NX PX 30000  # 原子性：NX+PX
# 释放时用 Lua 脚本保证原子性
if redis.call("get", KEYS[1]) == ARGV[1] then
    return redis.call("del", KEYS[1])
end
```

**集群（Redlock）**：
- 向 N（奇数，≥5）个独立 Redis 节点申请锁
- 超过 N/2+1 个节点成功且总耗时 < 锁有效期，则加锁成功
- 争议：Martin Kleppmann 认为 Redlock 在时钟漂移下不安全

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 第二十二章：Redis 7.0 新特性源码解析

- [x] 22.1 Multi-Part AOF
- [x] 22.2 Shard Pub/Sub
- [x] 22.3 Redis Functions
- [x] 22.4 listpack 全面替代 ziplist
- [x] 22.5 ACL 增强（多选择器）
- [x] 22.6 全局共享复制缓冲区
- [x] 22.7 延迟追踪增强

**文档路径**：`src/md/new-features/Redis7.0-NewFeatures-Complete.md`

### 22.1 Multi-Part AOF

**源码位置**：`src/aof.c`，`aofManifest` 结构

彻底解决 AOF 重写期间的数据安全问题：
- 旧版：重写期间父进程将新命令写入 `aof_rewrite_buf`，重写完成后追加（可能丢失）
- 新版：父进程直接写入新 INCR 文件，子进程写 BASE 文件，两者独立，无数据丢失风险

### 22.2 Shard Pub/Sub

集群模式下的分片发布订阅，消息只在 slot 所在分片传播，降低网络开销（旧版 Pub/Sub 需广播到所有节点）

### 22.3 Redis Functions

替代 EVAL 的新脚本系统：
- 函数库持久化（RDB/AOF），重启后自动加载
- 支持多引擎（当前仅 Lua）
- 更好的命名空间管理

### 22.4 listpack 全面替代 ziplist

| 数据类型 | 旧编码 | 新编码（7.0）|
|---------|--------|------------|
| Hash（小）| ziplist | listpack |
| ZSet（小）| ziplist | listpack |
| List（小）| ziplist | listpack |
| Set（小）| - | listpack（7.2 新增，7.0 无此编码）|
| quicklist 节点 | ziplist | listpack |

### 22.5 ACL 增强（多选择器）

支持多个权限选择器（`SELECTOR`），实现更细粒度的权限控制：
```bash
ACL SETUSER alice on >pwd (~read:* +GET) (~write:* +SET +DEL)
```

### 22.6 全局共享复制缓冲区

`replBufBlock` 链表替代每个从节点独立缓冲区：
- 旧版：10个从节点 × 复制缓冲区大小 = 10倍内存
- 新版：所有从节点共享同一份数据，内存消耗降低 ~90%

### 22.7 延迟追踪增强

```bash
latency-tracking yes
latency-tracking-info-percentiles "50 99 99.9"
# INFO latency 查看各命令的延迟百分位数
```

> **笔记区**：
>
> _（在此记录阅读心得）_

---

## 跨模块关联分析：全局数据流视图

> ✅ **已完成** — 详见 [`src/md/cross-module/CrossModule-GlobalView.md`](cross-module/CrossModule-GlobalView.md)

### 视图一：命令写入 → dirty 传播 → AOF → 主从复制

**核心链路**：`processCommand()` → `call()` → `server.dirty` 差值计算 → `alsoPropagate()` → `propagatePendingCommands()` → `propagateNow()` → `feedAppendOnlyFile()` + `replicationFeedSlaves()`

**关键结论**：
- `dirty` 是命令传播的开关：`call()` 通过执行前后的 `server.dirty` 差值决定是否传播
- `also_propagate` 是传播的缓冲队列：过期删除、内存淘汰产生的 DEL 都先入队，最后统一处理
- AOF 和复制在 `propagateNow()` 分叉，保证两者内容完全一致

### 视图二：expire 惰性删除 + 定期删除 + 内存淘汰协作

**三者触发时机**：
- 惰性删除（`expireIfNeeded()`）：每次 `lookupKey` 时触发，单 key 检查
- 定期删除 FAST（`activeExpireCycle(FAST)`）：`beforeSleep()` 中触发，时间限制 1ms
- 定期删除 SLOW（`activeExpireCycle(SLOW)`）：`serverCron()` 中触发，时间限制 25%CPU/hz
- 内存淘汰（`performEvictions()`）：每次写命令执行前触发，内存超限时启动

**关键结论**：
- 三者共享 `redisDb.dict` 和 `redisDb.expires` 数据结构
- 三者都通过 `propagatePendingCommands()` 统一传播 DEL 命令
- 从节点不主动删除过期 key，等待主节点 DEL 命令，保证主从一致性

---

## 附录：源码阅读路径建议

### 入门路径（1~2周）

- [ ] `src/sds.h` / `src/sds.c` → 理解动态字符串
- [ ] `src/dict.h` / `src/dict.c` → 理解哈希表与渐进式rehash
- [ ] `src/ae.h` / `src/ae.c` → 理解事件循环
- [ ] `src/server.h` → 理解核心数据结构（redisObject/redisDb/client/redisServer）

### 进阶路径（2~4周）

- [x] `src/networking.c` → 命令读取与响应写入（IO多线程）（`src/md/networking/Networking-Complete.md`）
- [x] `src/server.c` → `processCommand()` + `call()`（`src/md/server/processCommand-Complete.md`）
- [x] `src/server.c` → `serverCron()`（`src/md/server/serverCron-Complete.md`）
- [x] `src/t_string.c` → String 类型命令实现（SET扩展参数/INCR原子性/LCS动态规划）（`src/md/t_string/TString-Complete.md`）
- [x] `src/t_hash.c` → Hash 类型命令实现（双编码设计/hashTypeSet/HRANDFIELD四策略）（`src/md/t_hash/THash-Complete.md`）
- [x] `src/t_zset.c` → Sorted Set 类型命令实现（跳表/span排名/ZADD五标志/双向编码转换）（`src/md/t_zset/TZset-Complete.md`）
- [x] `src/t_list.c` → List 类型命令实现（quicklist统一迭代器/LPOS搜索/BLPOP阻塞机制/LMPOP多键弹出）（`src/md/t_list/TList-Complete.md`）
- [x] `src/t_set.c` → Set 类型命令实现（intset/HT双编码/SPOP两策略/SRANDMEMBER四策略/SDIFF算法自动选择）（`src/md/t_set/TSet-Complete.md`）
- [x] `src/t_stream.c` → Stream 类型命令实现（rax+listpack两层结构/SAMEFIELDS压缩/delta编码/消费者组PEL双层共享指针/XAUTOCLAIM游标/近似裁剪）（`src/md/t_stream/TStream-Complete.md`）
- [x] `src/object.c` → 对象编码转换逻辑（`src/md/object/Object-Complete.md`）
- [x] `src/listpack.c` → listpack 实现细节（`src/md/listpack/listpack-Complete.md`）
- [x] `src/quicklist.c` → quicklist 实现细节（`src/md/quicklist/quicklist-Complete.md`）
- [x] `src/ziplist.c` → ziplist（了解历史，对比listpack）（`src/md/listpack/listpack-Complete.md`）

### 高级路径（1~2月）

- [ ] `src/rdb.c` / `src/aof.c` → 持久化完整流程
- [ ] `src/replication.c` → PSYNC协议与复制缓冲区
- [ ] `src/evict.c` / `src/expire.c` → 内存管理
- [ ] `src/cluster.c` → 集群完整实现（28万行，重点看故障转移）
- [ ] `src/sentinel.c` → 哨兵机制（20万行）
- [ ] `src/acl.c` → ACL权限控制
- [ ] `src/tracking.c` → 客户端缓存

### 推荐阅读工具

```bash
# 查看函数调用关系
ctags -R src/
# 或使用 cscope
cscope -Rb

# 统计代码行数
find src/ -name "*.c" | xargs wc -l | sort -rn | head -20

# 查看某函数的所有调用者
grep -rn "processCommand" src/ --include="*.c"
```

### 推荐参考资料

| 资料 | 说明 |
|------|------|
| Redis 官方文档 | https://redis.io/docs |
| 《Redis 设计与实现》黄健宏 | 基于 Redis 3.0，原理讲解清晰 |
| Redis 源码注释版 | https://github.com/huangz1990/redis-3.0-annotated |
| antirez 博客 | http://antirez.com |
| Redis 7.0 Release Notes | https://github.com/redis/redis/releases/tag/7.0.0 |

---

---

## 第二十三章：性能压测与调优实战

> ✅ **已完成** — 详见 [`src/md/benchmark/Benchmark-Complete.md`](benchmark/Benchmark-Complete.md)

- [x] 23.1 `redis-benchmark` 工具源码分析
- [x] 23.2 基准压测实战（SET/GET/HSET/LPUSH 等）
- [x] 23.3 单线程 vs 多线程 IO 性能对比
- [x] 23.4 Pipeline 模式性能对比
- [x] 23.5 不同数据结构编码的性能差异（listpack vs hashtable）
- [x] 23.6 持久化对性能的影响（AOF on/off/always/everysec 对比）
- [x] 23.7 慢日志 + 延迟监控实战
- [x] 23.8 内存碎片整理效果验证（activedefrag）
- [x] 23.9 调优总结与生产建议

**分析进度**：
- [x] 第一轮：宏观理解（benchmark工具架构、ae事件循环复用、Pipeline机制）
- [x] 第二轮：数据结构全景（config/struct _client/benchmarkThread/hdr_histogram 全部6项）
- [x] 第三轮：算法/流程分析（benchmark主循环/createClient/writeHandler/readHandler）
- [x] 第四轮：运行时验证（实际压测数据 + Pipeline性能对比）
- [x] 第五轮：查漏补缺（hdr_histogram精度 + 多线程模式 + 延迟百分位）

### 23.1 `redis-benchmark` 工具源码分析

**源码位置**：`src/redis-benchmark.c`

**核心机制**：
- 基于 `ae` 事件循环（与 Redis 服务端共用同一套事件框架）
- 多客户端并发模拟（`-c` 参数，默认 50 个并发连接）
- Pipeline 批量发送（`-P` 参数，默认 1，即不使用 Pipeline）
- 支持 CSV 输出（`--csv`）、随机 key（`-r`）、指定数据大小（`-d`）

**关键数据结构**：
```c
typedef struct benchmarkThread {
    int index;
    pthread_t thread;
    aeEventLoop *el;
} benchmarkThread;

typedef struct benchmarkConfig {
    char *hostip;
    int hostport;
    int numclients;       // 并发连接数（-c，默认50）
    int requests;         // 总请求数（-n，默认100000）
    int pipeline;         // Pipeline深度（-P，默认1）
    int datasize;         // 数据大小（-d，默认3字节）
    int randomkeys;       // 随机key数量（-r）
    int keepalive;        // 是否保持连接（默认1）
    int quiet;            // 安静模式
    int csv;              // CSV输出
    int loop;             // 循环测试（-l）
    int idlemode;         // 空闲模式（测试连接数）
    int dbnum;            // 数据库编号（-n，默认0）
    sds auth;             // 认证密码
    int precision;        // 延迟精度（小数位数）
    int num_threads;      // 线程数（--threads，默认0=单线程）
    struct config *tests; // 测试项列表
} benchmarkConfig;
```

**压测流程**：
```
初始化配置 → 创建客户端连接池 → 注册写事件（发送请求）
  → 注册读事件（接收响应）→ 统计延迟分布 → 输出 QPS/延迟报告
```

> **笔记区**：_（在此记录阅读心得）_

### 23.2 基准压测实战

**标准压测命令**：
```bash
# 基础压测（100万请求，50并发，3字节value）
./src/redis-benchmark -h 127.0.0.1 -p 6379 -n 1000000 -c 50

# 指定测试命令
./src/redis-benchmark -t set,get,hset,lpush,zadd -n 1000000 -c 100

# Pipeline 压测（批量发送16条命令）
./src/redis-benchmark -t set -n 1000000 -c 50 -P 16

# 随机key（避免缓存效应）
./src/redis-benchmark -t set,get -n 1000000 -r 1000000

# 大value压测（1KB）
./src/redis-benchmark -t set -n 100000 -d 1024

# CSV输出（便于分析）
./src/redis-benchmark -t set,get -n 1000000 --csv
```

**关键指标解读**：
| 指标 | 说明 | 参考值（单机） |
|------|------|--------------|
| `requests per second` | QPS（每秒请求数）| SET: ~100K-200K |
| `avg latency` | 平均延迟（ms）| < 1ms |
| `p99 latency` | 99分位延迟 | < 5ms |
| `p99.9 latency` | 99.9分位延迟 | < 20ms |

> **笔记区**：_（在此记录阅读心得）_

### 23.3 单线程 vs 多线程 IO 性能对比

**测试方案**：
```bash
# 单线程模式（io-threads=1）
./src/redis-server --io-threads 1 --save "" --loglevel warning
./src/redis-benchmark -t set,get -n 1000000 -c 100

# 多线程模式（io-threads=4）
./src/redis-server --io-threads 4 --io-threads-do-reads yes --save "" --loglevel warning
./src/redis-benchmark -t set,get -n 1000000 -c 100
```

**预期结论**：
- 小value（< 1KB）：多线程提升有限（网络IO不是瓶颈）
- 大value（> 1KB）：多线程提升明显（网络IO成为瓶颈）
- 高并发（> 1000连接）：多线程提升显著

> **笔记区**：_（在此记录阅读心得）_

### 23.4 Pipeline 模式性能对比

**测试方案**：
```bash
# 无Pipeline（P=1）
./src/redis-benchmark -t set -n 1000000 -c 50 -P 1

# Pipeline=8
./src/redis-benchmark -t set -n 1000000 -c 50 -P 8

# Pipeline=16
./src/redis-benchmark -t set -n 1000000 -c 50 -P 16

# Pipeline=32
./src/redis-benchmark -t set -n 1000000 -c 50 -P 32
```

**源码关联**：`src/redis-benchmark.c` 中 `config.pipeline` 控制每次发送的命令数

> **笔记区**：_（在此记录阅读心得）_

### 23.5 不同数据结构编码的性能差异

**测试方案**：
```bash
# Hash listpack 编码（字段数 ≤ 512）
./src/redis-benchmark -t hset -n 1000000 -c 50

# Hash hashtable 编码（字段数 > 512，需先调整阈值）
./src/redis-cli config set hash-max-listpack-entries 0
./src/redis-benchmark -t hset -n 1000000 -c 50
```

**关键配置**：
```bash
hash-max-listpack-entries 128   # 调小触发 hashtable 编码
zset-max-listpack-entries 128   # 调小触发 skiplist 编码
set-max-intset-entries 512      # 调小触发 hashtable 编码
```

> **笔记区**：_（在此记录阅读心得）_

### 23.6 持久化对性能的影响

**测试方案**：
```bash
# 无持久化
./src/redis-server --save "" --appendonly no
./src/redis-benchmark -t set -n 1000000 -c 50

# AOF everysec（默认）
./src/redis-server --appendonly yes --appendfsync everysec
./src/redis-benchmark -t set -n 1000000 -c 50

# AOF always（最安全，最慢）
./src/redis-server --appendonly yes --appendfsync always
./src/redis-benchmark -t set -n 1000000 -c 50
```

**预期结论**：
- `no persistence` > `AOF everysec` > `AOF always`
- `AOF always` 性能下降可达 50%+（每条命令都 fsync）

> **笔记区**：_（在此记录阅读心得）_

### 23.7 慢日志 + 延迟监控实战

**慢日志实战**：
```bash
# 配置慢日志阈值（10ms）
CONFIG SET slowlog-log-slower-than 10000
CONFIG SET slowlog-max-len 128

# 触发慢命令（DEBUG SLEEP 模拟）
DEBUG SLEEP 0.1

# 查看慢日志
SLOWLOG GET 10
SLOWLOG LEN
SLOWLOG RESET
```

**延迟监控实战**：
```bash
# 开启延迟监控
CONFIG SET latency-monitor-threshold 1
CONFIG SET latency-tracking yes

# 查看延迟
LATENCY LATEST
LATENCY HISTORY event
LATENCY RESET

# 延迟诊断
DEBUG SLEEP 0.5
LATENCY LATEST
```

**源码关联**：
- 慢日志：`src/slowlog.c`，`slowlogPushEntryIfNeeded()`
- 延迟监控：`src/latency.c`，`latencyAddSample()`

> **笔记区**：_（在此记录阅读心得）_

### 23.8 内存碎片整理效果验证

**测试方案**：
```bash
# 制造内存碎片（大量写入后删除）
./src/redis-benchmark -t set -n 1000000 -r 1000000 -d 100
./src/redis-cli FLUSHALL

# 查看碎片率
./src/redis-cli INFO memory | grep mem_fragmentation_ratio

# 开启碎片整理
./src/redis-cli CONFIG SET activedefrag yes
./src/redis-cli CONFIG SET active-defrag-ignore-bytes 100mb
./src/redis-cli CONFIG SET active-defrag-threshold-lower 10

# 等待整理完成，再次查看碎片率
./src/redis-cli INFO memory | grep mem_fragmentation_ratio
```

**源码关联**：`src/defrag.c`，`activeDefragCycle()`

> **笔记区**：_（在此记录阅读心得）_

### 23.9 调优总结与生产建议

| 调优方向 | 关键参数 | 建议值 |
|---------|---------|-------|
| 网络IO | `io-threads` | CPU核数-1，不超过8 |
| 内存编码 | `hash-max-listpack-entries` | 根据业务调整，listpack更省内存 |
| 持久化 | `appendfsync` | `everysec`（平衡安全与性能）|
| 慢日志 | `slowlog-log-slower-than` | 生产环境 10000（10ms）|
| 延迟监控 | `latency-monitor-threshold` | 生产环境 100（100ms）|
| 碎片整理 | `activedefrag` | 碎片率 > 1.5 时开启 |
| Pipeline | 客户端批量 | 批量操作尽量使用 Pipeline |

---

## 第二十四章：Redis 8.0 新变化对比

> 📄 完整分析文档：`src/md/redis8/Redis8-Changes-Complete.md` ✅
>
> **分析基准**：`remotes/github/7.0`（Redis 7.0.15）vs `unstable`（Redis 8.0 开发主干，本地 git 分支）  
> **分析方法**：`git diff remotes/github/7.0 unstable`，所有结论来自本地源码

- [x] 24.1 keyspace 分片化（`dict*` → `kvstore*`）
- [x] 24.2 kvobj — key 内嵌到 value 对象（`redisObject` 扩展）
- [x] 24.3 Hash Field Expiration（HFE）— `mstr` + `ebuckets` + `estore` 体系
- [x] 24.4 IO 线程架构重构（每个 IOThread 有独立 `aeEventLoop`）
- [x] 24.5 dict 回调体系扩展（新增 6 个回调 + 双套 hash/compare）
- [x] 24.6 内存预取优化（`memory_prefetch` 批量预取状态机）

### 24.1 Redis 7.0 源码中的 TODO/FIXME 分析

**分析方法**：
```bash
# 统计 TODO/FIXME 数量
grep -rn "TODO\|FIXME\|HACK\|XXX" /data/workspace/redis-7.0/src/ --include="*.c" --include="*.h" | wc -l

# 按模块分类
grep -rn "TODO" /data/workspace/redis-7.0/src/cluster.c | head -20
grep -rn "TODO" /data/workspace/redis-7.0/src/replication.c | head -20
grep -rn "TODO" /data/workspace/redis-7.0/src/dict.c | head -20
```

**重点关注模块**：
- `cluster.c`：集群相关 TODO（故障转移、slot 迁移优化）
- `replication.c`：复制相关 TODO（部分同步、backlog 管理）
- `dict.c`：哈希表相关 TODO（rehash 优化）
- `evict.c`：淘汰策略相关 TODO（LFU 精度）

> **笔记区**：_（在此记录阅读心得）_

### 24.2 Redis 7.0 已知设计局限性

**哈希表（dict.c）**：
- 渐进式 rehash 期间需要同时维护两张哈希表，内存峰值可达 2x
- `pauserehash` 机制在迭代器遍历时暂停 rehash，可能导致 rehash 长时间未完成
- 哈希函数 SipHash 安全但性能不如 xxHash

**事件循环（ae.c）**：
- 时间事件链表无序，O(N) 遍历（虽然 Redis 只有 1 个时间事件，但扩展性差）
- `aeEventLoop.events[]` 按 fd 直接索引，`setsize` 固定分配，内存浪费

**持久化（aof.c/rdb.c）**：
- `fork()` COW 机制在大内存实例下延迟高（内存页表复制）
- AOF 重写期间父进程写入新 INCR 文件，但 INCR 文件可能积累过多

**集群（cluster.c）**：
- Gossip 协议消息量随节点数平方增长，大集群（> 1000节点）性能下降
- `clusterState.slots[16384]` 指针数组固定 16384 个槽，无法动态扩展

> **笔记区**：_（在此记录阅读心得）_

### 24.3 数据结构层面的潜在改进方向

| 模块 | 7.0 现状 | 潜在改进 |
|------|---------|---------|
| dict | 两张哈希表渐进 rehash | 单表原地 rehash（减少内存峰值）|
| listpack | 固定 backlen 字段（1-5字节）| 更紧凑的变长编码 |
| quicklist | 每节点 listpack 大小固定 | 自适应节点大小 |
| skiplist | 固定 32 层 | 动态层数上限 |
| intset | 升级时全量复制 | 增量升级 |

> **笔记区**：_（在此记录阅读心得）_

### 24.4 持久化层面的潜在改进方向

| 问题 | 7.0 现状 | 潜在改进 |
|------|---------|---------|
| fork() 延迟 | 大内存实例 fork 可达秒级 | 无 fork 持久化（增量快照）|
| AOF 文件大小 | INCR 文件可能积累 | 更激进的自动重写策略 |
| RDB 加载速度 | 单线程加载 | 多线程并行加载 |
| COW 内存峰值 | 写操作多时 COW 膨胀 | 减少 fork 期间写操作 |

> **笔记区**：_（在此记录阅读心得）_

### 24.5 集群层面的潜在改进方向

| 问题 | 7.0 现状 | 潜在改进 |
|------|---------|---------|
| Gossip 消息量 | O(N²) 增长 | 结构化 Gossip（减少冗余）|
| 故障转移延迟 | 500ms + random | 更快的故障检测 |
| slot 迁移 | 逐 key 迁移，阻塞 | 批量迁移、异步迁移 |
| 集群规模 | 推荐 < 1000 节点 | 更大规模支持 |

> **笔记区**：_（在此记录阅读心得）_

### 24.6 内存管理层面的潜在改进方向

| 问题 | 7.0 现状 | 潜在改进 |
|------|---------|---------|
| LRU 精度 | 1秒精度，采样近似 | 更高精度时钟 |
| LFU 衰减 | 分钟级衰减 | 更细粒度衰减 |
| 碎片整理 | 后台异步，影响性能 | 更智能的整理策略 |
| 内存统计 | `zmalloc_used_memory()` 有误差 | 更精确的内存追踪 |

> **笔记区**：_（在此记录阅读心得）_

### 24.7 【扩展】若提供 Redis 8.0 源码：完整 diff 对比

> ⚠️ **此节需要 Redis 8.0 源码**，请将源码放置于 `/data/workspace/redis-8.0/`，然后执行以下分析：

**对比方法**：
```bash
# 文件级别 diff
diff -rq /data/workspace/redis-7.0/src/ /data/workspace/redis-8.0/src/ \
  --include="*.c" --include="*.h" | grep "^Only in\|^Files differ"

# 关键文件 diff
diff /data/workspace/redis-7.0/src/dict.c /data/workspace/redis-8.0/src/dict.c
diff /data/workspace/redis-7.0/src/server.h /data/workspace/redis-8.0/src/server.h
diff /data/workspace/redis-7.0/src/ae.c /data/workspace/redis-8.0/src/ae.c

# 新增文件（8.0 新模块）
diff -rq /data/workspace/redis-7.0/src/ /data/workspace/redis-8.0/src/ | grep "^Only in redis-8.0"
```

**重点对比维度**：
- [ ] `server.h`：新增/修改的数据结构
- [ ] `dict.c`：哈希表实现变化
- [ ] `ae.c`：事件循环变化
- [ ] `networking.c`：网络层变化
- [ ] `cluster.c`：集群实现变化
- [ ] `rdb.c` / `aof.c`：持久化变化
- [ ] `evict.c`：淘汰策略变化
- [ ] 新增源文件（新功能模块）

> **笔记区**：_（在此记录阅读心得）_

---

---

## 第二十五章：Lazy Free 异步删除机制

> 📄 完整分析文档：`src/md/lazyfree/LazyFree-Complete.md` ✅
>
> 📌 **来源**：《Redis源码剖析与实战》第17讲 —— Lazy Free会影响缓存替换吗？

- [x] 25.1 为什么需要 Lazy Free（大 key 删除阻塞问题）
- [x] 25.2 `lazyfree.c` 核心数据结构分析
- [x] 25.3 `dbAsyncDelete()` vs `dbSyncDelete()` 对比
- [x] 25.4 后台线程（BIO）如何执行异步释放
- [x] 25.5 `lazyfree-lazy-eviction` / `lazyfree-lazy-expire` 等配置项
- [x] 25.6 Lazy Free 与淘汰策略的交互（是否影响缓存替换）
- [x] 25.7 GDB 验证：大 key 删除路径追踪

### 25.1 为什么需要 Lazy Free

**问题**：`DEL` 一个包含 100 万个元素的 Hash，主线程需要逐个释放内存，可能阻塞数百毫秒。

**解决方案**：`UNLINK` 命令（Redis 4.0+）将对象放入后台线程队列，主线程只做"断开引用"，实际内存释放由 BIO 线程完成。

**源码位置**：`src/lazyfree.c`

**关键配置**：
```bash
lazyfree-lazy-eviction   no   # 淘汰时是否异步释放
lazyfree-lazy-expire     no   # 过期时是否异步释放
lazyfree-lazy-server-del no   # DEL 命令是否走异步路径
lazyfree-lazy-user-del   no   # 用户 DEL 是否走异步路径
lazyfree-lazy-user-flush no   # FLUSHDB/FLUSHALL 是否异步
```

> **笔记区**：_（在此记录阅读心得）_

---

## 第二十六章：客户端/复制缓冲区溢出

> 📄 完整分析文档：`src/md/obuf/OutputBuffer-Complete.md` ✅
>
> 📌 **来源**：`networking.c`、`replication.c`、`server.h`、`config.c`

- [x] 26.1 三种缓冲区：输入缓冲区 / 输出缓冲区 / 复制缓冲区
- [x] 26.2 `client.reply` 链表（输出缓冲区）溢出机制（`_addReplyProtoToList`）
- [x] 26.3 `client-output-buffer-limit` 配置解析（`checkClientOutputBufferLimits` 双阈值状态机）
- [x] 26.4 复制缓冲区共享架构（Redis 7.0 `replBufBlock` + `refcount`）
- [x] 26.5 异步关闭机制（`freeClientAsync` + `CLIENT_CLOSE_ASAP` + `freeClientsInAsyncFreeQueue`）
- [x] 26.6 生产环境监控（`INFO everything` + `CLIENT LIST omem` + `INFO clients`）
- [x] 26.7 GDB 验证：C 程序验证 sizeof + redis-cli 验证默认配置

### 26.1 三种缓冲区概览

| 缓冲区 | 位置 | 溢出后果 | 关键配置 |
|--------|------|---------|---------|
| 输入缓冲区 | `client.querybuf` | 客户端被强制断开 | `client-query-buffer-limit`（默认1GB）|
| 输出缓冲区 | `client.buf` + `client.reply` | 客户端被强制断开 | `client-output-buffer-limit` |
| 复制积压缓冲区 | `server.repl_backlog` | 全量重同步 | `repl-backlog-size`（默认1MB）|

**源码位置**：`src/networking.c`（输入/输出缓冲区）、`src/replication.c`（复制缓冲区）

> **笔记区**：_（在此记录阅读心得）_

---

## 第二十七章：热点 Key 与数据倒斜处理

> ✅ **已完成** — 详见 [`src/md/hotkey/HotKey-Complete.md`](hotkey/HotKey-Complete.md)

- [x] 27.1 热点 Key 的成因与危害
- [x] 27.2 Redis 如何检测热点 Key（`--hotkeys` 参数、`OBJECT FREQ`）
- [x] 27.3 LFU 计数器在热点检测中的作用（源码级）
- [x] 27.4 数据倒斜的两种类型：数据量倒斜 vs 访问量倒斜
- [x] 27.5 Cluster 模式下的 slot 迁移与数据均衡
- [x] 27.6 客户端侧解决方案：本地缓存 + 读写分离
- [x] 27.7 GDB 验证：LFU 计数器在高频访问下的变化

### 27.1 热点 Key 检测方法

```bash
# 方法一：redis-cli --hotkeys（需要 maxmemory-policy 为 LFU 类型）
./src/redis-cli --hotkeys

# 方法二：OBJECT FREQ（查看单个 key 的 LFU 频率）
./src/redis-cli OBJECT FREQ mykey

# 方法三：monitor 命令（生产慎用，性能影响大）
./src/redis-cli MONITOR | grep "GET mykey"
```

**源码关联**：`src/evict.c` 中 `LFUGetTimeInMinutes()` 和 `LFULogIncr()` 函数

> **笔记区**：_（在此记录阅读心得）_

---

## 第二十八章：CPU NUMA 绑核优化

> ✅ **已完成** — 详见 [`src/md/numa/NUMA-Complete.md`](numa/NUMA-Complete.md)

- [x] 28.1 NUMA 架构基础：本地内存 vs 远端内存访问延迟
- [x] 28.2 Redis 进程绑核的正确姿势（`taskset` / `numactl`）
- [x] 28.3 IO 线程与主线程的 NUMA 亲和性配置
- [x] 28.4 `server_cpulist` / `bgsave_cpulist` 等配置项（源码级）
- [x] 28.5 绑核的副作用：CPU 利用率不均衡
- [x] 28.6 实测：绑核前后延迟对比

### 28.1 NUMA 架构对 Redis 的影响

**问题**：多 CPU 服务器上，Redis 主线程运行在 CPU0，但内存分配在 CPU1 的 NUMA 节点，跨节点内存访问延迟是本地访问的 2-3 倍。

**Redis 7.0 相关配置**（`src/server.c`）：
```bash
server_cpulist          # 主线程绑定的 CPU 列表
bgsave_cpulist          # RDB/AOF 子进程绑定的 CPU 列表
aof_rewrite_cpulist     # AOF 重写子进程绑定的 CPU 列表
bgsave_cpulist          # BGSAVE 子进程绑定的 CPU 列表
```

> **笔记区**：_（在此记录阅读心得）_

---

## 第二十九章：Module 模块系统

> ✅ **已完成** — 详见 [`src/md/module/Module-Complete.md`](module/Module-Complete.md)

- [x] 29.1 Module 系统的设计目标：动态扩展 Redis 功能
- [x] 29.2 `module.c` 核心数据结构（`RedisModule` / `RedisModuleCtx`）
- [x] 29.3 模块加载流程：`MODULE LOAD` 命令源码分析
- [x] 29.4 模块 API：如何注册新命令（`RedisModule_CreateCommand`）
- [x] 29.5 模块数据类型：如何定义自定义数据类型
- [x] 29.6 典型模块案例：RedisJSON / RedisSearch 架构分析
- [x] 29.7 GDB 验证：模块加载过程追踪

**分析进度**：
- [x] 第一轮：宏观理解（dlopen机制、调用链、阶段划分、数据结构清单）
- [x] 第二轮：数据结构全景（RedisModule/RedisModuleCtx/RedisModuleKey/RedisModuleCommand/RedisModuleType/moduleValue/RedisModuleBlockedClient/ModuleConfig 全部6项）
- [x] 第三轮：算法/流程分析（moduleInitModulesSystem/moduleLoad/RM_Init/RM_CreateCommand/RM_CreateDataType/moduleUnload）
- [x] 第四轮：运行时验证（GDB实测sizeof + offsetof验证）
- [x] 第五轮：查漏补缺（getapifuncptr设计/RTLD_LOCAL/线程安全GIL/RDB序列化/RM_Call实现）

### 已验证结论：

- `sizeof(RedisModule) = 112`（GDB实测）✅
- `sizeof(moduleValue) = 16`（2个指针）✅
- `sizeof(moduleType) = 160`（含18个函数指针回调）✅
- `sizeof(RedisModuleCtx) = 120`（GDB实测）✅
- `offsetof(RedisModuleCtx, getapifuncptr) = 0`（必须第一字段，ABI稳定性保证）✅
- 模块加载：`dlopen(RTLD_NOW|RTLD_LOCAL)` + `dlsym("RedisModule_OnLoad")` ✅
- 命令注册：`RedisModuleCommandDispatcher` 统一入口 + `CMD_MODULE` 标志 ✅
- 自定义类型ID：54位名称编码 + 10位编码版本，防冲突 ✅
- 线程安全：`moduleGIL` 在 `beforeSleep/afterSleep` 之间解锁 ✅

### 29.1 Module 系统概览

**源码位置**：`src/module.c`（~8000行，Redis 最大的单文件之一）

**核心机制**：
- 模块以动态库（`.so`）形式加载
- 通过 `RedisModule_Init()` 注册到 Redis
- 可以注册新命令、新数据类型、定时器、事件回调

```bash
# 加载模块
MODULE LOAD /path/to/module.so [args...]

# 查看已加载模块
MODULE LIST

# 卸载模块
MODULE UNLOAD module_name
```

> **笔记区**：_（在此记录阅读心得）_

---

> 📅 **最后更新**：2026-03-05
>
> 💡 **使用建议**：每完成一个小节，将 `- [ ]` 改为 `- [x]`，并在笔记区记录关键理解和疑问。
