# Redis 过期键手写笔记

> 这不是教程，是我自己啃 Redis 过期键源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——SET key EX 100 之后，key 到底什么时候消失？

### 我最开始的问题

我第一次用 Redis 过期键的时候，脑子里只有一个问题：

> **`SET key value EX 100` 之后，100 秒到了，key 是怎么消失的？**

我以为答案很简单：Redis 内部有个定时器，100 秒后触发，删掉这个 key。

结果我去看源码，发现完全不是这么回事。

### 定时器方案的问题

我想了一下，定时器方案有个致命问题：

```
假设有 100 万个 key，每个 key 都有过期时间
→ 需要 100 万个定时器
→ 每个定时器都要占内存（至少几十字节）
→ 100 万个定时器 = 几十 MB 额外内存
→ 而且定时器触发时需要精确调度，CPU 开销极大
→ 不可接受
```

**Redis 的选择：不用定时器，用两种策略组合**

```
策略一：惰性删除（Lazy Expiration）
  → key 被访问时，顺手检查是否过期
  → 如果过期，删掉，返回"不存在"
  → 优点：零额外开销（访问本身就要查字典）
  → 缺点：从不被访问的 key 永远不会被删除（内存泄漏！）

策略二：主动删除（Active Expiration）
  → 定期扫描，随机抽样，删除过期 key
  → 优点：能清理从不被访问的 key
  → 缺点：不能保证立刻删除（有延迟）
```

**两种策略互补**：惰性删除保证访问时的正确性，主动删除防止内存泄漏。

### 我没想到的：过期时间存在哪里？

我以为过期时间存在 key 对应的 value 对象里（比如 `robj` 的某个字段）。

结果我去看源码，发现过期时间存在一个**独立的字典**里：

```c
// server.h
typedef struct redisDb {
    dict *dict;     /* ★ 主字典：存所有 key-value */
    dict *expires;  /* ★ 过期字典：存有过期时间的 key → 过期时间戳（毫秒） */
    // ...
} redisDb;
```

**为什么要单独一个字典？**

```
方案一：把过期时间存在 value 对象里
  → 每个 robj 都要多一个字段（即使没有过期时间）
  → 大量 key 没有过期时间，浪费内存

方案二：单独一个 expires 字典
  → 只有设置了过期时间的 key 才在 expires 里有记录
  → 没有过期时间的 key 不占额外内存
  → 查过期时间：O(1) 哈希查找
```

**expires 字典的结构**：

```
expires 字典：
  key   = SDS 字符串（和 dict 字典共享同一个 SDS 对象，不复制）
  value = long long（毫秒时间戳，表示过期的绝对时间）

例如：
  SET mykey hello EX 100
  → dict["mykey"] = "hello"
  → expires["mykey"] = 1700000000000 + 100*1000 = 1700000100000
```

---

## 第一天：搞懂惰性删除——`expireIfNeeded()` 是怎么工作的？

### 我以为惰性删除很简单

我最开始以为，惰性删除就是：

```
lookupKey(key):
  if key 在 expires 里 && 当前时间 > 过期时间:
    删除 key
    return NULL
  return value
```

结果我去看源码，发现有好几个特殊情况我没想到。

### 我没想到的：从节点不能主动删除

我以为所有 Redis 实例（主节点、从节点）都会主动删除过期 key。

结果我发现：**从节点不能主动删除过期 key**。

原因：

```
主节点删除 key → 传播 DEL 命令给从节点
从节点收到 DEL → 删除 key

如果从节点自己也主动删除：
  → 从节点删除的时机可能和主节点不同（时钟不完全同步）
  → 主从数据不一致！
  → 不可接受
```

所以从节点的策略是：

```
key 过期了？
  → 不删除（等主节点发来 DEL）
  → 但返回"逻辑过期"（告诉调用者这个 key 已经过期了）
  → 调用者看到"逻辑过期"，返回给客户端"key 不存在"
```

### 源码：`expireIfNeeded()`（`db.c:1682`）

```c
// db.c:1682
// 解决什么问题：在 key 被访问时，检查是否过期，如果过期则删除
// 返回值：0 = 未过期（key 存在），1 = 已过期（key 不存在）
int expireIfNeeded(redisDb *db, robj *key, int flags) {
    /* ★ 快速路径：检查 key 是否在 expires 字典里，以及是否已过期
     *   keyIsExpired() 查 db->expires，比较当前时间和过期时间戳 */
    if (!keyIsExpired(db,key)) return 0;  // ★ 未过期，直接返回 0

    /* ★ 从节点特殊处理：不主动删除，等待主节点的 DEL 命令 */
    if (server.masterhost != NULL) {
        /* ★ 正在执行主节点传播来的命令（比如主节点发来的 DEL）：
         *   不要在这里删除，让命令自己处理 */
        if (server.current_client == server.master) return 0;

        /* ★ 只读从节点：返回 1（逻辑过期），但不实际删除
         *   EXPIRE_FORCE_DELETE_EXPIRED 标志用于可写从节点，允许主动删除 */
        if (!(flags & EXPIRE_FORCE_DELETE_EXPIRED)) return 1;
    }

    /* ★ EXPIRE_AVOID_DELETE_EXPIRED 标志：只检查不删除
     *   用于 TTL/PTTL 命令：只想知道过期时间，不想触发删除 */
    if (flags & EXPIRE_AVOID_DELETE_EXPIRED)
        return 1;

    /* ★ 客户端暂停期间（WAIT 命令等）：不删除 key
     *   原因：暂停期间数据集应该保持静止，不能有删除操作 */
    if (checkClientPauseTimeoutAndReturnIfPaused()) return 1;

    /* ★ 真正删除过期 key：
     *   1. 从 db->dict 和 db->expires 中删除
     *   2. 传播 DEL 命令给从节点和 AOF
     *   3. 触发 keyspace 通知（expired 事件） */
    deleteExpiredKeyAndPropagate(db,key);
    return 1;
}
```

### 我踩的坑：`keyIsExpired()` 用的不是实时时间

我以为 `keyIsExpired()` 就是 `mstime() > expires[key]`，用实时时间比较。

结果我发现它用的是 `server.mstime`（缓存的时间戳），而不是每次都调用 `mstime()`。

**为什么？**

```
考虑 RPOPLPUSH 命令：
  Step 1: 读 key A（此时 key A 未过期）
  Step 2: 写 key B
  如果 Step 1 和 Step 2 之间 key A 恰好过期（mstime() 变化）
  → Step 1 返回值，Step 2 发现 key A 过期
  → 同一命令内行为不一致！

用 server.mstime（在 call() 开始时固定）：
  → 同一命令内时间不变
  → 行为一致
```

---

## 第二天：搞懂主动删除——`activeExpireCycle()` 是怎么工作的？

### 我以为主动删除就是遍历所有 key

我最开始以为，主动删除就是定期遍历所有 key，检查是否过期，过期就删。

结果我去看源码，发现这样做有个致命问题：

```
假设有 1000 万个 key，其中只有 1000 个有过期时间
→ 遍历 1000 万个 key，只删了 1000 个
→ 99.99% 的时间都在做无用功
→ 而且遍历 1000 万个 key 需要很长时间，阻塞主线程
→ 不可接受
```

**Redis 的选择：只扫描 `expires` 字典，随机采样**

```
expires 字典里只有有过期时间的 key
→ 只扫描 expires，不扫描 dict
→ 每次随机采样 20 个 key（不是全部）
→ 如果采样中过期 key 比例 > 10%，继续扫
→ 否则停止，等下次
```

### 我没想到的：有两种模式（FAST 和 SLOW）

我以为主动删除只有一种模式：定期（比如每秒一次）扫描。

结果我发现有两种模式：

| 模式 | 触发时机 | 时间限制 | 目的 |
|------|---------|---------|------|
| **SLOW** | `serverCron()`，每 `1/hz` 秒（默认每 100ms） | CPU 时间的 25% | 常规清理 |
| **FAST** | `beforeSleep()`，每次事件循环 | 1ms | 快速补充清理 |

**为什么需要 FAST 模式？**

```
SLOW 模式每 100ms 才运行一次
如果某个时刻过期 key 突然很多（比如批量 SET EX）
→ 100ms 内内存可能暴涨
→ FAST 模式在每次事件循环都运行（每次最多 1ms）
→ 更快地清理过期 key
```

**FAST 模式的触发条件**（不是每次都运行）：

```
满足以下任一条件才运行 FAST 模式：
  1. 上次 SLOW 模式因超时提前退出（说明过期 key 很多）
  2. 估算的过期 key 比例 > 10%（stat_expired_stale_perc）

而且：距上次 FAST 模式不足 2ms，跳过（防止过于频繁）
```

### 源码：`activeExpireCycle()`（`expire.c:107`）

```c
// expire.c:107
// 解决什么问题：定期主动扫描 expires 字典，删除过期 key，防止内存泄漏
void activeExpireCycle(int type) {
    /* ★ 根据 active_expire_effort（1~10，默认 1）调整参数
     *   effort 越大，每次扫描越多 key，时间限制越宽松，清理越激进
     *   默认 effort=1（effort-1=0），不调整基准值 */
    unsigned long
    effort = server.active_expire_effort-1,
    config_keys_per_loop = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP +
                           ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP/4*effort,
    // ★ 默认每次采样 20 个 key（ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP = 20）
    config_cycle_fast_duration = ACTIVE_EXPIRE_CYCLE_FAST_DURATION +
                                 ACTIVE_EXPIRE_CYCLE_FAST_DURATION/4*effort,
    // ★ FAST 模式时间限制：默认 1000 微秒（1ms）
    config_cycle_slow_time_perc = ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC +
                                  2*effort,
    // ★ SLOW 模式 CPU 占比：默认 25%
    config_cycle_acceptable_stale = ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE-
                                    effort;
    // ★ 可接受的过期 key 比例：默认 10%（超过就继续扫）

    static unsigned int current_db = 0;   /* ★ 跨调用持久化：下次从哪个 DB 开始 */
    static int timelimit_exit = 0;        /* ★ 上次 SLOW 是否因超时退出 */
    static long long last_fast_cycle = 0; /* ★ 上次 FAST 模式的时间 */

    /* ★ FAST 模式门控：不是每次都运行 */
    if (type == ACTIVE_EXPIRE_CYCLE_FAST) {
        /* ★ 两个条件都满足时跳过（不需要 FAST）：
         *   1. 上次 SLOW 没有超时（key 不多）
         *   2. 估算过期比例 < 阈值 */
        if (!timelimit_exit &&
            server.stat_expired_stale_perc < config_cycle_acceptable_stale)
            return;

        /* ★ 距上次 FAST 不足 2ms：跳过（防止过于频繁） */
        if (start < last_fast_cycle + (long long)config_cycle_fast_duration*2)
            return;

        last_fast_cycle = start;
    }

    /* ★ 计算时间限制
     *   SLOW 模式：25% * 1000000 / hz 微秒（hz=10 时约 25ms）
     *   FAST 模式：1000 微秒（1ms） */
    timelimit = config_cycle_slow_time_perc*1000000/server.hz/100;
    if (type == ACTIVE_EXPIRE_CYCLE_FAST)
        timelimit = config_cycle_fast_duration;

    /* ★ 轮询多个 DB（默认每次最多 16 个 DB，CRON_DBS_PER_CALL = 16） */
    for (j = 0; j < dbs_per_call && timelimit_exit == 0; j++) {
        redisDb *db = server.db+(current_db % server.dbnum);
        current_db++;  /* ★ 先递增，保证下次从下一个 DB 开始（即使本次超时） */

        /* ★ 单 DB 内循环：持续扫描直到过期比例降到阈值以下或超时 */
        do {
            /* ★ expires 字典为空：跳过此 DB */
            if ((num = dictSize(db->expires)) == 0) {
                db->avg_ttl = 0;
                break;
            }

            /* ★ 填充率 < 1%：字典太稀疏，采样效率低，等待 resize 后再扫 */
            if (slots > DICT_HT_INITIAL_SIZE &&
                (num*100/slots < 1)) break;

            /* ★ 游标扫描：从 expires_cursor 位置开始，扫描 bucket
             *   expires_cursor 跨调用持久化，保证所有 bucket 最终都被扫到 */
            while (sampled < num && checked_buckets < max_buckets) {
                unsigned long idx = db->expires_cursor;
                idx &= DICTHT_SIZE_MASK(db->expires->ht_size_exp[table]);
                dictEntry *de = db->expires->ht_table[table][idx];

                while(de) {
                    dictEntry *e = de;
                    de = de->next;
                    /* ★ 尝试删除过期 key */
                    if (activeExpireCycleTryExpire(db,e,now)) expired++;
                    sampled++;
                }
                db->expires_cursor++;
            }

            /* ★ 每 16 次迭代检查一次超时（避免频繁调用 ustime()） */
            if ((iteration & 0xf) == 0) {
                elapsed = ustime()-start;
                if (elapsed > timelimit) {
                    timelimit_exit = 1;  /* ★ 标记超时，影响下次 FAST 触发 */
                    break;
                }
            }

        /* ★ 继续条件：过期 key 比例 > 阈值（说明还有很多过期 key，继续扫） */
        } while (sampled == 0 ||
                 (expired*100/sampled) > config_cycle_acceptable_stale);
    }

    /* ★ 批量传播所有 DEL 命令（不是每删一个就传播一次，减少网络开销） */
    propagatePendingCommands();

    /* ★ 更新 stat_expired_stale_perc（滚动平均：5% 新样本 + 95% 历史值）
     *   这个值是 FAST 模式的触发依据 */
    server.stat_expired_stale_perc = (current_perc*0.05)+
                                     (server.stat_expired_stale_perc*0.95);
}
```

### 我踩的坑：`expires_cursor` 是游标，不是随机的

我以为每次采样是完全随机的（`dictGetRandomKey`）。

结果我发现用的是**游标扫描**（`expires_cursor`），类似 `SCAN` 命令的游标。

**为什么用游标而不是随机？**

```
随机采样的问题：
  → 同一个 bucket 可能被重复采样
  → 某些 bucket 可能永远不被采样
  → 过期 key 可能长期残留

游标扫描：
  → expires_cursor 跨调用持久化
  → 每次从上次停止的位置继续
  → 保证所有 bucket 最终都被扫到，不重复不遗漏
  → 类似 SCAN 命令的游标迭代
```

---

## 第三天：搞懂 EXPIRE 命令——过期时间是怎么设置的？

### 我以为 EXPIRE 就是存个时间戳

我最开始以为，`EXPIRE key 100` 就是：

```
expires["key"] = mstime() + 100 * 1000
```

结果我去看源码，发现有好几个细节我没想到。

### 我没想到的：所有 EXPIRE 命令最终都转成 PEXPIREAT

Redis 有 4 个过期命令：

| 命令 | 参数 | 含义 |
|------|------|------|
| `EXPIRE key seconds` | 相对秒数 | 从现在起 N 秒后过期 |
| `PEXPIRE key milliseconds` | 相对毫秒数 | 从现在起 N 毫秒后过期 |
| `EXPIREAT key timestamp` | 绝对秒时间戳 | 在某个 Unix 时间戳过期 |
| `PEXPIREAT key ms-timestamp` | 绝对毫秒时间戳 | 在某个毫秒时间戳过期 |

它们最终都调用 `expireGenericCommand()`，而且**传播时统一转换为 `PEXPIREAT`**（绝对毫秒时间戳）。

**为什么要统一转换为 `PEXPIREAT`？**

```
主节点执行 EXPIRE key 100（相对时间）
→ 传播给从节点时，已经过了若干毫秒
→ 从节点执行 EXPIRE key 100，实际过期时间比主节点晚了若干毫秒
→ 主从过期时间不一致！

统一转换为 PEXPIREAT（绝对时间戳）：
→ 主节点计算好绝对时间戳
→ 传播 PEXPIREAT key 1700000100000
→ 从节点执行同样的绝对时间戳
→ 主从过期时间完全一致
```

### 源码：`expireGenericCommand()`（`expire.c:490`）

```c
// expire.c:490
// 解决什么问题：处理 EXPIRE/PEXPIRE/EXPIREAT/PEXPIREAT 命令，统一设置过期时间
void expireGenericCommand(client *c, long long basetime, int unit) {
    robj *key = c->argv[1], *param = c->argv[2];
    long long when; /* ★ 最终的过期时间戳（毫秒） */

    /* ★ 解析过期时间，转换为毫秒绝对时间戳
     *   EXPIRE key 100 → when = mstime() + 100*1000
     *   EXPIREAT key 1700000100 → when = 1700000100 * 1000
     *   PEXPIRE key 100000 → when = mstime() + 100000
     *   PEXPIREAT key 1700000100000 → when = 1700000100000 */
    if (unit == UNIT_SECONDS) when *= 1000;
    when += basetime;  /* ★ basetime=0 表示绝对时间，basetime=mstime() 表示相对时间 */

    /* ★ key 不存在：返回 0 */
    if (lookupKeyWrite(c->db,key) == NULL) {
        addReply(c,shared.czero);
        return;
    }

    /* ★ 过期时间已经过去（when <= mstime()）：
     *   不是设置过期时间，而是直接删除 key
     *   注意：AOF 加载期间或从节点不立即删除，而是设置过去的过期时间等待主节点 DEL */
    if (checkAlreadyExpired(when)) {
        int deleted = server.lazyfree_lazy_expire ? dbAsyncDelete(c->db,key) :
                                                    dbSyncDelete(c->db,key);
        /* ★ 传播为 DEL 或 UNLINK（而不是 EXPIRE），因为 key 已经删了 */
        aux = server.lazyfree_lazy_expire ? shared.unlink : shared.del;
        rewriteClientCommandVector(c,2,aux,key);
        addReply(c, shared.cone);
        return;
    } else {
        /* ★ 正常设置过期时间：写入 db->expires 字典 */
        setExpire(c,c->db,key,when);
        addReply(c,shared.cone);

        /* ★ 传播时统一转换为 PEXPIREAT（绝对毫秒时间戳）
         *   保证主从过期时间一致 */
        if (c->cmd->proc != pexpireatCommand) {
            rewriteClientCommandArgument(c,0,shared.pexpireat);
        }
        if (basetime != 0 || unit == UNIT_SECONDS) {
            robj *when_obj = createStringObjectFromLongLong(when);
            rewriteClientCommandArgument(c,2,when_obj);
            decrRefCount(when_obj);
        }
    }
}
```

---

## 第四天：把所有东西串起来——一次完整的过期键生命周期

### 我想搞清楚的问题

我想知道：从 `SET key value EX 100` 到 key 最终被删除，Redis 内部到底发生了什么？

### 完整时间线

```
T=0s    客户端执行 SET mykey hello EX 100：
        → expireGenericCommand()
        → when = mstime() + 100*1000（毫秒绝对时间戳）
        → setExpire()：db->expires["mykey"] = when
        → 传播 PEXPIREAT mykey <when>（绝对时间戳）给从节点和 AOF
        ↓
T=50s   客户端执行 GET mykey：
        → lookupKeyRead() → expireIfNeeded()
        → keyIsExpired()：mstime() < when → 未过期
        → 返回 "hello"
        ↓
T=80s   serverCron 触发 SLOW 主动删除：
        → activeExpireCycle(ACTIVE_EXPIRE_CYCLE_SLOW)
        → 随机扫描 expires 字典
        → 采样到 mykey：mstime() < when → 未过期，跳过
        ↓
T=100s  过期时间到达（when = mstime()）
        ↓
T=100s  事件循环 beforeSleep 触发 FAST 主动删除：
        → activeExpireCycle(ACTIVE_EXPIRE_CYCLE_FAST)
        → 扫描到 mykey：mstime() > when → 已过期
        → activeExpireCycleTryExpire()
        → deleteExpiredKeyAndPropagate()：
          1. dbSyncDelete()：从 dict 和 expires 中删除
          2. 传播 DEL mykey 给从节点和 AOF
          3. notifyKeyspaceEvent("expired")：触发 keyspace 通知
        ↓
T=100s+ 客户端执行 GET mykey（如果 FAST 还没扫到）：
        → lookupKeyRead() → expireIfNeeded()
        → keyIsExpired()：mstime() > when → 已过期
        → deleteExpiredKeyAndPropagate()（惰性删除兜底）
        → 返回 nil
```

### 验证：用 redis-cli 观察过期键行为

```bash
# 启动 Redis
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# 设置一个 5 秒过期的 key
$ ./src/redis-cli -p 6379 SET mykey hello EX 5
# OK

# 立刻查看 TTL
$ ./src/redis-cli -p 6379 TTL mykey
# (integer) 5

# 查看过期时间（绝对毫秒时间戳）
$ ./src/redis-cli -p 6379 PEXPIRETIME mykey
# (integer) 1700000005000（示例值）

# 等 5 秒后
$ sleep 5
$ ./src/redis-cli -p 6379 GET mykey
# (nil)

# 查看过期键统计
$ ./src/redis-cli -p 6379 INFO stats | grep expired
# expired_keys:1                    ← 已删除的过期 key 总数
# expired_stale_perc:0.00           ← 估算的"已逻辑过期但未删除"key 比例
# expired_time_cap_reached_count:0  ← 主动过期因超时提前退出的次数
```

---

## 总结：三个最重要的设计决策

| 决策 | 原因 | 源码位置 |
|------|------|---------|
| 过期时间存在独立的 `expires` 字典 | 只有有过期时间的 key 才占额外内存，节省空间 | `server.h redisDb` |
| 惰性删除 + 主动删除组合 | 惰性删除保证访问正确性，主动删除防止内存泄漏 | `db.c expireIfNeeded` + `expire.c activeExpireCycle` |
| 传播时统一转换为 `PEXPIREAT` | 保证主从过期时间一致（相对时间在传播过程中会漂移） | `expire.c expireGenericCommand` |

### 两个最容易忽略的细节

1. **从节点不主动删除过期 key**：从节点的 `expireIfNeeded()` 只返回"逻辑过期"标志，不实际删除，等待主节点发来 DEL 命令，保证主从一致性
2. **游标扫描而非随机采样**：`expires_cursor` 跨调用持久化，保证所有 bucket 最终都被扫到，不重复不遗漏

### 想深入看源码？

- 完整数据结构字段分析（6项标准）→ [`Expire-Complete.md`](./Expire-Complete.md) 第1部分
- `keyIsExpired()` 时间语义详解 → `Expire-Complete.md` 第2.3节
- GDB 验证数据（expires 字典结构 + activeExpireCycle 流程）→ `Expire-Complete.md` 第3部分
