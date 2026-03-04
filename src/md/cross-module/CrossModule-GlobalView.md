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
    C --> D["processCommand()\nserver.c:3679\n22项检查链"]
    D --> E["call()\nserver.c:3347"]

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

## 视图三：全局模块依赖关系图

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

### 算法层面

1. **三种清理机制互补**：惰性删除（访问时触发）+ 定期删除（定时触发）+ 内存淘汰（内存超限触发），三者共同保证内存不泄漏
2. **从节点不主动删除**：过期 key 在从节点上"逻辑过期"（返回 nil）但不实际删除，等待主节点的 DEL 命令，这是主从一致性的关键设计
3. **传播路径统一**：无论是命令执行、过期删除还是内存淘汰，最终都通过 `propagatePendingCommands()` → `propagateNow()` → `feedAppendOnlyFile()` + `replicationFeedSlaves()` 这条统一路径落地

---

> 📄 **关联文档**：
> - 命令处理：`src/md/server/processCommand-Complete.md`
> - 持久化：`src/md/persistence/Persistence-Complete.md`
> - 主从复制：`src/md/replication/Replication-Complete.md`
> - 过期键处理：`src/md/expire/Expire-Complete.md`
> - 内存淘汰：`src/md/evict/Evict-Complete.md`
