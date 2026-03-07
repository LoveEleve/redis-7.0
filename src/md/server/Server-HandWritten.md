# Redis Server 主循环手写笔记

> 这不是教程，是我自己啃 Redis Server 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——Redis 启动后到底在干什么？

### 我最开始的问题

我用了很久 Redis，一直觉得它就是个"内存 KV 数据库"，启动、连接、SET/GET，很简单。

直到有一天，我想搞清楚一件事：

> **Redis 启动后，在没有任何客户端连接的情况下，它在干什么？**

我以为答案是"什么都不干，等着"。

结果我去看了 `main()` 函数，发现完全不是这么回事。

### Redis 启动的三个阶段

我把 `main()` 函数（`server.c:6856`）从头到尾看了一遍，发现它做的事情可以分成三个阶段：

**阶段一：配置阶段**

```
initServerConfig()   → 加载所有默认配置（hz=10、maxmemory=0、save 900 1 等）
loadServerConfig()   → 解析 redis.conf，覆盖默认值
```

**阶段二：初始化阶段**

```
initServer()         → 创建 redisDb 数组、事件循环、TCP 监听
createSharedObjects() → 预分配 0~9999 共享整数、常用响应字符串（+OK\r\n 等）
loadDataFromDisk()   → 加载 RDB 或 AOF（如果有的话）
```

**阶段三：运行阶段（无限循环）**

```
aeMain()             → 事件循环主入口，永不退出
  ↓
  beforeSleep()      → 每次 epoll_wait 之前：发送响应、AOF flush
  epoll_wait()       → 等待 IO 事件（有超时，最长 1ms）
  处理文件事件        → readQueryFromClient / writeToClient
  处理时间事件        → serverCron（每 100ms 执行一次）
```

> **我踩的第一个坑**：我以为 Redis 是"有请求才干活"，结果发现即使没有客户端，`serverCron` 每 100ms 也在跑——过期键扫描、RDB 检查、统计更新……Redis 一直在忙。

### 为什么是事件循环？

我当时想：Redis 为什么不用多线程？一个线程处理一个客户端，不是更简单吗？

我想了一下，多线程的问题在于：

```
多线程方案：
  每个客户端一个线程
  → 1000 个客户端 = 1000 个线程
  → 线程切换开销：每次切换 ~1-10 微秒
  → 锁竞争：多个线程同时写同一个 key，需要加锁
  → 内存：每个线程栈 ~8MB，1000 个线程 = 8GB

事件循环方案：
  单线程，用 epoll 监听所有 fd
  → 1000 个客户端 = 1 个线程 + 1000 个 fd
  → 零线程切换开销
  → 零锁竞争（单线程，天然串行）
  → 内存：几 MB
```

Redis 的命令处理是 CPU 密集型还是 IO 密集型？

**IO 密集型**。大多数命令（GET/SET/HGET 等）的执行时间是微秒级，但网络 IO（等待客户端发数据）可能是毫秒级。

事件循环的核心思路：**不等 IO，有 IO 事件才处理，没有就去干别的**。

---

## 第一天：搞懂四大结构——Redis 的数据是怎么组织的？

### 我以为 Redis 的数据结构很简单

我最开始以为 Redis 的内部结构大概是这样的：

```c
// 我以为的设计
struct Redis {
    map<string, string> data;  // 存所有 key-value
};
```

结果我去看源码，发现 Redis 用了四个层层嵌套的结构体来管理数据：

```
redisServer（全局控制中心）
  └── redisDb × 16（16 个数据库）
        └── dict（键空间）
              └── robj（Redis 对象，统一封装所有数据）
                    └── SDS / dict / quicklist / listpack / skiplist...（底层数据结构）
```

### `robj`——万物皆对象（`server.h:854`）

我第一次看到 `robj` 的定义时，觉得它很小：

```c
// server.h:854
// 解决什么问题：统一封装所有 Redis 数据类型，支持 LRU/LFU 淘汰和引用计数共享
typedef struct redisObject {
    unsigned type:4;      // ★ 对象类型（4位）：STRING/LIST/SET/ZSET/HASH
    unsigned encoding:4;  // ★ 编码方式（4位）：决定 ptr 指向什么
    unsigned lru:LRU_BITS;// ★ LRU时钟（24位）或 LFU频率+时间
    int refcount;         // 引用计数（共享对象机制）
    void *ptr;            // ★ 指向实际数据（或直接存整数值）
} robj;
// sizeof(robj) = 16 bytes（位域压缩：type:4+encoding:4+lru:24 = 32位 = 4字节）
```

**只有 16 字节！**

我没想到的是 `type`、`encoding`、`lru` 三个字段用**位域**压缩到了一个 32 位整数里：

```
32 位 = type(4位) + encoding(4位) + lru(24位)
→ 三个字段共用 4 字节
→ 加上 refcount(4字节) + ptr(8字节) = 16 字节
→ 每个 Redis 对象只需要 16 字节的头部开销
```

**我踩的坑**：`lru` 字段在 LRU 模式和 LFU 模式下含义完全不同：

```
LRU 模式（maxmemory-policy 含 lru）：
  lru = 24位时钟戳（秒级精度，194天后溢出）

LFU 模式（maxmemory-policy 含 lfu）：
  lru 高16位 = 最后衰减时间（分钟精度）
  lru 低8位  = 访问频率（对数增长，0~255）
```

同一个字段，两种含义，根据配置动态切换。这是 Redis 节省内存的典型手法。

### `redisDb`——数据库结构（`server.h:922`）

我以为 Redis 的数据库就是一个大 dict。

结果我发现 `redisDb` 里有**五个** dict：

```c
// server.h:922
// 解决什么问题：单个数据库的完整状态，包括键空间、过期字典、阻塞/WATCH 等
typedef struct redisDb {
    dict *dict;           // ★ 键空间（所有 key-value）
    dict *expires;        // ★ 过期字典（key → 过期时间戳 ms）
    dict *blocking_keys;  // 阻塞等待的 key（BLPOP/BRPOP/XREAD 等）
    dict *ready_keys;     // 收到数据的阻塞 key（signalKeyAsReady 触发）
    dict *watched_keys;   // WATCH 监视的 key（MULTI/EXEC CAS）
    int id;               // DB 编号（0~15）
    long long avg_ttl;    // 平均 TTL（INFO keyspace 显示）
    unsigned long expires_cursor; // 主动过期扫描游标（serverCron 中使用）
    list *defrag_later;   // 碎片整理待处理 key 列表
    clusterSlotToKeyMapping *slots_to_keys; // 集群 slot→key 映射（仅 DB 0）
} redisDb;
// sizeof(redisDb) = 80 bytes
```

**我没想到的设计**：`expires` 是独立字典，而不是 `dict` 的 value 的一部分。

为什么？

```
如果把过期时间存在 value 里：
  → 每个 key 的 value 都要多存一个 long long（8字节）
  → 大多数 key 没有过期时间，浪费内存

独立 expires 字典：
  → 只有设置了过期时间的 key 才在 expires 里有记录
  → 过期扫描只遍历 expires，不需要扫描整个键空间
  → 内存更省，扫描更快
```

### `redisServer`——全局控制中心（`server.h:1455`）

`redisServer` 是 Redis 最大的结构体：**4368 字节，492 行**。

我第一次看到它的时候，直接被吓到了。

但仔细看，它其实是把所有子系统的状态都集中在一个地方：

```c
// server.h:1455（关键字段，按功能分组）
struct redisServer {
    /* 基础 */
    pid_t pid;                    // 主进程 PID
    int hz;                       // serverCron 每秒执行次数（默认10）
    aeEventLoop *el;              // ★ 事件循环

    /* 数据库 */
    redisDb *db;                  // ★ redisDb 数组（默认 16 个）
    int dbnum;                    // DB 数量（默认 16）
    dict *commands;               // ★ 命令表（命令名 → redisCommand）

    /* 网络 */
    int port;                     // TCP 监听端口
    list *clients;                // ★ 所有活跃客户端链表
    client *current_client;       // 当前正在执行命令的客户端

    /* 持久化 */
    long long dirty;              // ★ 上次 RDB 保存后的修改次数
    sds aof_buf;                  // AOF 写入缓冲区

    /* 复制 */
    char replid[41];              // 当前复制 ID
    long long master_repl_offset; // 当前复制偏移量

    /* 内存管理 */
    unsigned long long maxmemory; // 最大内存限制
    int maxmemory_policy;         // 淘汰策略（8种）
    redisAtomic unsigned int lruclock; // ★ 全局 LRU 时钟（serverCron 每秒更新）

    /* 统计 */
    long long stat_numcommands;   // 已处理命令总数
    long long stat_keyspace_hits; // 键命中次数
    // ...（还有很多）
};
// sizeof(redisServer) = 4368 bytes
```

**我踩的坑**：`server.dirty` 这个字段，我一开始以为是"脏数据的 key 数量"。

结果发现它是**写操作次数**：每次写命令执行后 `server.dirty++`，`MSET k1 v1 k2 v2` 会让 `dirty+2`（两个 key）。

`serverCron` 用 `server.dirty` 判断是否需要触发 RDB 保存（`save 900 1` = 900秒内有1次修改）。

---

## 第二天：搞懂命令处理——一条 SET 命令经历了什么？

### 我以为命令处理很简单

我以为 Redis 处理一条命令的流程大概是：

```
收到数据 → 解析命令 → 执行 → 返回结果
```

结果我去看源码，发现是**六个阶段**：

```
阶段1：acceptTcpHandler()  → TCP 连接建立，创建 client 对象
阶段2：readQueryFromClient() → 读取字节到 querybuf
阶段3：processMultibulkBuffer() → 解析 RESP 协议到 argv
阶段4：processCommand()    → 22 项安全检查
阶段5：call()              → 执行命令函数 + 传播
阶段6：addReply() + writeToClient() → 写回响应
```

### 阶段1：连接建立——`acceptTcpHandler`

新客户端连接时，epoll 通知监听 fd 可读，`acceptTcpHandler` 被调用：

```c
// networking.c:1359
// 解决什么问题：accept 新连接，创建 client 对象，注册读事件回调
void acceptTcpHandler(aeEventLoop *el, int fd, void *privdata, int mask) {
    int max = MAX_ACCEPTS_PER_CALL;  // ★ 一次最多 accept 1000 个连接
    while(max--) {
        cfd = anetTcpAccept(server.neterr, fd, cip, sizeof(cip), &cport);
        if (cfd == ANET_ERR) {
            if (errno != EWOULDBLOCK) serverLog(...);
            return;  // ★ EWOULDBLOCK = 没有更多连接了，正常退出
        }
        acceptCommonHandler(connCreateAcceptedSocket(cfd), 0, cip);
        // ★ 内部调用 createClient(conn)，注册 readQueryFromClient 为读事件回调
    }
}
```

**我没想到的**：为什么一次最多 accept 1000 个？

防止大量连接涌入时，accept 循环占用过多 CPU，导致其他事件（读写/定时器）饥饿。

`createClient` 初始化的关键字段：

```c
// networking.c:120（关键初始化）
client *createClient(connection *conn) {
    client *c = zmalloc(sizeof(client));  // ★ 分配 744 bytes
    c->querybuf = sdsempty();   // ★ 空输入缓冲区
    c->qb_pos = 0;
    c->argc = 0;
    c->argv = NULL;
    c->reqtype = 0;             // ★ 0 = 未知，第一个字节决定类型
    c->multibulklen = 0;
    c->bulklen = -1;            // ★ -1 = 未知 bulk 长度
    c->bufpos = 0;
    c->buf = zmalloc_usable(PROTO_REPLY_CHUNK_BYTES, &c->buf_usable_size);
    // ★ PROTO_REPLY_CHUNK_BYTES = 16KB，输出缓冲区
    connSetReadHandler(conn, readQueryFromClient);  // ★ 注册读事件
    return c;
}
```

### 阶段2：读取数据——`readQueryFromClient`

客户端发数据时，epoll 通知 fd 可读，`readQueryFromClient` 被调用：

```c
// networking.c:2619
// 解决什么问题：把 TCP 缓冲区的数据读入 querybuf，触发协议解析
void readQueryFromClient(connection *conn) {
    client *c = connGetPrivateData(conn);
    size_t readlen = PROTO_IOBUF_LEN;  // ★ 默认读 16KB

    // ★ 大参数优化：正在读 >= 32KB 的 bulk 参数时，精确计算剩余字节
    if (c->reqtype == PROTO_REQ_MULTIBULK && c->bulklen >= PROTO_MBULK_BIG_ARG) {
        ssize_t remaining = (size_t)(c->bulklen+2) - (sdslen(c->querybuf)-c->qb_pos);
        if (remaining > 0) readlen = remaining;  // ★ 精确读取，避免多次 read()
    }

    c->querybuf = sdsMakeRoomFor(c->querybuf, readlen);
    nread = connRead(c->conn, c->querybuf+qblen, readlen);  // ★ 实际 read() 系统调用
    sdsIncrLen(c->querybuf, nread);  // ★ 更新 querybuf 长度

    processInputBuffer(c);  // ★ 触发协议解析
}
```

### 阶段3：协议解析——RESP 状态机

**我踩的坑**：我以为 RESP 协议解析很简单，一次读完就行。

结果我发现 TCP 是流式的，一次 `read()` 可能只读到半个命令（TCP 分包），也可能读到多个命令（pipeline）。

Redis 用三个字段构成状态机来处理这个问题：

```
reqtype      → 协议类型（RESP 多行 or 内联格式）
multibulklen → 还剩多少个参数未读（*N 中的 N）
bulklen      → 当前参数的字节长度（$N 中的 N），-1 表示未知
```

以 `SET key value` 为例，RESP 格式是：

```
*3\r\n      ← multibulklen = 3
$3\r\n      ← bulklen = 3
SET\r\n     ← argv[0] = "SET"
$3\r\n      ← bulklen = 3
key\r\n     ← argv[1] = "key"
$5\r\n      ← bulklen = 5
value\r\n   ← argv[2] = "value"
```

`processMultibulkBuffer` 的核心逻辑（`networking.c:2264`）：

```c
// networking.c:2264
// 解决什么问题：解析 RESP 多行协议，支持 TCP 分包（不完整时返回 C_ERR 等下次读）
int processMultibulkBuffer(client *c) {
    // ★ 阶段1：解析 *N（只在 multibulklen==0 时执行一次）
    if (c->multibulklen == 0) {
        newline = strchr(c->querybuf+c->qb_pos, '\r');
        if (newline == NULL) return C_ERR;  // ★ \r\n 还没到，等下次读

        string2ll(c->querybuf+1+c->qb_pos, ..., &ll);
        c->qb_pos = (newline-c->querybuf)+2;  // ★ 跳过 *N\r\n
        c->multibulklen = ll;
        c->argv = zmalloc(sizeof(robj*) * min(ll, 1024));  // ★ 预分配 argv 数组
    }

    // ★ 阶段2：循环解析每个 $N\r\ndata\r\n
    while(c->multibulklen) {
        if (c->bulklen == -1) {
            newline = strchr(c->querybuf+c->qb_pos, '\r');
            if (newline == NULL) break;  // ★ 不完整，等下次

            string2ll(c->querybuf+c->qb_pos+1, ..., &ll);
            c->qb_pos = newline-c->querybuf+2;  // ★ 跳过 $N\r\n
            c->bulklen = ll;
        }

        // ★ 检查参数数据是否完整（需要 bulklen+2 字节，+2 是 \r\n）
        if (sdslen(c->querybuf)-c->qb_pos < (size_t)(c->bulklen+2)) break;

        // ★ 零拷贝优化：大参数且 querybuf 中只有这一个参数时，
        //   直接把 querybuf 的 sds 作为 robj 的 ptr，避免 memcpy
        if (c->qb_pos == 0 && c->bulklen >= PROTO_MBULK_BIG_ARG &&
            sdslen(c->querybuf) == (size_t)(c->bulklen+2)) {
            c->argv[c->argc++] = createObject(OBJ_STRING, c->querybuf);  // ★ 零拷贝
            // ...重新分配 querybuf
        } else {
            c->argv[c->argc++] = createStringObject(c->querybuf+c->qb_pos, c->bulklen);
            c->qb_pos += c->bulklen+2;  // ★ 跳过 data\r\n
        }
        c->bulklen = -1;   // ★ 重置，准备读下一个参数
        c->multibulklen--;
    }

    if (c->multibulklen == 0) return C_OK;  // ★ 所有参数解析完毕
    return C_ERR;  // ★ 还有参数未读完，等下次
}
```

**零拷贝优化的条件为什么这么严格**（`qb_pos==0 && sdslen==bulklen+2`）？

只有当 querybuf 中恰好只有这一个大参数时，才能把整个 querybuf 的 sds 直接给 robj，否则 querybuf 还有其他数据，不能转移所有权。

### 阶段4：命令检查——`processCommand` 的 22 项检查

**我踩的坑**：我以为 `processCommand` 就是"查找命令然后执行"。

结果我数了一下，它在执行命令之前做了 **22 项检查**：

| 检查项 | 失败时 |
|--------|--------|
| 命令查找 + 参数数量 | 返回 `-ERR unknown command` |
| 认证检查（AUTH）| 返回 `-NOAUTH` |
| ACL 权限验证 | 返回 `-NOPERM` |
| 集群重定向 | 返回 `-MOVED` 或 `-ASK` |
| maxmemory 检查 + 淘汰 | 返回 `-OOM` |
| 磁盘错误检查（写命令）| 返回 `-MISCONF` |
| 只读 slave 检查 | 返回 `-READONLY` |
| MULTI 事务入队 | 返回 `+QUEUED` |
| ... | ... |

**我没想到的**：`processCommand` 返回 `C_OK` **不等于**命令执行成功！

被 ACL 拒绝、被 OOM 拒绝等情况，`processCommand` 都返回 `C_OK`（因为已经给客户端发了错误响应）。只有客户端被释放时才返回 `C_ERR`。

命令查找的核心代码（`server.c:3709`）：

```c
// server.c:3709
// 解决什么问题：查找命令表，同时设置 cmd/lastcmd/realcmd 三个指针
c->cmd = c->lastcmd = c->realcmd = lookupCommand(c->argv, c->argc);
// ★ 三个指针初始相同
// ★ realcmd 在命令改写（如 GEOADD→ZADD）后保持原始命令，用于错误统计
```

**为什么需要 `realcmd`？**

`GEOADD` 内部会把命令改写为 `ZADD`，此时 `c->cmd` 变成了 `zadd`，但错误统计应该记录在 `geoadd` 上，所以需要 `realcmd` 保持原始命令。

### 阶段5：命令执行——`call()` 做了什么？

`call()` 不只是调用 `c->cmd->proc(c)`，它还做了很多事：

```c
// server.c:3347
// 解决什么问题：执行命令函数，同时处理慢日志、统计、AOF/Replica 传播
void call(client *c, int flags) {
    long long dirty = server.dirty;  // ★ 记录执行前的 dirty 值

    c->cmd->proc(c);  // ★★★ 核心：调用命令实现函数（如 setCommand、getCommand）

    // ★ 计算执行时长（单调时钟）
    ustime_t duration = getMonotonicUs() - monotonic_start;

    // ★ 慢日志（如果执行时间超过 slowlog-log-slower-than）
    if (flags & CMD_CALL_SLOWLOG)
        slowlogPushCurrentCommand(c, real_cmd, duration);

    // ★ 命令统计（INFO commandstats 的数据来源）
    if (flags & CMD_CALL_STATS) {
        real_cmd->microseconds += duration;
        real_cmd->calls++;
    }

    // ★ 传播到 AOF 和 Replica（只有写命令才传播）
    dirty = server.dirty - dirty;  // ★ 本次命令修改了多少个 key
    if (dirty > 0 && flags & CMD_CALL_PROPAGATE)
        alsoPropagate(c->db->id, c->argv, c->argc, PROPAGATE_AOF|PROPAGATE_REPL);

    server.stat_numcommands++;  // ★ 全局命令计数器
}
```

**`dirty` 计数的妙用**：

```
SET key value → server.dirty++（dirty=1）
GET key       → server.dirty 不变（dirty=0）
MSET k1 v1 k2 v2 → server.dirty+=2（dirty=2）

call() 通过 dirty 差值判断：
  dirty > 0 → 写命令，传播到 AOF 和 Replica
  dirty = 0 → 只读命令，不传播（避免无效传播）
```

### 阶段6：写回响应——双层缓冲区

**我踩的坑**：我以为 `addReply` 会立刻把数据发给客户端。

结果我发现 `addReply` 只是把数据写入缓冲区，真正发送是在 `beforeSleep` 里：

```
addReply()
  → _addReplyToBufferOrList()
    → 优先写 buf[]（16KB 固定缓冲区，零 malloc）
    → buf 满了才写 reply 链表（动态分配）

beforeSleep()（每次 epoll_wait 之前）
  → handleClientsWithPendingWritesUsingThreads()
    → writeToClient()
      → write(fd, buf, bufpos)  ← 真正的系统调用
```

**为什么不在 `addReply` 时立即 `write()`？**

批量发送减少系统调用次数。一个 pipeline 中的 100 条命令，所有响应都先写入缓冲区，最后一次 `write()` 全部发出，比 100 次 `write()` 效率高得多。

---

## 第三天：搞懂 serverCron——Redis 的"心跳"

### 我以为 serverCron 只是清理过期键

我第一次听说 `serverCron` 的时候，以为它就是个"定时清理过期键"的任务。

结果我去看源码（`server.c:1996`），发现它做的事情远不止这些：

```
serverCron 每 100ms 执行一次（hz=10），做的事情：

1. 更新全局时钟（server.unixtime / server.lruclock）
2. 更新内存统计（zmalloc_used_memory）
3. 检查是否需要触发 RDB 保存（save 900 1 等配置）
4. 主动过期键扫描（activeExpireCycle）
5. 内存淘汰检查（performEvictions）
6. 客户端超时检测（clientsCron）
7. 数据库大小调整（databasesCron → tryResizeHashTables）
8. AOF 重写检查（是否需要触发 BGREWRITEAOF）
9. 复制状态检查（replicationCron）
10. 集群状态检查（clusterCron）
11. 哨兵状态检查（sentinelTimer）
12. 统计信息更新（INFO 命令的数据来源）
```

**我没想到的**：`serverCron` 不是每次都做所有事情。

它用一个计数器 `server.cronloops` 来控制频率：

```c
// server.c:1996（serverCron 中的频率控制）
#define run_with_period(_ms_) if ((_ms_ <= 1000/server.hz) || \
    !(server.cronloops%((_ms_)/(1000/server.hz))))

run_with_period(100) {
    // 每 100ms 执行一次：内存统计更新
}

run_with_period(5000) {
    // 每 5s 执行一次：打印客户端连接数日志
}

// 每次都执行：过期键扫描、LRU 时钟更新
```

### 主动过期扫描——`activeExpireCycle`

**我踩的坑**：我以为 Redis 的过期键是"到期立刻删除"的。

结果我发现 Redis 用的是**惰性过期 + 主动扫描**双机制：

```
惰性过期：
  每次访问 key 时，检查是否过期（lookupKey → expireIfNeeded）
  → 优点：零额外开销
  → 缺点：没人访问的 key 永远不会被删除

主动扫描（activeExpireCycle）：
  serverCron 每次执行时，随机抽样 20 个 key 检查是否过期
  → 如果过期比例 > 25%，继续扫描（最多 25ms）
  → 如果过期比例 ≤ 25%，停止
  → 优点：能清理没人访问的过期 key
  → 缺点：有延迟，不能保证立刻删除
```

**为什么不直接遍历所有 key？**

```
如果有 100 万个 key，全部遍历一次：
  → 100 万次哈希查找 + 时间比较
  → 可能需要几十毫秒
  → 期间无法处理其他请求（单线程！）
  → 延迟飙升

随机抽样 20 个：
  → 几微秒就完成
  → 不影响正常请求处理
  → 统计上，如果过期比例高，会持续扫描直到降低
```

### `serverCron` 触发 RDB 保存的逻辑

```c
// server.c:2100（serverCron 中的 RDB 检查）
// 解决什么问题：根据 save 配置（如 save 900 1），判断是否需要触发 BGSAVE
for (j = 0; j < server.saveparamslen; j++) {
    struct saveparam *sp = server.saveparams+j;
    // ★ 检查：修改次数 >= 阈值 AND 距上次保存时间 >= 间隔
    if (server.dirty >= sp->changes &&
        server.unixtime-server.lastsave > sp->seconds &&
        (server.unixtime-server.lastbgsave_try > CONFIG_BGSAVE_RETRY_DELAY ||
         server.lastbgsave_status == C_OK))
    {
        serverLog(LL_NOTICE, "%d changes in %d seconds. Saving...",
                  sp->changes, (int)sp->seconds);
        rdbSaveBackground(SLAVE_REQ_NONE, server.rdb_filename, NULL);
        break;
    }
}
```

**`save 900 1` 的含义**：900 秒内有 1 次修改，就触发 BGSAVE。

---

## 第四天：搞懂 `client` 结构——命令处理的状态载体

### 我以为 `client` 就是个连接对象

我以为 `client` 就是封装了一个 TCP 连接，存一下 fd 就行了。

结果我发现 `client` 是整个命令处理流水线的**状态载体**，`sizeof(client) = 744 bytes`：

```c
// server.h:1089（关键字段，按功能分组）
typedef struct client {
    // ★ 身份标识
    uint64_t id;            // 客户端唯一 ID（单调递增）
    uint64_t flags;         // 客户端标志位（44个状态）
    connection *conn;       // 底层连接（封装 fd + TLS）
    redisDb *db;            // 当前 SELECT 的数据库

    // ★ 输入缓冲区（RESP 解析状态机）
    sds querybuf;           // 原始输入缓冲区，connRead() 写入此处
    size_t qb_pos;          // querybuf 中已解析到的位置（游标）
    int reqtype;            // 请求类型：INLINE(1) 或 MULTIBULK(2)
    int multibulklen;       // 还剩多少个 bulk 参数未读
    long bulklen;           // 当前 bulk 参数的字节长度，-1 表示未知

    // ★ 解析后的命令参数
    int argc;               // 参数个数
    robj **argv;            // 参数数组（argv[0] 是命令名）

    // ★ 命令指针
    struct redisCommand *cmd, *lastcmd, *realcmd;

    // ★ 输出缓冲区（双层设计）
    int bufpos;             // buf[] 中已写入的字节数
    char *buf;              // 静态输出缓冲区（16KB，小响应直接写这里）
    list *reply;            // 动态输出链表（大响应或 buf 满时）

    // ★ 事务状态
    multiState mstate;      // MULTI/EXEC 事务队列
} client;
```

### `client.flags` 的 44 个状态

`flags` 是一个 `uint64_t`，每个 bit 代表一种状态：

```c
// server.h:311（部分关键标志）
#define CLIENT_SLAVE          (1<<0)   // 这是一个从节点连接
#define CLIENT_MASTER         (1<<1)   // 这是主节点连接（从节点视角）
#define CLIENT_MULTI          (1<<3)   // 客户端在 MULTI 事务中
#define CLIENT_BLOCKED        (1<<4)   // 客户端在阻塞操作中（BLPOP等）
#define CLIENT_DIRTY_CAS      (1<<5)   // WATCH 的 key 被修改，EXEC 将失败
#define CLIENT_CLOSE_AFTER_REPLY (1<<6) // 发送完响应后关闭连接（QUIT 命令）
#define CLIENT_PUBSUB         (1<<18)  // 客户端在 Pub/Sub 模式
#define CLIENT_PENDING_WRITE  (1<<21)  // 有待发送的响应（加入 pending_write 链表）
```

**我踩的坑**：`CLIENT_DIRTY_CAS` 这个标志。

我以为 WATCH 是在 EXEC 时才检查 key 是否被修改。

结果我发现：每次有 key 被修改时，Redis 会立刻遍历所有 WATCH 了这个 key 的客户端，给它们设置 `CLIENT_DIRTY_CAS` 标志。

EXEC 时只需要检查这个标志，不需要再去比较 key 的值。

### 输出缓冲区双层设计

**为什么要双层？**

```
大多数响应很小（如 "+OK\r\n" = 5字节）：
  → 用 buf[]（16KB 固定缓冲区）
  → 零 malloc，cache 友好

少数响应很大（如 KEYS * 返回 10 万个 key）：
  → buf[] 装不下
  → 用 reply 链表（动态分配 clientReplyBlock）
  → 支持任意大小
```

切换逻辑（`networking.c:383`）：

```c
// networking.c:383
// 解决什么问题：响应数据写入缓冲区，优先用静态 buf，满了才用动态链表
void _addReplyToBufferOrList(client *c, const char *s, size_t len) {
    // ★ 优先写静态 buf（零 malloc）
    if (c->bufpos < (int)c->buf_usable_size) {
        size_t buf_avail = c->buf_usable_size - c->bufpos;
        if (len <= buf_avail) {
            memcpy(c->buf+c->bufpos, s, len);
            c->bufpos += len;
            return;
        }
    }
    // ★ buf 满了，追加到 reply 链表
    // ...（省略链表追加逻辑）
}
```

---

## 第五天：把所有东西串起来——一次完整的 SET 命令旅程

### 完整时间线

```
客户端执行 SET mykey "hello"：

1. TCP 连接建立（如果是新连接）：
   epoll 通知监听 fd 可读
   → acceptTcpHandler()
   → createClient()：分配 744 bytes，初始化 querybuf/argv/buf
   → 注册 readQueryFromClient 为读事件回调

2. 客户端发送数据：
   epoll 通知客户端 fd 可读
   → readQueryFromClient()
   → connRead()：读入 "*3\r\n$3\r\nSET\r\n$5\r\nmykey\r\n$5\r\nhello\r\n"
   → querybuf = "*3\r\n$3\r\nSET\r\n$5\r\nmykey\r\n$5\r\nhello\r\n"

3. 协议解析：
   → processInputBuffer()
   → processMultibulkBuffer()
   → 解析 *3：multibulklen = 3
   → 解析 $3 + SET：argv[0] = robj("SET")，multibulklen = 2
   → 解析 $5 + mykey：argv[1] = robj("mykey")，multibulklen = 1
   → 解析 $5 + hello：argv[2] = robj("hello")，multibulklen = 0
   → 返回 C_OK（解析完毕）

4. 命令检查：
   → processCommand()
   → lookupCommand(argv, argc) → 找到 setCommand
   → c->cmd = c->lastcmd = c->realcmd = &setCommand
   → 22 项检查（认证/ACL/内存/集群/...）全部通过
   → 不在 MULTI 事务中 → 直接调用 call()

5. 命令执行：
   → call(c, CMD_CALL_FULL)
   → dirty_before = server.dirty（假设 = 5）
   → setCommand(c)：
     → lookupKeyWrite(db, argv[1]) → 查找 "mykey"
     → dbAdd(db, argv[1], argv[2])：
       → sdsdup("mykey") → 复制 key
       → dictAddRaw(db->dict, "mykey", ...) → 插入键空间
       → dictSetVal(db->dict, de, robj("hello")) → 设置 value
       → server.dirty++（dirty = 6）
     → addReply(c, shared.ok) → 写入 "+OK\r\n" 到 buf[]
   → dirty_after = server.dirty（= 6）
   → dirty = 6 - 5 = 1（有修改）
   → alsoPropagate(db->id, argv, argc, PROPAGATE_AOF|PROPAGATE_REPL)
     → 追加到 AOF 缓冲区（aof_buf）
     → 发送给所有从节点
   → real_cmd->calls++（setCommand.calls++）
   → server.stat_numcommands++

6. 写回响应：
   → beforeSleep()（下一次 epoll_wait 之前）
   → writeToClient(c)
   → write(fd, "+OK\r\n", 5)  ← 真正的系统调用
   → 客户端收到 "+OK"
```

### 验证：用 redis-cli 观察整个流程

```bash
# 启动 Redis（开启 debug 日志）
$ ./src/redis-server --port 6379 --save "" --loglevel debug --daemonize yes

# === 验证 client 结构 ===
$ ./src/redis-cli CLIENT INFO
# → 可以看到 id/flags/db/cmd 等字段

# === 验证 dirty 计数 ===
$ ./src/redis-cli DEBUG SLEEP 0  # 触发一次 serverCron
$ ./src/redis-cli INFO stats | grep dirty
# → rdb_changes_since_last_save:0（初始为 0）

$ ./src/redis-cli SET k1 v1
$ ./src/redis-cli INFO stats | grep dirty
# → rdb_changes_since_last_save:1（SET 后 dirty=1）

$ ./src/redis-cli MSET k2 v2 k3 v3
$ ./src/redis-cli INFO stats | grep dirty
# → rdb_changes_since_last_save:3（MSET 2个key，dirty+2=3）

$ ./src/redis-cli GET k1
$ ./src/redis-cli INFO stats | grep dirty
# → rdb_changes_since_last_save:3（GET 不修改 dirty）

# === 验证 serverCron 频率 ===
$ ./src/redis-cli INFO server | grep hz
# → hz:10（每秒 10 次，即每 100ms 一次）

# === 验证命令统计（call() 中的 calls/microseconds）===
$ ./src/redis-cli INFO commandstats | grep set
# → cmdstat_set:calls=1,usec=XX,usec_per_call=XX

# === 验证 robj 编码 ===
$ ./src/redis-cli SET int_key 12345
$ ./src/redis-cli OBJECT ENCODING int_key
# → int（整数编码，ptr 直接存整数值）

$ ./src/redis-cli SET embstr_key "hello"
$ ./src/redis-cli OBJECT ENCODING embstr_key
# → embstr（短字符串，≤44字节，robj+SDS 连续内存）

# === 验证共享整数 ===
$ ./src/redis-cli SET shared_key 100
$ ./src/redis-cli OBJECT REFCOUNT shared_key
# → 2147483647（INT_MAX，共享对象，永不释放）

$ ./src/redis-cli SET non_shared_key 10000
$ ./src/redis-cli OBJECT REFCOUNT non_shared_key
# → 1（10000 超出共享范围，独立对象）

# === 验证 serverCron 触发 RDB ===
$ ./src/redis-cli CONFIG GET save
# → save 3600 1 300 100 60 10000（默认配置）

$ ./src/redis-cli CONFIG SET save "5 1"  # 5秒内有1次修改就保存
$ ./src/redis-cli SET trigger_rdb test
$ sleep 6
$ ./src/redis-cli LASTSAVE  # 查看上次 RDB 保存时间
# → 时间戳（比之前大，说明 serverCron 触发了 BGSAVE）
```

---

## 总结：三个最容易混淆的点

1. **`processCommand` 返回 `C_OK` ≠ 命令执行成功**
   - 被 ACL 拒绝、OOM 拒绝等都返回 `C_OK`（已给客户端发了错误响应）
   - 只有客户端被释放时才返回 `C_ERR`

2. **`addReply` 不会立刻发送数据**
   - `addReply` 只写缓冲区
   - 真正发送在 `beforeSleep` → `writeToClient` → `write()`
   - 这是批量发送优化，减少系统调用次数

3. **`server.dirty` 是写操作次数，不是 key 数量**
   - `MSET k1 v1 k2 v2` → `dirty+2`（两个 key）
   - `GET key` → `dirty` 不变
   - `serverCron` 用 `dirty` 判断是否触发 RDB 保存

### 想深入看源码？

- 命令处理全链路（六阶流水线完整分析）→ [`processCommand-Complete.md`](./processCommand-Complete.md)
- 核心数据结构（robj/redisDb/client/redisServer 完整分析）→ [`CoreDataStructures-Complete.md`](./CoreDataStructures-Complete.md)
- 事件循环（aeProcessEvents 完整分析）→ `ae/AE-HandWritten.md`
- 过期键机制 → `expire/Expire-HandWritten.md`
- 内存淘汰机制 → `evict/Evict-HandWritten.md`
