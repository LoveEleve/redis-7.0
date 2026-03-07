# Redis 事务手写笔记

> 这不是教程，是我自己啃 Redis 事务源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——Redis 为什么需要事务？

### 我最开始的问题

我第一次看 Redis 事务的时候，脑子里只有一个问题：

> **Redis 不是单线程的吗？单线程还需要事务？**

这个问题问错了。我后来才明白，单线程解决的是**命令执行的原子性**，但解决不了**读-改-写的竞态条件**。

### 单线程也有竞态条件

我来还原一个真实场景：

```
客户端 A 想做：如果 balance >= 100，就扣款 10

T=0s  客户端 A: GET balance → 100  ✅ 满足条件
                                    ← 客户端 B: SET balance 50（插入！）
T=0s+ 客户端 A: SET balance 90     ← 基于旧值 100 计算，但实际已经是 50 了！
```

Redis 是单线程的，但**两条命令之间**可以插入其他客户端的命令。

客户端 A 的 `GET` 和 `SET` 之间，客户端 B 的 `SET balance 50` 插进来了。

结果：balance 变成了 90，但正确值应该是 50（客户端 A 的操作应该失败）。

### 我推导出来的解法

既然问题是"两条命令之间被插入"，那解法就是：**把多条命令打包，一次性顺序执行，中间不允许插入**。

```
客户端 A:
  MULTI          ← 开始打包
  GET balance    ← 入队（不执行）
  SET balance 90 ← 入队（不执行）
  EXEC           ← 一次性顺序执行，中间不插入其他命令
```

这就是 `MULTI/EXEC` 的核心思路。

**但我很快发现这还不够。**

`MULTI/EXEC` 保证了命令顺序执行，但不能检测"执行前数据是否被修改"。

如果客户端 A 在 `MULTI` 之前读了 `balance=100`，然后在 `EXEC` 之前客户端 B 把 `balance` 改成了 50，客户端 A 的 `EXEC` 还是会执行 `SET balance 90`，数据仍然错误。

### 我没想到的：WATCH 乐观锁

我当时想到的解法是加锁——`MULTI` 的时候锁住 key，`EXEC` 完再解锁。

但这有个问题：如果客户端 A 加锁后崩溃了，key 永远被锁住，其他客户端全部阻塞。

Redis 的解法是**乐观锁（CAS）**：

```
不加锁，先读取数据
执行时检查数据是否被修改
如果被修改：放弃操作，让客户端重试
如果未被修改：执行操作
```

```
客户端 A:
  WATCH balance  ← 监视 balance
  GET balance    → 100
  MULTI
  SET balance 90
  EXEC           ← 如果 balance 在 WATCH 后被修改，返回 nil（事务取消）
```

这就是 `WATCH` 的本质。

---

## 第一天：搞懂数据结构——事务状态存在哪里？

### 我以为事务状态是全局的

我最开始以为，Redis 有一个全局的"事务队列"，所有客户端的事务都放在里面。

结果我去看源码，发现事务状态完全存在**每个客户端自己的 `client` 结构体**里。

我当时的反应是：**当然！每个客户端的事务是独立的，放全局队列才奇怪。**

### 先推导需要什么字段

```
推导过程：
  需要知道客户端是否在事务中 → client.flags 中的 CLIENT_MULTI 标志
  需要存储入队的命令 → client.mstate（multiState 结构）
  需要知道哪些 key 被 WATCH → client.watched_keys 链表
  需要知道 WATCH 的 key 是否被修改 → client.flags 中的 CLIENT_DIRTY_CAS 标志
  需要知道入队命令是否有语法错误 → client.flags 中的 CLIENT_DIRTY_EXEC 标志
```

### 源码：事务相关的 client 字段（`server.h`）

```c
// server.h（client 结构体内，事务相关字段）
// 解决什么问题：每个客户端独立维护自己的事务状态
typedef struct client {
    // ...
    int flags;              /* ★ 包含多个事务相关标志：
                             *   CLIENT_MULTI：客户端正在事务中
                             *   CLIENT_DIRTY_CAS：WATCH 的 key 被修改了
                             *   CLIENT_DIRTY_EXEC：事务中有命令语法错误
                             *   三个标志独立，用位运算 OR/AND 操作 */

    multiState mstate;      /* ★ 事务状态：存储入队的命令列表
                             *   只有 CLIENT_MULTI 时才有意义 */

    list *watched_keys;     /* ★ WATCH 监视的 key 列表
                             *   每个元素是 watchedKey 结构（db + key + client）
                             *   EXEC/DISCARD/UNWATCH 后清空 */
    // ...
} client;
```

### `multiState`：命令队列

```c
// server.h（multiState 结构体）
// 解决什么问题：存储事务中入队的所有命令，等待 EXEC 时批量执行
typedef struct multiState {
    multiCmd *commands;     /* ★ 入队命令数组（动态扩容）
                             *   初始分配 MULTI_MAX_INLINE_SIZE 个槽 */
    int count;              /* ★ 已入队的命令数量 */
    int cmd_flags;          /* ★ 所有入队命令 flags 的 OR 集合
                             *   用于判断事务是否包含写命令（触发持久化） */
    int cmd_inv_flags;      /* ★ 所有入队命令 flags 的 AND 集合（取反）
                             *   与 cmd_flags 配合做更精细的标志检查 */
    size_t argv_len_sums;   /* ★ 所有命令参数的总长度
                             *   用于内存限制检查（proto-max-bulk-len） */
    int alloc;              /* ★ commands 数组的已分配大小（容量）
                             *   count <= alloc，超出时 2 倍扩容 */
} multiState;
```

### `multiCmd`：单条入队命令

```c
// server.h（multiCmd 结构体）
// 解决什么问题：存储一条入队命令的完整信息，EXEC 时直接执行
typedef struct multiCmd {
    robj **argv;            /* ★ 命令参数数组（指向已解析好的 robj） */
    int argc;               /* ★ 参数数量 */
    struct redisCommand *cmd; /* ★ 命令处理函数指针（入队时已查找好）
                               *   EXEC 时直接调用，不需要再查找 */
} multiCmd;
```

### `watchedKey`：WATCH 的双向关联

```c
// multi.c（watchedKey 结构体）
// 解决什么问题：建立 client ↔ key 的双向关联，key 被修改时 O(1) 找到所有监视客户端
typedef struct watchedKey {
    robj *key;              /* ★ 被监视的 key */
    redisDb *db;            /* ★ key 所在的数据库（不同 db 的同名 key 是不同的） */
    client *client;         /* ★ 监视这个 key 的客户端（反向引用） */
    unsigned expired:1;     /* ★ key 是否在 WATCH 后过期
                             *   过期也算"被修改"，会触发 CLIENT_DIRTY_CAS */
} watchedKey;
```

**WATCH 的双向关联结构**：

```
client.watched_keys → [watchedKey{balance, db0, clientA},
                        watchedKey{stock, db0, clientA}]

db.watched_keys["balance"] → [watchedKey{balance, db0, clientA},
                               watchedKey{balance, db0, clientB}]
db.watched_keys["stock"]   → [watchedKey{stock, db0, clientA}]
```

**为什么要双向关联？**

- `client.watched_keys`：EXEC/DISCARD 时，快速清理这个客户端的所有监视
- `db.watched_keys[key]`：key 被修改时，快速找到所有监视这个 key 的客户端

如果只有单向，其中一个方向就是 O(N) 扫描。

---

## 第二天：搞懂 MULTI/EXEC——命令是怎么入队和执行的？

### 我以为 MULTI 会做很多事

我最开始以为 `MULTI` 命令会做很多初始化工作——分配队列、设置锁之类的。

结果我去看源码，`multiCommand()` 只做了一件事：设置 `CLIENT_MULTI` 标志。

### MULTI：只设置一个标志

```c
// multi.c:56
// 解决什么问题：标记客户端进入事务模式，后续命令入队而不执行
void multiCommand(client *c) {
    /* ★ 不允许嵌套事务：已经在 MULTI 中了，不能再 MULTI */
    if (c->flags & CLIENT_MULTI) {
        addReplyError(c, "ERR MULTI calls can not be nested");
        return;
    }
    /* ★ 设置 CLIENT_MULTI 标志，进入事务模式
     *   就这一行，没有其他初始化 */
    c->flags |= CLIENT_MULTI;
    addReply(c, shared.ok);
}
```

**为什么这么简单？**

因为 `mstate` 在 `client` 创建时就已经初始化好了（`count=0, commands=NULL`），不需要在 `MULTI` 时额外分配。

### 命令入队：`processCommand()` 中的判断

```c
// server.c（processCommand 内部）
// 解决什么问题：在事务模式下，将命令入队而不执行
if (c->flags & CLIENT_MULTI &&
    c->cmd->proc != execCommand &&
    c->cmd->proc != discardCommand &&
    c->cmd->proc != multiCommand &&
    c->cmd->proc != watchCommand &&
    c->cmd->proc != quitCommand &&
    c->cmd->proc != resetCommand)
{
    /* ★ 在事务中：命令入队（不执行）
     *   例外：EXEC/DISCARD/MULTI/WATCH/QUIT/RESET 直接执行
     *   为什么这 6 个命令不入队？它们是事务控制命令，必须立即生效 */
    queueMultiCommand(c, cmd_flags);
    addReply(c, shared.queued);  // ★ 返回 QUEUED 给客户端
} else {
    /* ★ 不在事务中：正常执行命令 */
    call(c, CMD_CALL_FULL);
}
```

**我当时没想到的细节**：命令入队时，Redis 已经查找好了命令处理函数（`c->cmd`），存进 `multiCmd.cmd`。EXEC 时直接调用，不需要再查找一次。

### EXEC：执行事务

```c
// multi.c:130
// 解决什么问题：执行事务中入队的所有命令，检查 WATCH 状态
void execCommand(client *c) {
    int j;
    robj **orig_argv;
    int orig_argc, orig_argv_len;
    struct redisCommand *orig_cmd;

    /* ★ 不在事务中：报错 */
    if (!(c->flags & CLIENT_MULTI)) {
        addReplyError(c, "ERR EXEC without MULTI");
        return;
    }

    /* ★ 检查两种失败情况：
     *   CLIENT_DIRTY_EXEC：入队时有命令语法错误 → 整个事务拒绝执行
     *   CLIENT_DIRTY_CAS：WATCH 的 key 被修改了 → 事务取消，返回 nil */
    if (c->flags & (CLIENT_DIRTY_CAS | CLIENT_DIRTY_EXEC)) {
        if (c->flags & CLIENT_DIRTY_EXEC) {
            addReplyError(c, "EXECABORT Transaction discarded because of "
                "previous errors.");
        } else {
            /* ★ CLIENT_DIRTY_CAS：返回 nil（空数组），表示事务取消
             *   客户端收到 nil 后应该重试整个事务 */
            addReply(c, shared.nullarray);
        }
        discardTransaction(c);
        return;
    }

    /* ★ 取消所有 WATCH（无论事务成功还是失败，EXEC 后都取消监视）
     *   为什么在执行命令之前取消？避免执行过程中触发 touchWatchedKey */
    unwatchAllKeys(c);

    /* ★ 逐条执行入队的命令 */
    orig_argv = c->argv;
    orig_argc = c->argc;
    orig_argv_len = c->argv_len;
    orig_cmd = c->cmd;
    addReplyArrayLen(c, c->mstate.count);  // ★ 返回数组，长度 = 命令数量

    for (j = 0; j < c->mstate.count; j++) {
        /* ★ 把入队命令的参数"装载"到 client 上，复用 call() 函数 */
        c->argc = c->mstate.commands[j].argc;
        c->argv = c->mstate.commands[j].argv;
        c->cmd = c->mstate.commands[j].cmd;

        /* ★ 执行命令
         *   注意：这里不检查 ACL、不检查内存限制（已在入队时检查过）
         *   server.loading 时用 CMD_CALL_NONE（AOF 重放时不触发持久化） */
        call(c, server.loading ? CMD_CALL_NONE : CMD_CALL_FULL);

        /* ★ call() 可能修改 c->argc/argv/cmd（某些命令会改写自身参数）
         *   把修改后的值写回 mstate，保持一致性 */
        c->mstate.commands[j].argc = c->argc;
        c->mstate.commands[j].argv = c->argv;
        c->mstate.commands[j].cmd = c->cmd;
    }

    /* ★ 恢复原始命令上下文（EXEC 命令本身的参数） */
    c->argv = orig_argv;
    c->argc = orig_argc;
    c->argv_len = orig_argv_len;
    c->cmd = orig_cmd;

    /* ★ 清理事务状态：释放 mstate，清除 CLIENT_MULTI 标志 */
    discardTransaction(c);
}
```

**我当时觉得最妙的设计**：EXEC 执行每条命令时，把命令参数"装载"到 `client` 上，然后直接调用 `call()`。这样复用了整个命令执行路径（包括慢日志、统计、AOF 记录），不需要为事务单独写一套执行逻辑。

---

## 第三天：搞懂 WATCH——乐观锁是怎么实现的？

### 我踩的坑：以为 WATCH 只是记录 key

我最开始以为 WATCH 就是把 key 记录下来，EXEC 时再去检查 key 是否被修改。

结果我去看源码，发现 WATCH 建立了**双向关联**，而且检查不是在 EXEC 时做的，而是在 key 被修改的**那一刻**就标记了。

### WATCH 命令：注册监视

```c
// multi.c:200
// 解决什么问题：监视一个 key，如果在 EXEC 前被修改，事务取消
void watchCommand(client *c) {
    int j;

    /* ★ 不能在事务中 WATCH（已经 MULTI 了再 WATCH 没意义）
     *   为什么？MULTI 之后的命令都入队了，WATCH 的效果无法在入队阶段体现 */
    if (c->flags & CLIENT_MULTI) {
        addReplyError(c, "ERR WATCH inside MULTI is not allowed");
        return;
    }
    /* ★ 不能在只读副本上 WATCH（副本不处理写命令，WATCH 没有意义） */
    if (c->flags & CLIENT_READONLY) {
        addReplyError(c, "ERR WATCH not allowed for read only slaves");
        return;
    }

    for (j = 1; j < c->argc; j++)
        watchForKey(c, c->argv[j]);  // ★ 注册监视（建立双向关联）

    addReply(c, shared.ok);
}
```

### `watchForKey()`：建立双向关联

```c
// multi.c:165
// 解决什么问题：在 client.watched_keys 和 db.watched_keys 中建立双向关联
void watchForKey(client *c, robj *key) {
    list *clients = NULL;
    listIter li;
    listNode *ln;
    watchedKey *wk;

    /* ★ 检查是否已经在监视这个 key（避免重复注册）
     *   遍历 client.watched_keys，找同一个 db 的同名 key */
    listRewind(c->watched_keys, &li);
    while ((ln = listNext(&li))) {
        wk = listNodeValue(ln);
        if (wk->db == c->db && equalStringObjects(key, wk->key))
            return;  // ★ 已经在监视，直接返回
    }

    /* ★ 在 db.watched_keys 中注册（key → 客户端列表）
     *   如果这个 key 还没有被任何客户端监视，创建新的客户端列表 */
    clients = dictFetchValue(c->db->watched_keys, key);
    if (!clients) {
        clients = listCreate();
        dictAdd(c->db->watched_keys, key, clients);
        incrRefCount(key);
    }

    /* ★ 创建 watchedKey 结构，同时加入两个方向的关联 */
    wk = zmalloc(sizeof(*wk));
    wk->key = key;
    wk->client = c;
    wk->db = c->db;
    wk->expired = 0;
    incrRefCount(key);

    /* ★ 加入 client.watched_keys（client → key 方向） */
    listAddNodeTail(c->watched_keys, wk);

    /* ★ 加入 db.watched_keys[key] 的客户端列表（key → client 方向） */
    listAddNodeTail(clients, wk);
}
```

### key 被修改时：`touchWatchedKey()` 立刻标记

```c
// multi.c:240
// 解决什么问题：当 key 被修改时，通知所有监视这个 key 的客户端
void touchWatchedKey(redisDb *db, robj *key) {
    list *clients;
    listIter li;
    listNode *ln;

    /* ★ 快速路径：没有任何 WATCH，直接返回
     *   大多数情况下没有 WATCH，这个检查避免了哈希表查找开销 */
    if (dictSize(db->watched_keys) == 0) return;

    /* ★ 查找监视这个 key 的客户端列表 */
    clients = dictFetchValue(db->watched_keys, key);
    if (!clients) return;

    /* ★ 遍历所有监视这个 key 的客户端，立刻标记 CLIENT_DIRTY_CAS
     *   注意：是"立刻标记"，不是等到 EXEC 时再检查
     *   这样 EXEC 时只需要检查一个标志位，O(1) */
    listRewind(clients, &li);
    while ((ln = listNext(&li))) {
        watchedKey *wk = listNodeValue(ln);
        client *c = wk->client;
        c->flags |= CLIENT_DIRTY_CAS;  // ★ 标记：这个客户端的 WATCH 已经失效
    }
}
```

**`touchWatchedKey()` 在哪里被调用？**

```c
// db.c（每次修改 key 时都会调用）
void signalModifiedKey(client *c, redisDb *db, robj *key) {
    touchWatchedKey(db, key);           // ★ 通知 WATCH 监视者
    trackingInvalidateKey(c, key, 1);   // ★ 同时通知客户端缓存追踪（CLIENT TRACKING）
}
```

`signalModifiedKey()` 被 `dbAdd()`、`dbOverwrite()`、`dbDelete()`、`dbFlush()` 等所有写操作调用。

**我当时没想到的细节**：`touchWatchedKey()` 的快速路径——`dictSize(db->watched_keys) == 0` 时直接返回。这意味着没有 WATCH 的情况下，每次写操作的额外开销只是一次整数比较，几乎为零。

---

## 第四天：把所有东西串起来——一次完整的 WATCH + MULTI/EXEC

### 我想搞清楚的问题

我想知道：当我执行一个完整的 `WATCH → MULTI → EXEC` 流程时，Redis 内部到底发生了什么？

### 完整时间线（事务被取消的场景）

```
场景：实现"如果 balance >= 100，则扣款 10"的原子操作

T=0s    客户端 A: WATCH balance
        → watchForKey(c, "balance")
        → client_A.watched_keys = [watchedKey{balance, db0, clientA}]
        → db.watched_keys["balance"] = [watchedKey{balance, db0, clientA}]
        ↓
T=0s    客户端 A: GET balance → 100
        ↓
T=0s    客户端 A: MULTI
        → client_A.flags |= CLIENT_MULTI
        ↓
T=0s    客户端 A: SET balance 90
        → queueMultiCommand：入队，不执行
        → client_A.mstate.commands[0] = {SET, ["balance","90"], cmd}
        → client_A.mstate.count = 1
        ↓
T=0s+   客户端 B: SET balance 50
        → dbOverwrite → signalModifiedKey → touchWatchedKey
        → client_A.flags |= CLIENT_DIRTY_CAS  ← 立刻标记！
        ↓
T=0s+   客户端 A: EXEC
        → 检查 CLIENT_DIRTY_CAS：已设置！
        → addReply(c, shared.nullarray)  ← 返回 nil
        → discardTransaction(c)：
          - 清空 mstate（释放命令数组）
          - unwatchAllKeys（清理双向关联）
          - 清除 CLIENT_MULTI / CLIENT_DIRTY_CAS 标志
        ↓
        客户端 A 收到 nil，知道事务失败，重试：
        WATCH balance → GET balance → 50 → MULTI → SET balance 40 → EXEC → OK
```

### 完整时间线（事务成功的场景）

```
T=0s    客户端 A: WATCH balance
        → 建立双向关联
        ↓
T=0s    客户端 A: GET balance → 100
        ↓
T=0s    客户端 A: MULTI
        → client_A.flags |= CLIENT_MULTI
        ↓
T=0s    客户端 A: SET balance 90
        → 入队，mstate.count = 1
        ↓
        （没有其他客户端修改 balance）
        ↓
T=0s+   客户端 A: EXEC
        → 检查 CLIENT_DIRTY_CAS：未设置 ✅
        → unwatchAllKeys（提前取消监视）
        → 逐条执行：
          call(c, CMD_CALL_FULL) for SET balance 90
          → balance = 90
        → discardTransaction(c)：清理 mstate
        → 返回 [OK]
```

### 验证：用 redis-cli 观察 WATCH 的 CAS 效果

```bash
# 终端 1：客户端 A
$ ./src/redis-cli -p 6379
127.0.0.1:6379> SET balance 100
OK
127.0.0.1:6379> WATCH balance
OK
127.0.0.1:6379> MULTI
OK
127.0.0.1:6379> SET balance 90
QUEUED
# 此时切换到终端 2...

# 终端 2：客户端 B（在客户端 A 执行 EXEC 之前）
$ ./src/redis-cli -p 6379
127.0.0.1:6379> SET balance 50
OK

# 回到终端 1：
127.0.0.1:6379> EXEC
(nil)   ← ✅ 事务取消！balance 被修改了

127.0.0.1:6379> GET balance
"50"    ← ✅ 客户端 B 的修改生效，客户端 A 的事务被取消
```

---

## 总结：三个最重要的设计决策

| 决策 | 原因 | 源码位置 |
|------|------|---------|
| WATCH 用双向关联（client ↔ db） | key 被修改时 O(1) 找到所有监视客户端 | `multi.c:165` |
| key 修改时立刻标记 CLIENT_DIRTY_CAS | EXEC 时只需检查一个标志位，O(1) | `multi.c:240` |
| EXEC 时复用 call() 执行命令 | 复用整个命令执行路径，不需要为事务单独写执行逻辑 | `multi.c:130` |

### 两个最容易忽略的细节

1. **EXEC 后自动取消所有 WATCH**：无论事务成功还是失败，EXEC 后都会调用 `unwatchAllKeys()`，不需要手动 UNWATCH
2. **WATCH 的 key 过期也会触发 CLIENT_DIRTY_CAS**：`watchedKey.expired = 1` 标记，过期的 key 被访问时也会标记事务失效

### 想深入看源码？

- 完整数据结构字段分析（6项标准）→ [`Transaction-Complete.md`](./Transaction-Complete.md) 第1部分
- `discardTransaction()` 的完整清理流程 → `Transaction-Complete.md` 第2.3节
- GDB 验证数据（watched_keys/mstate 状态）→ `Transaction-Complete.md` 第3部分
