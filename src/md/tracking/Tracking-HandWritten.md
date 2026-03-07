# Redis Tracking（客户端缓存追踪）手写笔记

> 这不是教程，是我自己啃 Redis Tracking 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：我第一次遇到客户端缓存读到脏数据的问题

### 现象

我们有一个服务，把 Redis 里的热点数据缓存在本地内存里（用一个 `HashMap<String, String>` 存着）。

逻辑很简单：
1. 先查本地缓存，命中就直接返回
2. 本地缓存没有，就去 Redis 查，查到了存进本地缓存

这样可以省掉大量的网络往返，延迟从 1ms 降到 10μs。

但有一天，我们发现一个 bug：某个 key 的值在 Redis 里已经更新了，但客户端读到的还是旧值，持续了好几分钟。

### 问题根源

本地缓存没有失效机制。

Redis 里的值更新了，但本地 `HashMap` 里的旧值没有被清除，客户端一直读旧值。

### 我最开始的解法是错的

我的第一个想法：给本地缓存加 TTL，比如 30 秒过期。

这样最多 30 秒后，本地缓存失效，客户端会重新去 Redis 查最新值。

但这个方案有两个问题：
1. **TTL 期间仍然读脏数据**：如果 key 刚被更新，最多要等 30 秒才能读到新值
2. **TTL 太短会失去缓存效果**：TTL 设成 1 秒，缓存命中率很低，和不缓存差不多

### Redis 6.0 的解法：Client-Side Caching（客户端缓存追踪）

Redis 6.0 引入了 **Client-Side Caching（CSC）** 机制，核心思路是：

**Redis 服务端记住"哪个客户端读过哪些 key"，当这些 key 被修改时，主动推送失效通知给对应的客户端。**

```
客户端 A：GET user:1001 → Redis 返回 "Alice"
          Redis 记录：user:1001 被客户端 A 读过

客户端 B：SET user:1001 "Bob"
          Redis 发现 user:1001 被修改了
          Redis 主动推送给客户端 A：invalidate [user:1001]

客户端 A：收到失效通知，从本地缓存删除 user:1001
          下次读 user:1001 时，重新去 Redis 查
```

这样客户端本地缓存可以**无限期缓存**，只有在收到失效通知时才清除，不需要 TTL。

---

## 第一天：搞懂核心数据结构——两棵 Radix Tree

### 我的第一个问题

Redis 怎么记住"哪个客户端读过哪些 key"？

最朴素的想法：用一个 `HashMap<key, Set<clientId>>` 来存。

Redis 实际用的是两棵 **Radix Tree（基数树）**：

```c
// tracking.c:46
rax *TrackingTable = NULL;  // ★ key → Set<clientId>
rax *PrefixTable = NULL;    // ★ prefix → bcastState（BCAST 模式专用）
```

### TrackingTable：普通模式的核心

`TrackingTable` 是一棵 Radix Tree：
- **key**：Redis key 的字节串（如 `"user:1001"`）
- **value**：另一棵 Radix Tree，存储读过这个 key 的所有客户端 ID

```
TrackingTable（Radix Tree）
  ├── "user:1001" → rax{ clientId=101, clientId=203 }
  ├── "user:1002" → rax{ clientId=101 }
  ├── "order:5001" → rax{ clientId=203 }
  └── ...
```

**为什么用 Radix Tree 而不是 HashMap？**

Radix Tree 对有公共前缀的 key 有天然的压缩效果。

比如 `user:1001`、`user:1002`、`user:1003` 这三个 key，在 Radix Tree 里共享 `user:100` 这个前缀节点，内存占用比三个独立的 HashMap entry 少很多。

而 Redis 的 key 通常有大量公共前缀（`user:`、`order:`、`session:` 等），Radix Tree 的压缩效果非常好。

### PrefixTable：BCAST 模式的核心

`PrefixTable` 也是一棵 Radix Tree：
- **key**：前缀字节串（如 `"user:"`）
- **value**：`bcastState` 结构

```c
// tracking.c:57
typedef struct bcastState {
    rax *keys;      // ★ 本次事件循环周期内被修改的 key（临时收集）
    rax *clients;   // ★ 订阅了这个前缀的所有客户端指针
} bcastState;
```

**BCAST 模式的工作方式**：

```
客户端 A：CLIENT TRACKING on BCAST PREFIX user:
          → PrefixTable["user:"].clients 加入客户端 A

某个 key 被修改（如 SET user:1001 "Bob"）：
          → trackingRememberKeyToBroadcast() 检查 "user:1001" 是否匹配前缀 "user:"
          → 匹配！把 "user:1001" 加入 PrefixTable["user:"].keys

事件循环结束时（beforeSleep）：
          → trackingBroadcastInvalidationMessages() 遍历 PrefixTable
          → 对每个前缀，把 keys 里的所有 key 批量发送给 clients 里的所有客户端
          → 清空 keys，等待下一轮收集
```

**BCAST 模式 vs 普通模式的核心区别**：

| 特性 | 普通模式 | BCAST 模式 |
|------|---------|-----------|
| 服务端记录什么 | 每个 key 被哪些客户端读过 | 哪些客户端订阅了哪些前缀 |
| 失效通知触发条件 | key 被修改，且有客户端读过它 | key 被修改，且匹配某个前缀 |
| 客户端是否需要先读 key | 是（读了才会被记录） | 否（只要 key 匹配前缀就会收到通知） |
| 服务端内存压力 | 高（每个 key 都要记录） | 低（只记录前缀） |
| 误报率 | 低（精确追踪） | 高（前缀匹配，可能收到不在本地缓存的 key 的通知） |

> **我踩的第一个坑**：我以为 BCAST 模式是"广播给所有客户端"。
>
> 实际上，BCAST 是"按前缀广播"——只有订阅了匹配前缀的客户端才会收到通知。
>
> 如果客户端执行 `CLIENT TRACKING on BCAST PREFIX user:`，它只会收到 `user:` 开头的 key 的失效通知，不会收到 `order:` 开头的 key 的通知。
>
> 如果执行 `CLIENT TRACKING on BCAST`（不带 PREFIX），则订阅空前缀 `""`，匹配所有 key，相当于真正的"广播给所有 key 的变更"。

---

## 第二天：搞懂完整链路——从 GET 到失效通知

### 链路一：普通模式下，GET 之后 Redis 记录了什么

```
客户端执行 GET user:1001
    ↓
call()（server.c:3827）
    ↓
trackingRememberKeys(server.current_client, c)
    ↓
trackingRememberKeys()（tracking.c:220）
    ├── 检查 optin/optout 标志（决定是否跳过）
    ├── getKeysFromCommand() 获取命令涉及的所有 key
    └── 对每个 key：
        ├── raxFind(TrackingTable, key) 查找是否已有记录
        ├── 没有 → raxNew() 创建新的 clientId 集合
        └── raxTryInsert(ids, &c->id) 把客户端 ID 插入集合
```

**关键源码**（`tracking.c:220`）：

```c
void trackingRememberKeys(client *c) {
    // ★ optin 模式：只有显式执行 CLIENT CACHING yes 后才记录
    uint64_t optin = c->flags & CLIENT_TRACKING_OPTIN;
    // ★ optout 模式：只有显式执行 CLIENT CACHING no 后才跳过
    uint64_t optout = c->flags & CLIENT_TRACKING_OPTOUT;
    uint64_t caching_given = c->flags & CLIENT_TRACKING_CACHING;
    if ((optin && !caching_given) || (optout && caching_given)) return;

    getKeysResult result = GETKEYS_RESULT_INIT;
    int numkeys = getKeysFromCommand(c->cmd,c->argv,c->argc,&result);
    if (!numkeys) { getKeysFreeResult(&result); return; }

    keyReference *keys = result.keys;
    for(int j = 0; j < numkeys; j++) {
        int idx = keys[j].pos;
        sds sdskey = c->argv[idx]->ptr;
        // ★ 查找 TrackingTable 中是否已有这个 key 的记录
        rax *ids = raxFind(TrackingTable,(unsigned char*)sdskey,sdslen(sdskey));
        if (ids == raxNotFound) {
            ids = raxNew();  // ★ 没有 → 创建新的 clientId 集合
            raxTryInsert(TrackingTable,(unsigned char*)sdskey,sdslen(sdskey),ids,NULL);
        }
        // ★ 把当前客户端 ID 插入集合（TryInsert：已存在则跳过）
        if (raxTryInsert(ids,(unsigned char*)&c->id,sizeof(c->id),NULL,NULL))
            TrackingTableTotalItems++;  // ★ 全局计数 +1
    }
    getKeysFreeResult(&result);
}
```

**注意**：`trackingRememberKeys` 只在**只读命令**执行后调用（`call()` 里判断 `CMD_READONLY`）。

写命令不需要记录，因为写命令会触发失效通知，不需要追踪。

### 链路二：SET 之后，失效通知怎么发出去

```
客户端执行 SET user:1001 "Bob"
    ↓
setCommand() → dbAdd()/dbOverwrite()
    ↓
signalModifiedKey(c, db, key)（db.c:556）
    ├── touchWatchedKey()（WATCH 机制）
    └── trackingInvalidateKey(c, key, bcast=1)（tracking.c:340）
        ├── 如果 bcast=1 且 PrefixTable 非空：
        │   └── trackingRememberKeyToBroadcast()（收集到 bcastState.keys）
        ├── raxFind(TrackingTable, key) 查找读过这个 key 的客户端
        ├── 遍历所有客户端 ID：
        │   ├── lookupClientByID(id) 找到客户端对象
        │   ├── 跳过：客户端已断开 / 未开启 tracking / 是 BCAST 模式
        │   ├── 跳过：NOLOOP 模式且是当前客户端自己修改的
        │   └── sendTrackingMessage(target, key, keylen, 0)  ← 发送失效通知
        └── 从 TrackingTable 删除这个 key 的记录（释放内存）
```

**关键源码**（`tracking.c:340`）：

```c
void trackingInvalidateKey(client *c, robj *keyobj, int bcast) {
    if (TrackingTable == NULL) return;

    unsigned char *key = (unsigned char*)keyobj->ptr;
    size_t keylen = sdslen(keyobj->ptr);

    // ★ BCAST 模式：把 key 收集到对应前缀的 bcastState.keys 里
    //   不立即发送，等事件循环结束时批量发送（减少网络往返）
    if (bcast && raxSize(PrefixTable) > 0)
        trackingRememberKeyToBroadcast(c,(char *)key,keylen);

    // ★ 普通模式：查找读过这个 key 的所有客户端
    rax *ids = raxFind(TrackingTable,key,keylen);
    if (ids == raxNotFound) return;  // ★ 没有客户端读过这个 key，直接返回

    raxIterator ri;
    raxStart(&ri,ids);
    raxSeek(&ri,"^",NULL,0);
    while(raxNext(&ri)) {
        uint64_t id;
        memcpy(&id,ri.key,sizeof(id));
        client *target = lookupClientByID(id);

        // ★ 跳过无效客户端
        if (target == NULL ||
            !(target->flags & CLIENT_TRACKING)||
            target->flags & CLIENT_TRACKING_BCAST)
        {
            continue;
        }

        // ★ NOLOOP：不给自己发失效通知（自己改的 key，自己知道）
        if (target->flags & CLIENT_TRACKING_NOLOOP &&
            target == server.current_client)
        {
            continue;
        }

        // ★ 特殊情况：当前客户端正在执行命令时，延迟发送
        //   （避免失效通知和命令响应交错）
        if (target == server.current_client && server.fixed_time_expire) {
            incrRefCount(keyobj);
            listAddNodeTail(server.tracking_pending_keys, keyobj);
        } else {
            sendTrackingMessage(target,(char *)keyobj->ptr,sdslen(keyobj->ptr),0);
        }
    }
    raxStop(&ri);

    // ★ 关键：发完通知后，立即从 TrackingTable 删除这个 key 的记录
    //   下次有客户端再读这个 key，才会重新记录
    TrackingTableTotalItems -= raxSize(ids);
    raxFree(ids);
    raxRemove(TrackingTable,(unsigned char*)key,keylen,NULL);
}
```

**为什么发完通知后立即删除 TrackingTable 里的记录？**

这是我当时最困惑的地方。

删除记录的原因：**失效通知已经发出去了，客户端会清除本地缓存，不需要再追踪这个 key 了。**

如果不删除，下次这个 key 再被修改，还会再发一次失效通知——但客户端本地缓存里已经没有这个 key 了（上次通知后已经清除），发了也是白发，浪费网络。

删除后，如果客户端再次读这个 key，`trackingRememberKeys` 会重新把它加入 TrackingTable，开始新一轮追踪。

---

## 第三天：搞懂失效通知的发送方式——RESP3 vs RESP2

### 我的第一个问题

失效通知怎么发给客户端？

客户端和 Redis 之间只有一条 TCP 连接，这条连接上既有命令请求/响应，又要发失效通知，怎么区分？

### RESP3：Push 消息

Redis 6.0 引入了 RESP3 协议，支持 **Push 消息**（服务端主动推送，不是对某个命令的响应）。

失效通知用 Push 消息发送：

```
*2\r\n
$10\r\n
invalidate\r\n
*1\r\n
$9\r\n
user:1001\r\n
```

客户端收到 Push 消息后，知道这不是某个命令的响应，而是服务端主动推送的失效通知。

**关键源码**（`tracking.c:270`）：

```c
void sendTrackingMessage(client *c, char *keyname, size_t keylen, int proto) {
    // ...
    if (c->resp > 2) {
        // ★ RESP3：发送 Push 消息
        //   格式：*2 → ["invalidate", [key1, key2, ...]]
        addReplyPushLen(c,2);
        addReplyBulkCBuffer(c,"invalidate",10);
    } else if (using_redirection && c->flags & CLIENT_PUBSUB) {
        // ★ RESP2 + 重定向 + 目标客户端在 PubSub 模式：
        //   通过 __redis__:invalidate 频道发送 PubSub 消息
        addReplyPubsubMessage(c,TrackingChannelName,NULL,shared.messagebulk);
    } else {
        // ★ RESP2 且没有重定向：无法发送，直接返回
        //   RESP2 不支持在同一连接上混合命令响应和推送消息
        if (!(old_flags & CLIENT_PUSHING)) c->flags &= ~CLIENT_PUSHING;
        return;
    }
    // ...
}
```

### RESP2 的解决方案：重定向（REDIRECT）

RESP2 不支持 Push 消息，怎么办？

Redis 提供了 **REDIRECT** 机制：

```
客户端 A（RESP2，执行命令）：
  CLIENT TRACKING on REDIRECT 200
  → 失效通知不发给我，发给 ID=200 的客户端

客户端 B（ID=200，RESP2，订阅了 __redis__:invalidate 频道）：
  SUBSCRIBE __redis__:invalidate
  → 通过 PubSub 接收失效通知
```

这样客户端 A 专门用来执行命令，客户端 B 专门用来接收失效通知，两条连接各司其职。

> **我踩的第二个坑**：我以为 RESP2 客户端可以直接用 `CLIENT TRACKING on` 接收失效通知。
>
> 实际上，RESP2 客户端如果不指定 REDIRECT，`sendTrackingMessage` 会直接 return，什么都不发。
>
> RESP2 客户端必须：
> 1. 用 `CLIENT TRACKING on REDIRECT <id>` 指定一个接收通知的客户端 ID
> 2. 那个客户端必须订阅 `__redis__:invalidate` 频道（PubSub 模式）
>
> 或者直接升级到 RESP3（`HELLO 3`），就可以在同一连接上接收 Push 消息。

---

## 第四天：搞懂 4 个模式选项——OPTIN / OPTOUT / NOLOOP / BCAST

### OPTIN：只追踪我明确说要追踪的 key

默认情况下，开启 tracking 后，客户端读的**所有** key 都会被追踪。

如果客户端只想追踪部分 key，可以用 OPTIN 模式：

```bash
CLIENT TRACKING on OPTIN
# 现在读 key 不会被追踪

CLIENT CACHING yes
GET user:1001   # ← 这个 key 会被追踪（因为前面说了 CACHING yes）

GET user:1002   # ← 这个 key 不会被追踪（没有说 CACHING yes）
```

`CLIENT CACHING yes` 只对**紧接着的下一个命令**有效，执行完后 `CLIENT_TRACKING_CACHING` 标志会被清除。

**源码判断逻辑**（`tracking.c:222`）：

```c
uint64_t optin = c->flags & CLIENT_TRACKING_OPTIN;
uint64_t optout = c->flags & CLIENT_TRACKING_OPTOUT;
uint64_t caching_given = c->flags & CLIENT_TRACKING_CACHING;
// ★ optin 模式 且 没有给 CACHING yes → 跳过（不追踪）
// ★ optout 模式 且 给了 CACHING no  → 跳过（不追踪）
if ((optin && !caching_given) || (optout && caching_given)) return;
```

### OPTOUT：只排除我明确说不追踪的 key

和 OPTIN 相反：默认追踪所有 key，但可以用 `CLIENT CACHING no` 排除某个 key：

```bash
CLIENT TRACKING on OPTOUT
# 现在读 key 默认都会被追踪

CLIENT CACHING no
GET user:1001   # ← 这个 key 不会被追踪（因为前面说了 CACHING no）

GET user:1002   # ← 这个 key 会被追踪（默认追踪）
```

### NOLOOP：不给自己发失效通知

默认情况下，如果客户端 A 修改了一个 key，而客户端 A 自己也读过这个 key（在 TrackingTable 里有记录），Redis 会给客户端 A 发失效通知。

但客户端 A 自己修改的 key，自己肯定知道新值，不需要失效通知。

NOLOOP 模式：**不给修改 key 的客户端自己发失效通知**。

```c
// tracking.c:370
// ★ NOLOOP：如果目标客户端就是当前正在执行命令的客户端，跳过
if (target->flags & CLIENT_TRACKING_NOLOOP &&
    target == server.current_client)
{
    continue;
}
```

### BCAST：按前缀广播，不需要先读 key

前面已经介绍过，这里补充一个细节：

BCAST 模式下，失效通知**不是立即发送**的，而是在事件循环结束时（`beforeSleep`）批量发送：

```c
// server.c（beforeSleep 里）
trackingBroadcastInvalidationMessages();
```

**为什么要批量发送？**

一次事件循环里可能有多个 key 被修改，如果每次修改都立即发送，可能给同一个客户端发多条消息。

批量发送可以把多个 key 合并成一条消息：

```
*3\r\n
$10\r\n
invalidate\r\n
*3\r\n
$9\r\n
user:1001\r\n
$9\r\n
user:1002\r\n
$9\r\n
user:1003\r\n
```

一条消息通知 3 个 key 失效，比 3 条消息效率高很多。

---

## 第五天：验证——用 redis-cli 把所有概念跑一遍

### 验证普通模式（RESP3）

```bash
# 启动 Redis
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# === 终端 1：客户端 A，使用 RESP3 ===
$ ./src/redis-cli -3 -p 6379
# -3 参数：使用 RESP3 协议（自动发送 HELLO 3）

127.0.0.1:6379> CLIENT TRACKING on
→ OK
✅ 验证：开启 tracking

127.0.0.1:6379> GET user:1001
→ (nil)
# Redis 记录：user:1001 被这个客户端读过

# === 终端 2：客户端 B，修改 key ===
$ ./src/redis-cli -p 6379
127.0.0.1:6379> SET user:1001 "Alice"
→ OK

# === 回到终端 1 ===
# 客户端 A 收到 Push 消息（失效通知）：
→ 1) "invalidate"
   2) 1) "user:1001"
✅ 验证：key 被修改后，客户端 A 收到失效通知
```

### 验证 NOLOOP 模式

```bash
# === 终端 1：开启 NOLOOP ===
127.0.0.1:6379> CLIENT TRACKING on NOLOOP
→ OK

127.0.0.1:6379> GET user:1002
→ (nil)
# Redis 记录：user:1002 被这个客户端读过

127.0.0.1:6379> SET user:1002 "Bob"
→ OK
# 自己修改了 user:1002，但因为 NOLOOP，不会收到失效通知

# 没有收到任何 Push 消息
✅ 验证：NOLOOP 模式下，自己修改的 key 不会收到失效通知
```

### 验证 BCAST 模式

```bash
# === 终端 1：开启 BCAST 模式，订阅 user: 前缀 ===
127.0.0.1:6379> CLIENT TRACKING on BCAST PREFIX user:
→ OK

# === 终端 2：修改 user: 开头的 key ===
127.0.0.1:6379> SET user:1003 "Charlie"
→ OK

# === 回到终端 1 ===
# 收到失效通知（事件循环结束时批量发送）：
→ 1) "invalidate"
   2) 1) "user:1003"
✅ 验证：BCAST 模式下，匹配前缀的 key 被修改后收到通知（不需要先读这个 key）

# === 终端 2：修改 order: 开头的 key ===
127.0.0.1:6379> SET order:5001 "item"
→ OK

# === 回到终端 1 ===
# 没有收到任何通知（order: 不匹配 user: 前缀）
✅ 验证：BCAST 模式下，不匹配前缀的 key 修改不会收到通知
```

### 验证 TrackingTable 的内存限制

```bash
# === 设置 TrackingTable 最大 key 数为 100 ===
$ ./src/redis-cli CONFIG SET tracking-table-max-keys 100
→ OK

# === 写入 200 个 key 并让客户端读取 ===
$ for i in $(seq 1 200); do ./src/redis-cli -3 -p 6379 GET "key:$i" > /dev/null; done

# === 查看 TrackingTable 状态 ===
$ ./src/redis-cli INFO clients | grep tracking
→ tracking_clients:0

$ ./src/redis-cli INFO stats | grep tracking
→ tracking_table_entries:100   ← 被限制在 100 以内
✅ 验证：tracking-table-max-keys 限制生效，超出部分被随机淘汰并发送失效通知
```

### 验证 FLUSHDB 时的全量失效

```bash
# === 终端 1：开启 tracking ===
127.0.0.1:6379> CLIENT TRACKING on
→ OK
127.0.0.1:6379> GET user:1001
→ "Alice"

# === 终端 2：FLUSHDB ===
127.0.0.1:6379> FLUSHDB
→ OK

# === 回到终端 1 ===
# 收到 NULL 失效通知（表示所有 key 都失效了）：
→ 1) "invalidate"
   2) (nil)
✅ 验证：FLUSHDB 后，客户端收到 NULL 失效通知，表示所有本地缓存都应该清除
```

---

## 总结：三个最容易混淆的点

1. **BCAST 模式不是"广播给所有客户端"，而是"按前缀广播"**
   - `CLIENT TRACKING on BCAST PREFIX user:` → 只收到 `user:` 开头的 key 的通知
   - `CLIENT TRACKING on BCAST`（不带 PREFIX）→ 订阅空前缀，匹配所有 key
   - BCAST 模式下，客户端不需要先读 key，只要 key 匹配前缀就会收到通知

2. **RESP2 客户端必须用 REDIRECT，不能直接接收失效通知**
   - RESP2 不支持 Push 消息，`sendTrackingMessage` 对 RESP2 且无重定向的客户端直接 return
   - 解决方案：用两条连接，一条执行命令（REDIRECT 到另一条），另一条订阅 `__redis__:invalidate` 频道
   - 或者直接升级到 RESP3（`HELLO 3`）

3. **失效通知发出后，TrackingTable 里的记录会被立即删除**
   - 不是"一直追踪，每次修改都通知"
   - 而是"通知一次后停止追踪，客户端再次读 key 才重新开始追踪"
   - 这样避免了重复发送无效的失效通知（客户端本地缓存已经清除了）

### 想深入看源码？

- TrackingTable 的 Radix Tree 结构 → `tracking.c:46`
- `trackingRememberKeys()` 完整实现 → `tracking.c:220`
- `trackingInvalidateKey()` 完整实现 → `tracking.c:340`
- `sendTrackingMessage()` RESP3/RESP2 分支 → `tracking.c:270`
- `trackingBroadcastInvalidationMessages()` BCAST 批量发送 → `tracking.c:590`
- `trackingLimitUsedSlots()` 内存限制 → `tracking.c:490`
