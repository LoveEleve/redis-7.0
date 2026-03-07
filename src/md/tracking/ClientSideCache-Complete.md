# 客户端缓存（Client-Side Caching）完整分析

> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理 ⭐

### 0.1 解决什么问题

Redis 是内存数据库，但客户端每次读取数据都要走网络，在高频读场景下网络 RTT 成为瓶颈。

**朴素方案**：客户端自己缓存热点 key → 问题：key 被修改后客户端不知道，读到脏数据。

**Redis 的解法**：服务端帮客户端"盯着"它读过的 key，一旦 key 被修改，立刻推送 invalidation（失效）消息给客户端，客户端收到后删除本地缓存。这就是 **Client-Side Caching（CSC）**。

### 0.2 为什么这样设计

| 设计决策 | 原因 |
|---------|------|
| 服务端维护 TrackingTable（key → clientID集合） | 客户端不需要主动轮询，服务端主动推送，延迟最低 |
| 用 rax（基数树）存储 key | key 是字符串，rax 前缀共享节省内存，查找 O(key_len) |
| 失效后立即删除 TrackingTable 中该 key 的记录 | 避免无限增长；下次客户端再读该 key 时重新记录 |
| BCAST 模式用前缀匹配 | 服务端无需记录每个客户端读了哪些 key，内存更省 |
| 支持 RESP3 Push 消息 | RESP2 只能请求-响应，无法在同一连接推送；RESP3 支持服务端主动 Push |

### 0.3 两种工作模式对比

```
模式一：普通 Tracking（默认）
  客户端读 key → 服务端记录 (key → clientID)
  key 被修改 → 查 TrackingTable → 推送 invalidation

模式二：BCAST（广播）
  客户端订阅前缀 → 服务端记录 (prefix → clientID集合)
  key 被修改 → 匹配前缀 → 攒到 bcastState.keys
  每个事件循环结束 → 批量推送 invalidation
```

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 涉及的数据结构清单

| 结构 | 位置 | 作用 |
|------|------|------|
| `rax *TrackingTable` | tracking.c 全局变量 | 普通模式：key → rax(clientID集合) |
| `rax *PrefixTable` | tracking.c 全局变量 | BCAST模式：prefix → bcastState |
| `bcastState` | tracking.c:55 | BCAST模式下每个前缀的状态 |
| `client.client_tracking_redirection` | server.h:1173 | 重定向目标客户端ID |
| `client.client_tracking_prefixes` | server.h:1174 | 客户端订阅的前缀集合 |
| `server.tracking_pending_keys` | server.h:1836 | 待发送的失效消息队列 |

---

### 1.2 TrackingTable（全局 rax 树）

**创建位置**：`enableTracking()` → tracking.c:196，第一个客户端开启 tracking 时懒创建。

**结构**：两层嵌套 rax 树

```
TrackingTable (rax)
  ├── "user:1001" → rax { clientID=3, clientID=7 }
  ├── "order:500" → rax { clientID=3 }
  └── "stock:A"  → rax { clientID=9 }
```

- 外层 rax：key = Redis key 名（字节串），value = 内层 rax 指针
- 内层 rax：key = `uint64_t clientID`（8字节），value = NULL（只需存在性）

**关键字段生命周期**：

| 操作 | 谁触发 | 效果 |
|------|--------|------|
| 插入 `(key, clientID)` | `trackingRememberKeys()` | 客户端执行只读命令后 |
| 删除整个 key 条目 | `trackingInvalidateKey()` | key 被修改时，发完 invalidation 后立即删除 |
| 全部清空 | `trackingInvalidateKeysOnFlush()` | FLUSHALL/FLUSHDB 时 |
| 随机淘汰 | `trackingLimitUsedSlots()` | 超过 `tracking_table_max_keys` 时 |

**TrackingTableTotalItems**：记录所有内层 rax 中 clientID 的总数量，用于内存估算。

---

### 1.3 PrefixTable（全局 rax 树）

**创建位置**：`enableTracking()` → tracking.c:197，与 TrackingTable 同时懒创建。

**结构**：

```
PrefixTable (rax)
  ├── "cache:" → bcastState { keys=rax{...}, clients=rax{clientPtr=3, clientPtr=7} }
  ├── "user:"  → bcastState { keys=rax{...}, clients=rax{clientPtr=9} }
  └── ""       → bcastState { ... }  ← 空前缀 = 订阅所有 key
```

- key = 前缀字符串（字节串）
- value = `bcastState *`

---

### 1.4 bcastState 结构体

**源码位置**：tracking.c:55

```c
typedef struct bcastState {
    rax *keys;      /* Keys modified in the current event loop cycle. */
    rax *clients;   /* Clients subscribed to the notification events for this prefix. */
} bcastState;
```

**sizeof**：16 字节（两个指针）

| 字段 | 类型 | 含义 |
|------|------|------|
| `keys` | `rax *` | 本轮事件循环中被修改的 key 集合（key=key名, value=最后修改该key的client指针，用于 NOLOOP） |
| `clients` | `rax *` | 订阅该前缀的客户端指针集合（key=client指针字节串, value=NULL） |

**生命周期**：
- 创建：`enableBcastTrackingForPrefix()` → tracking.c:155，第一个客户端订阅某前缀时
- `keys` 每轮事件循环结束后清空（`trackingBroadcastInvalidationMessages()` 末尾 `raxFree` + `raxNew`）
- 销毁：`disableTracking()` → 最后一个客户端取消订阅该前缀时

---

### 1.5 client 结构体中的 tracking 相关字段

**源码位置**：server.h:1173

```c
uint64_t client_tracking_redirection;  /* 重定向目标客户端ID，0=不重定向 */
rax *client_tracking_prefixes;         /* BCAST模式下该客户端订阅的前缀集合 */
```

**client_tracking_redirection**：
- 用途：将 invalidation 消息发给另一个客户端（通常是专门处理失效的连接）
- 场景：RESP2 客户端无法在同一连接接收 Push，可以用另一个 RESP2+PubSub 连接接收

**client_tracking_prefixes**：
- 仅 BCAST 模式使用
- key = 前缀字符串，value = NULL（只需存在性）
- 用于 `disableTracking()` 时快速找到该客户端订阅的所有前缀并清理

---

### 1.6 CLIENT_TRACKING 相关 flags

**源码位置**：server.h:346

```c
#define CLIENT_TRACKING              (1ULL<<31)  // 已开启 tracking
#define CLIENT_TRACKING_BROKEN_REDIR (1ULL<<32)  // 重定向目标已失效
#define CLIENT_TRACKING_BCAST        (1ULL<<33)  // BCAST 模式
#define CLIENT_TRACKING_OPTIN        (1ULL<<34)  // opt-in 模式（默认不追踪，需 CACHING yes）
#define CLIENT_TRACKING_OPTOUT       (1ULL<<35)  // opt-out 模式（默认追踪，需 CACHING no 跳过）
#define CLIENT_TRACKING_CACHING      (1ULL<<36)  // 当前命令已给出 CACHING yes/no
#define CLIENT_TRACKING_NOLOOP       (1ULL<<37)  // 不向自己发送 invalidation
```

**值域图**：

```
CLIENT_TRACKING_OPTIN + CLIENT_TRACKING_CACHING(yes)  → 追踪本次命令
CLIENT_TRACKING_OPTIN + 无 CACHING                    → 不追踪
CLIENT_TRACKING_OPTOUT + CLIENT_TRACKING_CACHING(no)  → 不追踪本次命令
CLIENT_TRACKING_OPTOUT + 无 CACHING                   → 追踪
```

---

### 1.7 server.tracking_pending_keys

**源码位置**：server.h:1836

```c
list *tracking_pending_keys;  /* tracking invalidation keys pending to flush */
```

**用途**：当 `target == server.current_client`（即客户端修改了自己读过的 key）且处于命令执行中（`server.fixed_time_expire > 0`）时，不能立即发送 invalidation（会与命令响应交错），先放入此队列，命令执行完后统一发送。

**生命周期**：
- 入队：`trackingInvalidateKey()` → 检测到 target == current_client 时
- 出队：`trackingHandlePendingKeyInvalidations()` → `afterCommand()` 中调用

---

## 第 2 部分：算法/流程分析

### 2.1 整体流程图

```mermaid
sequenceDiagram
    participant C as 客户端
    participant S as Redis服务端

    C->>S: CLIENT TRACKING ON
    S->>S: enableTracking() 设置 CLIENT_TRACKING flag

    C->>S: GET user:1001
    S->>S: 执行命令（只读）
    S->>S: trackingRememberKeys() 记录 (user:1001 → clientID)
    S->>C: 返回值

    Note over C: 客户端缓存 user:1001 的值

    C->>S: SET user:1001 newval（另一个客户端）
    S->>S: signalModifiedKey()
    S->>S: trackingInvalidateKey()
    S->>S: 查 TrackingTable[user:1001] → 找到 clientID
    S->>C: Push: invalidate [user:1001]

    Note over C: 删除本地缓存 user:1001
```

---

### 2.2 enableTracking()：开启 Tracking

**源码位置**：tracking.c:180

**解决什么问题**：处理 `CLIENT TRACKING ON [BCAST] [PREFIX p] [REDIRECT id] [OPTIN] [OPTOUT] [NOLOOP]` 命令，初始化客户端的 tracking 状态。

```c
// tracking.c:180
void enableTracking(client *c, uint64_t redirect_to, uint64_t options, robj **prefix, size_t numprefix) {
    if (!(c->flags & CLIENT_TRACKING)) server.tracking_clients++;  // ★ 首次开启才计数
    c->flags |= CLIENT_TRACKING;
    c->flags &= ~(CLIENT_TRACKING_BROKEN_REDIR|CLIENT_TRACKING_BCAST|
                  CLIENT_TRACKING_OPTIN|CLIENT_TRACKING_OPTOUT|
                  CLIENT_TRACKING_NOLOOP);                          // ★ 清除旧的子模式标志
    c->client_tracking_redirection = redirect_to;                  // ★ 设置重定向目标（0=不重定向）

    /* 懒创建全局表：第一个客户端开启时才分配内存 */
    if (TrackingTable == NULL) {
        TrackingTable = raxNew();
        PrefixTable = raxNew();
        TrackingChannelName = createStringObject("__redis__:invalidate",20);  // ★ RESP2 PubSub 频道名
    }

    /* BCAST 模式：注册前缀 */
    if (options & CLIENT_TRACKING_BCAST) {
        c->flags |= CLIENT_TRACKING_BCAST;
        if (numprefix == 0) enableBcastTrackingForPrefix(c,"",0);  // ★ 无前缀 = 订阅所有 key（空前缀）
        for (size_t j = 0; j < numprefix; j++) {
            sds sdsprefix = prefix[j]->ptr;
            enableBcastTrackingForPrefix(c,sdsprefix,sdslen(sdsprefix));
        }
    }

    /* 设置其余标志（OPTIN/OPTOUT/NOLOOP） */
    c->flags |= options & (CLIENT_TRACKING_OPTIN|CLIENT_TRACKING_OPTOUT|
                           CLIENT_TRACKING_NOLOOP);
}
```

**设计决策**：TrackingTable 懒创建——大多数 Redis 部署不使用 CSC，不应在启动时分配内存。

---

### 2.3 trackingRememberKeys()：记录读操作

**源码位置**：tracking.c:217

**解决什么问题**：客户端执行只读命令后，将本次读取的 key 记录到 TrackingTable，建立 `key → clientID` 的映射。

**调用时机**：`call()` → server.c:3527，只读命令执行完后。

```c
// tracking.c:217
void trackingRememberKeys(client *c) {
    /* opt-in/opt-out 模式的过滤逻辑 */
    uint64_t optin = c->flags & CLIENT_TRACKING_OPTIN;
    uint64_t optout = c->flags & CLIENT_TRACKING_OPTOUT;
    uint64_t caching_given = c->flags & CLIENT_TRACKING_CACHING;
    if ((optin && !caching_given) || (optout && caching_given)) return;  // ★ 不满足条件则跳过

    /* 从命令参数中提取 key 列表 */
    getKeysResult result = GETKEYS_RESULT_INIT;
    int numkeys = getKeysFromCommand(c->cmd,c->argv,c->argc,&result);
    if (!numkeys) { getKeysFreeResult(&result); return; }
    if (c->cmd->flags & CMD_PUBSUB) { return; }  // ★ PubSub 命令的 channel 不追踪

    keyReference *keys = result.keys;
    for(int j = 0; j < numkeys; j++) {
        int idx = keys[j].pos;
        sds sdskey = c->argv[idx]->ptr;

        /* 查找或创建该 key 对应的内层 rax（clientID 集合） */
        rax *ids = raxFind(TrackingTable,(unsigned char*)sdskey,sdslen(sdskey));
        if (ids == raxNotFound) {
            ids = raxNew();
            int inserted = raxTryInsert(TrackingTable,(unsigned char*)sdskey,
                                        sdslen(sdskey),ids, NULL);
            serverAssert(inserted == 1);
        }
        /* 将 clientID 插入内层 rax（TryInsert：已存在则不重复插入） */
        if (raxTryInsert(ids,(unsigned char*)&c->id,sizeof(c->id),NULL,NULL))
            TrackingTableTotalItems++;  // ★ 只有真正新增时才计数
    }
    getKeysFreeResult(&result);
}
```

**设计决策**：
- 用 `raxTryInsert` 而非 `raxInsert`：同一客户端多次读同一 key，只记录一次，避免重复
- clientID 用 8 字节二进制存为 rax key：rax 支持任意字节串，直接存指针大小的整数，查找 O(8)

---

### 2.4 trackingInvalidateKey()：发送失效通知

**源码位置**：tracking.c:366

**解决什么问题**：key 被修改时，找到所有追踪该 key 的客户端，发送 invalidation 消息，并清理 TrackingTable 中该 key 的记录。

**调用时机**：`signalModifiedKey()` → db.c:558，任何写操作都会调用。

```c
// tracking.c:366
void trackingInvalidateKey(client *c, robj *keyobj, int bcast) {
    if (TrackingTable == NULL) return;  // ★ 没有任何客户端开启 tracking，直接返回

    unsigned char *key = (unsigned char*)keyobj->ptr;
    size_t keylen = sdslen(keyobj->ptr);

    /* BCAST 模式：将 key 记录到匹配前缀的 bcastState.keys 中（延迟批量发送） */
    if (bcast && raxSize(PrefixTable) > 0)
        trackingRememberKeyToBroadcast(c,(char *)key,keylen);

    /* 普通 Tracking 模式：查找追踪该 key 的客户端列表 */
    rax *ids = raxFind(TrackingTable,key,keylen);
    if (ids == raxNotFound) return;  // ★ 没有客户端追踪该 key，直接返回

    raxIterator ri;
    raxStart(&ri,ids);
    raxSeek(&ri,"^",NULL,0);
    while(raxNext(&ri)) {
        uint64_t id;
        memcpy(&id,ri.key,sizeof(id));
        client *target = lookupClientByID(id);

        /* 跳过无效客户端：已断开、未开启 tracking、或已切换到 BCAST 模式 */
        if (target == NULL ||
            !(target->flags & CLIENT_TRACKING)||
            target->flags & CLIENT_TRACKING_BCAST)
        {
            continue;
        }

        /* NOLOOP：不向修改 key 的客户端自身发送 invalidation */
        if (target->flags & CLIENT_TRACKING_NOLOOP &&
            target == server.current_client)
        {
            continue;
        }

        /* 如果 target 就是当前正在执行命令的客户端，需要延迟发送
         * 避免 invalidation 消息插入到命令响应中间 */
        if (target == server.current_client && server.fixed_time_expire) {
            incrRefCount(keyobj);
            listAddNodeTail(server.tracking_pending_keys, keyobj);  // ★ 入队，命令结束后发
        } else {
            sendTrackingMessage(target,(char *)keyobj->ptr,sdslen(keyobj->ptr),0);
        }
    }
    raxStop(&ri);

    /* 发完 invalidation 后立即删除该 key 的追踪记录
     * 原因：key 已失效，客户端会重新 GET，届时再重新记录 */
    TrackingTableTotalItems -= raxSize(ids);
    raxFree(ids);
    raxRemove(TrackingTable,(unsigned char*)key,keylen,NULL);  // ★ 一次性清理，不留残留
}
```

**设计决策**：失效后立即删除 TrackingTable 中该 key 的记录，而不是等客户端确认。原因：
1. 避免 TrackingTable 无限增长
2. 客户端收到 invalidation 后会重新 GET，届时重新记录即可
3. 即使客户端没收到（网络丢包），下次读时也会重新建立追踪

---

### 2.5 sendTrackingMessage()：发送 invalidation 消息

**源码位置**：tracking.c:268

**解决什么问题**：根据客户端的协议版本（RESP2/RESP3）和是否有重定向，选择正确的方式发送 invalidation 消息。

```c
// tracking.c:268
void sendTrackingMessage(client *c, char *keyname, size_t keylen, int proto) {
    uint64_t old_flags = c->flags;
    c->flags |= CLIENT_PUSHING;  // ★ 标记为 Push 模式，允许在命令响应外发送数据

    int using_redirection = 0;
    if (c->client_tracking_redirection) {
        /* 有重定向：找到目标客户端 */
        client *redir = lookupClientByID(c->client_tracking_redirection);
        if (!redir) {
            /* 重定向目标已断开：设置 BROKEN_REDIR 标志，通知原客户端 */
            c->flags |= CLIENT_TRACKING_BROKEN_REDIR;
            if (c->resp > 2) {
                addReplyPushLen(c,2);
                addReplyBulkCBuffer(c,"tracking-redir-broken",21);
                addReplyLongLong(c,c->client_tracking_redirection);
            }
            // ... 清理 flags
            return;
        }
        c = redir;  // ★ 切换发送目标为重定向客户端
        using_redirection = 1;
        // ...
    }

    /* 根据协议版本选择发送方式 */
    if (c->resp > 2) {
        /* RESP3：使用 Push 消息类型（>3 表示 RESP3） */
        addReplyPushLen(c,2);
        addReplyBulkCBuffer(c,"invalidate",10);
    } else if (using_redirection && c->flags & CLIENT_PUBSUB) {
        /* RESP2 + 重定向 + 目标在 PubSub 模式：通过 __redis__:invalidate 频道发送 */
        addReplyPubsubMessage(c,TrackingChannelName,NULL,shared.messagebulk);
    } else {
        /* RESP2 且无重定向：无法发送，直接返回 */
        if (!(old_flags & CLIENT_PUSHING)) c->flags &= ~CLIENT_PUSHING;
        return;
    }

    /* 发送 key 列表（value 部分） */
    if (proto) {
        addReplyProto(c,keyname,keylen);  // ★ proto=1：keyname 已是 RESP 格式（BCAST 批量发送用）
    } else {
        addReplyArrayLen(c,1);
        addReplyBulkCBuffer(c,keyname,keylen);  // ★ proto=0：单个 key，包装成数组
    }
    updateClientMemUsageAndBucket(c);
    if (!(old_flags & CLIENT_PUSHING)) c->flags &= ~CLIENT_PUSHING;
}
```

**三种发送路径对比**：

| 场景 | 协议 | 发送方式 |
|------|------|---------|
| RESP3 客户端 | RESP3 Push | `addReplyPushLen` + `"invalidate"` |
| RESP2 + 重定向到 PubSub 连接 | RESP2 PubSub | `addReplyPubsubMessage` 到 `__redis__:invalidate` |
| RESP2 无重定向 | 无法发送 | 直接返回（不支持） |

---

### 2.6 BCAST 模式流程

#### 2.6.1 trackingRememberKeyToBroadcast()：记录被修改的 key

**源码位置**：tracking.c:332

**解决什么问题**：key 被修改时，找到所有匹配该 key 的前缀，将 key 记录到对应 `bcastState.keys` 中，等待批量发送。

```c
// tracking.c:332
void trackingRememberKeyToBroadcast(client *c, char *keyname, size_t keylen) {
    raxIterator ri;
    raxStart(&ri,PrefixTable);
    raxSeek(&ri,"^",NULL,0);
    while(raxNext(&ri)) {
        if (ri.key_len > keylen) continue;  // ★ 前缀比 key 还长，不可能匹配
        if (ri.key_len != 0 && memcmp(ri.key,keyname,ri.key_len) != 0)
            continue;  // ★ 前缀不匹配（空前缀 ri.key_len==0 跳过此检查，匹配所有 key）
        bcastState *bs = ri.data;
        /* 将 key 插入 bcastState.keys，value 存修改者 client 指针（用于 NOLOOP） */
        raxInsert(bs->keys,(unsigned char*)keyname,keylen,c,NULL);
    }
    raxStop(&ri);
}
```

**设计决策**：不立即发送，而是攒到事件循环结束再批量发送（`trackingBroadcastInvalidationMessages`）。原因：一个事务可能修改多个 key，批量发送减少网络往返。

#### 2.6.2 trackingBroadcastInvalidationMessages()：批量广播

**源码位置**：tracking.c:594

**调用时机**：`beforeSleep()` → server.c:1651，每次事件循环进入 epoll_wait 前调用。

```c
// tracking.c:594
void trackingBroadcastInvalidationMessages(void) {
    raxIterator ri, ri2;
    if (TrackingTable == NULL || !server.tracking_clients) return;

    raxStart(&ri,PrefixTable);
    raxSeek(&ri,"^",NULL,0);
    while(raxNext(&ri)) {
        bcastState *bs = ri.data;
        if (raxSize(bs->keys)) {
            /* 为非 NOLOOP 客户端生成公共 RESP 协议串（一次序列化，多次发送） */
            sds proto = trackingBuildBroadcastReply(NULL,bs->keys);

            /* 遍历订阅该前缀的所有客户端 */
            raxStart(&ri2,bs->clients);
            raxSeek(&ri2,"^",NULL,0);
            while(raxNext(&ri2)) {
                client *c;
                memcpy(&c,ri2.key,sizeof(c));
                if (c->flags & CLIENT_TRACKING_NOLOOP) {
                    /* NOLOOP 客户端：单独生成（排除自己修改的 key） */
                    sds adhoc = trackingBuildBroadcastReply(c,bs->keys);
                    if (adhoc) {
                        sendTrackingMessage(c,adhoc,sdslen(adhoc),1);
                        sdsfree(adhoc);
                    }
                } else {
                    sendTrackingMessage(c,proto,sdslen(proto),1);  // ★ 复用公共 proto
                }
            }
            raxStop(&ri2);
            sdsfree(proto);
        }
        /* 清空本轮 keys，准备下一轮 */
        raxFree(bs->keys);
        bs->keys = raxNew();  // ★ 重置，不是 NULL，避免下次判断空指针
    }
    raxStop(&ri);
}
```

**设计决策**：公共 proto 只序列化一次，所有非 NOLOOP 客户端复用同一份，节省 CPU。

---

### 2.7 trackingLimitUsedSlots()：内存限制

**源码位置**：tracking.c:504

**解决什么问题**：TrackingTable 可能无限增长（大量读操作），通过随机淘汰控制内存。

```c
// tracking.c:504
void trackingLimitUsedSlots(void) {
    static unsigned int timeout_counter = 0;
    if (TrackingTable == NULL) return;
    if (server.tracking_table_max_keys == 0) return;  // ★ 0 = 不限制
    size_t max_keys = server.tracking_table_max_keys;
    if (raxSize(TrackingTable) <= max_keys) {
        timeout_counter = 0;
        return;
    }

    /* effort 与超限次数成正比：超限越久，每次清理越多 */
    int effort = 100 * (timeout_counter+1);

    raxIterator ri;
    raxStart(&ri,TrackingTable);
    while(effort > 0) {
        effort--;
        raxSeek(&ri,"^",NULL,0);
        raxRandomWalk(&ri,0);  // ★ 随机游走到某个 key
        if (raxEOF(&ri)) break;
        robj *keyobj = createStringObject((char*)ri.key,ri.key_len);
        trackingInvalidateKey(NULL,keyobj,0);  // ★ 发送 invalidation 并删除记录
        decrRefCount(keyobj);
        if (raxSize(TrackingTable) <= max_keys) {
            timeout_counter = 0;
            raxStop(&ri);
            return;
        }
    }
    raxStop(&ri);
    timeout_counter++;  // ★ 本轮没清理到位，下次加大力度
}
```

**设计决策**：淘汰时也发送 invalidation 消息（`trackingInvalidateKey(NULL, keyobj, 0)`），客户端收到后会删除本地缓存，保证一致性——即使 key 没有真正被修改。

---

## 第 3 部分：运行时验证

### 3.1 验证计划

验证目标：
1. 普通 Tracking 模式：GET 后 SET，客户端收到 invalidation
2. BCAST 模式：订阅前缀，修改匹配 key，收到批量 invalidation
3. RESP2 重定向模式：通过 PubSub 频道接收 invalidation

### 3.2 验证结果

**验证一：普通 Tracking + RESP3（Python 脚本实际运行）**

```
[C1] HELLO 3: proto=3 confirmed=True
[C1] TRACKING ON: b'+OK\r\n'
[C1] GET test:key: b'$5\r\nhello\r\n'
[C2] SET test:key: b'+OK\r\n'
[C1] Invalidation received: b'>2\r\n$10\r\ninvalidate\r\n*1\r\n$8\r\ntest:key\r\n'
     Contains 'invalidate': True
     Contains 'test:key': True
```

**RESP3 Push 消息格式解析**：
```
>2\r\n              ← RESP3 Push 类型（'>' 开头），包含 2 个元素
$10\r\ninvalidate\r\n  ← 第1个元素：字符串 "invalidate"
*1\r\n              ← 第2个元素：数组，长度1
$8\r\ntest:key\r\n  ← 数组第1项：被失效的 key 名
```

**验证二：BCAST 前缀冲突检测（实际运行）**

```bash
$ ./src/redis-cli CLIENT TRACKING ON BCAST PREFIX cache:
OK

$ ./src/redis-cli CLIENT TRACKING ON BCAST PREFIX cache: PREFIX cache:user:
ERR Prefix 'cache:' overlaps with another provided prefix 'cache:user:'.
    Prefixes for a single client must not overlap.
```

**验证三：RESP2 重定向（设计验证）**

```bash
# 终端1（RESP2）：订阅 invalidation 频道
127.0.0.1:6379> SUBSCRIBE __redis__:invalidate

# 终端2（RESP2）：开启 tracking，重定向到终端1的 clientID
127.0.0.1:6379> CLIENT TRACKING ON REDIRECT <client1_id>
127.0.0.1:6379> GET mykey

# 终端3：修改 key
$ ./src/redis-cli SET mykey newval

# 终端1 收到 PubSub 消息（通过 __redis__:invalidate 频道）
```

---

## 数据结构关系图

```mermaid
classDiagram
    class TrackingTable {
        <<rax 全局变量>>
        key: Redis key名(字节串)
        value: rax* (clientID集合)
    }

    class InnerRax {
        <<rax>>
        key: uint64_t clientID (8字节)
        value: NULL
    }

    class PrefixTable {
        <<rax 全局变量>>
        key: 前缀字符串
        value: bcastState*
    }

    class bcastState {
        rax* keys
        rax* clients
    }

    class KeysRax {
        <<rax>>
        key: Redis key名
        value: client* (最后修改者，用于NOLOOP)
    }

    class ClientsRax {
        <<rax>>
        key: client* (8字节指针)
        value: NULL
    }

    class client {
        uint64_t id
        uint64_t flags
        uint64_t client_tracking_redirection
        rax* client_tracking_prefixes
    }

    TrackingTable --> InnerRax : value
    InnerRax --> client : key=clientID
    PrefixTable --> bcastState : value
    bcastState --> KeysRax : keys
    bcastState --> ClientsRax : clients
    ClientsRax --> client : key=client指针
    client --> PrefixTable : client_tracking_prefixes(BCAST模式)
```

---

## 总结

### 5.1 数据结构层面

| 结构 | 设计亮点 |
|------|---------|
| TrackingTable（两层 rax） | 外层按 key 索引，内层按 clientID 索引；失效后立即删除，自动控制大小 |
| PrefixTable（rax + bcastState） | 前缀匹配天然适合 rax；bcastState.keys 每轮重置，批量发送 |
| client_tracking_prefixes | 客户端侧维护自己订阅的前缀，`disableTracking` 时快速清理 |
| tracking_pending_keys | 解决"自己修改自己追踪的 key"时消息顺序问题 |

### 5.2 算法层面

| 算法 | 核心思路 |
|------|---------|
| 普通 Tracking | 读时记录，写时查表推送，推送后立即清理 |
| BCAST 模式 | 写时攒 key，事件循环末尾批量广播，公共 proto 复用 |
| 内存限制 | 随机游走淘汰，淘汰时也发 invalidation 保证一致性，超限越久力度越大 |
| 消息发送 | 三路分发：RESP3 Push / RESP2+PubSub重定向 / 不支持 |
| 延迟发送 | current_client 修改自己追踪的 key 时入队，命令结束后统一发送 |
