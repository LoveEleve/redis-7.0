# Redis 7.0 跨模块关联分析：全局数据流视图

> 本文档补充各章节文档中缺失的**跨模块关联视图**，将分散在多个文档中的链路串联成整体。

---

## 视图一：命令写入 → dirty 传播 → AOF → 主从复制

### 1.1 解决什么问题

各章节文档分别分析了 `processCommand`、`call()`、AOF 写入、主从复制，但**它们之间的数据流是如何串联的**？一条 `SET key value` 命令，从执行到落盘、从落盘到从节点，经历了哪些函数、哪些数据结构？

### 1.2 完整数据流图

```mermaid
flowchart TD
    A["客户端发送 SET key value"] --> B["readQueryFromClient()\nnetworking.c"]
    B --> C["processInputBuffer()\n解析 RESP 协议"]
    C --> D["processCommand()\nserver.c:3988\n22项检查链"]
    D --> E["call()\nserver.c:3635"]

    subgraph CALL["call() 内部"]
        E1["dirty = server.dirty\n记录执行前脏数据计数"]
        E2["c->cmd->proc(c)\n执行命令函数\n例：setCommand()"]
        E3["server.dirty++\nt_string.c:112\n命令函数内部递增"]
        E4["dirty = server.dirty - dirty\n计算本次命令产生的脏数据量"]
        E5{"dirty > 0 ?"}
        E6["alsoPropagate()\n将命令加入 server.also_propagate 队列"]
        E1 --> E2 --> E3 --> E4 --> E5
        E5 -->|"是"| E6
        E5 -->|"否（只读命令）"| E7["不传播"]
    end

    E --> CALL
    E6 --> F["afterCommand()\n→ propagatePendingCommands()\nserver.c"]

    subgraph PROP["propagatePendingCommands() 内部"]
        F1["遍历 server.also_propagate.ops[]"]
        F2["propagateNow(dbid, argv, argc, target)\nserver.c"]
        F3{"target & PROPAGATE_AOF ?"}
        F4["feedAppendOnlyFile()\naof.c\n写入 AOF 缓冲区"]
        F5{"target & PROPAGATE_REPL ?"}
        F6["replicationFeedSlaves()\nreplication.c\n写入复制缓冲区"]
        F1 --> F2 --> F3
        F3 -->|"是"| F4
        F3 -->|"否"| F5
        F4 --> F5
        F5 -->|"是"| F6
    end

    F --> PROP

    subgraph AOF["AOF 落盘路径"]
        G1["server.aof_buf\nSDS 缓冲区"]
        G2["beforeSleep()\n→ flushAppendOnlyFile()"]
        G3{"appendfsync 策略"}
        G4["write() 系统调用\n写入 INCR AOF 文件"]
        G5["fsync()\n刷盘（everysec/always）"]
        G1 --> G2 --> G3 --> G4 --> G5
    end

    F4 --> AOF

    subgraph REPL["主从复制路径"]
        H1["replBufBlock 链表\n全局共享复制缓冲区（7.0新架构）"]
        H2["每个从节点 client\n通过 ref_repl_buf_node 引用"]
        H3["beforeSleep()\n→ handleClientsWithPendingWritesUsingThreads()\n→ writeToClient()"]
        H4["TCP socket 发送给从节点"]
        H5["从节点 replicationFeedSlave()\n写入从节点 AOF（若开启）"]
        H1 --> H2 --> H3 --> H4 --> H5
    end

    F6 --> REPL
```

### 1.3 关键数据结构串联

| 阶段 | 关键数据结构 | 字段 | 作用 |
|------|------------|------|------|
| 命令执行 | `redisServer` | `dirty` (long long) | 全局脏数据计数器，命令函数执行后递增 |
| 传播决策 | `call()` 局部变量 | `dirty` (long long) | 执行前后的差值，决定是否需要传播 |
| 传播队列 | `redisOpArray` | `also_propagate` | 待传播命令队列，`propagatePendingCommands()` 消费 |
| AOF 缓冲 | `redisServer` | `aof_buf` (sds) | AOF 写入缓冲区，`beforeSleep()` 刷盘 |
| 复制缓冲 | `replBufBlock` | `buf[]` + `refcount` | 共享复制缓冲区，所有从节点共享同一份数据 |
| 从节点引用 | `client` | `ref_repl_buf_node` | 从节点当前读取位置的 replBufBlock 指针 |

### 1.4 核心源码串联（L4 深度）

#### ① call() — dirty 差值计算（server.c:3347）

```c
void call(client *c, int flags) {
    long long dirty;
    // ...
    dirty = server.dirty;          // ★ 记录执行前的 dirty 值

    c->cmd->proc(c);               // ★ 执行命令（内部会 server.dirty++）

    dirty = server.dirty - dirty;  // ★ 差值 = 本次命令修改的 key 数量
    if (dirty < 0) dirty = 0;

    // ...
    if (flags & CMD_CALL_PROPAGATE && ...) {
        int propagate_flags = PROPAGATE_NONE;
        if (dirty) propagate_flags |= (PROPAGATE_AOF|PROPAGATE_REPL); // ★ dirty>0 才传播
        if (c->flags & CLIENT_FORCE_REPL) propagate_flags |= PROPAGATE_REPL;
        if (c->flags & CLIENT_FORCE_AOF)  propagate_flags |= PROPAGATE_AOF;
        // ...
        if (propagate_flags != PROPAGATE_NONE)
            alsoPropagate(c->db->id, c->argv, c->argc, propagate_flags); // ★ 入队
    }
    // ...
    afterCommand(c);  // ★ 触发 propagatePendingCommands()
}
```

**设计决策**：为什么用差值而不是直接判断命令类型？
- 因为有些命令（如 `SPOP`）在某些情况下不修改数据（集合为空），用差值可以精确判断
- `CLIENT_FORCE_AOF/REPL` 标志用于强制传播（如 Lua 脚本中的随机命令）

#### ② propagateNow() — AOF 与复制的分叉点（server.c）

```c
static void propagateNow(int dbid, robj **argv, int argc, int target) {
    if (!shouldPropagate(target)) return;

    if (server.aof_state != AOF_OFF && target & PROPAGATE_AOF)
        feedAppendOnlyFile(dbid, argv, argc);  // ★ 写入 AOF 缓冲区（aof_buf）

    if (target & PROPAGATE_REPL)
        replicationFeedSlaves(server.slaves, dbid, argv, argc); // ★ 写入复制缓冲区
}
```

**设计决策**：AOF 和复制在同一个函数中处理，保证两者看到的命令序列完全一致。

#### ③ 命令函数内部 — dirty 递增（t_string.c:112）

```c
void setCommand(client *c) {
    // ... 参数解析 ...
    setGenericCommand(c, flags, c->argv[1], c->argv[2], expire, unit, NULL, NULL);
}

void setGenericCommand(client *c, ...) {
    // ... 执行 SET 逻辑 ...
    server.dirty++;  // ★ 每次成功写入都递增 dirty
    // ...
}
```

---

## 视图二：expire 惰性删除 + 定期删除 + 内存淘汰协作关系

### 2.1 解决什么问题

Redis 有三种"清理"机制：惰性删除、定期删除、内存淘汰。它们**各自在什么时机触发？互相之间有什么关系？共同作用于哪些数据结构？** 这三者的协作关系分散在第十章和第十一章，需要一张全局视图串联。

### 2.2 三者协作全景图

```mermaid
flowchart TD
    subgraph TRIGGER["触发时机"]
        T1["客户端命令到来\n（每次读写操作）"]
        T2["beforeSleep()\n每次事件循环迭代前"]
        T3["serverCron()\n每 1000/hz ms 一次\n默认 100ms"]
        T4["processCommand()\n命令执行前"]
    end

    subgraph LAZY["① 惰性删除\nexpireIfNeeded()\ndb.c:1682"]
        L1["keyIsExpired(db, key)\n检查 db->expires 字典"]
        L2{"已过期?"}
        L3["deleteExpiredKeyAndPropagate()\n删除 key + 传播 DEL 给 AOF/从节点"]
        L4["返回 0（key 有效）"]
        L1 --> L2
        L2 -->|"是"| L3
        L2 -->|"否"| L4
    end

    subgraph ACTIVE["② 定期删除\nactiveExpireCycle()\nexpire.c"]
        A1["FAST 模式\nbeforeSleep() 调用\n时间限制: 1ms"]
        A2["SLOW 模式\nserverCron() 调用\n时间限制: 25%CPU/hz"]
        A3["随机采样 expires 字典\n每次 20 个 key"]
        A4["activeExpireCycleTryExpire()\n过期则删除"]
        A5["过期率 > 10%?\n继续扫描"]
        A6["propagatePendingCommands()\n批量传播 DEL"]
        A1 --> A3
        A2 --> A3
        A3 --> A4 --> A5
        A5 -->|"是"| A3
        A5 -->|"否"| A6
    end

    subgraph EVICT["③ 内存淘汰\nperformEvictions()\nevict.c:540"]
        E1["getMaxmemoryState()\n检查内存是否超限"]
        E2{"超过 maxmemory?"}
        E3["按策略选 bestkey\nLRU/LFU/TTL/Random"]
        E4["dbAsyncDelete() 或 dbSyncDelete()\n删除 key"]
        E5["propagateDeletion()\n传播 DEL 给 AOF/从节点"]
        E6["propagatePendingCommands()\n批量传播"]
        E1 --> E2
        E2 -->|"是"| E3 --> E4 --> E5 --> E6
        E2 -->|"否"| E7["EVICT_OK 直接返回"]
    end

    T1 -->|"每次 lookupKey 前"| LAZY
    T2 -->|"ACTIVE_EXPIRE_CYCLE_FAST"| A1
    T3 -->|"ACTIVE_EXPIRE_CYCLE_SLOW"| A2
    T4 -->|"命令执行前"| EVICT

    subgraph SHARED["共享数据结构"]
        S1["redisDb.dict\n主键空间"]
        S2["redisDb.expires\n过期时间字典\nkey→int64_t 毫秒时间戳"]
        S3["server.also_propagate\n待传播命令队列"]
        S4["AOF 缓冲区\nserver.aof_buf"]
        S5["复制缓冲区\nreplBufBlock 链表"]
    end

    LAZY -->|"删除 db->dict 中的 key"| S1
    LAZY -->|"删除 db->expires 中的记录"| S2
    ACTIVE -->|"删除 db->dict 中的 key"| S1
    ACTIVE -->|"删除 db->expires 中的记录"| S2
    EVICT -->|"删除 db->dict 中的 key"| S1
    EVICT -->|"若 volatile-* 策略，也删除 db->expires"| S2

    LAZY -->|"传播 DEL"| S3
    ACTIVE -->|"传播 DEL"| S3
    EVICT -->|"传播 DEL"| S3
    S3 -->|"propagateNow()"| S4
    S3 -->|"propagateNow()"| S5
```

### 2.3 三者对比表

| 维度 | 惰性删除 | 定期删除（FAST） | 定期删除（SLOW） | 内存淘汰 |
|------|---------|----------------|----------------|---------|
| **触发时机** | 每次 `lookupKey` | `beforeSleep()` | `serverCron()` | `processCommand()` 前 |
| **触发频率** | 每次命令 | 每次事件循环 | 每 100ms（hz=10） | 每次写命令前 |
| **时间限制** | 无（单 key 检查） | 1ms | 25%CPU/hz ≈ 25ms | `evictionTimeLimitUs()` |
| **扫描范围** | 单个 key | 随机 20 key/DB | 随机 20 key/DB | 全 DB 采样池 |
| **删除条件** | key 已过期 | key 已过期 | key 已过期 | 内存超限 + 策略选择 |
| **操作对象** | `db->expires` | `db->expires` | `db->expires` | `db->dict` 或 `db->expires` |
| **传播方式** | `deleteExpiredKeyAndPropagate()` | `propagatePendingCommands()` | `propagatePendingCommands()` | `propagateDeletion()` |
| **源码位置** | `db.c:1682` | `expire.c` | `expire.c` | `evict.c:540` |

### 2.4 关键源码串联（L4 深度）

#### ① expireIfNeeded() — 惰性删除（db.c:1682）

```c
int expireIfNeeded(redisDb *db, robj *key, int flags) {
    if (!keyIsExpired(db, key)) return 0;  // ★ 检查 db->expires 字典

    /* 从节点不主动删除，等待主节点的 DEL 命令 */
    if (server.masterhost != NULL) {
        if (server.current_client == server.master) return 0;
        if (!(flags & EXPIRE_FORCE_DELETE_EXPIRED)) return 1; // ★ 逻辑过期，不实际删除
    }

    if (flags & EXPIRE_AVOID_DELETE_EXPIRED) return 1;

    if (checkClientPauseTimeoutAndReturnIfPaused()) return 1; // ★ 客户端暂停时不删除

    deleteExpiredKeyAndPropagate(db, key); // ★ 删除 + 传播 DEL
    return 1;
}
```

**设计决策**：从节点不主动删除过期 key，只返回"逻辑过期"标志，等待主节点发来 DEL 命令。这保证了主从数据一致性。

#### ② activeExpireCycle() — 定期删除（expire.c）

```c
void activeExpireCycle(int type) {
    // FAST 模式：timelimit = 1ms（config_cycle_fast_duration）
    // SLOW 模式：timelimit = 25% * 1000000 / hz 微秒
    if (type == ACTIVE_EXPIRE_CYCLE_FAST)
        timelimit = config_cycle_fast_duration;  // ★ FAST 模式时间上限（基准 1000μs，随 active-expire-effort 动态调整）

    for (j = 0; j < dbs_per_call && timelimit_exit == 0; j++) {
        do {
            // ★ 随机采样 expires 字典中的 key
            while (sampled < num && checked_buckets < max_buckets) {
                // 遍历 expires->ht_table[table][idx] 链表
                if (activeExpireCycleTryExpire(db, e, now)) expired++;
                sampled++;
            }
            // ★ 每 16 次迭代检查一次时间限制
            if ((iteration & 0xf) == 0) {
                elapsed = ustime() - start;
                if (elapsed > timelimit) { timelimit_exit = 1; break; }
            }
        } while (sampled == 0 ||
                 (expired*100/sampled) > config_cycle_acceptable_stale); // ★ 过期率超阈值继续扫（基准 10%，随 effort 动态调整）
    }

    propagatePendingCommands();  // ★ 批量传播所有 DEL 命令
}
```

**设计决策**：
- FAST 模式在 `beforeSleep()` 中调用，时间极短（1ms），保证事件循环不被阻塞
- SLOW 模式在 `serverCron()` 中调用，时间稍长，负责清理大量过期 key
- 两者互补：FAST 快速响应，SLOW 彻底清理

#### ③ performEvictions() — 内存淘汰（evict.c:540）

```c
int performEvictions(void) {
    if (!isSafeToPerformEvictions()) return EVICT_OK;  // ★ 安全检查（非slave等）

    if (getMaxmemoryState(&mem_reported, NULL, &mem_tofree, NULL) == C_OK)
        goto update_metrics;  // ★ 内存未超限，直接返回

    if (server.maxmemory_policy == MAXMEMORY_NO_EVICTION) {
        result = EVICT_FAIL;  // ★ noeviction 策略：标记失败
        goto update_metrics;  // ★ 跳转到指标更新，不实际淘汰
    }

    while (mem_freed < (long long)mem_tofree) {
        // ★ LRU/LFU/TTL 策略：填充候选池，选 idle time 最大的 key
        // ★ Random 策略：随机选 key
        if (bestkey) {
            if (server.lazyfree_lazy_eviction)
                dbAsyncDelete(db, keyobj);  // ★ 异步删除（BIO线程）
            else
                dbSyncDelete(db, keyobj);   // ★ 同步删除
            propagateDeletion(db, keyobj, server.lazyfree_lazy_eviction); // ★ 传播 DEL
        }
    }
    propagatePendingCommands();  // ★ 批量传播所有 DEL 命令
}
```

**设计决策**：
- `lazyfree_lazy_eviction=yes` 时使用 `dbAsyncDelete()`，将实际内存释放交给 BIO 线程，避免大 key 删除阻塞主线程
- 内存淘汰在每次写命令执行前触发，保证写入时内存不超限

### 2.5 三者的边界与协作

```mermaid
sequenceDiagram
    participant Client as 客户端
    participant Main as 主线程
    participant AOF as AOF 文件
    participant Slave as 从节点

    Note over Main: 场景：key 已过期，内存也超限

    Client->>Main: GET expired_key
    Main->>Main: expireIfNeeded()\n惰性删除：发现过期
    Main->>Main: deleteExpiredKeyAndPropagate()\n删除 + 加入 also_propagate 队列
    Main->>Client: 返回 nil

    Note over Main: 同一事件循环的 beforeSleep()
    Main->>Main: activeExpireCycle(FAST)\n扫描其他过期 key
    Main->>Main: propagatePendingCommands()\n批量传播所有 DEL

    Main->>AOF: feedAppendOnlyFile()\n写入 DEL 命令
    Main->>Slave: replicationFeedSlaves()\n发送 DEL 命令

    Note over Main: 下一条写命令到来前
    Client->>Main: SET new_key value
    Main->>Main: processCommand()\n→ performEvictions()\n内存超限则淘汰
    Main->>Main: 选出 bestkey，dbAsyncDelete()
    Main->>Main: propagateDeletion()\n加入 also_propagate 队列
    Main->>Main: call() 执行 SET
    Main->>Main: propagatePendingCommands()\n传播 SET + 淘汰的 DEL
    Main->>AOF: 写入 SET + DEL
    Main->>Slave: 发送 SET + DEL
```

### 2.6 关键设计决策汇总

| 问题 | 设计决策 | 原因 |
|------|---------|------|
| 为什么需要惰性删除？ | 不在过期时立即删除，而是在访问时检查 | 避免定期扫描遗漏的 key 被读取时返回错误数据 |
| 为什么需要定期删除？ | 惰性删除只在访问时触发，长期不访问的 key 永远不会被清理 | 防止内存泄漏 |
| 为什么定期删除分 FAST/SLOW？ | FAST 保证事件循环不阻塞，SLOW 保证清理彻底 | 平衡延迟和清理效率 |
| 内存淘汰和过期删除的区别？ | 过期删除：key 有 TTL 且已到期；内存淘汰：内存超限，按策略选 key | 两者独立触发，但都通过 `propagatePendingCommands()` 传播 |
| 为什么从节点不主动删除过期 key？ | 主从时钟可能不同步，从节点自行删除会导致主从不一致 | 统一由主节点发 DEL 命令，保证一致性 |
| 为什么淘汰用 `propagateDeletion()` 而过期用 `deleteExpiredKeyAndPropagate()`？ | 两者语义不同：淘汰是主动选择，过期是被动触发 | 但最终都通过 `propagatePendingCommands()` → `propagateNow()` 落地 |

---

## 视图三：SET 命令完整生命周期（网络 → 执行 → 响应 → AOF → 复制）

> 这是对视图一的深度补充。视图一聚焦"传播链路"，视图三聚焦"完整生命周期"——从字节进入 TCP 缓冲区，到 `+OK` 回到客户端，再到 AOF 落盘、从节点收到命令，每一步都追踪到函数级别。

### 3.1 完整生命周期时序图

```mermaid
sequenceDiagram
    participant Net as TCP 网络层
    participant IO as IO 线程 / 主线程
    participant Parse as 协议解析层
    participant Cmd as 命令执行层
    participant AOF as AOF 缓冲区
    participant Repl as 复制缓冲区
    participant Disk as 磁盘
    participant Slave as 从节点

    Note over Net,Slave: 阶段一：网络读取（readQueryFromClient, networking.c:2903）
    Net->>IO: epoll_wait 返回可读事件
    IO->>IO: readQueryFromClient(conn)\n从 socket 读取字节流到 c->querybuf (SDS)
    Note right of IO: connRead() 系统调用\n读取最多 PROTO_IOBUF_LEN(16KB) 字节

    Note over Net,Slave: 阶段二：RESP 协议解析（processMultibulkBuffer, networking.c:2459）
    IO->>Parse: processInputBuffer(c)
    Parse->>Parse: processMultibulkBuffer(c)\n解析 *3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$3\r\nbar\r\n
    Note right of Parse: 解析结果存入 c->argv[]\n c->argc = 3\n argv[0]="SET", argv[1]="foo", argv[2]="bar"

    Note over Net,Slave: 阶段三：命令执行（processCommand → call, server.c）
    Parse->>Cmd: processCommandAndResetClient(c)\n→ processCommand(c)
    Cmd->>Cmd: 22项检查（认证/权限/内存/集群等）
    Cmd->>Cmd: performEvictions()\n内存超限则先淘汰
    Cmd->>Cmd: call(c, CMD_CALL_FULL)\n记录 dirty_before = server.dirty
    Cmd->>Cmd: setCommand(c)\n→ setGenericCommand()\n→ setKey() + server.dirty++
    Cmd->>Cmd: dirty_delta = server.dirty - dirty_before\n= 1（本次修改了1个key）
    Cmd->>Cmd: alsoPropagate(dbid, argv, argc, AOF|REPL)\n命令入队 server.also_propagate

    Note over Net,Slave: 阶段四：响应写入（addReply, networking.c:438）
    Cmd->>IO: addReply(c, shared.ok)\n写入 "+OK\r\n" 到 c->buf 或 c->reply 链表
    Note right of IO: _prepareClientToWrite():\n若无待发数据，加入 pending_write_queue\n等待 beforeSleep() 统一发送

    Note over Net,Slave: 阶段五：传播（propagatePendingCommands, server.c）
    Cmd->>Cmd: afterCommand(c)\n→ propagatePendingCommands()
    Cmd->>AOF: feedAppendOnlyFile(dbid, argv, argc)\n将 SET foo bar 序列化为 RESP 格式\n追加到 server.aof_buf (SDS)
    Cmd->>Repl: replicationFeedSlaves(slaves, dbid, argv, argc)\n将 SET foo bar 写入 replBufBlock 链表

    Note over Net,Slave: 阶段六：AOF 刷盘（flushAppendOnlyFile, aof.c:1062）
    AOF->>Disk: beforeSleep() → flushAppendOnlyFile()\naofWrite(fd, aof_buf, len) 系统调用 write()\n根据 appendfsync 策略决定是否 fsync()

    Note over Net,Slave: 阶段七：响应发送（writeToClient, networking.c:2116）
    IO->>Net: beforeSleep() → handleClientsWithPendingWrites()\n→ writeToClient(c, 1)\n→ connWrite() 系统调用发送 "+OK\r\n"

    Note over Net,Slave: 阶段八：复制发送（writeToClient slave 路径）
    Repl->>Slave: beforeSleep() → handleClientsWithPendingWrites()\n→ writeToClient(slave_client)\n→ _writeToClientSlave()\n从 ref_repl_buf_node 读取数据发送
```

### 3.2 八个阶段详解

#### 阶段一：网络读取（networking.c:2903）

```c
void readQueryFromClient(connection *conn) {
    client *c = connGetPrivateData(conn);
    size_t readlen = PROTO_IOBUF_LEN;  // ★ 默认读取 16KB

    /* 大参数优化：精确计算剩余字节数，避免多次 read() */
    if (c->reqtype == PROTO_REQ_MULTIBULK && c->bulklen >= PROTO_MBULK_BIG_ARG) {
        ssize_t remaining = (size_t)(c->bulklen+2) - (sdslen(c->querybuf)-c->qb_pos);
        if (remaining > 0) readlen = remaining;  // ★ 精确读取，减少 read() 次数
    }

    /* 可复用查询缓冲区（7.0 新特性）：多个客户端共享同一个 querybuf */
    if (c->querybuf == NULL) {
        if (!thread_reusable_qb_used) {
            c->querybuf = thread_reusable_qb;          // ★ 使用共享缓冲区
            c->io_flags |= CLIENT_IO_REUSABLE_QUERYBUFFER;
            thread_reusable_qb_used = 1;
        } else {
            c->querybuf = sdsnewlen(NULL, PROTO_IOBUF_LEN); // ★ 共享缓冲区已被占用，分配私有缓冲区
        }
    }

    nread = connRead(c->conn, c->querybuf+qblen, readlen); // ★ 系统调用 read()
    sdsIncrLen(c->querybuf, nread);
    // ...
    processInputBuffer(c);  // ★ 读完立即解析
}
```

**设计决策**：
- `PROTO_IOBUF_LEN = 16KB`：一次读取 16KB，减少系统调用次数
- 可复用查询缓冲区（`thread_reusable_qb`）：避免每个客户端都分配独立缓冲区，节省内存

#### 阶段二：RESP 协议解析（networking.c:2459）

```c
int processMultibulkBuffer(client *c) {
    /* 解析 *3\r\n（参数个数行） */
    if (c->multibulklen == 0) {
        serverAssertWithInfo(c, NULL, c->querybuf[c->qb_pos] == '*');
        ok = string2ll(c->querybuf+1+c->qb_pos, newline-(c->querybuf+1+c->qb_pos), &ll);
        c->multibulklen = ll;  // ★ 记录参数个数（SET foo bar → 3）
        c->qb_pos = (newline-c->querybuf)+2;  // ★ 跳过 *3\r\n
    }

    while(c->multibulklen) {
        /* 解析 $3\r\n（参数长度行） */
        if (c->bulklen == -1) {
            ok = string2ll(c->querybuf+1+c->qb_pos, newline-(c->querybuf+1+c->qb_pos), &ll);
            c->bulklen = ll;  // ★ 记录当前参数长度（"SET" → 3）
        }

        /* 解析参数值 */
        if (sdslen(c->querybuf)-c->qb_pos >= (size_t)(c->bulklen+2)) {
            /* 零拷贝优化：直接在 querybuf 上创建 robj，避免内存拷贝 */
            c->argv[c->argc++] = createObject(OBJ_STRING,
                sdsnewlen(c->querybuf+c->qb_pos, c->bulklen));  // ★ 创建 robj
            c->qb_pos += c->bulklen+2;  // ★ 跳过参数值 + \r\n
            c->multibulklen--;
        }
    }
    return C_OK;  // ★ 解析完成，c->argv[] 已填充
}
```

**设计决策**：
- 增量解析：每次 `readQueryFromClient()` 后立即尝试解析，不等待完整命令到达
- 解析结果直接存入 `c->argv[]`，命令执行层直接使用，无需再次解析

#### 阶段三：命令执行（server.c:3347）

```c
void call(client *c, int flags) {
    long long dirty;
    dirty = server.dirty;          // ★ 记录执行前 dirty 值

    /* 执行命令函数（setCommand → setGenericCommand → setKey + server.dirty++） */
    c->cmd->proc(c);               // ★ 实际执行

    dirty = server.dirty - dirty;  // ★ 差值 = 本次修改的 key 数量
    if (dirty < 0) dirty = 0;

    if (flags & CMD_CALL_PROPAGATE) {
        int propagate_flags = PROPAGATE_NONE;
        if (dirty) propagate_flags |= (PROPAGATE_AOF|PROPAGATE_REPL); // ★ dirty>0 才传播
        if (propagate_flags != PROPAGATE_NONE)
            alsoPropagate(c->db->id, c->argv, c->argc, propagate_flags); // ★ 入队
    }
    afterCommand(c);  // ★ 触发 propagatePendingCommands()
}
```

**setGenericCommand 中的 dirty 递增（t_string.c:112）**：

```c
void setGenericCommand(client *c, int flags, robj *key, robj *val, ...) {
    // ... NX/XX 检查 ...
    setKey(c, c->db, key, val, setkey_flags);  // ★ 写入 db->dict
    server.dirty++;                             // ★ 递增全局脏数据计数器
    notifyKeyspaceEvent(NOTIFY_STRING, "set", key, c->db->id); // ★ 发布键空间通知
    // ...
    addReply(c, ok_reply ? ok_reply : shared.ok); // ★ 写入响应 "+OK\r\n"
}
```

#### 阶段四：响应写入（networking.c:438 / networking.c:384）

```c
// networking.c:438
void addReply(client *c, robj *obj) {
    if (_prepareClientToWrite(c) != C_OK) return;  // ★ 检查是否可写

    if (sdsEncodedObject(obj)) {
        _addReplyToBufferOrList(c, obj->ptr, sdslen(obj->ptr));
    }
}

// networking.c:384
void _addReplyToBufferOrList(client *c, const char *s, size_t len) {
    const size_t available = c->buf_usable_size - c->bufpos;

    /* 优先写入固定缓冲区（16KB），避免内存分配 */
    if (listLength(c->reply) < 1) {
        size_t reply_len = len > available ? available : len;
        memcpy(c->buf + c->bufpos, s, reply_len);  // ★ 写入固定缓冲区 c->buf
        c->bufpos += reply_len;
        len -= reply_len;
        s += reply_len;
    }
    /* 固定缓冲区满了，溢出到链表 */
    if (len) {
        _addReplyProtoToList(c, c->reply, s, len);  // ★ 写入 clientReplyBlock 链表
    }
}
```

**_prepareClientToWrite 中的写队列注册（networking.c:272）**：

```c
static inline int _prepareClientToWrite(client *c) {
    // ... 各种 flag 检查 ...

    /* 首次有待发数据时，加入 pending_write_queue */
    if (!clientHasPendingReplies(c) &&
        likely(c->running_tid == IOTHREAD_MAIN_THREAD_ID))
        putClientInPendingWriteQueue(c);  // ★ 加入待写队列，beforeSleep() 统一发送

    return C_OK;
}
```

**设计决策**：
- 两级缓冲区：固定缓冲区（`c->buf`，16KB）+ 动态链表（`c->reply`）
- 固定缓冲区优先：避免内存分配，适合小响应（如 `+OK\r\n`）
- 不在命令执行时立即发送，而是加入 `pending_write_queue`，由 `beforeSleep()` 批量发送，减少系统调用次数

#### 阶段五：AOF 写入（aof.c:1309）

```c
void feedAppendOnlyFile(int dictid, robj **argv, int argc) {
    sds buf = sdsempty();

    /* 如果当前 DB 与上次不同，先写入 SELECT 命令 */
    if (dictid != server.aof_selected_db) {
        buf = sdscatprintf(buf, "*2\r\n$6\r\nSELECT\r\n$%lu\r\n%d\r\n", ...);
        server.aof_selected_db = dictid;  // ★ 更新当前 DB 记录
    }

    /* 将命令序列化为 RESP 格式 */
    buf = catAppendOnlyGenericCommand(buf, argc, argv);
    // SET foo bar → "*3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$3\r\nbar\r\n"

    /* 追加到 AOF 缓冲区 */
    if (server.aof_state == AOF_ON || ...) {
        server.aof_buf = sdscatlen(server.aof_buf, buf, sdslen(buf)); // ★ 追加到 aof_buf
    }
    sdsfree(buf);  // ★ 释放临时 buf，aof_buf 已保存副本
}
```

**设计决策**：
- 不直接写磁盘，先写 `server.aof_buf`（SDS 缓冲区），由 `beforeSleep()` 统一刷盘
- 这样可以将多条命令合并成一次 `write()` 系统调用，减少 IO 次数

#### 阶段六：AOF 刷盘（aof.c:1062）

```c
void flushAppendOnlyFile(int force) {
    if (sdslen(server.aof_buf) == 0) {
        /* 缓冲区为空但 everysec 模式下可能需要补 fsync */
        if (server.aof_fsync == AOF_FSYNC_EVERYSEC && ...) goto try_fsync;
        return;
    }

    /* everysec 模式：如果后台 fsync 还在进行，最多等待 2 秒 */
    if (server.aof_fsync == AOF_FSYNC_EVERYSEC && !force) {
        if (sync_in_progress) {
            if (server.unixtime - server.aof_flush_postponed_start < 2) return; // ★ 最多推迟 2 秒
            server.aof_delayed_fsync++;  // ★ 超过 2 秒强制写入，记录延迟次数
        }
    }

    /* 系统调用 write()：将 aof_buf 写入内核页缓存 */
    nwritten = aofWrite(server.aof_fd, server.aof_buf, sdslen(server.aof_buf)); // ★ write()

try_fsync:
    /* 根据 appendfsync 策略决定是否 fsync() */
    if (server.aof_fsync == AOF_FSYNC_ALWAYS) {
        redis_fsync(server.aof_fd);  // ★ always：每次都 fsync，最安全但最慢
    } else if (server.aof_fsync == AOF_FSYNC_EVERYSEC &&
               server.unixtime > server.aof_last_fsync) {
        if (!sync_in_progress)
            aof_background_fsync(server.aof_fd); // ★ everysec：后台线程 fsync，每秒一次
        // no：不 fsync，依赖 OS 刷盘
    }
}
```

**三种 appendfsync 策略对比**：

| 策略 | write() | fsync() | 数据安全 | 性能 |
|------|---------|---------|---------|------|
| `always` | 每次命令 | 每次命令（同步） | 最安全（最多丢 0 条） | 最慢 |
| `everysec` | 每次事件循环 | 每秒一次（后台线程） | 较安全（最多丢 1 秒数据） | 较快 |
| `no` | 每次事件循环 | 不调用（OS 决定） | 最不安全 | 最快 |

#### 阶段七：复制缓冲区写入（replication.c:323）

```c
void feedReplicationBuffer(char *s, size_t len) {
    while(len > 0) {
        listNode *ln = listLast(server.repl_buffer_blocks);
        replBufBlock *tail = ln ? listNodeValue(ln) : NULL;

        /* 优先追加到尾部 block（避免频繁分配） */
        if (tail && tail->size > tail->used) {
            size_t copy = min(tail->size - tail->used, len);
            memcpy(tail->buf + tail->used, s, copy);  // ★ 追加到尾部 block
            tail->used += copy;
            server.master_repl_offset += copy;  // ★ 更新主节点复制偏移量
            s += copy; len -= copy;
        }

        if (len) {
            /* 尾部 block 已满，分配新 block */
            size_t limit = max(server.repl_backlog_size / 16, PROTO_REPLY_CHUNK_BYTES);
            size_t size = min(max(len, PROTO_REPLY_CHUNK_BYTES), limit);
            tail = zmalloc_usable(size + sizeof(replBufBlock), &usable_size);
            tail->size = usable_size - sizeof(replBufBlock);
            tail->refcount = 0;  // ★ 引用计数初始为 0
            tail->repl_offset = server.master_repl_offset + 1;  // ★ 记录起始偏移量
            memcpy(tail->buf, s, copy);
            listAddNodeTail(server.repl_buffer_blocks, tail);  // ★ 加入链表尾部
        }

        /* 更新每个从节点的引用位置 */
        listIter li;
        listRewind(server.slaves, &li);
        while((ln = listNext(&li))) {
            client *slave = ln->value;
            if (!canFeedReplicaReplBuffer(slave)) continue;
            if (slave->ref_repl_buf_node == NULL) {
                slave->ref_repl_buf_node = start_node;  // ★ 从节点指向新 block
                ((replBufBlock *)listNodeValue(start_node))->refcount++;  // ★ 引用计数+1
            }
        }
    }
}
```

**设计决策（Redis 7.0 新架构）**：
- Redis 6.x：每个从节点有独立的输出缓冲区，相同数据被复制 N 份（N = 从节点数量）
- Redis 7.0：所有从节点共享同一个 `replBufBlock` 链表，通过 `ref_repl_buf_node` 指针各自记录读取位置，内存占用从 O(N) 降为 O(1)

#### 阶段八：响应发送（networking.c:2116）

```c
int writeToClient(client *c, int handler_installed) {
    if (unlikely(clientTypeIsSlave(c))) {
        /* 从节点客户端：从 replBufBlock 链表读取数据发送 */
        while(_clientHasPendingRepliesSlave(c)) {
            int ret = _writeToClientSlave(c, &nwritten);  // ★ 从 ref_repl_buf_node 读取
            if (ret == C_ERR) break;
        }
    } else {
        /* 普通客户端：从 c->buf 和 c->reply 链表读取数据发送 */
        while (_clientHasPendingRepliesNonSlave(c)) {
            int ret = _writeToClientNonSlave(c, &nwritten);  // ★ 从 c->buf/c->reply 读取
            if (ret == C_ERR) break;
            /* 单次最多发送 NET_MAX_WRITES_PER_EVENT 字节，避免饥饿其他客户端 */
            if (totwritten > NET_MAX_WRITES_PER_EVENT && is_normal_client) break;
        }
    }
}
```

### 3.3 八个阶段的数据结构流转图

```mermaid
flowchart LR
    subgraph NET["网络层"]
        A["TCP socket\n字节流"]
    end

    subgraph PARSE["解析层"]
        B["c->querybuf\nSDS 缓冲区\n（可复用）"]
        C["c->argv[]\nrobj* 数组\n（解析结果）"]
    end

    subgraph EXEC["执行层"]
        D["db->dict\ndict 哈希表\n（实际存储）"]
        E["server.dirty\nlong long\n（脏数据计数）"]
        F["server.also_propagate\nredisOpArray\n（传播队列）"]
    end

    subgraph RESP["响应层"]
        G["c->buf\n固定缓冲区 16KB"]
        H["c->reply\nclientReplyBlock 链表"]
    end

    subgraph PERSIST["持久化层"]
        I["server.aof_buf\nSDS 缓冲区"]
        J["AOF 文件\n（磁盘）"]
    end

    subgraph REPL["复制层"]
        K["replBufBlock 链表\n（共享复制缓冲区）"]
        L["slave->ref_repl_buf_node\n（从节点读取位置）"]
    end

    A -->|"connRead()\nread() 系统调用"| B
    B -->|"processMultibulkBuffer()\nRESP 解析"| C
    C -->|"setKey()\n写入"| D
    C -->|"server.dirty++\n递增"| E
    E -->|"dirty>0\nalsoPropagate()"| F
    C -->|"addReply()\n写入响应"| G
    G -->|"溢出时"| H
    F -->|"feedAppendOnlyFile()"| I
    I -->|"flushAppendOnlyFile()\nwrite()+fsync()"| J
    F -->|"replicationFeedSlaves()\nfeedReplicationBuffer()"| K
    K -->|"引用"| L
    G -->|"writeToClient()\nwrite() 系统调用"| A
    L -->|"_writeToClientSlave()\nwrite() 系统调用"| A
```

### 3.4 关键时序：同一事件循环内的执行顺序

```mermaid
gantt
    title 一次事件循环内的执行顺序（单条 SET 命令）
    dateFormat X
    axisFormat %s

    section beforeSleep()
    activeExpireCycle(FAST)     :a1, 0, 1
    flushAppendOnlyFile()       :a2, 1, 2
    handleClientsWithPendingWrites() :a3, 2, 3

    section aeProcessEvents()
    epoll_wait()                :b1, 3, 4

    section 读事件处理
    readQueryFromClient()       :c1, 4, 5
    processInputBuffer()        :c2, 5, 6
    processCommand()            :c3, 6, 7
    call() → setCommand()       :c4, 7, 8
    addReply("+OK")             :c5, 8, 9
    propagatePendingCommands()  :c6, 9, 10
    feedAppendOnlyFile()        :c7, 10, 11
    replicationFeedSlaves()     :c8, 11, 12

    section 下一次事件循环 beforeSleep()
    flushAppendOnlyFile()       :d1, 12, 13
    handleClientsWithPendingWrites() :d2, 13, 14
```

**关键时序结论**：
1. `addReply()` 在 `propagatePendingCommands()` **之前**执行：客户端先收到 `+OK`，AOF 和复制是异步的
2. `flushAppendOnlyFile()` 在 `beforeSleep()` 中执行：AOF 落盘发生在**下一次**事件循环开始前，而非命令执行时
3. 从节点收到数据也在 `beforeSleep()` 的 `handleClientsWithPendingWrites()` 中发送：同样是异步的

---

## 视图四：全局模块依赖关系图

```mermaid
classDiagram
    class redisServer {
        +dirty: long long
        +aof_buf: sds
        +also_propagate: redisOpArray
        +aof_state: int
        +slaves: list
    }

    class redisDb {
        +dict: dict*
        +expires: dict*
        +expires_cursor: unsigned long
    }

    class call_flow {
        <<function>>
        +call() server.c
        +alsoPropagate()
        +propagatePendingCommands()
        +propagateNow()
    }

    class expire_flow {
        <<function>>
        +expireIfNeeded() db.c
        +activeExpireCycle() expire.c
        +deleteExpiredKeyAndPropagate()
    }

    class evict_flow {
        <<function>>
        +performEvictions() evict.c
        +dbAsyncDelete()
        +propagateDeletion()
    }

    class aof_flow {
        <<function>>
        +feedAppendOnlyFile() aof.c
        +flushAppendOnlyFile()
        +write() + fsync()
    }

    class repl_flow {
        <<function>>
        +replicationFeedSlaves() replication.c
        +replBufBlock 链表
        +writeToClient()
    }

    redisServer --> redisDb : db[]
    call_flow --> redisServer : dirty++
    call_flow --> redisServer : also_propagate
    expire_flow --> redisDb : expires 字典
    evict_flow --> redisDb : dict 字典
    call_flow --> aof_flow : propagateNow()
    call_flow --> repl_flow : propagateNow()
    expire_flow --> call_flow : propagatePendingCommands()
    evict_flow --> call_flow : propagatePendingCommands()
```

---

## 总结

### 数据流层面

1. **dirty 是命令传播的开关**：`call()` 通过执行前后的 `server.dirty` 差值决定是否传播，而非判断命令类型，这使得"空操作"（如 `SET` 一个已存在的相同值）也能正确跳过传播
2. **`also_propagate` 是传播的缓冲队列**：所有需要传播的命令（包括过期删除、内存淘汰产生的 DEL）都先入队，最后由 `propagatePendingCommands()` 统一处理，保证 AOF 和复制看到的命令序列一致
3. **AOF 和复制在 `propagateNow()` 分叉**：同一个函数同时写 AOF 缓冲区和复制缓冲区，保证两者内容完全一致
4. **SET 命令经历 8 个阶段**：网络读取 → RESP 解析 → 命令执行 → 响应写入 → 传播入队 → AOF 缓冲 → 复制缓冲 → 异步发送。其中阶段 1-5 在同一次事件循环的读事件处理中完成，阶段 6-8 在下一次 `beforeSleep()` 中完成
5. **响应先于 AOF 落盘**：`addReply()` 在 `propagatePendingCommands()` 之前执行，客户端收到 `+OK` 时 AOF 可能还未 fsync，这是 Redis 的性能优先设计（`always` 模式除外）
6. **两级响应缓冲区**：固定缓冲区（`c->buf`，16KB）优先，溢出时使用 `clientReplyBlock` 链表，避免小响应的内存分配开销
7. **复制缓冲区 O(1) 内存（Redis 7.0）**：所有从节点共享同一个 `replBufBlock` 链表，通过 `ref_repl_buf_node` 指针各自记录读取位置，内存占用从 O(N×数据量) 降为 O(数据量)

### 算法层面

1. **三种清理机制互补**：惰性删除（访问时触发）+ 定期删除（定时触发）+ 内存淘汰（内存超限触发），三者共同保证内存不泄漏
2. **从节点不主动删除**：过期 key 在从节点上"逻辑过期"（返回 nil）但不实际删除，等待主节点的 DEL 命令，这是主从一致性的关键设计
3. **传播路径统一**：无论是命令执行、过期删除还是内存淘汰，最终都通过 `propagatePendingCommands()` → `propagateNow()` → `feedAppendOnlyFile()` + `replicationFeedSlaves()` 这条统一路径落地
4. **批量 IO 是性能关键**：`addReply()` 不立即发送，`feedAppendOnlyFile()` 不立即落盘，都是先写缓冲区，由 `beforeSleep()` 统一批量处理，将 N 次系统调用合并为 1 次
5. **可复用查询缓冲区（Redis 7.0）**：`thread_reusable_qb` 让同一线程的多个客户端共享查询缓冲区，减少内存分配，但同一时刻只有一个客户端可以使用

### 跨模块数据结构汇总

| 数据结构 | 所属模块 | 生命周期 | 跨模块作用 |
|---------|---------|---------|-----------|
| `c->querybuf` (SDS) | networking | 读事件期间 | 网络层→解析层的字节流载体 |
| `c->argv[]` (robj*[]) | networking | 命令执行期间 | 解析层→执行层的参数传递 |
| `server.dirty` (long long) | server | 全局持久 | 执行层→传播层的开关信号 |
| `server.also_propagate` (redisOpArray) | server | 命令执行期间 | 传播队列，统一 AOF 和复制 |
| `c->buf` + `c->reply` | networking | 响应发送前 | 执行层→网络层的响应缓冲 |
| `server.aof_buf` (SDS) | aof | beforeSleep 前 | 执行层→磁盘的 AOF 缓冲 |
| `replBufBlock` 链表 | replication | 从节点追上前 | 执行层→从节点的复制缓冲 |
| `db->dict` (dict*) | db | 全局持久 | 实际 KV 存储，所有模块共享 |
| `db->expires` (dict*) | db | 全局持久 | 过期时间存储，expire/evict 共享 |

---

> 📄 **关联文档**：
> - 命令处理：`src/md/server/processCommand-Complete.md`
> - 持久化：`src/md/persistence/Persistence-Complete.md`
> - 主从复制：`src/md/replication/Replication-Complete.md`
> - 过期键处理：`src/md/expire/Expire-Complete.md`
> - 内存淘汰：`src/md/evict/Evict-Complete.md`
> - 网络层：`src/md/networking/Networking-Complete.md`
> - 事件循环：`src/md/ae/aeProcessEvents-Complete.md`
