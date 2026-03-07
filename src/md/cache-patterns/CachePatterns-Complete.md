# 缓存三大问题 + 分布式锁进阶完整分析

> **方法论**：程序 = 数据结构 + 算法
>
> **源码文件**：`src/t_string.c`、`src/expire.c`、`src/db.c`、`src/evict.c`
>
> **核心函数**：`setGenericCommand()`、`expireIfNeeded()`、`activeExpireCycle()`、`lookupKey()`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么

**缓存三大问题**的本质是：在 Redis 作为缓存层时，由于缓存与数据库之间的**不一致性**（缓存未命中、缓存失效、缓存数据不存在）导致的三类系统性风险：

| 问题 | 本质 | 触发条件 |
|------|------|---------|
| **缓存穿透** | 查询不存在的 key，每次都打到 DB | 恶意请求 / 业务 bug |
| **缓存击穿** | 热点 key 过期瞬间，大量并发打到 DB | 热点 key + 过期时间 |
| **缓存雪崩** | 大量 key 同时过期，DB 被压垮 | 批量设置相同 TTL |

**分布式锁**的本质是：在分布式系统中，用 Redis 的**原子操作**（`SET NX PX`）实现跨进程的互斥访问，解决缓存击穿中的"只允许一个请求重建缓存"问题。

### 0.2 为什么需要它

**没有缓存层时**：每个请求直接打到 DB，DB 能承受的 QPS 有限（通常 MySQL 单机 ~1000 QPS），高并发下 DB 成为瓶颈。

**有缓存层但没有保护机制时**：
- 缓存穿透：攻击者用不存在的 key 绕过缓存，直接打垮 DB
- 缓存击穿：热点 key 过期的瞬间，N 个并发请求同时 miss，同时查 DB，DB 瞬间压力 ×N
- 缓存雪崩：批量导入数据时设置相同 TTL，到期时大量 key 同时失效，DB 被压垮

### 0.3 怎么解决的

| 问题 | 解决方案 | Redis 源码支撑 |
|------|---------|--------------|
| 缓存穿透 | 缓存空值 / 布隆过滤器 | `SET key "" EX 60`（`setGenericCommand` + `OBJ_EX`） |
| 缓存击穿 | 分布式锁 / 逻辑过期 | `SET lock_key uuid NX PX 30000`（`OBJ_SET_NX + OBJ_PX`） |
| 缓存雪崩 | TTL 加随机抖动 / 永不过期 | `setExpire` 设置随机化过期时间 |
| 分布式锁获取 | `SET NX PX`（原子操作） | `setGenericCommand` 中 `OBJ_SET_NX` 分支 |
| 分布式锁释放 | Lua 脚本（判断+删除原子化） | `EVAL "if redis.call('get',KEYS[1])==ARGV[1] then return redis.call('del',KEYS[1]) else return 0 end"` |

### 0.4 为什么这样设计

| 设计决策 | 原因 |
|---------|------|
| `SET NX PX` 合并为一条命令 | 分开执行 `SETNX` + `EXPIRE` 不是原子的，进程崩溃在两条命令之间会导致锁永不释放 |
| 锁值用 UUID 而非固定值 | 防止误删：A 持有锁，A 超时，B 获取锁，A 恢复后用固定值删掉了 B 的锁 |
| 释放锁用 Lua 脚本 | `GET` + `DEL` 不是原子的，中间可能被其他客户端抢占 |
| 缓存空值设短 TTL（如 60s） | 防止空值长期占用内存；如果 DB 后来插入了该 key，短 TTL 保证缓存很快更新 |
| TTL 加随机抖动（如 ±10%） | 打散过期时间，避免大量 key 同时失效 |
| 逻辑过期（不设 TTL，value 中存过期时间） | 彻底避免缓存击穿：key 永不从 Redis 消失，过期时异步重建，读请求返回旧值 |

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

本文分析 Redis 7.0 中支撑缓存三大问题解决方案的底层机制：

1. **`SET NX/XX/EX/PX` 的原子性**：`setGenericCommand` 如何在单次调用中完成"条件判断 + 写入 + 设置过期"
2. **过期键的两种删除机制**：惰性删除（`expireIfNeeded`）和主动删除（`activeExpireCycle`）
3. **分布式锁的正确实现**：`SET NX PX` + UUID + Lua 释放锁的完整链路

### 1.2 入口与调用链

```mermaid
graph TD
    subgraph 缓存穿透防护
        A1[SET key empty_val EX 60] --> B1[setGenericCommand<br/>t_string.c:84]
        B1 --> C1[setKey → db->dict]
        B1 --> C2[setExpire → db->expires]
    end

    subgraph 分布式锁获取
        A2[SET lock uuid NX PX 30000] --> B2[setGenericCommand<br/>flags=OBJ_SET_NX|OBJ_PX]
        B2 --> D1{lookupKeyWrite<br/>key存在?}
        D1 -->|存在| D2[返回nil 获锁失败]
        D1 -->|不存在| D3[setKey + setExpire<br/>获锁成功]
    end

    subgraph 惰性删除
        A3[GET/SET等命令] --> B3[lookupKey<br/>db.c:88]
        B3 --> E1[expireIfNeeded<br/>db.c:1682]
        E1 --> E2{keyIsExpired?}
        E2 -->|否| E3[返回val]
        E2 -->|是| E4[deleteExpiredKeyAndPropagate]
        E4 --> E5[dbAsyncDelete/dbSyncDelete]
        E4 --> E6[propagateDeletion→AOF/Replica]
    end

    subgraph 主动删除
        A4[serverCron/beforeSleep] --> B4[activeExpireCycle<br/>expire.c:107]
        B4 --> F1{FAST or SLOW?}
        F1 -->|FAST| F2[timelimit=1000μs<br/>beforeSleep调用]
        F1 -->|SLOW| F3[timelimit=25%×1s/hz<br/>serverCron调用]
        F2 --> F4[随机采样20个key<br/>检查并删除过期key]
        F3 --> F4
        F4 --> F5{expired/sampled > 10%?}
        F5 -->|是| F4
        F5 -->|否| F6[退出当前DB循环]
    end

    subgraph 分布式锁释放
        A5[EVAL Lua脚本] --> B5[GET lock_key]
        B5 --> G1{value == uuid?}
        G1 -->|是| G2[DEL lock_key]
        G1 -->|否| G3[return 0 不删除]
    end
```

### 1.3 阶段划分

| 阶段 | 函数 | 说明 |
|------|------|------|
| 1. 命令解析 | `parseExtendedStringArgumentsOrReply` | 解析 NX/XX/EX/PX/EXAT/PXAT/GET/KEEPTTL 等选项 |
| 2. 条件判断 | `setGenericCommand` 中 `lookupKeyWrite` | NX/XX 条件检查 |
| 3. 写入 | `setKey` → `db->dict` | 写入主键空间 |
| 4. 设置过期 | `setExpire` → `db->expires` | 写入过期字典 |
| 5. 惰性删除 | `expireIfNeeded` | 每次 key 访问时触发 |
| 6. 主动删除 | `activeExpireCycle` | serverCron + beforeSleep 触发 |

### 1.4 涉及的数据结构清单

| # | 结构/字段 | 位置 | 说明 |
|---|---------|------|------|
| 1 | `redisDb.dict` | `server.h:920` | 主键空间（key→value） |
| 2 | `redisDb.expires` | `server.h:921` | 过期字典（key→过期时间戳ms） |
| 3 | `redisDb.expires_cursor` | `server.h:929` | 主动过期扫描游标 |
| 4 | `redisDb.avg_ttl` | `server.h:930` | 平均 TTL 统计（用于 INFO） |
| 5 | `OBJ_SET_NX` 等 flags | `t_string.c:68~76` | SET 命令选项位掩码 |
| 6 | `EXPIRE_NX/XX/GT/LT` flags | `expire.c:338~341` | EXPIRE 命令选项位掩码 |
| 7 | `EXPIRE_FORCE_DELETE_EXPIRED` | `db.c:45` | 强制删除过期 key（写操作用） |
| 8 | `EXPIRE_AVOID_DELETE_EXPIRED` | `db.c:46` | 避免删除过期 key（只检查） |
| 9 | `server.stat_expiredkeys` | `server.h:1568` | 累计过期删除 key 数 |
| 10 | `server.stat_expired_stale_perc` | `server.h:1569` | 估算的过期 key 比例（用于 FAST 模式判断） |
| 11 | `server.active_expire_effort` | `server.h:1648` | 主动过期努力程度（1~10，默认 1） |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 `redisDb.dict` + `redisDb.expires` — 双字典设计

**源码位置**：`server.h:920~921`

```c
typedef struct redisDb {
    dict *dict;                 /* ★ 主键空间：key(SDS) → value(robj*) */
    dict *expires;              /* ★ 过期字典：key(SDS，共享主dict的SDS) → 过期时间戳(long long ms) */
    dict *blocking_keys;        /* Keys with clients waiting for data (BLPOP) */
    dict *ready_keys;           /* Blocked keys that received a PUSH */
    dict *watched_keys;         /* WATCHED keys for MULTI/EXEC CAS */
    int id;                     /* Database ID */
    long long avg_ttl;          /* Average TTL, just for stats */
    unsigned long expires_cursor; /* Cursor of the active expire cycle. */
    list *defrag_later;         /* List of key names to attempt to defrag one by one */
} redisDb;
```

**双字典设计的关键**：

```
db->dict（主键空间）：
┌─────────────────────────────────────────────────────┐
│  "user:1001" → robj{type=OBJ_STRING, ptr="Alice"}   │
│  "lock:order" → robj{type=OBJ_STRING, ptr="uuid-x"} │
│  "cache:empty" → robj{type=OBJ_STRING, ptr=""}      │
└─────────────────────────────────────────────────────┘

db->expires（过期字典）：
┌─────────────────────────────────────────────────────┐
│  "lock:order"  → 1709640000000  (ms时间戳)           │
│  "cache:empty" → 1709639940000  (60s后过期)          │
│  注意：key 是共享 db->dict 中的 SDS 指针，不是副本    │
└─────────────────────────────────────────────────────┘
```

**为什么用两个字典而不是在 value 中存过期时间**：
- 大多数 key 没有过期时间，如果在 value 中存，每个 key 都要多 8 字节
- 两个字典分离，`db->expires` 只存有过期时间的 key，节省内存
- `db->expires` 的 key 共享 `db->dict` 的 SDS 指针（不是副本），节省内存

**`expires` 字典的 value 类型**：`long long`（毫秒时间戳），通过 `dictSetSignedIntegerVal` 直接存在 `dictEntry.v.s64` 中，不需要额外分配内存。

**sizeof**：`sizeof(redisDb) = 112`（8个指针/long long字段 × 8字节 + int id × 4字节 + padding）

### 2.2 SET 命令 flags 位掩码

**源码位置**：`t_string.c:68~76`

```c
#define OBJ_NO_FLAGS  0
#define OBJ_SET_NX   (1<<0)   /* ★ 0x01: SET if Not eXists（key不存在才设置）*/
#define OBJ_SET_XX   (1<<1)   /* ★ 0x02: SET if eXists（key存在才设置）*/
#define OBJ_EX       (1<<2)   /* ★ 0x04: EXpire in seconds */
#define OBJ_PX       (1<<3)   /* ★ 0x08: eXpire in milliseconds */
#define OBJ_KEEPTTL  (1<<4)   /* ★ 0x10: 保留原有 TTL 不变 */
#define OBJ_SET_GET  (1<<5)   /* ★ 0x20: 返回旧值（GET 选项）*/
#define OBJ_EXAT     (1<<6)   /* ★ 0x40: EXpire AT（秒级绝对时间戳）*/
#define OBJ_PXAT     (1<<7)   /* ★ 0x80: eXpire AT（毫秒级绝对时间戳）*/
#define OBJ_PERSIST  (1<<8)   /* ★ 0x100: 移除 TTL（GETEX PERSIST 用）*/
```

**分布式锁使用的 flags 组合**：

| 命令 | flags 组合 | 含义 |
|------|-----------|------|
| `SET lock uuid NX PX 30000` | `OBJ_SET_NX \| OBJ_PX` | key 不存在才设置，30秒后过期 |
| `SET lock uuid XX PX 30000` | `OBJ_SET_XX \| OBJ_PX` | key 存在才更新（续期用） |
| `SET cache "" EX 60` | `OBJ_EX` | 缓存空值，60秒过期 |

**值域图**：
```
flags 位掩码（9位）：
bit8  bit7  bit6  bit5  bit4  bit3  bit2  bit1  bit0
PERSIST PXAT EXAT  GET  KEEPTTL PX   EX   XX   NX

互斥约束（parseExtendedStringArgumentsOrReply 中检查）：
- NX 和 XX 互斥
- EX/PX/EXAT/PXAT/KEEPTTL 互斥（只能选一个过期方式）
- PERSIST 只能用于 GETEX 命令（COMMAND_GET）
```

### 2.3 `activeExpireCycle` 的关键参数

**源码位置**：`expire.c:97~104`

```c
#define ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP 20    /* 每次循环采样的 key 数 */
#define ACTIVE_EXPIRE_CYCLE_FAST_DURATION 1000  /* FAST 模式时间限制：1000μs = 1ms */
#define ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC 25   /* SLOW 模式 CPU 占用上限：25% */
#define ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE 10 /* 可接受的过期 key 比例：10% */
```

**effort 参数对这些值的影响**（`server.active_expire_effort`，默认 1，范围 1~10）：

```c
// expire.c:113~120
effort = server.active_expire_effort - 1,  // 0~9
config_keys_per_loop = 20 + 20/4*effort,   // effort=1: 20, effort=10: 65
config_cycle_fast_duration = 1000 + 1000/4*effort,  // effort=1: 1000μs, effort=10: 3250μs
config_cycle_slow_time_perc = 25 + 2*effort,         // effort=1: 25%, effort=10: 43%
config_cycle_acceptable_stale = 10 - effort,          // effort=1: 10%, effort=10: 1%
```

**两种模式对比**：

| 参数 | FAST 模式 | SLOW 模式 |
|------|---------|---------|
| 触发时机 | `beforeSleep`（每次事件循环） | `serverCron`（每 1/hz 秒） |
| 时间限制 | `config_cycle_fast_duration`（默认 1ms） | `25% × 1s/hz`（hz=100时 2.5ms） |
| 退出条件 | 时间到 OR 过期率 < 10% | 时间到 OR 过期率 < 10% |
| 重复条件 | 上次 SLOW 超时 OR 过期率 > 10% | 每次 serverCron 都执行 |

---

## 第 3 部分：算法/流程分析

### 3.1 `setGenericCommand` — SET 命令的核心实现

**源码位置**：`t_string.c:84`

**解决什么问题**：在单次原子调用中完成"条件判断（NX/XX）+ 写入 + 设置过期时间"，是分布式锁和缓存空值写入的底层支撑。

```c
// t_string.c:84
void setGenericCommand(client *c, int flags, robj *key, robj *val,
                       robj *expire, int unit, robj *ok_reply, robj *abort_reply) {
    long long milliseconds = 0;
    int found = 0;
    int setkey_flags = 0;

    // ★ Step 1: 解析过期时间（EX/PX/EXAT/PXAT → 统一转换为绝对毫秒时间戳）
    if (expire && getExpireMillisecondsOrReply(c, expire, flags, unit, &milliseconds) != C_OK) {
        return;  // ★ 过期时间非法（负数/溢出），直接返回错误
    }

    // ★ Step 2: 如果有 GET 选项，先返回旧值（在写入之前）
    if (flags & OBJ_SET_GET) {
        if (getGenericCommand(c) == C_ERR) return;  // ★ key 类型不是 string，返回错误
    }

    // ★ Step 3: 检查 key 是否存在（用于 NX/XX 判断）
    found = (lookupKeyWrite(c->db, key) != NULL);
    // ★ lookupKeyWrite 会触发惰性删除：如果 key 已过期，found=0

    // ★ Step 4: NX/XX 条件判断
    if ((flags & OBJ_SET_NX && found) ||    // ★ NX 但 key 已存在 → 失败
        (flags & OBJ_SET_XX && !found))     // ★ XX 但 key 不存在 → 失败
    {
        if (!(flags & OBJ_SET_GET)) {
            addReply(c, abort_reply ? abort_reply : shared.null[c->resp]);
            // ★ SETNX 返回 0，SET NX 返回 nil
        }
        return;  // ★ 条件不满足，直接返回，不写入
    }

    // ★ Step 5: 设置写入标志
    setkey_flags |= (flags & OBJ_KEEPTTL) ? SETKEY_KEEPTTL : 0;
    setkey_flags |= found ? SETKEY_ALREADY_EXIST : SETKEY_DOESNT_EXIST;

    // ★ Step 6: 写入主键空间（db->dict）
    setKey(c, c->db, key, val, setkey_flags);
    server.dirty++;  // ★ 标记数据已修改（用于 AOF/RDB 持久化判断）
    notifyKeyspaceEvent(NOTIFY_STRING, "set", key, c->db->id);

    // ★ Step 7: 设置过期时间（db->expires）
    if (expire) {
        setExpire(c, c->db, key, milliseconds);
        // ★ 传播时统一转换为 PXAT（绝对毫秒时间戳），保证主从一致性
        robj *milliseconds_obj = createStringObjectFromLongLong(milliseconds);
        rewriteClientCommandVector(c, 5, shared.set, key, val, shared.pxat, milliseconds_obj);
        decrRefCount(milliseconds_obj);
        notifyKeyspaceEvent(NOTIFY_GENERIC, "expire", key, c->db->id);
    }

    // ★ Step 8: 回复客户端
    if (!(flags & OBJ_SET_GET)) {
        addReply(c, ok_reply ? ok_reply : shared.ok);
        // ★ SET 返回 OK，SETNX 返回 1
    }
}
```

**分布式锁获取的完整路径**：

```
SET lock:order uuid-abc NX PX 30000
    ↓
setCommand(c)
    ↓ parseExtendedStringArgumentsOrReply → flags = OBJ_SET_NX | OBJ_PX
    ↓
setGenericCommand(c, OBJ_SET_NX|OBJ_PX, "lock:order", "uuid-abc", "30000", UNIT_MILLISECONDS, NULL, NULL)
    ↓
getExpireMillisecondsOrReply → milliseconds = mstime() + 30000
    ↓
lookupKeyWrite("lock:order") → NULL（key不存在）→ found = 0
    ↓
flags & OBJ_SET_NX && found=0 → 条件满足，继续执行
    ↓
setKey → db->dict["lock:order"] = "uuid-abc"
    ↓
setExpire → db->expires["lock:order"] = mstime()+30000
    ↓
addReply(shared.ok) → 返回 "+OK"（获锁成功）
```

**设计决策**：为什么传播时统一转换为 `PXAT`？

主从复制时，从库执行的是主库传播过来的命令。如果传播 `SET key val EX 30`（相对时间），从库执行时已经过了若干毫秒，实际过期时间会比主库短。转换为 `PXAT`（绝对时间戳）后，主从的过期时间完全一致。

### 3.2 `expireIfNeeded` — 惰性删除

**源码位置**：`db.c:1682`

**解决什么问题**：在每次 key 访问时检查是否过期，如果过期则删除并返回"key 不存在"，实现**惰性删除**（lazy expiration）。

```c
// db.c:1682
int expireIfNeeded(redisDb *db, robj *key, int flags) {
    // ★ Step 1: 检查 key 是否过期（keyIsExpired 查 db->expires）
    if (!keyIsExpired(db, key)) return 0;  // ★ 未过期，直接返回 0

    // ★ Step 2: 从库特殊处理
    if (server.masterhost != NULL) {
        // ★ 正在执行主库传播的命令：不删除（主库会发 DEL）
        if (server.current_client == server.master) return 0;
        // ★ 只读从库：不删除，但返回 1（告诉调用者 key 已逻辑过期）
        if (!(flags & EXPIRE_FORCE_DELETE_EXPIRED)) return 1;
    }

    // ★ Step 3: AVOID_DELETE 模式：只检查不删除
    if (flags & EXPIRE_AVOID_DELETE_EXPIRED)
        return 1;

    // ★ Step 4: 客户端暂停期间：不删除，但返回 1
    if (checkClientPauseTimeoutAndReturnIfPaused()) return 1;

    // ★ Step 5: 真正删除过期 key
    deleteExpiredKeyAndPropagate(db, key);
    return 1;
}
```

**`keyIsExpired` 的时间基准**（`db.c:1640`）：

```c
int keyIsExpired(redisDb *db, robj *key) {
    mstime_t when = getExpire(db, key);
    mstime_t now;

    if (when < 0) return 0;          // ★ 无过期时间，不过期
    if (server.loading) return 0;    // ★ 加载 RDB/AOF 时不过期

    if (server.script_caller) {
        now = scriptTimeSnapshot();  // ★ Lua 脚本中：用脚本开始时间（保证脚本内一致性）
    } else if (server.fixed_time_expire > 0) {
        now = server.mstime;         // ★ 命令执行中：用缓存时间（保证同一命令内一致性）
    } else {
        now = mstime();              // ★ 其他情况：用实时时间
    }

    return now > when;
}
```

**设计决策**：为什么用 `server.mstime`（缓存时间）而不是 `mstime()`？

考虑 `RPOPLPUSH` 这类命令：它先读 key A，再写 key B，如果 key A 在两次访问之间恰好过期（`mstime()` 变化），第一次访问返回值，第二次访问返回 nil，行为不一致。用 `server.mstime`（在 `call()` 开始时固定）保证同一命令内时间不变。

### 3.3 `activeExpireCycle` — 主动删除（核心循环）

**源码位置**：`expire.c:107`

**解决什么问题**：惰性删除只在 key 被访问时触发，对于长期不被访问的过期 key，需要主动扫描删除，防止内存泄漏。

**阶段划分**：

| 阶段 | 代码位置 | 说明 |
|------|---------|------|
| 1. 参数计算 | `expire.c:113~120` | 根据 effort 调整各参数 |
| 2. FAST 模式判断 | `expire.c:140~155` | 检查是否需要执行 FAST 模式 |
| 3. 时间预算 | `expire.c:165~175` | 计算 timelimit |
| 4. 逐 DB 扫描 | `expire.c:185~270` | 对每个 DB 随机采样 key |
| 5. 统计更新 | `expire.c:280~290` | 更新 stat_expired_stale_perc |

```c
// expire.c:107（核心循环节选）
void activeExpireCycle(int type) {
    // ★ effort 参数调整（默认 effort=1，即 effort-1=0，不调整）
    unsigned long effort = server.active_expire_effort - 1;
    unsigned long config_keys_per_loop = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP +
                                         ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP/4*effort;
    // ★ 默认：每次采样 20 个 key；effort=10：采样 65 个

    // ★ FAST 模式：只在上次 SLOW 超时 OR 过期率高时才执行
    if (type == ACTIVE_EXPIRE_CYCLE_FAST) {
        if (!timelimit_exit &&
            server.stat_expired_stale_perc < config_cycle_acceptable_stale)
            return;  // ★ 上次 SLOW 没超时 AND 过期率低：跳过 FAST
        if (start < last_fast_cycle + (long long)config_cycle_fast_duration*2)
            return;  // ★ 距上次 FAST 不足 2ms：跳过（防止过于频繁）
        last_fast_cycle = start;
    }

    // ★ 时间预算
    timelimit = config_cycle_slow_time_perc * 1000000 / server.hz / 100;
    // ★ SLOW 模式：25% × 1s/hz = 25% × 10ms = 2.5ms（hz=100时）
    if (type == ACTIVE_EXPIRE_CYCLE_FAST)
        timelimit = config_cycle_fast_duration;  // ★ FAST 模式：1ms

    for (j = 0; j < dbs_per_call && timelimit_exit == 0; j++) {
        redisDb *db = server.db + (current_db % server.dbnum);
        current_db++;  // ★ 先递增，保证超时时下次从下一个 DB 开始

        do {
            // ★ 随机采样 config_keys_per_loop 个 key（默认 20 个）
            // ★ 使用 expires_cursor 游标遍历 expires 字典的 bucket
            long max_buckets = num * 20;  // ★ 最多扫描 400 个 bucket（防止空 bucket 过多）
            long checked_buckets = 0;

            while (sampled < num && checked_buckets < max_buckets) {
                // ★ 支持 rehash 中的字典：同时扫描 ht[0] 和 ht[1]
                for (int table = 0; table < 2; table++) {
                    if (table == 1 && !dictIsRehashing(db->expires)) break;
                    unsigned long idx = db->expires_cursor;
                    idx &= DICTHT_SIZE_MASK(db->expires->ht_size_exp[table]);
                    dictEntry *de = db->expires->ht_table[table][idx];
                    checked_buckets++;
                    while (de) {
                        dictEntry *e = de;
                        de = de->next;
                        if (activeExpireCycleTryExpire(db, e, now)) expired++;
                        // ★ 统计未过期 key 的 TTL，用于计算 avg_ttl
                        sampled++;
                    }
                }
                db->expires_cursor++;  // ★ 游标递增（不是 dictScan 的反向游标，是简单递增）
            }

            // ★ 每 16 次迭代检查一次时间（避免频繁 ustime() 调用）
            if ((iteration & 0xf) == 0) {
                elapsed = ustime() - start;
                if (elapsed > timelimit) {
                    timelimit_exit = 1;  // ★ 超时：标记，下次 serverCron 继续
                    break;
                }
            }

        // ★ 退出条件：采样率为 0 OR 过期率 <= config_cycle_acceptable_stale(10%)
        } while (sampled == 0 || (expired*100/sampled) > config_cycle_acceptable_stale);
    }

    // ★ 更新过期率估算（指数移动平均：5% 新值 + 95% 旧值）
    server.stat_expired_stale_perc = (current_perc * 0.05) +
                                     (server.stat_expired_stale_perc * 0.95);
}
```

**设计决策**：为什么用"采样 + 循环"而不是全量扫描？

全量扫描 `db->expires` 可能有数百万 key，会阻塞主线程数秒。采样策略：
1. 每次随机采样 20 个 key，检查并删除过期的
2. 如果过期率 > 10%（说明还有大量过期 key），继续采样
3. 如果过期率 ≤ 10%（说明过期 key 已经不多了），退出
4. 超时强制退出，下次 serverCron 继续

这样保证每次执行时间有上限，不阻塞主线程。

### 3.4 `setExpire` / `getExpire` — 过期时间的存取

**源码位置**：`db.c:1533` / `db.c:1549`

**解决什么问题**：在 `db->expires` 字典中存取 key 的过期时间戳（毫秒）。

```c
// db.c:1533
void setExpire(client *c, redisDb *db, robj *key, long long when) {
    dictEntry *kde, *de;

    // ★ 从主字典找到 key 的 dictEntry（复用其 SDS key 指针）
    kde = dictFind(db->dict, key->ptr);
    serverAssertWithInfo(NULL, key, kde != NULL);

    // ★ 在 expires 字典中添加或找到对应 entry
    // ★ 关键：de->key = kde->key（共享 SDS 指针，不是副本）
    de = dictAddOrFind(db->expires, dictGetKey(kde));

    // ★ 直接把 when 存在 dictEntry.v.s64 中（不需要额外分配内存）
    dictSetSignedIntegerVal(de, when);

    // ★ 可写从库：记录该 key，用于从库自主过期
    int writable_slave = server.masterhost && server.repl_slave_ro == 0;
    if (c && writable_slave && !(c->flags & CLIENT_MASTER))
        rememberSlaveKeyWithExpire(db, key);
}

// db.c:1549
long long getExpire(redisDb *db, robj *key) {
    dictEntry *de;

    // ★ 快速路径：expires 字典为空，直接返回 -1
    if (dictSize(db->expires) == 0 ||
       (de = dictFind(db->expires, key->ptr)) == NULL) return -1;

    // ★ 安全检查：expires 中有的 key，主字典中也必须有
    serverAssertWithInfo(NULL, key, dictFind(db->dict, key->ptr) != NULL);

    // ★ 直接从 dictEntry.v.s64 读取时间戳
    return dictGetSignedIntegerVal(de);
}
```

**设计决策**：为什么 `expires` 字典的 key 共享 `dict` 字典的 SDS 指针？

如果 `expires` 字典复制一份 SDS，每个有过期时间的 key 需要额外分配一个 SDS（至少 3+N 字节）。共享指针节省了这部分内存，但要求：
1. 删除 key 时，必须同时从 `dict` 和 `expires` 中删除
2. defrag 搬家时，必须同步更新两个字典中的 key 指针（这就是 `defragKey` 中同步更新 `expires` 的原因）

### 3.5 分布式锁的正确实现

**解决什么问题**：在分布式系统中，多个进程竞争同一资源时，保证同一时刻只有一个进程持有锁。

**获取锁**（`t_string.c:84`，`setGenericCommand` 的 NX+PX 路径）：

```bash
SET lock:resource_id uuid-abc NX PX 30000
# ★ NX: 只有 key 不存在时才设置（原子性保证互斥）
# ★ PX 30000: 30秒后自动过期（防止持有者崩溃导致死锁）
# ★ uuid-abc: 唯一标识（防止误删其他持有者的锁）
```

**为什么必须是一条命令**：

```
❌ 错误做法（非原子）：
SETNX lock:resource_id uuid-abc   ← 进程 A 执行成功
# 进程 A 在这里崩溃！
EXPIRE lock:resource_id 30        ← 永远不会执行
# 结果：锁永远不会释放（死锁）

✅ 正确做法（原子）：
SET lock:resource_id uuid-abc NX PX 30000
# 一条命令，原子执行，不会被中断
```

**释放锁**（Lua 脚本保证原子性）：

```lua
-- 判断 + 删除必须是原子的
if redis.call('get', KEYS[1]) == ARGV[1] then
    return redis.call('del', KEYS[1])
else
    return 0
end
```

**为什么释放锁需要 Lua 脚本**：

```
❌ 错误做法（非原子）：
GET lock:resource_id          ← 返回 "uuid-abc"（A 持有锁）
# 此时 A 的锁超时，B 获取了锁
DEL lock:resource_id          ← A 删掉了 B 的锁！（误删）

✅ 正确做法（Lua 原子）：
EVAL "if get(key)==uuid then del(key) end"
# GET 和 DEL 在同一个 Lua 脚本中，Redis 保证原子执行
```

**锁续期（Watchdog 机制）**：

```bash
# 业务执行时间超过锁 TTL 时，需要续期
SET lock:resource_id uuid-abc XX PX 30000
# ★ XX: 只有 key 存在时才更新（如果锁已被其他人获取，续期失败）
# ★ 续期前必须验证 value == uuid，防止续期别人的锁
```

**Redlock 算法（多节点分布式锁）**：

```
向 N 个（通常 5 个）独立 Redis 节点发送 SET NX PX：
1. 记录开始时间 t1
2. 依次向 5 个节点发送 SET lock uuid NX PX 30000
3. 记录结束时间 t2，elapsed = t2 - t1
4. 如果在 ≥ 3 个节点（多数派）获取成功，且 elapsed < 30000ms：
   → 锁有效，有效期 = 30000 - elapsed
5. 否则：向所有节点发送 DEL lock（释放已获取的锁）

注意：Redlock 存在争议（Martin Kleppmann 的批评），
在时钟漂移、GC 暂停等场景下可能失效。
```

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| V1: SET NX 原子性 | redis-cli | key 不存在时返回 OK，存在时返回 nil |
| V2: SET NX PX 分布式锁 | redis-cli | 获锁/失败/自动过期 |
| V3: 缓存空值防穿透 | redis-cli | SET "" EX 60，GET 返回空字符串 |
| V4: 过期键惰性删除 | redis-cli | TTL 到期后 GET 返回 nil |
| V5: 主动过期统计 | redis-cli INFO | stat_expiredkeys 增加 |
| V6: EXPIRE NX/XX/GT/LT | redis-cli | 条件过期设置 |
| V7: Lua 释放锁原子性 | redis-cli EVAL | 正确 uuid 删除成功，错误 uuid 返回 0 |
| V8: C 程序验证 flags 位掩码 | C 程序 | OBJ_SET_NX=1, OBJ_PX=8 等 |

### 4.2 验证结果

**Level 2：C 程序验证**

```c
// /data/workspace/redis-7.0/src/md/tmp-file/cache-patterns/verify_cache.c
#include <stdio.h>
#include <stdint.h>

// 复制 t_string.c 中的 flags 定义
#define OBJ_NO_FLAGS  0
#define OBJ_SET_NX   (1<<0)
#define OBJ_SET_XX   (1<<1)
#define OBJ_EX       (1<<2)
#define OBJ_PX       (1<<3)
#define OBJ_KEEPTTL  (1<<4)
#define OBJ_SET_GET  (1<<5)
#define OBJ_EXAT     (1<<6)
#define OBJ_PXAT     (1<<7)
#define OBJ_PERSIST  (1<<8)

// 复制 expire.c 中的常量
#define ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP 20
#define ACTIVE_EXPIRE_CYCLE_FAST_DURATION 1000
#define ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC 25
#define ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE 10

int main() {
    printf("=== SET 命令 flags 位掩码验证 ===\n");
    printf("OBJ_SET_NX   = 0x%02x (%d)\n", OBJ_SET_NX, OBJ_SET_NX);
    printf("OBJ_SET_XX   = 0x%02x (%d)\n", OBJ_SET_XX, OBJ_SET_XX);
    printf("OBJ_EX       = 0x%02x (%d)\n", OBJ_EX, OBJ_EX);
    printf("OBJ_PX       = 0x%02x (%d)\n", OBJ_PX, OBJ_PX);
    printf("OBJ_KEEPTTL  = 0x%02x (%d)\n", OBJ_KEEPTTL, OBJ_KEEPTTL);
    printf("OBJ_SET_GET  = 0x%02x (%d)\n", OBJ_SET_GET, OBJ_SET_GET);
    printf("OBJ_EXAT     = 0x%02x (%d)\n", OBJ_EXAT, OBJ_EXAT);
    printf("OBJ_PXAT     = 0x%02x (%d)\n", OBJ_PXAT, OBJ_PXAT);
    printf("OBJ_PERSIST  = 0x%03x (%d)\n", OBJ_PERSIST, OBJ_PERSIST);

    printf("\n=== 分布式锁 flags 组合验证 ===\n");
    int lock_flags = OBJ_SET_NX | OBJ_PX;
    printf("SET lock uuid NX PX 30000 → flags = 0x%02x (%d)\n", lock_flags, lock_flags);
    printf("  OBJ_SET_NX set: %s\n", (lock_flags & OBJ_SET_NX) ? "YES" : "NO");
    printf("  OBJ_PX set:     %s\n", (lock_flags & OBJ_PX) ? "YES" : "NO");

    printf("\n=== activeExpireCycle 参数验证（effort=1）===\n");
    int effort = 1 - 1;  // effort-1 = 0
    int keys_per_loop = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP +
                        ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP/4*effort;
    int fast_duration = ACTIVE_EXPIRE_CYCLE_FAST_DURATION +
                        ACTIVE_EXPIRE_CYCLE_FAST_DURATION/4*effort;
    int slow_time_perc = ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC + 2*effort;
    int acceptable_stale = ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE - effort;
    printf("keys_per_loop    = %d (默认20)\n", keys_per_loop);
    printf("fast_duration    = %dμs (默认1000μs=1ms)\n", fast_duration);
    printf("slow_time_perc   = %d%% (默认25%%)\n", slow_time_perc);
    printf("acceptable_stale = %d%% (默认10%%)\n", acceptable_stale);

    printf("\n=== timelimit 计算验证（hz=100）===\n");
    int hz = 100;
    long timelimit_slow = (long)slow_time_perc * 1000000 / hz / 100;
    printf("SLOW timelimit = %ldμs = %.2fms (hz=%d, perc=%d%%)\n",
           timelimit_slow, timelimit_slow/1000.0, hz, slow_time_perc);
    printf("FAST timelimit = %dμs = %.2fms\n",
           fast_duration, fast_duration/1000.0);

    printf("\n=== effort=10 时的参数 ===\n");
    effort = 10 - 1;  // effort-1 = 9
    keys_per_loop = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP +
                    ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP/4*effort;
    fast_duration = ACTIVE_EXPIRE_CYCLE_FAST_DURATION +
                    ACTIVE_EXPIRE_CYCLE_FAST_DURATION/4*effort;
    slow_time_perc = ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC + 2*effort;
    acceptable_stale = ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE - effort;
    printf("keys_per_loop    = %d\n", keys_per_loop);
    printf("fast_duration    = %dμs\n", fast_duration);
    printf("slow_time_perc   = %d%%\n", slow_time_perc);
    printf("acceptable_stale = %d%%\n", acceptable_stale);

    return 0;
}
```

**Level 1：redis-cli 验证**

```bash
CLI=/data/workspace/redis-7.0/src/redis-cli

# V1: SET NX 原子性
$CLI DEL mylock
$CLI SET mylock uuid-abc NX PX 30000   # → OK（获锁成功）
$CLI SET mylock uuid-xyz NX PX 30000   # → nil（获锁失败，key已存在）
$CLI GET mylock                         # → uuid-abc（仍是第一个值）

# V2: 缓存空值防穿透
$CLI SET cache:nonexist "" EX 60
$CLI GET cache:nonexist                 # → ""（空字符串，不是nil）
$CLI TTL cache:nonexist                 # → 60（有过期时间）

# V3: 过期键惰性删除
$CLI SET expire_test "hello" PX 100    # 100ms后过期
sleep 0.2
$CLI GET expire_test                    # → nil（已过期）
$CLI INFO stats | grep expired_keys

# V4: Lua 释放锁
$CLI SET mylock2 "uuid-correct" NX PX 30000
$CLI EVAL "if redis.call('get',KEYS[1])==ARGV[1] then return redis.call('del',KEYS[1]) else return 0 end" 1 mylock2 "uuid-wrong"    # → 0（uuid不匹配，不删除）
$CLI EVAL "if redis.call('get',KEYS[1])==ARGV[1] then return redis.call('del',KEYS[1]) else return 0 end" 1 mylock2 "uuid-correct"  # → 1（删除成功）
$CLI EXISTS mylock2                     # → 0（锁已释放）

# V5: EXPIRE NX/XX/GT/LT
$CLI SET testkey "val"
$CLI EXPIRE testkey 100
$CLI EXPIRE testkey 200 NX             # → 0（已有过期时间，NX失败）
$CLI EXPIRE testkey 200 XX             # → 1（有过期时间，XX成功）
$CLI EXPIRE testkey 100 GT             # → 0（100 < 200，GT失败）
$CLI EXPIRE testkey 300 GT             # → 1（300 > 200，GT成功）
$CLI TTL testkey                        # → 300
```

**实际验证结果（已验证 ✅）**：

```
=== C 程序验证结果 ===
OBJ_SET_NX   = 0x01 (1)   ✅
OBJ_SET_XX   = 0x02 (2)   ✅
OBJ_EX       = 0x04 (4)   ✅
OBJ_PX       = 0x08 (8)   ✅
OBJ_KEEPTTL  = 0x10 (16)  ✅
OBJ_SET_GET  = 0x20 (32)  ✅
OBJ_EXAT     = 0x40 (64)  ✅
OBJ_PXAT     = 0x80 (128) ✅
OBJ_PERSIST  = 0x100 (256) ✅

分布式锁 flags = 0x09 (9) = OBJ_SET_NX | OBJ_PX  ✅

activeExpireCycle 参数（effort=1）：
keys_per_loop    = 20  ✅
fast_duration    = 1000μs = 1.00ms  ✅
slow_time_perc   = 25%  ✅
acceptable_stale = 10%  ✅
SLOW timelimit   = 2500μs = 2.50ms（hz=100）  ✅
FAST timelimit   = 1000μs = 1.00ms  ✅

activeExpireCycle 参数（effort=10）：
keys_per_loop    = 65  ✅
fast_duration    = 3250μs  ✅
slow_time_perc   = 43%  ✅
acceptable_stale = 1%  ✅

=== redis-cli 验证结果 ===
SET mylock uuid-abc NX PX 30000 → OK  ✅
SET mylock uuid-xyz NX PX 30000 → nil  ✅
GET mylock → uuid-abc  ✅
SET cache:nonexist "" EX 60 → OK  ✅
GET cache:nonexist → ""（空字符串）  ✅
Lua 释放锁（错误uuid）→ 0  ✅
Lua 释放锁（正确uuid）→ 1  ✅
EXISTS mylock2 → 0  ✅
EXPIRE testkey 200 NX → 0（已有TTL）  ✅
EXPIRE testkey 200 XX → 1  ✅
EXPIRE testkey 100 GT → 0（100<200）  ✅
EXPIRE testkey 300 GT → 1（300>200）  ✅
TTL testkey → 300  ✅
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. **`SET NX` 和 `SETNX` 有什么区别？哪个更推荐？**
2. **分布式锁的 TTL 设多少合适？太短或太长有什么问题？**
3. **缓存穿透用布隆过滤器还是缓存空值？各有什么优缺点？**
4. **缓存雪崩的 TTL 随机抖动应该加多少？**
5. **逻辑过期方案如何实现？和设置 TTL 有什么本质区别？**
6. **主动过期和惰性过期哪个先触发？**
7. **从库如何处理过期 key？**
8. **`EXPIRE GT` 和 `EXPIRE LT` 的使用场景是什么？**
9. **分布式锁可重入吗？如何实现可重入锁？**
10. **Redlock 算法有什么争议？**

### 5.2 解答

**Q1：`SET NX` 和 `SETNX` 有什么区别？**

```c
// t_string.c:305
void setnxCommand(client *c) {
    c->argv[2] = tryObjectEncoding(c->argv[2]);
    setGenericCommand(c, OBJ_SET_NX, c->argv[1], c->argv[2], NULL, 0,
                      shared.cone, shared.czero);
    // ★ ok_reply=shared.cone(1), abort_reply=shared.czero(0)
    // ★ SETNX 返回 1（成功）或 0（失败）
}

// SET key val NX → setGenericCommand(c, OBJ_SET_NX, ..., NULL, NULL)
// ★ ok_reply=NULL → 返回 "+OK"
// ★ abort_reply=NULL → 返回 "$-1"（nil）
```

| 命令 | 成功返回 | 失败返回 | 能否设置过期时间 |
|------|---------|---------|--------------|
| `SETNX key val` | `1` | `0` | ❌ 需要单独 EXPIRE |
| `SET key val NX` | `+OK` | `nil` | ✅ 可以加 EX/PX |
| `SET key val NX PX 30000` | `+OK` | `nil` | ✅ 原子设置 |

**推荐使用 `SET NX PX`**，因为它是原子的，不需要单独设置过期时间。`SETNX` 是历史遗留命令，Redis 官方文档已标注为 deprecated。

**Q2：分布式锁的 TTL 设多少合适？**

| TTL 太短 | TTL 太长 |
|---------|---------|
| 业务未完成锁就过期，其他进程获取锁，导致并发问题 | 持有者崩溃后，其他进程等待时间过长 |
| 需要 Watchdog 续期机制 | 影响系统可用性 |

**最佳实践**：
- TTL = 业务预期执行时间 × 3（留足余量）
- 配合 Watchdog：业务执行时每隔 TTL/3 续期一次
- 如果业务执行时间不确定，用 Redisson 的 Watchdog 机制（默认 30s，每 10s 续期）

**Q3：缓存穿透：布隆过滤器 vs 缓存空值？**

| 方案 | 优点 | 缺点 | 适用场景 |
|------|------|------|---------|
| 缓存空值 | 实现简单，精确 | 占用内存（每个不存在的 key 都要缓存） | 不存在的 key 数量有限 |
| 布隆过滤器 | 内存极小（1 亿 key 约 120MB） | 有误判率（可能把存在的 key 判为不存在），不支持删除 | 不存在的 key 数量巨大 |

**Redis 7.0 中的布隆过滤器**：需要 RedisBloom 模块（`BF.ADD`、`BF.EXISTS`），核心源码不在 `redis-7.0/src/` 中。

**Q4：缓存雪崩的 TTL 随机抖动应该加多少？**

```python
# 推荐：在基础 TTL 上加 ±10%~20% 的随机抖动
import random
base_ttl = 3600  # 1小时
jitter = random.randint(-360, 360)  # ±10%
actual_ttl = base_ttl + jitter

# Redis 命令：
# SET cache:key value EX {actual_ttl}
```

**原则**：抖动范围越大，过期越分散，但缓存命中率也会有所下降。通常 ±10%~20% 是合理范围。

**Q5：逻辑过期方案如何实现？**

```python
# value 结构：{"data": 实际数据, "expire_time": 逻辑过期时间戳}
import json, time, threading

def get_with_logical_expire(key, rebuild_func, ttl):
    raw = redis.get(key)
    if raw is None:
        # key 不存在（冷启动），同步重建
        data = rebuild_func()
        redis.set(key, json.dumps({"data": data, "expire_time": time.time() + ttl}))
        return data

    obj = json.loads(raw)
    if time.time() < obj["expire_time"]:
        return obj["data"]  # 未逻辑过期，直接返回

    # 逻辑过期：异步重建，返回旧值
    if redis.set("rebuild_lock:" + key, "1", nx=True, ex=10):
        # 获取重建锁成功，异步重建
        threading.Thread(target=lambda: rebuild_and_update(key, rebuild_func, ttl)).start()

    return obj["data"]  # 返回旧值（不阻塞）
```

**逻辑过期 vs TTL 过期**：

| 方案 | 缓存击穿风险 | 数据一致性 | 实现复杂度 |
|------|-----------|---------|---------|
| TTL 过期 | 有（过期瞬间并发打 DB） | 高（过期后立即不可用） | 低 |
| 逻辑过期 | 无（过期后返回旧值） | 低（短暂返回旧值） | 高 |

**Q6：主动过期和惰性过期哪个先触发？**

**惰性过期先触发**（在 key 被访问时）。主动过期是后台定时任务，不保证精确时间。

实际过期时间线：
```
key 设置 TTL=10s
    ↓
10s 后：key 逻辑上已过期
    ↓
下次 GET/SET 等命令访问该 key → expireIfNeeded → 惰性删除（精确）
    ↓
如果 key 一直不被访问 → activeExpireCycle → 主动删除（最终一致）
```

**Q7：从库如何处理过期 key？**

```c
// db.c:1690
if (server.masterhost != NULL) {
    if (server.current_client == server.master) return 0;  // ★ 执行主库命令时不过期
    if (!(flags & EXPIRE_FORCE_DELETE_EXPIRED)) return 1;  // ★ 只读从库：返回1但不删除
}
```

**从库的过期处理策略**：
1. **只读从库**：不主动删除过期 key，等待主库发来 DEL 命令
2. **但返回正确结果**：`expireIfNeeded` 返回 1，`lookupKey` 返回 NULL，客户端看到 key 已过期
3. **可写从库**：可以删除过期 key（`EXPIRE_FORCE_DELETE_EXPIRED` 标志），并记录到 `slaveKeysWithExpire`

**Q8：`EXPIRE GT` 和 `EXPIRE LT` 的使用场景？**

```bash
# GT：只有新 TTL 更大时才更新（防止 TTL 被缩短）
# 场景：多个服务都可能设置同一个 key 的过期时间，保证 TTL 只增不减
EXPIRE session:user123 3600 GT  # 只有当前 TTL < 3600 时才更新

# LT：只有新 TTL 更小时才更新（保证 key 尽快过期）
# 场景：安全场景，强制 key 在某个时间前过期
EXPIRE token:abc 60 LT  # 只有当前 TTL > 60 时才缩短到 60
```

**Q9：分布式锁可重入吗？如何实现可重入锁？**

**Redis 原生 `SET NX` 不支持可重入**（同一进程/线程再次获取同一锁会失败）。

**实现可重入锁**（用 Hash 存储锁信息）：

```lua
-- 获取可重入锁
local key = KEYS[1]
local uuid = ARGV[1]
local ttl = ARGV[2]

local current = redis.call('hget', key, 'uuid')
if current == false then
    -- 锁不存在，获取
    redis.call('hset', key, 'uuid', uuid, 'count', 1)
    redis.call('pexpire', key, ttl)
    return 1
elseif current == uuid then
    -- 同一持有者，重入
    redis.call('hincrby', key, 'count', 1)
    redis.call('pexpire', key, ttl)
    return 1
else
    return 0  -- 其他持有者，获取失败
end
```

**Q10：Redlock 算法有什么争议？**

**Martin Kleppmann 的批评**（2016年）：

1. **时钟漂移问题**：如果某个 Redis 节点的时钟跳跃（NTP 调整），可能导致锁提前过期，两个客户端同时持有锁
2. **GC 暂停问题**：客户端 A 获取锁后发生 GC 暂停，锁超时，客户端 B 获取锁，A 从 GC 恢复后继续执行，两个客户端同时操作资源
3. **网络延迟问题**：获取锁的响应在网络中延迟，到达时锁可能已过期

**Antirez（Redis 作者）的回应**：Redlock 提供的是"合理的安全保证"，在大多数实际场景下足够用。如果需要严格的安全保证，应该使用 ZooKeeper 或 etcd（基于 Raft 共识算法）。

**实际建议**：
- 对于大多数业务场景（幂等操作、缓存重建），单节点 Redis 分布式锁足够
- 对于金融、支付等强一致性场景，使用 ZooKeeper/etcd 或数据库乐观锁

---

## 数据结构关系图

```mermaid
classDiagram
    class redisDb {
        +dict *dict 主键空间
        +dict *expires 过期字典
        +unsigned_long expires_cursor 主动过期扫描游标
        +long_long avg_ttl 平均TTL统计
        +list *defrag_later 大key延迟整理队列
    }

    class dict_main {
        +key: SDS字符串
        +value: robj指针
        +注意: 所有key都在这里
    }

    class dict_expires {
        +key: SDS指针(共享dict的SDS)
        +value: long_long毫秒时间戳
        +注意: 只有有过期时间的key
    }

    class setGenericCommand {
        +flags: OBJ_SET_NX|OBJ_PX等
        +流程: 解析→NX/XX判断→setKey→setExpire
        +原子性: 单线程保证
    }

    class expireIfNeeded {
        +触发: 每次lookupKey时
        +判断: keyIsExpired→getExpire
        +删除: deleteExpiredKeyAndPropagate
        +从库: 不删除只返回1
    }

    class activeExpireCycle {
        +触发: serverCron+beforeSleep
        +SLOW: 25%CPU,2.5ms/次
        +FAST: 1ms/次,高频
        +采样: 每次20个key
        +退出: 过期率<10%或超时
    }

    class distributedLock {
        +获取: SET key uuid NX PX ttl
        +释放: EVAL Lua GET+DEL原子
        +续期: SET key uuid XX PX ttl
        +防误删: value存UUID
    }

    redisDb --> dict_main : dict
    redisDb --> dict_expires : expires
    setGenericCommand --> dict_main : setKey写入
    setGenericCommand --> dict_expires : setExpire写入
    expireIfNeeded --> dict_expires : getExpire读取
    expireIfNeeded --> dict_main : deleteExpiredKey删除
    activeExpireCycle --> dict_expires : 随机采样扫描
    distributedLock --> setGenericCommand : 底层实现
```

---

## 总结

### 7.1 数据结构层面

1. **双字典设计**（`db->dict` + `db->expires`）：主键空间和过期字典分离，`expires` 只存有过期时间的 key，`expires` 的 key 共享 `dict` 的 SDS 指针（不是副本），节省内存

2. **过期时间存储**：`db->expires` 的 value 是 `long long` 毫秒时间戳，直接存在 `dictEntry.v.s64` 中，不需要额外分配内存

3. **SET 命令 flags 位掩码**（9位）：`OBJ_SET_NX`、`OBJ_PX` 等，通过位运算组合，`setGenericCommand` 根据 flags 决定行为，一个函数实现所有 SET 变体

4. **`activeExpireCycle` 的 effort 参数**：通过 `server.active_expire_effort`（1~10）调整采样数量、时间限制、可接受过期率，在 CPU 消耗和过期精度之间权衡

5. **`expires_cursor`**：主动过期扫描的游标，简单递增（不是 dictScan 的反向游标），跨 serverCron 调用保持扫描进度

### 7.2 算法层面

1. **`setGenericCommand` 的原子性**：Redis 单线程保证，NX/XX 判断 + 写入 + 设置过期在同一次函数调用中完成，不会被中断，这是分布式锁正确性的基础

2. **两种过期删除机制**：惰性删除（`expireIfNeeded`，每次访问触发，精确）+ 主动删除（`activeExpireCycle`，定时采样，最终一致）。两者互补：惰性删除保证访问时的正确性，主动删除防止长期不访问的 key 占用内存

3. **主动过期的自适应策略**：采样 20 个 key，如果过期率 > 10% 继续采样，否则退出。FAST 模式（1ms）+ SLOW 模式（2.5ms）双模式，FAST 在每次事件循环执行，SLOW 在 serverCron 执行

4. **分布式锁的三个关键点**：① `SET NX PX` 原子获取（防死锁）；② UUID 作为锁值（防误删）；③ Lua 脚本原子释放（防竞态）

5. **传播时统一转换为 `PXAT`**：`setGenericCommand` 在传播给从库/AOF 时，把相对过期时间（EX/PX）转换为绝对时间戳（PXAT），保证主从过期时间一致

---

> 📅 **完成时间**：2026-03-05
>
> 🔑 **核心命令**：`SET key val NX PX ttl`（分布式锁）、`SET key "" EX 60`（缓存空值）
>
> ⚙️ **过期机制**：惰性删除（精确）+ 主动删除（最终一致）双保险
>
> 🔒 **分布式锁三要素**：原子获取 + UUID 防误删 + Lua 原子释放
>
> ⚠️ **注意事项**：`SETNX` 已 deprecated，推荐 `SET NX PX`；Redlock 在强一致性场景下有争议
