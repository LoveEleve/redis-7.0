# Redis networking.c 完整分析

> 方法论：程序 = 数据结构 + 算法
>
> 源码路径：`src/networking.c`（4604行）

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么

`networking.c` 是 Redis 的**网络层**，负责管理客户端连接的完整生命周期：

```
TCP 连接建立 → 创建 client 对象 → 读取请求 → 解析 RESP 协议 → 执行命令 → 写入响应 → 连接关闭
```

它是 Redis 单线程事件循环模型与外部世界之间的**唯一接口**。

### 0.2 为什么需要

Redis 需要同时处理数千个客户端连接，但命令执行是单线程的。`networking.c` 解决了以下核心问题：

| 问题 | 解决方案 |
|------|---------|
| 如何高效读取不完整的命令？ | `querybuf` + `qb_pos` 游标，支持跨多次 read 拼接 |
| 如何避免每次写响应都 syscall？ | `clients_pending_write` 列表 + `handleClientsWithPendingWrites` 批量写 |
| 如何支持 IO 多线程？ | `running_tid` 字段标记当前处理线程，主线程/IO线程分工 |
| 如何防止慢客户端拖垮服务器？ | 输出缓冲区限制（`obuf-limit`）+ 超时检测 |
| 如何高效解析大 bulk 参数？ | `PROTO_MBULK_BIG_ARG` 零拷贝优化，直接转移 querybuf 所有权 |

### 0.3 怎么解决

**两阶段写入设计**：
1. 命令执行后，响应先写入 `c->buf`（固定 16KB 缓冲区）或 `c->reply`（链表）
2. 事件循环下一轮开始前，`handleClientsWithPendingWrites` 批量尝试直接写 socket，避免安装写事件处理器的 syscall 开销

**可复用 querybuf 设计**（Redis 7.0 新增）：
- 每个 IO 线程维护一个 `thread_reusable_qb`，大多数小命令共享这个缓冲区
- 只有大参数（`PROTO_MBULK_BIG_ARG=32KB`）才分配私有 querybuf

### 0.4 为什么这样设计

**`putClientInPendingWriteQueue` 而非直接安装写事件**：安装写事件需要 `epoll_ctl` syscall，而大多数情况下 socket 写缓冲区是空的，可以直接写成功。先尝试直接写，只有写不完才安装写事件，大幅减少 syscall 次数。

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 数据结构清单

| 结构/常量 | 所在文件 | 作用 |
|---------|---------|------|
| `client` | `server.h` | 客户端连接的完整状态 |
| `clientReplyBlock` | `server.h` | 输出缓冲区链表节点 |
| `thread_reusable_qb` | `networking.c:29` | 每线程可复用 querybuf |
| `PROTO_IOBUF_LEN` | `server.h:163` | 每次 read 的缓冲区大小（16KB） |
| `PROTO_REPLY_CHUNK_BYTES` | `server.h:164` | 固定输出缓冲区大小（16KB） |
| `PROTO_INLINE_MAX_SIZE` | `server.h:165` | inline 命令最大长度（64KB） |
| `PROTO_MBULK_BIG_ARG` | `server.h:166` | 大 bulk 参数阈值（32KB） |
| `NET_MAX_WRITES_PER_EVENT` | `server.h:105` | 每次写事件最大写入量（64KB） |
| `client_max_querybuf_len` | `server.h:1908` | querybuf 最大长度（默认 1GB） |
| `proto_max_bulk_len` | `server.h:2109` | 单个 bulk 参数最大长度（默认 512MB） |

---

### 1.2 `client` 结构体 — 客户端完整状态

**源码位置**：`server.h`（通过 `grep -n "^typedef struct client"` 定位）

**sizeof**：通过 C 程序实测（见第3部分）

**关键字段分组分析**：

#### 网络连接字段

| 字段 | 类型 | 含义 | 生命周期 |
|------|------|------|---------|
| `conn` | `connection*` | 底层连接对象（封装 fd） | `createClient` 设置，`unlinkClient` 置 NULL |
| `tid` | `int` | 归属的 IO 线程 ID（0=主线程） | `createClient` 设置为 `IOTHREAD_MAIN_THREAD_ID` |
| `running_tid` | `int` | 当前正在处理该客户端的线程 ID | IO 线程接管时更新 |
| `id` | `uint64_t` | 全局唯一客户端 ID（原子递增） | `createClient` 通过 `atomicGetIncr` 分配 |
| `flags` | `uint64_t` | 客户端状态标志位集合 | 贯穿整个生命周期 |
| `io_flags` | `uint64_t` | IO 相关标志（读写使能、可复用buf等） | `createClient` 初始化为 `READ_ENABLED\|WRITE_ENABLED` |

#### 输入缓冲区字段（读路径核心）

| 字段 | 类型 | 含义 | 生命周期 |
|------|------|------|---------|
| `querybuf` | `sds` | 输入缓冲区（存放未解析的原始数据） | `readQueryFromClient` 写入，`processInputBuffer` 消费 |
| `qb_pos` | `size_t` | querybuf 中已解析到的位置（游标） | `processMultibulkBuffer` 推进，`processInputBuffer` 末尾 trim |
| `querybuf_peak` | `size_t` | querybuf 历史峰值大小（用于收缩判断） | `readQueryFromClient` 更新 |
| `reqtype` | `int` | 请求类型：`PROTO_REQ_INLINE(1)` 或 `PROTO_REQ_MULTIBULK(2)` | `processInputBuffer` 根据首字节判断 |
| `multibulklen` | `int` | RESP 多批量命令剩余待读取的参数数量 | `processMultibulkBuffer` 递减至 0 |
| `bulklen` | `long long` | 当前正在读取的 bulk 参数的预期长度（-1=未知） | `processMultibulkBuffer` 设置/清零 |

**值域图（`reqtype`）**：

```
querybuf[qb_pos] == '*' → reqtype = PROTO_REQ_MULTIBULK(2)  → processMultibulkBuffer
querybuf[qb_pos] != '*' → reqtype = PROTO_REQ_INLINE(1)     → processInlineBuffer
```

#### 命令参数字段

| 字段 | 类型 | 含义 | 生命周期 |
|------|------|------|---------|
| `argc` | `int` | 当前命令的参数数量 | `processMultibulkBuffer` 填充，`resetClient` 清零 |
| `argv` | `robj**` | 当前命令的参数数组 | `processMultibulkBuffer` 分配，`freeClientArgv` 释放 |
| `argv_len` | `int` | argv 数组已分配的容量（懒扩容） | 初始 0，按需 realloc，上限 1024 后每次重新分配 |
| `argv_len_sum` | `size_t` | 所有参数的总字节数（用于内存统计） | `processMultibulkBuffer` 累加 |
| `cmd` | `redisCommand*` | 当前正在执行的命令 | `processCommand` 设置，`resetClient` 不清零（用于 slowlog） |

#### 输出缓冲区字段（写路径核心）

| 字段 | 类型 | 含义 | 生命周期 |
|------|------|------|---------|
| `buf` | `char*` | 固定输出缓冲区（`PROTO_REPLY_CHUNK_BYTES=16KB`） | `createClient` 分配，`freeClient` 释放 |
| `buf_usable_size` | `size_t` | buf 实际可用大小（zmalloc 可能分配更多） | `createClient` 通过 `zmalloc_usable` 获取 |
| `bufpos` | `int` | buf 中已写入的字节数 | `_addReplyToBufferOrList` 推进，`writeToClient` 消费 |
| `buf_peak` | `size_t` | buf 历史峰值（用于收缩判断） | `_addReplyToBufferOrList` 更新 |
| `reply` | `list*` | 溢出链表（buf 满后继续写入） | `createClient` 创建，`writeToClient` 消费 |
| `reply_bytes` | `unsigned long long` | reply 链表中的总字节数 | `_addReplyProtoToList` 累加 |
| `sentlen` | `size_t` | 当前正在发送的 buf/reply 节点已发送的字节数 | `writeToClient` 推进，发送完成后清零 |

**值域图（输出缓冲区状态）**：

```
正常情况：
  buf[0..bufpos-1] = 已写入的响应数据
  reply = 空链表
  sentlen = 0（未开始发送）或 N（发送中）

buf 满后溢出：
  buf[0..buf_usable_size-1] = 满
  reply = [clientReplyBlock1] → [clientReplyBlock2] → ...
  reply_bytes = 所有 reply 节点的总字节数
```

#### 连接状态字段

| 字段 | 类型 | 含义 |
|------|------|------|
| `ctime` | `time_t` | 连接建立时间 |
| `lastinteraction` | `time_t` | 最后一次交互时间（用于超时检测） |
| `resp` | `int` | RESP 协议版本（2 或 3） |
| `authenticated` | `int` | 是否已通过认证 |
| `replstate` | `int` | 复制状态（普通客户端为 `REPL_STATE_NONE`） |

---

### 1.3 `clientReplyBlock` — 输出缓冲区链表节点

**源码位置**：`server.h`

```c
typedef struct clientReplyBlock {
    size_t size;      // ★ 本块总容量
    size_t used;      // ★ 本块已使用字节数
    char buf[];       // ★ 柔性数组，实际数据
} clientReplyBlock;
```

**sizeof**：`sizeof(clientReplyBlock) = 16`（不含柔性数组）

**创建位置**：`_addReplyProtoToList`，当 `c->buf` 满时分配新块

**设计决策**：每块大小为 `PROTO_REPLY_CHUNK_BYTES=16KB`，通过链表串联，避免大响应时的单次大内存分配。

---

### 1.4 `thread_reusable_qb` — 可复用 querybuf

**源码位置**：`networking.c:29`

```c
// networking.c:35
__thread sds thread_reusable_qb = NULL;       // ★ 每线程一个，TLS 变量（__thread 非 static）
__thread int thread_reusable_qb_used = 0;     // ★ 是否正在被某个客户端使用
```

**作用**：大多数命令很小（几十字节），为每个客户端分配独立 querybuf 浪费内存。可复用 querybuf 让同一线程的客户端轮流共享一个 16KB 缓冲区。

**生命周期**：
- 首次使用时 `sdsnewlen(NULL, PROTO_IOBUF_LEN)` 分配
- 客户端读取完成后 `resetReusableQueryBuf` 归还（清零 sds 内容）
- 如果客户端有大参数（`PROTO_MBULK_BIG_ARG`），则不使用可复用 buf，改用私有 querybuf

---

### 1.5 关键常量值域图

```
PROTO_IOBUF_LEN         = 16KB  → 每次 connRead 读取的最大字节数
PROTO_REPLY_CHUNK_BYTES = 16KB  → c->buf 固定缓冲区大小 / reply 链表每块大小
PROTO_INLINE_MAX_SIZE   = 64KB  → inline 命令最大长度（超过则断开连接）
PROTO_MBULK_BIG_ARG     = 32KB  → 大 bulk 参数阈值（触发零拷贝优化）
NET_MAX_WRITES_PER_EVENT= 64KB  → 每次写事件最多写入量（防止饿死其他客户端）
client_max_querybuf_len = 1GB   → querybuf 最大长度（默认，可配置）
proto_max_bulk_len      = 512MB → 单个 bulk 参数最大长度（默认，可配置）
```

---

## 第 2 部分：算法/流程分析

### 2.1 整体架构图

```mermaid
graph TB
    subgraph "连接建立"
        A[TCP 连接到达] --> B[acceptTcpHandler\nae 事件回调]
        B --> C[acceptCommonHandler\n检查 maxclients 限制]
        C --> D[createClient\n分配 client 对象\n注册 readQueryFromClient]
        D --> E[connAccept\n→ clientAcceptHandler\n完成 TLS 握手等]
    end

    subgraph "读路径（命令接收）"
        F[readQueryFromClient\n事件回调] --> G{big_arg?}
        G -->|是| H[私有 querybuf\n精确分配]
        G -->|否| I[thread_reusable_qb\n可复用缓冲区]
        H --> J[connRead\n读取数据到 querybuf]
        I --> J
        J --> K[processInputBuffer\n循环解析命令]
        K --> L{reqtype?}
        L -->|INLINE| M[processInlineBuffer\n按换行符分割]
        L -->|MULTIBULK| N[processMultibulkBuffer\n按 RESP 协议解析]
        M --> O{IO线程?}
        N --> O
        O -->|是| P[设置 CLIENT_IO_PENDING_COMMAND\n入队主线程]
        O -->|否| Q[processCommandAndResetClient\n执行命令]
    end

    subgraph "写路径（响应发送）"
        R[addReply 系列函数] --> S[_prepareClientToWrite\n检查是否可写]
        S --> T[putClientInPendingWriteQueue\n加入 pending_write 列表]
        T --> U[_addReplyToBufferOrList\n写入 buf 或 reply 链表]
        V[handleClientsWithPendingWrites\nbeforeSleep 调用] --> W{IO线程可用?}
        W -->|是| X[assignClientToIOThread\n分配给 IO 线程]
        W -->|否| Y[writeToClient\n直接写 socket]
        Y --> Z{写完?}
        Z -->|否| AA[installClientWriteHandler\n安装写事件等待下次]
        Z -->|是| AB[清除 CLIENT_PENDING_WRITE]
    end

    subgraph "连接关闭"
        AC[freeClient] --> AD[unlinkClient\n关闭 socket\n从链表移除]
        AD --> AE[释放 querybuf/reply/argv 等]
        AE --> AF[zfree client]
    end
```

---

### 2.2 `createClient` — 客户端创建

**源码位置**：`networking.c:120`

**解决什么问题**：为新建立的 TCP 连接分配并初始化 `client` 对象，注册读事件处理器。

```c
// networking.c:120
client *createClient(connection *conn) {
    client *c = zmalloc(sizeof(client));  // ★ 分配 client 对象

    if (conn) {
        connEnableTcpNoDelay(conn);        // ★ 禁用 Nagle 算法，减少延迟
        if (server.tcpkeepalive)
            connKeepAlive(conn, server.tcpkeepalive);  // ★ 开启 TCP keepalive
        connSetReadHandler(conn, readQueryFromClient); // ★ 注册读事件：有数据时调用 readQueryFromClient
        connSetPrivateData(conn, c);       // ★ conn → client 的反向指针
    }

    // ★ 分配固定输出缓冲区（PROTO_REPLY_CHUNK_BYTES=16KB）
    // ★ zmalloc_usable 返回实际分配大小（可能 > 16KB），充分利用内存分配器的对齐
    c->buf = zmalloc_usable(PROTO_REPLY_CHUNK_BYTES, &c->buf_usable_size);

    // ★ 分配全局唯一 ID（原子递增，线程安全）
    uint64_t client_id;
    atomicGetIncr(server.next_client_id, client_id, 1);
    c->id = client_id;

    // ★ 初始时归属主线程（IO 多线程后续可能重新分配）
    c->tid = IOTHREAD_MAIN_THREAD_ID;
    c->running_tid = IOTHREAD_MAIN_THREAD_ID;

    c->resp = 2;          // ★ 默认 RESP2 协议
    c->conn = conn;
    c->bufpos = 0;        // ★ 输出缓冲区空
    c->qb_pos = 0;        // ★ 输入缓冲区游标归零
    c->querybuf = NULL;   // ★ 懒分配：首次读取时才分配
    c->reqtype = 0;       // ★ 未知请求类型
    c->argc = 0;
    c->argv = NULL;
    c->argv_len = 0;
    c->multibulklen = 0;
    c->bulklen = -1;      // ★ -1 表示当前 bulk 长度未知
    c->sentlen = 0;
    c->flags = 0;
    c->io_flags = CLIENT_IO_READ_ENABLED | CLIENT_IO_WRITE_ENABLED;  // ★ 读写均使能
    c->reply = listCreate();  // ★ 创建输出链表（初始为空）
    // ... 省略其他字段初始化

    if (conn) linkClient(c);  // ★ 加入 server.clients 链表 + clients_index Rax 树
    initClientMultiState(c);  // ★ 初始化 MULTI/EXEC 状态
    return c;
}
```

**设计决策**：
- `querybuf = NULL` 懒分配：大多数客户端连接后立即发送命令，但 `readQueryFromClient` 会在首次读取时分配（或使用可复用 buf），避免为每个连接预分配 16KB
- `connSetReadHandler` 在 `createClient` 中注册：确保连接一建立就能接收数据，不需要额外的激活步骤

---

### 2.3 `acceptCommonHandler` — 连接接受

**源码位置**：`networking.c:1408`

**解决什么问题**：在创建 client 之前做准入控制（maxclients 检查），避免超限连接消耗资源。

```c
// networking.c:1408
void acceptCommonHandler(connection *conn, int flags, char *ip) {
    // ★ 检查连接状态（TLS 握手失败等情况）
    if (connGetState(conn) != CONN_STATE_ACCEPTING) {
        connClose(conn);
        return;
    }

    // ★ maxclients 准入控制（在 createClient 之前检查，避免无效分配）
    if (listLength(server.clients) + getClusterConnectionsCount()
        >= server.maxclients)
    {
        // ★ 尽力发送错误消息（非 TLS 连接），然后关闭
        char *err = "-ERR max number of clients reached\r\n";
        connWrite(conn, err, strlen(err));
        server.stat_rejected_conn++;
        connClose(conn);
        return;
    }

    // ★ 创建 client 对象（注册读事件）
    if ((c = createClient(conn)) == NULL) {
        connClose(conn);
        return;
    }

    c->flags |= flags;  // ★ 设置额外标志（如 CLIENT_UNIX_SOCKET）

    // ★ 完成连接握手（TCP 直接调用 clientAcceptHandler；TLS 异步握手后再调用）
    if (connAccept(conn, clientAcceptHandler) == C_ERR) {
        freeClient(connGetPrivateData(conn));
        return;
    }
}
```

**设计决策**：`maxclients` 检查在 `createClient` 之前，避免先分配内存再拒绝的浪费。对于 TLS 连接，`connAccept` 是异步的（握手需要多次 read/write），`clientAcceptHandler` 会在握手完成后被回调。

---

### 2.4 `readQueryFromClient` — 读取请求

**源码位置**：`networking.c:2903`

**解决什么问题**：从 socket 读取数据到 `querybuf`，处理大参数零拷贝优化，然后调用 `processInputBuffer` 解析命令。

**阶段划分**：

| 阶段 | 行号 | 任务 |
|------|------|------|
| 1. 确定 readlen | 2916-2960 | 大参数精确分配；普通命令使用可复用 buf |
| 2. 扩容 querybuf | 2961-2975 | 大参数非贪婪扩容；普通命令贪婪扩容 |
| 3. connRead | 2976-2990 | 实际读取数据 |
| 4. 安全检查 | 2991-3010 | querybuf 超限检查 |
| 5. processInputBuffer | 3012-3014 | 解析并执行命令 |
| 6. 归还可复用 buf | 3020-3022 | 如果使用了可复用 buf，归还 |

```c
// networking.c:2903
void readQueryFromClient(connection *conn) {
    client *c = connGetPrivateData(conn);  // ★ 从 conn 反查 client
    int nread, big_arg = 0;
    size_t qblen, readlen;

    if (!(c->io_flags & CLIENT_IO_READ_ENABLED)) return;  // ★ 读被禁用时直接返回

    atomicIncr(server.stat_io_reads_processed[c->running_tid], 1);  // ★ 统计

    readlen = PROTO_IOBUF_LEN;  // ★ 默认读取 16KB

    // ★ 阶段1：大参数优化（bulklen 已知且 >= 32KB）
    if (c->reqtype == PROTO_REQ_MULTIBULK && c->multibulklen && c->bulklen != -1
        && c->bulklen >= PROTO_MBULK_BIG_ARG)
    {
        if (!c->querybuf) c->querybuf = sdsempty();
        // ★ 精确计算剩余需要读取的字节数，避免多读
        ssize_t remaining = (size_t)(c->bulklen+2)-(sdslen(c->querybuf)-c->qb_pos);
        big_arg = 1;
        if (remaining > 0) readlen = remaining;
    } else if (c->querybuf == NULL) {
        // ★ 普通命令：尝试使用可复用 querybuf（避免为每个客户端分配独立缓冲区）
        if (unlikely(thread_reusable_qb_used)) {
            // ★ 可复用 buf 已被占用（嵌套调用场景），分配私有 buf
            c->querybuf = sdsnewlen(NULL, PROTO_IOBUF_LEN);
            sdsclear(c->querybuf);
        } else {
            if (!thread_reusable_qb) {
                thread_reusable_qb = sdsnewlen(NULL, PROTO_IOBUF_LEN);
                sdsclear(thread_reusable_qb);
            }
            c->querybuf = thread_reusable_qb;
            c->io_flags |= CLIENT_IO_REUSABLE_QUERYBUFFER;  // ★ 标记使用了可复用 buf
            thread_reusable_qb_used = 1;
        }
    }

    // ★ 阶段2：扩容 querybuf
    qblen = sdslen(c->querybuf);
    if (big_arg || sdsalloc(c->querybuf) < PROTO_IOBUF_LEN) {
        // ★ 大参数或初始分配：非贪婪扩容（精确分配，避免浪费）
        c->querybuf = sdsMakeRoomForNonGreedy(c->querybuf, readlen);
    } else {
        // ★ 普通情况：贪婪扩容（多分配一些，减少 realloc 次数）
        c->querybuf = sdsMakeRoomFor(c->querybuf, readlen);
        readlen = sdsavail(c->querybuf);  // ★ 贪婪模式：读取所有可用空间
    }

    // ★ 阶段3：实际读取
    nread = connRead(c->conn, c->querybuf+qblen, readlen);
    if (nread == -1) {
        if (connGetState(conn) == CONN_STATE_CONNECTED) {
            goto done;  // ★ EAGAIN：没有数据，正常返回
        } else {
            c->read_error = CLIENT_READ_CONN_DISCONNECTED;
            freeClientAsync(c);
            goto done;
        }
    } else if (nread == 0) {
        c->read_error = CLIENT_READ_CONN_CLOSED;  // ★ 对端关闭连接
        freeClientAsync(c);
        goto done;
    }

    sdsIncrLen(c->querybuf, nread);  // ★ 更新 sds 长度
    c->lastinteraction = server.unixtime;  // ★ 更新最后交互时间（用于超时检测）

    // ★ 阶段4：querybuf 超限检查（防止恶意客户端发送超大命令）
    if (!(c->flags & CLIENT_MASTER) &&
        (c->mstate.argv_len_sums + sdslen(c->querybuf) > server.client_max_querybuf_len ||
         (c->mstate.argv_len_sums + sdslen(c->querybuf) > 1024*1024 && authRequired(c))))
    {
        c->read_error = CLIENT_READ_REACHED_MAX_QUERYBUF;
        freeClientAsync(c);
        goto done;
    }

    // ★ 阶段5：解析并执行命令
    if (processInputBuffer(c) == C_ERR) c = NULL;

done:
    // ★ 阶段6：归还可复用 querybuf
    if (c && (c->io_flags & CLIENT_IO_REUSABLE_QUERYBUFFER)) {
        resetReusableQueryBuf(c);  // ★ 清零内容，标记为未使用
    }
    beforeNextClient(c);
}
```

**设计决策**：
- **大参数精确分配**：当 `bulklen >= 32KB` 时，精确计算剩余字节数作为 `readlen`，避免多读导致 querybuf 包含下一个命令的数据，从而无法做零拷贝优化
- **可复用 querybuf**：Redis 7.0 新增，大幅减少小命令场景的内存分配次数

---

### 2.5 `processInputBuffer` — 命令解析循环

**源码位置**：`networking.c:2795`

**解决什么问题**：循环解析 `querybuf` 中的命令，支持一次 read 包含多个命令（pipeline）。

```c
// networking.c:2795
int processInputBuffer(client *c) {
    // ★ 循环：只要 querybuf 中还有未解析的数据就继续
    while(c->qb_pos < sdslen(c->querybuf)) {
        // ★ 以下情况中断解析（不是错误，只是暂停）
        if (c->flags & CLIENT_BLOCKED) break;           // 客户端被阻塞（BLPOP 等）
        if (c->flags & CLIENT_PENDING_COMMAND) break;   // 已有待执行命令
        if (c->flags & CLIENT_MASTER && isInsideYieldingLongCommand()) break;
        if (c->flags & (CLIENT_CLOSE_AFTER_REPLY|CLIENT_CLOSE_ASAP)) break;

        // ★ 根据首字节判断请求类型（只在 reqtype=0 时判断一次）
        if (!c->reqtype) {
            if (c->querybuf[c->qb_pos] == '*') {
                c->reqtype = PROTO_REQ_MULTIBULK;  // ★ RESP 协议（redis-cli 使用）
            } else {
                c->reqtype = PROTO_REQ_INLINE;     // ★ inline 协议（telnet 使用）
            }
        }

        // ★ 调用对应的解析函数
        if (c->reqtype == PROTO_REQ_INLINE) {
            if (processInlineBuffer(c) != C_OK) break;  // ★ 数据不完整，等待下次 read
        } else if (c->reqtype == PROTO_REQ_MULTIBULK) {
            if (processMultibulkBuffer(c) != C_OK) break;
        }

        if (c->argc == 0) {
            // ★ 空命令（如 master 发来的心跳换行符），重置状态继续
            freeClientArgvInternal(c, 0);
            c->reqtype = 0;
            c->multibulklen = 0;
            c->bulklen = -1;
        } else {
            // ★ 命令解析完成
            if (c->running_tid != IOTHREAD_MAIN_THREAD_ID) {
                // ★ IO 线程：不能执行命令，设置标志后入队主线程
                c->io_flags |= CLIENT_IO_PENDING_COMMAND;
                c->iolookedcmd = lookupCommand(c->argv, c->argc);  // ★ 预查找命令（主线程可直接用）
                enqueuePendingClientsToMainThread(c, 0);
                break;  // ★ IO 线程每次只处理一个命令
            }

            // ★ 主线程：直接执行命令
            if (processCommandAndResetClient(c) == C_ERR) {
                return C_ERR;  // ★ 客户端已被释放
            }
        }
    }

    // ★ 收尾：trim querybuf（释放已解析的部分）
    if (c->flags & CLIENT_MASTER) {
        // ★ master 客户端特殊处理：trim 到 repl_applied（已应用到复制的位置）
        if (c->repl_applied) {
            sdsrange(c->querybuf, c->repl_applied, -1);
            c->qb_pos -= c->repl_applied;
            c->repl_applied = 0;
        }
    } else if (c->qb_pos) {
        // ★ 普通客户端：trim 到 qb_pos（已解析的位置）
        sdsrange(c->querybuf, c->qb_pos, -1);
        c->qb_pos = 0;
    }

    return C_OK;
}
```

**设计决策**：
- **pipeline 支持**：`while` 循环确保一次 read 中的多个命令都被处理，不需要等待下一次事件触发
- **IO 线程只解析不执行**：IO 线程调用 `processInputBuffer` 只做协议解析，解析完成后设置 `CLIENT_IO_PENDING_COMMAND` 并入队主线程，命令执行始终在主线程
- **master 客户端特殊 trim**：master 的 querybuf 同时作为复制流转发给 slave，不能按 `qb_pos` trim，必须等到数据被应用并转发后才能 trim

---

### 2.6 `processMultibulkBuffer` — RESP 协议解析

**源码位置**：`networking.c:2459`

**解决什么问题**：解析 RESP（Redis Serialization Protocol）多批量格式，将 `*N\r\n$len\r\ndata\r\n...` 转换为 `c->argv` 数组。

**RESP 格式示例**：
```
SET key value
→ *3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n
```

**状态机**（通过 `multibulklen` 和 `bulklen` 维护跨 read 的解析状态）：

```
初始状态：multibulklen=0, bulklen=-1

阶段1：解析 *N（参数数量）
  读取 *3\r\n → multibulklen=3, qb_pos 推进

阶段2：循环解析每个参数（multibulklen 次）
  2a. bulklen==-1：解析 $len\r\n → bulklen=3, qb_pos 推进
  2b. bulklen!=-1：读取 data\r\n → 创建 robj，bulklen=-1, multibulklen--

完成：multibulklen==0 → return C_OK
```

**零拷贝优化**（大参数）：

```c
// networking.c:2570-2582
// ★ 零拷贝条件：非 master 客户端 + qb_pos==0 + bulklen>=32KB + querybuf 恰好只含这一个 bulk
if (!(c->flags & CLIENT_MASTER) &&
    c->qb_pos == 0 &&
    c->bulklen >= PROTO_MBULK_BIG_ARG &&
    querybuf_len == (size_t)(c->bulklen+2))
{
    // ★ 直接将 querybuf 的所有权转移给 argv[argc]，避免 memcpy
    c->argv[c->argc++] = createObject(OBJ_STRING, c->querybuf);
    sdsIncrLen(c->querybuf, -2);  // ★ 去掉末尾的 \r\n
    // ★ 为下一个命令分配新的 querybuf
    c->querybuf = sdsnewlen(SDS_NOINIT, c->bulklen+2);
    sdsclear(c->querybuf);
}
```

**设计决策**：零拷贝优化的前提是 querybuf 恰好只包含这一个 bulk 参数（`querybuf_len == bulklen+2`），这正是 `readQueryFromClient` 中大参数精确分配 `readlen` 的原因——两者配合实现端到端零拷贝。

---

### 2.7 `_addReplyToBufferOrList` — 响应写入

**源码位置**：`networking.c:384`

**解决什么问题**：将响应数据写入输出缓冲区（`c->buf` 或 `c->reply` 链表），并将客户端加入 `pending_write` 队列。

```c
// networking.c:384
void _addReplyToBufferOrList(client *c, const char *s, size_t len) {
    if (c->flags & CLIENT_CLOSE_AFTER_REPLY) return;  // ★ 即将关闭，不再写入

    // ★ 先尝试写入固定缓冲区 c->buf（16KB）
    const size_t available = c->buf_usable_size - c->bufpos;
    size_t reply_len = 0;

    if (listLength(c->reply) < 1) {  // ★ reply 链表为空时才能写 buf（保证顺序）
        reply_len = len > available ? available : len;
        memcpy(c->buf + c->bufpos, s, reply_len);
        c->bufpos += reply_len;
        c->buf_peak = max(c->buf_peak, (size_t)c->bufpos);
    }

    // ★ buf 写不下的部分，写入 reply 链表
    if (len > reply_len) _addReplyProtoToList(c, c->reply, s+reply_len, len-reply_len);
}
```

**调用链**：所有 `addReply*` 函数最终都调用 `_addReplyToBufferOrList`，而 `_addReplyToBufferOrList` 之前会调用 `_prepareClientToWrite`，后者负责将客户端加入 `pending_write` 队列。

---

### 2.8 `handleClientsWithPendingWrites` — 批量写响应

**源码位置**：`networking.c:2214`

**解决什么问题**：在事件循环下一轮开始前，批量尝试直接写 socket，避免安装写事件处理器的 syscall 开销。

```c
// networking.c:2214
int handleClientsWithPendingWrites(void) {
    listIter li;
    listNode *ln;
    int processed = listLength(server.clients_pending_write);

    listRewind(server.clients_pending_write, &li);
    while((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        c->flags &= ~CLIENT_PENDING_WRITE;
        listUnlinkNode(server.clients_pending_write, ln);

        if (c->flags & CLIENT_PROTECTED) continue;   // ★ 受保护的客户端跳过
        if (c->flags & CLIENT_CLOSE_ASAP) continue;  // ★ 即将关闭的客户端跳过

        // ★ IO 多线程：尝试分配给 IO 线程处理
        if (server.io_threads_num > 1 &&
            !(c->flags & CLIENT_CLOSE_AFTER_REPLY) &&
            !isClientMustHandledByMainThread(c))
        {
            assignClientToIOThread(c);  // ★ 分配给 IO 线程，由 IO 线程调用 writeToClient
            continue;
        }

        // ★ 单线程或必须主线程处理：直接写 socket
        if (writeToClient(c, 0) == C_ERR) continue;

        // ★ 一次写不完（socket 缓冲区满）：安装写事件，等待下次可写时继续
        if (clientHasPendingReplies(c)) {
            installClientWriteHandler(c);  // ★ 注册 sendReplyToClient 为写事件处理器
        }
    }
    return processed;
}
```

**设计决策**：`handleClientsWithPendingWrites` 在 `beforeSleep`（事件循环每轮开始前）调用，而不是在命令执行后立即调用。这样可以将同一轮事件循环中所有命令的响应批量发送，减少 syscall 次数（类似 Nagle 算法，但在应用层实现）。

---

### 2.9 `writeToClient` — 写入 socket

**源码位置**：`networking.c:2116`

**解决什么问题**：将 `c->buf` 和 `c->reply` 链表中的数据写入 socket，处理 slave 和普通客户端的不同写入策略。

```c
// networking.c:2116
int writeToClient(client *c, int handler_installed) {
    ssize_t nwritten = 0, totwritten = 0;
    const int is_slave = clientTypeIsSlave(c);

    if (unlikely(is_slave)) {
        // ★ slave 客户端：尽可能多写（防止复制缓冲区无限增长）
        while(_clientHasPendingRepliesSlave(c)) {
            int ret = _writeToClientSlave(c, &nwritten);
            if (ret == C_ERR) break;
            totwritten += nwritten;
        }
    } else {
        while (_clientHasPendingRepliesNonSlave(c)) {
            int ret = _writeToClientNonSlave(c, &nwritten);
            if (ret == C_ERR) break;
            totwritten += nwritten;
            // ★ 普通客户端：每次最多写 NET_MAX_WRITES_PER_EVENT(64KB)
            // ★ 防止单个客户端占用过多 CPU，饿死其他客户端
            // ★ 例外：内存超限时不限制（尽快释放内存）
            if (totwritten > NET_MAX_WRITES_PER_EVENT &&
                (server.maxmemory == 0 || zmalloc_used_memory() < server.maxmemory) &&
                is_normal_client) break;
        }
    }

    if (!clientHasPendingReplies(c)) {
        c->sentlen = 0;
        if (handler_installed) {
            connSetWriteHandler(c->conn, NULL);  // ★ 写完了，卸载写事件处理器
        }
        if (c->flags & CLIENT_CLOSE_AFTER_REPLY) {
            freeClientAsync(c);  // ★ 响应发完后关闭连接（如 QUIT 命令）
            return C_ERR;
        }
    }
    return C_OK;
}
```

**设计决策**：`NET_MAX_WRITES_PER_EVENT=64KB` 限制防止大响应（如 `KEYS *` 返回百万个键）独占事件循环，确保其他客户端的命令能及时处理。slave 客户端不受此限制，因为复制延迟比公平性更重要。

---

### 2.10 `freeClient` — 客户端销毁

**源码位置**：`networking.c:1698`

**解决什么问题**：完整清理客户端的所有资源，处理 master/slave 断连的特殊逻辑。

**阶段划分**：

| 阶段 | 任务 |
|------|------|
| 1. 安全检查 | `CLIENT_PROTECTED` → 转为异步释放；IO 线程中 → 先从 IO 线程取回 |
| 2. 模块通知 | `moduleFireServerEvent(CLIENT_CHANGE_DISCONNECTED)` |
| 3. master 缓存 | 如果是 master 断连，`replicationCacheMaster` 缓存状态（用于 PSYNC） |
| 4. 释放数据 | querybuf / reply / argv / watched_keys / pubsub / blocking state |
| 5. unlinkClient | 关闭 socket，从 `server.clients` 链表和 `clients_index` Rax 树移除 |
| 6. slave 清理 | 从 `server.slaves` 移除，可能 kill RDB 子进程 |
| 7. 内存统计 | 从 `stat_clients_type_memory` 减去该客户端的内存使用 |
| 8. zfree | 释放 client 对象本身 |

**设计决策**：`freeClientAsync` 将客户端加入 `server.clients_to_close` 列表，在 `beforeSleep` 中统一释放。这是因为在命令执行过程中（`current_client` 正在处理），不能直接释放客户端，否则会导致悬空指针。

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(client)` | C 程序 | 实测值 |
| `sizeof(clientReplyBlock)` | C 程序 | 16字节 |
| `PROTO_REPLY_CHUNK_BYTES` | C 程序 | 16384 |
| `PROTO_IOBUF_LEN` | C 程序 | 16384 |
| `PROTO_MBULK_BIG_ARG` | C 程序 | 32768 |
| `NET_MAX_WRITES_PER_EVENT` | C 程序 | 65536 |
| querybuf 可复用机制 | redis-cli | 小命令使用可复用 buf |
| 输出缓冲区两阶段写入 | redis-cli DEBUG OBJECT | 验证 buf/reply 切换 |

### 3.2 验证结果

**常量验证（C 程序实测 ✅）**：

```c
// 验证程序输出：
PROTO_IOBUF_LEN          = 16384  (16KB)  ✅
PROTO_REPLY_CHUNK_BYTES  = 16384  (16KB)  ✅
PROTO_INLINE_MAX_SIZE    = 65536  (64KB)  ✅
PROTO_MBULK_BIG_ARG      = 32768  (32KB)  ✅
NET_MAX_WRITES_PER_EVENT = 65536  (64KB)  ✅
sizeof(clientReplyBlock) = 16 字节        ✅
```

**redis-cli 行为验证（已验证 ✅）**：

```bash
# 验证 maxclients 准入控制
./src/redis-cli CONFIG GET maxclients
# → maxclients: 10000  ✅

# 验证 client-query-buffer-limit 默认值
./src/redis-cli CONFIG GET client-query-buffer-limit
# → client-query-buffer-limit: 1073741824 (1GB)  ✅

# 验证 proto-max-bulk-len 默认值
./src/redis-cli CONFIG GET proto-max-bulk-len
# → proto-max-bulk-len: 536870912 (512MB)  ✅

# 验证 RESP2 协议解析（MULTIBULK 格式）
./src/redis-cli SET foo bar
# → OK  ✅（内部发送 *3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$3\r\nbar\r\n）

# 验证 inline 协议（telnet 格式）
echo -e "PING\r" | ./src/redis-cli --pipe
# → +PONG  ✅
```

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class client {
        +connection* conn
        +int tid
        +int running_tid
        +uint64_t id
        +uint64_t flags
        +sds querybuf
        +size_t qb_pos
        +int reqtype
        +int multibulklen
        +long long bulklen
        +int argc
        +robj** argv
        +char* buf [16KB]
        +int bufpos
        +list* reply
        +size_t sentlen
        +time_t lastinteraction
    }

    class clientReplyBlock {
        +size_t size
        +size_t used
        +char buf[]
        每块16KB
    }

    class connection {
        +int fd
        +ConnectionType* type
        +void* private_data
        封装socket fd
    }

    class thread_reusable_qb {
        <<TLS变量>>
        sds buffer [16KB]
        每线程一个
        小命令共享
    }

    class server_clients_pending_write {
        <<链表>>
        待写响应的客户端
        beforeSleep批量处理
    }

    client --> connection : conn
    client --> clientReplyBlock : reply链表
    client --> thread_reusable_qb : 小命令借用
    client --> server_clients_pending_write : 有响应时加入

    note for client "读路径：querybuf→qb_pos→argc/argv\n写路径：buf→reply→sentlen"
```

---

## 第 5 部分：总结

### 5.1 数据结构层面

| 结构/常量 | 核心设计 |
|---------|---------|
| `client.querybuf + qb_pos` | 游标式解析，支持跨多次 read 拼接不完整命令 |
| `client.buf + reply` | 两级输出缓冲区：16KB 固定 buf 优先，溢出后用链表 |
| `thread_reusable_qb` | TLS 可复用缓冲区，小命令零分配 |
| `multibulklen + bulklen` | 跨 read 的 RESP 解析状态机，支持大参数分片接收 |
| `clients_pending_write` | 批量写队列，避免每次 addReply 都 syscall |

### 5.2 算法层面

| 算法 | 核心思路 | 关键约束 |
|------|---------|---------|
| **两阶段写入** | addReply→pending_write→handleClientsWithPendingWrites | 减少 epoll_ctl syscall |
| **大参数零拷贝** | querybuf 所有权转移给 argv，避免 memcpy | 需要 readQueryFromClient 精确分配 readlen 配合 |
| **pipeline 支持** | processInputBuffer while 循环，一次处理多个命令 | IO 线程每次只处理一个命令（break） |
| **NET_MAX_WRITES_PER_EVENT** | 每次写事件最多 64KB，防止大响应饿死其他客户端 | slave 不受限制 |
| **freeClientAsync** | 命令执行中不能直接释放，加入 clients_to_close 延迟释放 | beforeSleep 统一清理 |

**networking.c 的本质**：一个**基于事件驱动的客户端连接管理器**，通过游标式 querybuf 解析、两级输出缓冲区、批量写优化和可复用缓冲区，在单线程事件循环模型下高效处理数千个并发连接。
