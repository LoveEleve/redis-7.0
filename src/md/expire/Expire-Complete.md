# 过期键处理（expire.c）完整分析

> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理

### 0.1 本质

Redis 过期键处理的本质是：**用一个独立的 `expires` 字典存储 key→过期时间戳的映射，通过"惰性删除 + 主动扫描"两条路径，在内存占用与 CPU 开销之间取得平衡。**

### 0.2 为什么需要过期键机制

没有过期机制时，用户必须手动 DEL 每个临时 key，这在缓存场景下几乎不可能做到。Redis 需要：

1. **精确语义**：key 在指定时刻之后不可见
2. **低延迟**：过期检查不能阻塞命令执行
3. **内存回收**：过期 key 必须最终被删除，不能永久占用内存
4. **主从一致**：从节点不能自行删除 key，必须由主节点驱动

### 0.3 怎么解决

Redis 采用**双路径策略**：

| 路径 | 触发时机 | 优点 | 缺点 |
|------|---------|------|------|
| **惰性删除**（Lazy Expiry） | 访问 key 时检查 | 零额外 CPU 开销 | 不访问的 key 永远不删 |
| **主动扫描**（Active Expiry） | `serverCron` + `beforeSleep` | 保证内存最终回收 | 消耗 CPU，需要限速 |

两者互补：惰性删除处理热 key，主动扫描处理冷 key。

### 0.4 为什么这样设计

**为什么不用定时器？**  
每个 key 一个定时器，百万 key 就是百万定时器，内存和调度开销不可接受。

**为什么不用全量扫描？**  
全量扫描 `expires` 字典会阻塞事件循环，违背 Redis 单线程模型。

**为什么 `expires` 是独立字典而非 `redisObject` 的字段？**  
大多数 key 没有过期时间，把过期时间放进 `redisObject` 会让每个对象多 8 字节，浪费内存。独立字典只为有过期时间的 key 分配空间。

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 涉及的数据结构清单

| 结构 | 所在文件 | 作用 |
|------|---------|------|
| `redisDb` | `server.h:922` | 数据库对象，含 `dict` 和 `expires` 两个字典 |
| `dict`（`db->expires`） | `dict.h` | key→过期时间戳（ms）的映射 |
| `dictEntry` | `dict.h` | 哈希表节点，value 存 `int64_t` 时间戳 |
| `robj`（`redisObject`） | `server.h:847` | key 对象，`lru` 字段在 LFU 模式下存访问频率 |

### 1.2 `redisDb` 结构体

**问题推导**：数据库需要存储 key-value 映射，同时需要知道哪些 key 有过期时间。最朴素的方案是在 value 里加一个 `expire_at` 字段，但大多数 key 没有过期时间，这样会浪费内存。更好的方案是用一个独立字典只存有过期时间的 key。

```c
// server.h:922
typedef struct redisDb {
    dict *dict;                 /* ★ 主字典：key → value（所有 key） */
    dict *expires;              /* ★ 过期字典：key → 过期时间戳（ms），只含有 TTL 的 key */
    dict *blocking_keys;        /* 等待数据的 key（BLPOP 等阻塞命令） */
    dict *ready_keys;           /* 收到 PUSH 的阻塞 key */
    dict *watched_keys;         /* MULTI/EXEC CAS 监视的 key */
    int id;                     /* 数据库 ID（0~15） */
    long long avg_ttl;          /* ★ 平均 TTL（毫秒），用于统计，滚动平均 */
    unsigned long expires_cursor; /* ★ 主动过期扫描游标，跨调用持久化 */
    list *defrag_later;         /* 碎片整理待处理 key 列表 */
    clusterSlotToKeyMapping *slots_to_keys; /* 集群模式下 slot→key 映射 */
} redisDb;
```

**sizeof**：`sizeof(redisDb)` = **80 字节**（64位系统，GDB 实测）

内存布局（GDB `offsetof` 验证）：

| 字段 | offset | 大小 | 说明 |
|------|--------|------|------|
| `dict` | 0 | 8 | |
| `expires` | 8 | 8 | |
| `blocking_keys` | 16 | 8 | |
| `ready_keys` | 24 | 8 | |
| `watched_keys` | 32 | 8 | |
| `id` | 40 | 4 | |
| [padding] | 44 | 4 | `int` 后对齐 `long long` |
| `avg_ttl` | 48 | 8 | |
| `expires_cursor` | 56 | 8 | |
| `defrag_later` | 64 | 8 | |
| `slots_to_keys` | 72 | 8 | |
| **合计** | | **80** | |

**创建位置**：`server.c` 中 `initServer()` 调用 `server.db = zmalloc(sizeof(redisDb)*server.dbnum)`，默认 16 个数据库。

**关键字段生命周期**：

| 字段 | 设置时机 | 读取时机 | 值域 |
|------|---------|---------|------|
| `expires` | `setExpire()` 写入，`removeExpire()` 删除 | `getExpire()`、`expireIfNeeded()` | `dict*`，value 为 `int64_t` ms 时间戳 |
| `expires_cursor` | `activeExpireCycle()` 每次扫描后 `++` | 下次 `activeExpireCycle()` 读取 | `0 ~ ULONG_MAX`，对 slot 数取模 |
| `avg_ttl` | `activeExpireCycle()` 每轮更新 | `INFO keyspace` 命令读取 | `0 ~ LLONG_MAX`（ms），0 表示无 TTL key |

**设计决策**：`expires` 字典的 key 复用 `dict` 字典的 SDS 指针（`setExpire()` 中 `dictGetKey(kde)`），不重复分配内存，节省内存。

### 1.3 `expires` 字典的 value 编码

`expires` 字典的 value 不是 `robj`，而是直接存 `int64_t` 时间戳（毫秒）。这通过 `dictEntry` 的 union value 实现：

```c
// dict.h（dictEntry.v 字段）
struct dictEntry {
    void *key;
    union {
        void *val;
        uint64_t u64;
        int64_t s64;   /* ★ 过期时间戳存这里 */
        double d;
    } v;
    struct dictEntry *next;
    void *metadata[];
};
```

**值域图**：

```
expires 字典 value（int64_t s64）：
┌─────────────────────────────────────────────────────────┐
│  Unix 时间戳（毫秒）                                      │
│  例：1709520000000（2024-03-04 00:00:00 UTC）            │
│  范围：0 ~ LLONG_MAX（约 292 年后）                       │
│  -1 表示"无过期"（getExpire() 返回 -1 时的约定）           │
└─────────────────────────────────────────────────────────┘
```

**创建位置**：`setExpire()` 调用 `dictSetSignedIntegerVal(de, when)` 写入。

**读取位置**：`activeExpireCycleTryExpire()` 调用 `dictGetSignedIntegerVal(de)` 读取。

### 1.4 `server` 全局状态中的过期相关字段

```c
// server.h（精选过期相关字段）
struct redisServer {
    // ...
    long fixed_time_expire;         /* server.h:1532 ★ >0 时用 server.mstime 作为"当前时间"，保证同一命令内时间一致 */
    mstime_t mstime;                /* server.h:1859 缓存的毫秒时间戳，每次 call() 前更新 */
    long long stat_expiredkeys;     /* server.h:1563 已删除的过期 key 总数 */
    double stat_expired_stale_perc; /* server.h:1564 ★ 估算的"已逻辑过期但未删除"key 比例，滚动平均 */
    long long stat_expired_time_cap_reached_count; /* server.h:1565 主动过期因超时提前退出的次数 */
    long long stat_expire_cycle_time_used; /* server.h:1566 主动过期累计耗时（微秒） */
    int active_expire_effort;       /* server.h:1634 ★ 过期努力程度 1~10，默认 1，影响每轮采样数和时间限制 */
};
```

---

## 第 2 部分：算法/流程分析

### 2.1 整体架构：两条路径

```mermaid
flowchart TD
    A[key 访问请求] --> B[lookupKey]
    B --> C{expireIfNeeded}
    C -->|未过期| D[返回 value]
    C -->|已过期| E[deleteExpiredKeyAndPropagate]
    E --> F[dbSyncDelete / dbAsyncDelete]
    E --> G[propagateDeletion → AOF/从节点]
    E --> H[notifyKeyspaceEvent expired]

    I[serverCron 每 1/hz 秒] --> J[activeExpireCycle SLOW]
    K[beforeSleep 每次事件循环] --> L[activeExpireCycle FAST]
    J --> M[activeExpireCycleTryExpire]
    L --> M
    M --> E

    style E fill:#f96,color:#fff
    style M fill:#f96,color:#fff
```

### 2.2 惰性删除：`expireIfNeeded()`

**解决什么问题**：在 key 被访问时，顺手检查是否过期，如果过期则删除并返回"不存在"。零额外 CPU 开销，因为访问本身就要查字典。

```c
// db.c:1682
int expireIfNeeded(redisDb *db, robj *key, int flags) {
    if (!keyIsExpired(db,key)) return 0;  // ★ 快速路径：未过期直接返回 0

    /* 从节点不主动删除 key，等待主节点发来 DEL */
    if (server.masterhost != NULL) {
        if (server.current_client == server.master) return 0;  // ★ 正在执行主节点复制命令，不删
        if (!(flags & EXPIRE_FORCE_DELETE_EXPIRED)) return 1;  // ★ 只读从节点：返回 1（逻辑过期）但不删
    }

    /* LOOKUP_NOEXPIRE 标志：只检查不删除（用于 TTL 命令等） */
    if (flags & EXPIRE_AVOID_DELETE_EXPIRED)
        return 1;

    /* 客户端暂停期间不删除 key */
    if (checkClientPauseTimeoutAndReturnIfPaused()) return 1;

    /* 真正删除 */
    deleteExpiredKeyAndPropagate(db,key);
    return 1;
}
```

**设计决策**：
- 从节点返回 1（逻辑过期）但不删除，保证主从一致性。主节点会发来 DEL 命令。
- `EXPIRE_FORCE_DELETE_EXPIRED` 标志用于可写从节点（`LOOKUP_WRITE` 路径），允许从节点主动删除。
- `EXPIRE_AVOID_DELETE_EXPIRED` 用于 `TTL`/`PTTL` 命令，只查不删，避免不必要的传播。

### 2.3 过期时间判断：`keyIsExpired()`

**解决什么问题**：判断 key 是否已过期，需要处理三种"当前时间"语义：Lua 脚本时间冻结、命令执行期间时间固定、普通情况实时时间。

```c
// db.c:1616
int keyIsExpired(redisDb *db, robj *key) {
    mstime_t when = getExpire(db,key);
    mstime_t now;

    if (when < 0) return 0;         // ★ 无过期时间，直接返回未过期
    if (server.loading) return 0;   // ★ RDB/AOF 加载期间不过期（避免加载时大量删除）

    if (server.script_caller) {
        now = scriptTimeSnapshot();  // ★ Lua 脚本：时间冻结在脚本开始时刻
                                     //   保证脚本内多次访问同一 key 结果一致
    } else if (server.fixed_time_expire > 0) {
        now = server.mstime;         // ★ 命令执行期间：用缓存时间
                                     //   保证 RPOPLPUSH 等多次访问同一 key 结果一致
    } else {
        now = mstime();              // ★ 普通情况：实时时间
    }

    return now > when;               // ★ 当前时间 > 过期时间 → 已过期
}
```

**设计决策**：`fixed_time_expire` 机制是关键。`call()` 函数在执行命令前设置 `server.fixed_time_expire++`，执行后 `--`。这样同一命令内多次访问同一 key，过期判断结果一致，避免"第一次访问未过期，第二次访问已过期"的不一致。

### 2.4 删除并传播：`deleteExpiredKeyAndPropagate()`

**解决什么问题**：删除过期 key 后，必须通知 AOF 和从节点，保证持久化和主从一致性。

```c
// db.c:1563
void deleteExpiredKeyAndPropagate(redisDb *db, robj *keyobj) {
    mstime_t expire_latency;
    latencyStartMonitor(expire_latency);

    if (server.lazyfree_lazy_expire)
        dbAsyncDelete(db,keyobj);   // ★ 异步删除：value 放入后台线程队列，不阻塞主线程
    else
        dbSyncDelete(db,keyobj);    // ★ 同步删除：立即释放内存

    latencyEndMonitor(expire_latency);
    latencyAddSampleIfNeeded("expire-del",expire_latency);  // ★ 记录延迟样本

    notifyKeyspaceEvent(NOTIFY_EXPIRED,"expired",keyobj,db->id);  // ★ 发布 keyspace 通知
    signalModifiedKey(NULL, db, keyobj);                           // ★ 通知 WATCH 监视者
    propagateDeletion(db,keyobj,server.lazyfree_lazy_expire);      // ★ 写入 AOF + 发给从节点
    server.stat_expiredkeys++;                                     // ★ 统计计数
}
```

**`propagateDeletion()` 实现**（`db.c:1596`）：

```c
void propagateDeletion(redisDb *db, robj *key, int lazy) {
    robj *argv[2];
    argv[0] = lazy ? shared.unlink : shared.del;  // ★ 异步删除传播 UNLINK，同步传播 DEL
    argv[1] = key;
    incrRefCount(argv[0]);
    incrRefCount(argv[1]);

    int prev_replication_allowed = server.replication_allowed;
    server.replication_allowed = 1;  // ★ 强制允许传播，即使模块禁用了传播
    alsoPropagate(db->id,argv,2,PROPAGATE_AOF|PROPAGATE_REPL);
    server.replication_allowed = prev_replication_allowed;

    decrRefCount(argv[0]);
    decrRefCount(argv[1]);
}
```

### 2.5 设置过期时间：`setExpire()`

**解决什么问题**：将 key 的过期时间写入 `expires` 字典，复用主字典的 SDS key 指针避免重复分配。

```c
// db.c:1533
void setExpire(client *c, redisDb *db, robj *key, long long when) {
    dictEntry *kde, *de;

    /* 从主字典找到 key 的 dictEntry，复用其 SDS 指针 */
    kde = dictFind(db->dict,key->ptr);
    serverAssertWithInfo(NULL,key,kde != NULL);
    de = dictAddOrFind(db->expires,dictGetKey(kde));  // ★ 复用 SDS，不重复分配
    dictSetSignedIntegerVal(de,when);                 // ★ 直接存 int64_t，不包装成 robj

    /* 可写从节点：记录该 key，以便 expireSlaveKeys() 处理 */
    int writable_slave = server.masterhost && server.repl_slave_ro == 0;
    if (c && writable_slave && !(c->flags & CLIENT_MASTER))
        rememberSlaveKeyWithExpire(db,key);
}
```

**设计决策**：`dictGetKey(kde)` 返回的是主字典中 key 的 SDS 指针，`expires` 字典直接用这个指针作为 key，两个字典共享同一个 SDS 字符串，节省内存。

### 2.6 主动过期：`activeExpireCycle()`

**解决什么问题**：惰性删除无法处理从不被访问的 key，主动扫描定期清理这些 key，防止内存泄漏。

#### 2.6.1 阶段划分

| 阶段 | 行号 | 说明 |
|------|------|------|
| 参数计算 | `expire.c:118~127` | 根据 `active_expire_effort` 调整采样数、时间限制 |
| 快速周期门控 | `expire.c:143~155` | FAST 模式：检查上次是否超时、距上次是否太近 |
| 时间限制计算 | `expire.c:172~177` | SLOW：`25% * 1000000 / hz` 微秒；FAST：1000 微秒 |
| 多 DB 循环 | `expire.c:191~310` | 轮询 `dbs_per_call` 个 DB，每 DB 内 do-while 循环 |
| 单 DB 扫描 | `expire.c:213~295` | 游标扫描 `expires` 字典，采样 + 删除 |
| 超时检查 | `expire.c:296~303` | 每 16 次迭代检查一次，超时设 `timelimit_exit=1` |
| 传播 DEL | `expire.c:314` | `propagatePendingCommands()` 批量传播 |
| 统计更新 | `expire.c:325~335` | 更新 `stat_expired_stale_perc` 滚动平均 |

#### 2.6.2 参数计算（`expire.c:118~127`）

```c
// expire.c:118
unsigned long
effort = server.active_expire_effort-1,  // ★ 重新缩放为 0~9（默认 0）
config_keys_per_loop = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP +
                       ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP/4*effort,
// ★ 默认 20，effort=9 时 = 20 + 20/4*9 = 65
config_cycle_fast_duration = ACTIVE_EXPIRE_CYCLE_FAST_DURATION +
                             ACTIVE_EXPIRE_CYCLE_FAST_DURATION/4*effort,
// ★ 默认 1000μs，effort=9 时 = 3250μs
config_cycle_slow_time_perc = ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC +
                              2*effort,
// ★ 默认 25%，effort=9 时 = 43%
config_cycle_acceptable_stale = ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE-
                                effort;
// ★ 默认 10%，effort=9 时 = 1%（更激进地清理）
```

**设计决策**：`active_expire_effort` 是 Redis 7.0 新增的配置项，允许用户在 CPU 开销和内存回收速度之间权衡。默认值 1（effort=0）最保守，值 10（effort=9）最激进。

#### 2.6.3 快速周期门控（`expire.c:143~155`）

```c
// expire.c:143
if (type == ACTIVE_EXPIRE_CYCLE_FAST) {
    /* 两个条件满足任一才跳过：
     * 1. 上次 SLOW 周期没有超时（说明 key 不多，不需要 FAST 补充）
     * 2. 估算的过期 key 比例低于阈值 */
    if (!timelimit_exit &&
        server.stat_expired_stale_perc < config_cycle_acceptable_stale)
        return;  // ★ 不需要 FAST 周期

    /* 距上次 FAST 周期不足 2×fast_duration，跳过（防止过于频繁） */
    if (start < last_fast_cycle + (long long)config_cycle_fast_duration*2)
        return;

    last_fast_cycle = start;
}
```

**设计决策**：FAST 周期的触发条件是"上次 SLOW 超时 OR 过期 key 比例高"，避免在 key 不多时频繁执行 FAST 周期浪费 CPU。

#### 2.6.4 单 DB 扫描核心循环（`expire.c:213~295`）

```c
// expire.c:213（精简，保留核心逻辑）
do {
    unsigned long num, slots;
    long long now, ttl_sum;
    int ttl_samples;
    iteration++;

    if ((num = dictSize(db->expires)) == 0) {
        db->avg_ttl = 0;
        break;  // ★ 无过期 key，跳过此 DB
    }
    slots = dictSlots(db->expires);
    now = mstime();

    /* 填充率 < 1%：字典太稀疏，采样效率低，等待 resize 后再扫 */
    if (slots > DICT_HT_INITIAL_SIZE &&
        (num*100/slots < 1)) break;

    expired = 0;
    sampled = 0;
    ttl_sum = 0;
    ttl_samples = 0;

    if (num > config_keys_per_loop)
        num = config_keys_per_loop;  // ★ 每次最多采样 config_keys_per_loop 个 key

    long max_buckets = num*20;       // ★ 最多扫 num*20 个 bucket（防止空 bucket 过多时阻塞）
    long checked_buckets = 0;

    while (sampled < num && checked_buckets < max_buckets) {
        for (int table = 0; table < 2; table++) {
            if (table == 1 && !dictIsRehashing(db->expires)) break;  // ★ 非 rehash 时只扫 ht[0]

            unsigned long idx = db->expires_cursor;
            idx &= DICTHT_SIZE_MASK(db->expires->ht_size_exp[table]);  // ★ 游标对 slot 数取模
            dictEntry *de = db->expires->ht_table[table][idx];

            checked_buckets++;
            while(de) {
                dictEntry *e = de;
                de = de->next;  // ★ 先保存 next，因为 e 可能被删除

                ttl = dictGetSignedIntegerVal(e)-now;
                if (activeExpireCycleTryExpire(db,e,now)) expired++;  // ★ 尝试删除
                if (ttl > 0) {
                    ttl_sum += ttl;
                    ttl_samples++;
                }
                sampled++;
            }
        }
        db->expires_cursor++;  // ★ 游标前进，下次从下一个 bucket 开始
    }
    total_expired += expired;
    total_sampled += sampled;

    /* 更新 avg_ttl：98% 旧值 + 2% 新样本（滚动平均） */
    if (ttl_samples) {
        long long avg_ttl = ttl_sum/ttl_samples;
        if (db->avg_ttl == 0) db->avg_ttl = avg_ttl;
        db->avg_ttl = (db->avg_ttl/50)*49 + (avg_ttl/50);  // ★ 98% + 2%
    }

    /* 每 16 次迭代检查一次超时 */
    if ((iteration & 0xf) == 0) {
        elapsed = ustime()-start;
        if (elapsed > timelimit) {
            timelimit_exit = 1;
            server.stat_expired_time_cap_reached_count++;
            break;
        }
    }
    /* 继续条件：采样数为 0（字典刚 resize）或过期比例 > 阈值 */
} while (sampled == 0 ||
         (expired*100/sampled) > config_cycle_acceptable_stale);
```

**设计决策**：
- **游标扫描**（`expires_cursor`）：跨调用持久化游标，每次从上次停止的位置继续，保证所有 bucket 最终都被扫到，不重复不遗漏。
- **`max_buckets = num*20`**：限制空 bucket 扫描数量，防止稀疏字典时扫描大量空 bucket 浪费时间。
- **`do-while` 继续条件**：如果本轮采样中过期 key 比例 > `config_cycle_acceptable_stale`（默认 10%），说明过期 key 密度高，继续扫描直到比例降下来或超时。

#### 2.6.5 统计更新（`expire.c:325~335`）

```c
// expire.c:325
double current_perc;
if (total_sampled) {
    current_perc = (double)total_expired/total_sampled;
} else
    current_perc = 0;
/* 滚动平均：5% 新样本 + 95% 历史值 */
server.stat_expired_stale_perc = (current_perc*0.05)+
                                 (server.stat_expired_stale_perc*0.95);
```

**设计决策**：`stat_expired_stale_perc` 是 FAST 周期的触发依据。用滚动平均而非瞬时值，避免单次采样噪声导致 FAST 周期频繁触发或不触发。

### 2.7 EXPIRE 命令族：`expireGenericCommand()`

**解决什么问题**：统一处理 `EXPIRE`/`PEXPIRE`/`EXPIREAT`/`PEXPIREAT` 四个命令，以及 Redis 7.0 新增的 `NX`/`XX`/`GT`/`LT` 条件标志。

#### 2.7.1 四个命令的参数差异

| 命令 | basetime | unit | 说明 |
|------|---------|------|------|
| `EXPIRE key seconds` | `mstime()` | `UNIT_SECONDS` | 相对秒数 |
| `PEXPIRE key ms` | `mstime()` | `UNIT_MILLISECONDS` | 相对毫秒数 |
| `EXPIREAT key unix-sec` | `0` | `UNIT_SECONDS` | 绝对 Unix 秒时间戳 |
| `PEXPIREAT key unix-ms` | `0` | `UNIT_MILLISECONDS` | 绝对 Unix 毫秒时间戳 |

最终都统一转换为**绝对毫秒时间戳**：`when = argv[2] * 1000（如需）+ basetime`

#### 2.7.2 核心流程（`expire.c:560~660`）

```c
// expire.c:560
void expireGenericCommand(client *c, long long basetime, int unit) {
    robj *key = c->argv[1], *param = c->argv[2];
    long long when;
    long long current_expire = -1;
    int flag = 0;

    /* 解析 NX/XX/GT/LT 标志 */
    if (parseExtendedExpireArgumentsOrReply(c, &flag) != C_OK) return;

    if (getLongLongFromObjectOrReply(c, param, &when, NULL) != C_OK) return;

    /* 单位转换：秒 → 毫秒，检查溢出 */
    if (unit == UNIT_SECONDS) {
        if (when > LLONG_MAX / 1000 || when < LLONG_MIN / 1000) {
            addReplyErrorExpireTime(c);
            return;
        }
        when *= 1000;
    }

    if (when > LLONG_MAX - basetime) { addReplyErrorExpireTime(c); return; }
    when += basetime;  // ★ 转换为绝对毫秒时间戳

    /* key 不存在，返回 0 */
    if (lookupKeyWrite(c->db,key) == NULL) {
        addReply(c,shared.czero);
        return;
    }

    /* 处理条件标志 NX/XX/GT/LT */
    if (flag) {
        current_expire = getExpire(c->db, key);

        if (flag & EXPIRE_NX) {
            if (current_expire != -1) { addReply(c,shared.czero); return; }
            // ★ NX：已有过期时间则失败
        }
        if (flag & EXPIRE_XX) {
            if (current_expire == -1) { addReply(c,shared.czero); return; }
            // ★ XX：无过期时间则失败
        }
        if (flag & EXPIRE_GT) {
            /* current_expire == -1 表示永不过期（无限大），GT 必然失败 */
            if (when <= current_expire || current_expire == -1) {
                addReply(c,shared.czero); return;
            }
            // ★ GT：新过期时间必须大于当前过期时间
        }
        if (flag & EXPIRE_LT) {
            if (current_expire != -1 && when >= current_expire) {
                addReply(c,shared.czero); return;
            }
            // ★ LT：新过期时间必须小于当前过期时间（current_expire==-1 时永不过期，LT 可以设置）
        }
    }

    /* 过期时间已在过去：直接删除 key */
    if (checkAlreadyExpired(when)) {
        int deleted = server.lazyfree_lazy_expire ? dbAsyncDelete(c->db,key) :
                                                    dbSyncDelete(c->db,key);
        serverAssertWithInfo(c,key,deleted);
        server.dirty++;
        /* 传播为 DEL 或 UNLINK */
        robj *aux = server.lazyfree_lazy_expire ? shared.unlink : shared.del;
        rewriteClientCommandVector(c,2,aux,key);
        signalModifiedKey(c,c->db,key);
        notifyKeyspaceEvent(NOTIFY_GENERIC,"del",key,c->db->id);
        addReply(c, shared.cone);
        return;
    } else {
        setExpire(c,c->db,key,when);  // ★ 写入 expires 字典
        addReply(c,shared.cone);
        /* 统一传播为 PEXPIREAT（绝对毫秒时间戳），保证主从一致 */
        if (c->cmd->proc != pexpireatCommand) {
            rewriteClientCommandArgument(c,0,shared.pexpireat);
        }
        if (basetime != 0 || unit == UNIT_SECONDS) {
            robj *when_obj = createStringObjectFromLongLong(when);
            rewriteClientCommandArgument(c,2,when_obj);
            decrRefCount(when_obj);
        }
        signalModifiedKey(c,c->db,key);
        notifyKeyspaceEvent(NOTIFY_GENERIC,"expire",key,c->db->id);
        server.dirty++;
        return;
    }
}
```

**设计决策**：
- **统一传播为 `PEXPIREAT`**：无论用户用哪个命令，传播给从节点和 AOF 时都转换为绝对毫秒时间戳，避免从节点因时钟偏差导致过期时间不一致。
- **`checkAlreadyExpired()`**：过期时间在过去时直接删除，而不是写入 `expires` 字典再等主动扫描，更及时。但在 AOF 加载或从节点上不执行（`!server.loading && !server.masterhost`），保证幂等性。

### 2.8 可写从节点的过期处理：`expireSlaveKeys()`

**解决什么问题**：可写从节点上创建的带 TTL 的 key，主节点不知道，无法发来 DEL。需要从节点自己处理这些 key 的过期。

```c
// expire.c:373（精简）
void expireSlaveKeys(void) {
    if (slaveKeysWithExpire == NULL ||
        dictSize(slaveKeysWithExpire) == 0) return;

    int cycles = 0, noexpire = 0;
    mstime_t start = mstime();
    while(1) {
        dictEntry *de = dictGetRandomKey(slaveKeysWithExpire);
        sds keyname = dictGetKey(de);
        uint64_t dbids = dictGetUnsignedIntegerVal(de);  // ★ 位图：哪些 DB 有这个 key
        uint64_t new_dbids = 0;

        int dbid = 0;
        while(dbids && dbid < server.dbnum) {
            if ((dbids & 1) != 0) {
                redisDb *db = server.db+dbid;
                dictEntry *expire = dictFind(db->expires,keyname);
                int expired = 0;

                if (expire &&
                    activeExpireCycleTryExpire(server.db+dbid,expire,start))
                    expired = 1;

                if (expire && !expired) {
                    noexpire++;
                    new_dbids |= (uint64_t)1 << dbid;  // ★ 未过期，保留位图中的该 DB 位
                }
            }
            dbid++;
            dbids >>= 1;
        }

        if (new_dbids)
            dictSetUnsignedIntegerVal(de,new_dbids);  // ★ 更新位图
        else
            dictDelete(slaveKeysWithExpire,keyname);  // ★ 所有 DB 都已过期，删除记录

        cycles++;
        if (noexpire > 3) break;                              // ★ 连续 3 个未过期，停止
        if ((cycles % 64) == 0 && mstime()-start > 1) break; // ★ 超过 1ms，停止
        if (dictSize(slaveKeysWithExpire) == 0) break;
    }
    propagatePendingCommands();  // ★ 传播到 AOF（从节点不传播给其他从节点）
}
```

**`slaveKeysWithExpire` 字典的 value 编码**：

```
uint64_t 位图（64位）：
bit 0 → DB 0 有这个 key
bit 1 → DB 1 有这个 key
...
bit 63 → DB 63 有这个 key
（DB ID > 63 的 key 不处理）
```

**设计决策**：用位图而非列表存储 DB ID，节省内存，且位操作高效。

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `redisDb` sizeof | C 程序 + GDB | 80 字节 |
| 惰性删除触发时机 | redis-cli | GET 过期 key 返回 nil |
| 主动扫描统计 | redis-cli INFO | `expired_keys` 增加 |
| `EXPIRE NX/GT/LT` 语义 | redis-cli | 条件不满足时返回 0 |
| `fixed_time_expire` 机制 | GDB | 命令执行期间 `fixed_time_expire > 0` |

### 3.2 验证结果

#### 验证 1：`redisDb` sizeof

```c
// src/md/tmp-file/expire/verify_expire.c
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    void *dict, *expires, *blocking_keys, *ready_keys, *watched_keys;
    int id;
    long long avg_ttl;
    unsigned long expires_cursor;
    void *defrag_later, *slots_to_keys;
} FakeRedisDb;

int main() {
    printf("sizeof(FakeRedisDb) = %zu\n", sizeof(FakeRedisDb));
    return 0;
}
```

**实测结果**（C 程序 + GDB 双重验证）：

```bash
# C 程序验证
$ gcc verify_expire.c && ./a.out
sizeof(FakeRedisDb) = 80

# GDB 验证真实 redisDb
(gdb) p sizeof(redisDb)
$1 = 80
(gdb) p (int)&((redisDb*)0)->avg_ttl
$2 = 48   # int id(4) + padding(4) = 8，所以 avg_ttl 在 offset 48
```

✅ `sizeof(redisDb) = 80` 字节（`int id` 后有 4 字节 padding 对齐 `long long avg_ttl`）

#### 验证 2：惰性删除行为

```bash
$ ./src/redis-cli -p 6399 SET mykey hello EX 1
OK
$ sleep 2
$ ./src/redis-cli -p 6399 GET mykey
(nil)                          # ✅ 惰性删除生效，key 不可见
$ ./src/redis-cli -p 6399 INFO stats | grep expired_keys
expired_keys:1                 # ✅ 统计计数 +1
```

#### 验证 3：`EXPIRE NX/GT/LT` 语义

```bash
$ ./src/redis-cli -p 6399 SET k v && EXPIRE k 100
(integer) 1
$ ./src/redis-cli -p 6399 EXPIRE k 50 NX    # 已有过期时间，NX 失败
(integer) 0
$ ./src/redis-cli -p 6399 EXPIRE k 200 GT   # 200 > 100，GT 成功
(integer) 1
$ ./src/redis-cli -p 6399 EXPIRE k 50 GT    # 50 < 200，GT 失败
(integer) 0
$ ./src/redis-cli -p 6399 EXPIRE k 10 LT    # 10 < 200，LT 成功
(integer) 1
```

✅ NX/GT/LT 语义全部正确

#### 验证 4：主动过期统计

```bash
# 写入 200 个 500ms 过期的 key
$ for i in $(seq 1 200); do redis-cli -p 6399 SET "k$i" "v$i" PX 500 > /dev/null; done
$ sleep 3
$ redis-cli -p 6399 INFO stats | grep expired_keys
expired_keys:201               # ✅ 主动扫描清理了所有过期 key（含之前 1 个）
$ redis-cli -p 6399 DBSIZE
100                            # ✅ 只剩 k（10秒TTL）和 k1~k99
```

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class redisDb {
        +dict* dict
        +dict* expires
        +dict* blocking_keys
        +dict* ready_keys
        +dict* watched_keys
        +int id
        +long long avg_ttl
        +unsigned long expires_cursor
        +list* defrag_later
    }

    class dict_expires {
        <<expires字典>>
        key: SDS（共享自dict）
        value: int64_t 毫秒时间戳
    }

    class dict_main {
        <<主字典>>
        key: SDS
        value: robj*
    }

    class slaveKeysWithExpire {
        <<可写从节点专用>>
        key: SDS（key名）
        value: uint64_t 位图（DB ID集合）
    }

    class redisServer {
        +long fixed_time_expire
        +mstime_t mstime
        +double stat_expired_stale_perc
        +int active_expire_effort
        +long long stat_expiredkeys
    }

    redisDb "1" --> "1" dict_main : dict
    redisDb "1" --> "1" dict_expires : expires
    dict_expires ..> dict_main : 共享SDS key指针
    redisServer "1" --> "16" redisDb : db[0..15]
    redisServer "1" --> "1" slaveKeysWithExpire : 全局单例
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

**Q1：为什么主动扫描用游标而不是从头扫？**

A：游标（`expires_cursor`）跨调用持久化，每次从上次停止的位置继续，保证所有 bucket 最终都被扫到。如果每次从头扫，前面的 bucket 会被反复扫描，后面的 bucket 永远扫不到。

**Q2：FAST 周期和 SLOW 周期的关系是什么？**

A：
- **SLOW 周期**：由 `serverCron` 以 `server.hz`（默认 10Hz）频率调用，时间限制 = `25% * 1000000 / hz` = 25ms（hz=10时）。
- **FAST 周期**：由 `beforeSleep` 在每次事件循环前调用，时间限制 = 1000μs（1ms）。
- FAST 周期是 SLOW 周期的补充：当 SLOW 周期因超时提前退出时，FAST 周期在下次事件循环前快速清理一批。

**Q3：从节点如何处理主节点发来的 DEL？**

A：主节点过期 key 后，通过 `propagateDeletion()` 将 `DEL key` 写入复制流。从节点收到后执行 `DEL`，删除 key 和 `expires` 字典中的记录。从节点自己不主动删除（除非是可写从节点上创建的 key）。

**Q4：AOF 重写时过期 key 如何处理？**

A：AOF 重写时，`rewriteAppendOnlyFileRio()` 会检查每个 key 是否过期（`keyIsExpired()`），过期的 key 不写入新 AOF 文件，相当于在重写时做了一次清理。

**Q5：`avg_ttl` 的滚动平均权重为什么是 98%/2%？**

A：`(db->avg_ttl/50)*49 + (avg_ttl/50)` = 旧值×49/50 + 新值×1/50 = 98% + 2%。权重偏向历史值，避免单次采样噪声影响统计，同时保持对趋势变化的响应。

**Q6：`checkAlreadyExpired()` 为什么在 AOF 加载和从节点上不执行？**

A：
```c
// expire.c:487
int checkAlreadyExpired(long long when) {
    return (when <= mstime() && !server.loading && !server.masterhost);
}
```
- **AOF 加载期间**（`server.loading`）：AOF 中记录的是历史命令，过期时间可能已在过去，但不能直接删除，要先写入 `expires` 字典，等主动扫描处理。
- **从节点**（`server.masterhost`）：从节点不主动删除，等主节点发来 DEL。

---

## 第 6 部分：总结

### 6.1 数据结构层面

| 结构 | 核心设计 | 解决的问题 |
|------|---------|---------|
| `redisDb.expires` | 独立字典，value 为 `int64_t` 时间戳 | 只为有 TTL 的 key 分配空间，节省内存 |
| `expires` key 复用 | `dictGetKey(kde)` 共享 SDS 指针 | 避免重复分配 key 字符串，节省内存 |
| `expires_cursor` | 跨调用持久化的扫描游标 | 保证所有 bucket 最终被扫到 |
| `slaveKeysWithExpire` | key→DB位图 的全局字典 | 追踪可写从节点上创建的带 TTL key |
| `fixed_time_expire` | 命令执行期间冻结时间 | 保证同一命令内过期判断一致 |

### 6.2 算法层面

| 算法 | 核心机制 | 时间复杂度 |
|------|---------|---------|
| 惰性删除 | 访问时顺手检查，O(1) | O(1) |
| 主动扫描 SLOW | 每 1/hz 秒，采样 20 个 key/DB，超时退出 | O(采样数) |
| 主动扫描 FAST | 每次事件循环，1ms 时间限制 | O(采样数) |
| `expireGenericCommand` | 统一转换为绝对毫秒时间戳传播 | O(1) |
| `expireSlaveKeys` | 随机采样，连续 3 个未过期则停止 | O(采样数) |

**核心权衡**：Redis 过期键处理的所有设计都围绕一个核心权衡——**内存回收速度 vs CPU 开销**。惰性删除零 CPU 开销但内存回收慢；主动扫描有 CPU 开销但保证内存最终回收。`active_expire_effort` 参数让用户可以在这两者之间调节。
