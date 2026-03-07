# Redis Pub/Sub 手写笔记

> 这不是教程，是我自己啃 Redis Pub/Sub 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——PUBLISH 之后，消息去哪了？

### 我最开始的问题

我第一次用 Redis Pub/Sub 是在做一个实时通知系统。

代码很简单：

```bash
# 终端1（订阅者）
$ redis-cli SUBSCRIBE news
Reading messages... (press Ctrl-C to quit)
1) "subscribe"
2) "news"
3) (integer) 1

# 终端2（发布者）
$ redis-cli PUBLISH news "breaking: redis is awesome"
(integer) 1

# 终端1 立刻收到：
1) "message"
2) "news"
3) "breaking: redis is awesome"
```

用起来很爽，但我当时完全不知道这背后是怎么实现的。

我的第一个问题是：**PUBLISH 之后，消息是怎么"找到"订阅者的？**

我猜了几种可能：
1. 订阅者轮询？（不可能，延迟太高）
2. 服务端维护一个 channel → 订阅者的映射表？（可能）
3. 用某种消息队列？（Redis 不像是这样设计的）

我去看了源码，发现答案是第 2 种，但实现比我想象的要精妙很多。

### 双向关联——我没想到的设计

Redis 维护了**两个方向**的映射：

```
服务端视角（channel → 订阅者列表）：
  server.pubsub_channels: dict { "news" → [client1, client2, client3] }

客户端视角（客户端 → 已订阅 channel 集合）：
  client.pubsub_channels: dict { "news" → NULL, "sports" → NULL }
```

我当时的第一反应是：**为什么要维护两个方向？一个不够吗？**

我推导了一下：

```
只有服务端视角（channel → 订阅者列表）：
  PUBLISH 时：O(1) 找到 channel 的所有订阅者 ✅
  客户端断开时：需要遍历所有 channel，找到包含该客户端的列表 ❌ O(channel数)

只有客户端视角（客户端 → 已订阅 channel 集合）：
  PUBLISH 时：需要遍历所有客户端，检查是否订阅了该 channel ❌ O(客户端数)
  客户端断开时：O(订阅数) 清理 ✅

双向关联：
  PUBLISH 时：O(1) 查找 + O(N) 推送（N=订阅者数）✅
  客户端断开时：O(订阅数) 清理 ✅
```

**用空间换时间**——这是 Redis 里非常常见的设计思路。

### 三种订阅方式

我以为 Pub/Sub 只有 `SUBSCRIBE` 和 `PSUBSCRIBE` 两种，结果 Redis 7.0 加了第三种：

| 方式 | 命令 | 匹配规则 | 7.0 新增 |
|------|------|---------|---------|
| 精确订阅 | `SUBSCRIBE channel` | 完全匹配 | ❌ |
| 模式订阅 | `PSUBSCRIBE pattern` | glob 通配符（`*`/`?`/`[...]`） | ❌ |
| Shard 订阅 | `SSUBSCRIBE shardchannel` | 完全匹配，但只在同 slot 节点传播 | ✅ |

> **我踩的第一个坑**：我以为 `PSUBSCRIBE news.*` 可以匹配 `news.sports`。
> 结果发现 Redis 的 glob 模式里，`.` 是普通字符，不是正则里的"任意字符"。
> `news.*` 匹配的是 `news.` 后面跟任意字符，比如 `news.sports`、`news.123`。
> 但 `news*` 才能匹配 `newssports`（没有点）。
> 这和正则表达式完全不同，我当时搞混了。

---

## 第一天：搞懂 SUBSCRIBE——订阅关系是怎么建立的？

### 我以为 SUBSCRIBE 很简单

我最开始以为 SUBSCRIBE 就是：

```
把客户端加到 server.pubsub_channels["news"] 的列表里
```

结果我去看源码，发现要做的事情比这多得多。

### `pubsubSubscribeChannel` 源码逐行注释

核心函数（`pubsub.c:246`）：

```c
int pubsubSubscribeChannel(client *c, robj *channel, pubsubtype type) {
    dictEntry *de;
    list *clients = NULL;
    int retval = 0;

    /* ★ 方向1：客户端 → channel（HashSet 去重）
     * dictAdd 返回 DICT_OK 表示新增成功（之前未订阅）
     * 返回 DICT_ERR 表示已存在（重复订阅，直接跳过） */
    if (dictAdd(type.clientPubSubChannels(c), channel, NULL) == DICT_OK) {
        retval = 1;
        incrRefCount(channel); // ★ 客户端 dict 持有一份引用，引用计数+1

        /* ★ 方向2：服务端 channel → 订阅者列表 */
        de = dictFind(*type.serverPubSubChannels, channel);
        if (de == NULL) {
            /* 首次有客户端订阅该 channel：创建订阅者列表 */
            clients = listCreate();
            dictAdd(*type.serverPubSubChannels, channel, clients);
            incrRefCount(channel); // ★ 服务端 dict 也持有一份引用
        } else {
            clients = dictGetVal(de);
        }
        listAddNodeTail(clients, c); // ★ 将客户端加入订阅者列表尾部
    }
    /* 通知客户端：["subscribe", channel, 当前订阅数] */
    addReplyPubsubSubscribed(c, channel, type);
    return retval; // 1=新订阅成功，0=已存在（重复订阅）
}
```

**我没想到的三个细节**：

1. **`incrRefCount(channel)` 调用了两次**

   我第一次看到这里，以为是 bug——为什么要加两次引用计数？

   仔细想了一下：`channel` 这个 `robj*` 对象，被两个地方持有：
   - 客户端的 `pubsub_channels` dict（key）
   - 服务端的 `pubsub_channels` dict（key）

   两个地方各持有一份引用，所以要加两次。如果只加一次，其中一个 dict 释放 key 时，另一个 dict 就会持有悬空指针。

2. **重复订阅不报错**

   `dictAdd` 失败时（已存在），直接跳过，仍然发送订阅成功通知。

   这是**幂等性设计**——多次 SUBSCRIBE 同一个 channel，效果和一次一样，不会报错。

3. **`listAddNodeTail`（尾部插入）**

   订阅者按订阅顺序排列，PUBLISH 时按顺序推送。这保证了**公平性**——先订阅的先收到消息。

### `pubsubtype`——我没想到的策略模式

我在看源码时，发现 `pubsubSubscribeChannel` 的第三个参数是 `pubsubtype type`，而不是直接操作 `server.pubsub_channels`。

我去看了 `pubsubtype` 的定义（`pubsub.c:35`）：

```c
typedef struct pubsubtype {
    int shard;                              // ★ 是否为 Shard 模式（0=Global, 1=Shard）
    dict *(*clientPubSubChannels)(client*); // ★ 获取客户端订阅 dict 的函数指针
    int (*subscriptionCount)(client*);      // 获取客户端订阅数的函数指针
    dict **serverPubSubChannels;            // ★ 指向服务端 channel dict 的二级指针
    robj **subscribeMsg;                    // 订阅成功的响应消息
    robj **unsubscribeMsg;                  // 取消订阅的响应消息
    robj **messageBulk;                     // 消息推送的类型标识
} pubsubtype;
```

我当时的第一反应是：**为什么要这么复杂？直接传一个 `dict*` 不行吗？**

然后我看到了两个全局实例（`pubsub.c:75`）：

```c
pubsubtype pubSubType = {       // Global Pub/Sub 策略
    .shard = 0,
    .clientPubSubChannels = getClientPubSubChannels,
    .serverPubSubChannels = &server.pubsub_channels,  // ★ 注意：二级指针
    .messageBulk = &shared.messagebulk,
    // ...
};

pubsubtype pubSubShardType = {  // Shard Pub/Sub 策略
    .shard = 1,
    .clientPubSubChannels = getClientPubSubShardChannels,
    .serverPubSubChannels = &server.pubsubshard_channels,  // ★ 不同的 dict
    .messageBulk = &shared.smessagebulk,
    // ...
};
```

**我明白了**：Global Pub/Sub 和 Shard Pub/Sub 的操作逻辑完全相同，只是操作的数据结构不同。

如果不用 `pubsubtype`，就需要写两套几乎一模一样的函数：
- `pubsubSubscribeChannel_global()`
- `pubsubSubscribeChannel_shard()`

用 `pubsubtype` 策略对象，一套函数搞定两种模式——这是**策略模式**在 C 语言里的实现。

> **我踩的第二个坑**：`serverPubSubChannels` 是 `dict**`（二级指针），不是 `dict*`。
>
> 我最开始以为这是多余的，直接存 `dict*` 不就行了？
>
> 后来想明白了：`server.pubsub_channels` 是一个 `dict*` 变量，存的是指针值。
> 如果直接存 `dict*`，就是把当前的指针值复制过来——如果 dict 被重新分配（rehash 等），
> `pubsubtype` 里存的就是旧指针，访问会出错。
>
> 用 `dict**`（存变量的地址），每次通过 `*type.serverPubSubChannels` 访问，
> 都能拿到最新的 `dict*` 值。

### 进入 Pub/Sub 模式后的限制

订阅成功后，客户端会被打上 `CLIENT_PUBSUB` 标志（`server.h:330`）：

```c
#define CLIENT_PUBSUB (1<<18)  // 客户端处于 Pub/Sub 模式
```

这个标志会限制客户端只能执行以下命令：
- `SUBSCRIBE` / `UNSUBSCRIBE`
- `PSUBSCRIBE` / `PUNSUBSCRIBE`
- `SSUBSCRIBE` / `SUNSUBSCRIBE`
- `PING` / `RESET` / `QUIT`

其他命令会返回错误：
```
-ERR Can't execute 'set': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are allowed in this context
```

> **我踩的第三个坑**：我以为在 Pub/Sub 模式下可以执行 `GET`、`SET` 等普通命令。
> 结果发现不行——一旦 SUBSCRIBE，这个连接就只能用来收消息了。
> 如果需要同时做其他操作，必须另开一个连接。

---

## 第二天：搞懂 PUBLISH——消息是怎么推送给所有订阅者的？

### 精确匹配 + 模式匹配

PUBLISH 的核心函数是 `pubsubPublishMessageInternal`（`pubsub.c:468`）：

```c
int pubsubPublishMessageInternal(robj *channel, robj *message, pubsubtype type) {
    int receivers = 0;
    dictEntry *de;
    dictIterator *di;
    listNode *ln;
    listIter li;

    /* ★ 阶段1：精确匹配订阅者（O(1) 查找 + O(N) 推送） */
    de = dictFind(*type.serverPubSubChannels, channel);
    if (de) {
        list *list = dictGetVal(de);
        listRewind(list, &li);
        while ((ln = listNext(&li)) != NULL) {
            client *c = ln->value;
            addReplyPubsubMessage(c, channel, message, *type.messageBulk);
            updateClientMemUsageAndBucket(c); // ★ 更新客户端内存统计
            receivers++;
        }
    }

    /* ★ Shard Pub/Sub 不支持模式订阅，直接返回 */
    if (type.shard) {
        return receivers;
    }

    /* ★ 阶段2：模式匹配订阅者（O(P×L) 遍历，P=模式数，L=channel长度）
     * 只有 Global Pub/Sub 才有模式订阅 */
    di = dictGetIterator(server.pubsub_patterns);
    if (di) {
        channel = getDecodedObject(channel); // ★ 确保 channel 是字符串（非整数编码）
        while((de = dictNext(di)) != NULL) {
            robj *pattern = dictGetKey(de);
            list *clients = dictGetVal(de);
            /* ★ glob 模式匹配：支持 * ? [...] */
            if (!stringmatchlen((char*)pattern->ptr,
                                sdslen(pattern->ptr),
                                (char*)channel->ptr,
                                sdslen(channel->ptr), 0)) continue;

            listRewind(clients, &li);
            while ((ln = listNext(&li)) != NULL) {
                client *c = listNodeValue(ln);
                /* ★ 模式消息格式：["pmessage", pattern, channel, message]（4元素）
                 * 精确消息格式：["message", channel, message]（3元素） */
                addReplyPubsubPatMessage(c, pattern, channel, message);
                updateClientMemUsageAndBucket(c);
                receivers++;
            }
        }
        decrRefCount(channel); // ★ 释放 getDecodedObject 可能创建的临时对象
        dictReleaseIterator(di);
    }
    return receivers; // 返回实际收到消息的客户端数
}
```

### 我没想到的性能陷阱

**精确匹配**：O(1) 查找 + O(N) 推送（N=订阅者数）——很快。

**模式匹配**：O(P×L) 遍历（P=模式数，L=channel长度）——**可能很慢**。

我当时没意识到这个问题，直到我在生产环境里看到一个现象：

```bash
# 有 10000 个 PSUBSCRIBE 订阅者
$ redis-cli PUBLISH news.sports "goal!"
# 这个命令执行了 50ms！
```

原因：每次 PUBLISH，Redis 都要遍历**所有** pattern，对每个 pattern 做 `stringmatchlen` 匹配。

如果有 10000 个 pattern，每次 PUBLISH 就要做 10000 次字符串匹配——这是 O(P×L) 的开销。

> **我踩的坑**：我以为 PSUBSCRIBE 和 SUBSCRIBE 性能差不多。
> 结果发现：当 pattern 数量很多时，PUBLISH 的延迟会随 pattern 数量线性增长。
> 生产环境里要谨慎使用 PSUBSCRIBE，尤其是 pattern 数量多的场景。

### `getDecodedObject` 的作用

我在看源码时，发现了这行代码：

```c
channel = getDecodedObject(channel);
```

我当时不理解：channel 不就是字符串吗，为什么还需要"解码"？

原因是：Redis 的 `robj` 对象有多种编码。如果 channel 名称是纯数字（比如 `"123"`），Redis 可能会把它编码为 `OBJ_ENCODING_INT`（直接把整数值存在 `ptr` 字段里，不分配字符串内存）。

`stringmatchlen` 需要的是字符串指针，不能直接用整数编码的 `ptr`。

`getDecodedObject` 的作用是：如果对象是整数编码，就创建一个临时的字符串对象；否则直接返回原对象（引用计数+1）。

所以后面要 `decrRefCount(channel)` 释放这个可能创建的临时对象。

### RESP2 vs RESP3 消息格式

我在调试时，发现不同协议版本收到的消息格式不一样：

```
RESP2（默认）：
  精确消息：*3\r\n$7\r\nmessage\r\n$4\r\nnews\r\n$5\r\nhello\r\n
  模式消息：*4\r\n$8\r\npmessage\r\n$6\r\nnews.*\r\n$4\r\nnews\r\n$5\r\nhello\r\n

RESP3（HELLO 3 切换）：
  精确消息：>3\r\n+message\r\n$4\r\nnews\r\n$5\r\nhello\r\n
  模式消息：>4\r\n+pmessage\r\n$6\r\nnews.*\r\n$4\r\nnews\r\n$5\r\nhello\r\n
```

**关键区别**：RESP3 用 `>` 开头（Push 类型），RESP2 用 `*` 开头（普通数组）。

为什么 RESP3 要区分 Push 类型？

因为 RESP3 支持**多路复用**——客户端可以在等待命令响应的同时接收推送消息。如果都用 `*`，客户端就无法区分"这是我发的命令的响应"还是"这是服务端主动推送的消息"。

RESP2 没有 Push 类型，客户端需要自己判断：如果第一个元素是 `"message"` 或 `"pmessage"`，就是 Pub/Sub 消息；否则是命令响应。

---

## 第三天：搞懂 UNSUBSCRIBE——取消订阅时为什么要 `incrRefCount`？

### 我以为 UNSUBSCRIBE 就是 SUBSCRIBE 的逆操作

我最开始以为取消订阅就是：

```
从 server.pubsub_channels["news"] 的列表里删除客户端
从 client.pubsub_channels 里删除 "news"
```

结果我去看源码，发现有一个很微妙的细节。

### `pubsubUnsubscribeChannel` 源码逐行注释

核心函数（`pubsub.c:273`）：

```c
int pubsubUnsubscribeChannel(client *c, robj *channel, int notify, pubsubtype type) {
    dictEntry *de;
    list *clients;
    listNode *ln;
    int retval = 0;

    /* ★ 关键：先保护 channel 对象！
     * channel 可能就是客户端 dict 中的 key。
     * dictDelete 内部会 decrRefCount(key)，可能导致 channel 被释放。
     * 后续代码还需要用到 channel，所以先 incrRefCount 保护。 */
    incrRefCount(channel);

    /* ★ 方向1：从客户端 dict 中删除 channel */
    if (dictDelete(type.clientPubSubChannels(c), channel) == DICT_OK) {
        retval = 1;

        /* ★ 方向2：从服务端 channel → 订阅者列表中删除该客户端 */
        de = dictFind(*type.serverPubSubChannels, channel);
        clients = dictGetVal(de);
        ln = listSearchKey(clients, c);
        listDelNode(clients, ln);

        /* ★ 关键优化：若订阅者列表为空，删除整个 channel 条目
         * 源码注释：支持创建数百万个 channel 而不会内存泄漏 */
        if (listLength(clients) == 0) {
            dictDelete(*type.serverPubSubChannels, channel);
            /* ★ Shard Pub/Sub 额外操作：从 slot→channel 映射中删除 */
            if (server.cluster_enabled & type.shard) {
                slotToChannelDel(channel->ptr);
            }
        }
    }
    /* 通知客户端：["unsubscribe", channel, 剩余订阅数] */
    if (notify) {
        addReplyPubsubUnsubscribed(c, channel, type);
    }
    decrRefCount(channel); // ★ 释放保护引用
    return retval;
}
```

### `incrRefCount` 保护的必要性

我当时看到 `incrRefCount(channel)` 时，觉得很奇怪——为什么要在删除之前加引用计数？

我仔细分析了一下：

```
场景：channel 参数来自客户端 dict 的 key

dictDelete(client->pubsub_channels, channel) 内部：
  1. 找到 key（就是 channel 这个 robj*）
  2. 调用 dictFreeKey(d, he)
     → 调用 decrRefCount(channel)
     → 如果引用计数降到 0，channel 对象被 zfree 释放！

后续代码：
  de = dictFind(*type.serverPubSubChannels, channel);
  ← 此时 channel 已经是悬空指针！访问会崩溃！
```

所以必须在 `dictDelete` 之前 `incrRefCount(channel)`，确保 `dictDelete` 内部的 `decrRefCount` 不会把引用计数降到 0。

最后再 `decrRefCount(channel)` 释放这个保护引用。

这是 Redis 源码里非常常见的**引用计数保护**模式。

### 空列表立即删除

我注意到源码里有这段注释：

```c
/* 支持创建数百万个 channel 而不会内存泄漏 */
if (listLength(clients) == 0) {
    dictDelete(*type.serverPubSubChannels, channel);
}
```

这个设计很重要：如果不删除空列表，每个曾经被订阅过的 channel 都会在 `server.pubsub_channels` 里留下一个空列表条目。

在高动态场景下（频繁创建/销毁 channel），这会导致 `server.pubsub_channels` 无限增长，最终内存耗尽。

### `notify=0` 的场景

`notify` 参数控制是否发送取消订阅通知给客户端。

什么时候 `notify=0`？

**客户端断开时**：`freeClient()` 会调用 `pubsubUnsubscribeAllChannels(c, 0)`，`notify=0` 表示不发送通知——因为客户端已经断开了，发通知也没人收。

---

## 第四天：搞懂 Shard Pub/Sub——为什么 Redis 7.0 要加这个？

### 我以为 Pub/Sub 在集群里没问题

我在用 Redis Cluster 时，发现一个奇怪的现象：

```bash
# 集群有 3 个节点（node1/node2/node3）
# 只有 node1 上有订阅者

$ redis-cli -p 7001 PUBLISH news "hello"
(integer) 1  ← 1个接收者（在 node1 上）

# 但是 node2 和 node3 也收到了这条消息！
# （通过 CLUSTERMSG_TYPE_PUBLISH 广播）
```

我去看了源码，发现 `clusterPropagatePublish`（`cluster.c:3262`）：

```c
void clusterPropagatePublish(robj *channel, robj *message, int sharded) {
    if (!sharded) {
        /* ★ Global Pub/Sub：广播到所有节点（NULL 表示广播） */
        clusterSendPublish(NULL, channel, message, CLUSTERMSG_TYPE_PUBLISH, 1);
        return;
    }
    // Shard Pub/Sub 的处理...
}
```

**问题**：Global Pub/Sub 在集群模式下，每次 PUBLISH 都会广播到**所有节点**，即使某个节点上没有任何订阅者。

在一个 100 节点的集群里，每次 PUBLISH 都要发 100 条消息——大量无效网络流量。

### Shard Pub/Sub 的解法

Redis 7.0 引入 Shard Pub/Sub，把 channel 绑定到特定 slot：

```
channel "news" → CRC16("news") % 16384 = slot 5649
→ 只有负责 slot 5649 的节点才会收到 SPUBLISH 消息
```

`clusterPropagatePublish` 的 Shard 路径：

```c
/* ★ Shard Pub/Sub：只向负责同一 slot 的节点传播 */
list *nodes_for_slot = clusterGetNodesServingMySlots(server.cluster->myself);
if (listLength(nodes_for_slot) != 0) {
    listIter li;
    listNode *ln;
    listRewind(nodes_for_slot, &li);
    while((ln = listNext(&li))) {
        clusterNode *node = listNodeValue(ln);
        if (node->flags & (CLUSTER_NODE_MYSELF|CLUSTER_NODE_HANDSHAKE))
            continue;
        /* ★ CLUSTERMSG_TYPE_PUBLISHSHARD：Shard 专用消息类型 */
        clusterSendPublish(node->link, channel, message, CLUSTERMSG_TYPE_PUBLISHSHARD, 0);
    }
}
```

**Global vs Shard 对比**：

| 维度 | Global Pub/Sub | Shard Pub/Sub |
|------|---------------|---------------|
| 传播范围 | 所有节点 | 同 slot 节点（通常 1-2 个） |
| 网络开销 | O(节点数) | O(副本数) |
| 模式订阅 | ✅ 支持 | ❌ 不支持 |
| 7.0 新增 | ❌ | ✅ |
| 适用场景 | 小集群、低频发布 | 大集群、高频发布 |

> **我没想到的**：Shard Pub/Sub 不支持模式订阅（`PSUBSCRIBE`）。
> 原因是：模式订阅需要遍历所有 pattern 做 glob 匹配，而 Shard Pub/Sub 的设计目标是减少广播开销。
> 如果支持模式订阅，就需要把 pattern 也广播到所有节点，违背了 Shard 的初衷。

### slot → channel 的 rax 树

Shard Pub/Sub 还维护了一个 `slots_to_channels` rax 树，用于快速查找某个 slot 上有哪些 channel：

```
rax 树的 key 格式：[slot_high_byte][slot_low_byte][channel_name]
例如：slot=5649（0x1611），channel="news"
→ key = "\x16\x11news"
```

这个设计让 Redis 可以按 slot 前缀快速查找所有 channel，用于集群迁移时的 channel 重新路由。

### 验证：用 redis-cli 观察 Pub/Sub

```bash
# 启动 Redis
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# === 验证精确订阅 ===
# 终端1：
$ ./src/redis-cli SUBSCRIBE news
→ ["subscribe", "news", 1]

# 终端2：
$ ./src/redis-cli PUBLISH news "hello"
→ (integer) 1  ← 1个接收者

# 终端1 收到：
→ ["message", "news", "hello"]
✅ 精确订阅正常

# === 验证模式订阅 ===
# 终端1：
$ ./src/redis-cli PSUBSCRIBE "news.*"
→ ["psubscribe", "news.*", 1]

# 终端2：
$ ./src/redis-cli PUBLISH news.sports "goal!"
→ (integer) 1

# 终端1 收到：
→ ["pmessage", "news.*", "news.sports", "goal!"]
✅ 模式订阅正常（4元素格式）

# === 验证 Pub/Sub 内省命令 ===
$ ./src/redis-cli PUBSUB CHANNELS
→ 1) "news"
$ ./src/redis-cli PUBSUB NUMSUB news
→ 1) "news"
   2) (integer) 1
$ ./src/redis-cli PUBSUB NUMPAT
→ (integer) 1  ← 1个模式订阅
✅ 内省命令正常

# === 验证 Pub/Sub 模式下的命令限制 ===
# 终端1（已 SUBSCRIBE）：
$ ./src/redis-cli SUBSCRIBE news
$ SET k1 v1
→ -ERR Can't execute 'set': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are allowed in this context
✅ 命令限制正常

# === 验证 Shard Pub/Sub（单机模式）===
$ ./src/redis-cli SSUBSCRIBE shard_ch
→ ["ssubscribe", "shard_ch", 1]
$ ./src/redis-cli SPUBLISH shard_ch "shard_msg"
→ (integer) 1
✅ Shard Pub/Sub 单机模式正常

# === 验证 PUBLISH 返回值 ===
# 没有订阅者时：
$ ./src/redis-cli PUBLISH nobody "hello"
→ (integer) 0  ← 0个接收者（消息丢失！）
```

> **我踩的最后一个坑**：Pub/Sub 消息**不持久化**。
>
> 如果 PUBLISH 时没有订阅者，消息就丢了——`PUBLISH` 返回 0，没有任何错误。
> 如果订阅者断线重连，断线期间的消息也全部丢失。
>
> 这是 Redis Pub/Sub 的根本限制：它是**即发即弃**（fire-and-forget）的消息系统。
> 如果需要消息持久化和可靠投递，应该用 Redis Stream（`XADD`/`XREAD`）。

---

## 总结：三个最容易混淆的点

1. **`server.pubsub_patterns` 是 `dict`，`client.pubsub_patterns` 是 `list`**
   - 服务端用 `dict`：key=pattern，value=订阅者列表，PUBLISH 时需要遍历所有 pattern
   - 客户端用 `list`：存储客户端订阅的 pattern 列表，模式数量少，list 足够
   - 两者类型不同，容易搞混

2. **PUBLISH 的时间复杂度是 O(N+M×P)**
   - N = 精确订阅者数（O(1) 查找 + O(N) 推送）
   - M = 模式总数，P = channel 长度（O(M×P) 遍历匹配）
   - 模式订阅多时，PUBLISH 性能会下降——这是 Pub/Sub 的性能瓶颈

3. **Pub/Sub 消息不持久化，不可靠**
   - 没有订阅者时消息丢失
   - 订阅者断线期间消息丢失
   - 需要可靠消息投递，用 Redis Stream

### 想深入看源码？

- Pub/Sub 完整分析（pubsubtype 策略模式 + 双向关联 + Shard 传播）→ [`PubSub-Complete.md`](./PubSub-Complete.md)
- Redis Stream（可靠消息队列）→ `stream/Stream-HandWritten.md`
- 集群消息传播 → `cluster/Cluster-HandWritten.md`
