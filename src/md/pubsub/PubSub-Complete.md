# 第十七章：发布订阅 完整分析

> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理

### 0.1 本质

Redis Pub/Sub 是一个**消息广播系统**：发布者向 channel 发送消息，所有订阅该 channel 的客户端都会收到消息。

**三种订阅方式**：

| 方式 | 命令 | 匹配规则 | 7.0 新增 |
|------|------|---------|---------|
| 精确订阅 | `SUBSCRIBE channel` | 完全匹配 | ❌ |
| 模式订阅 | `PSUBSCRIBE pattern` | glob 通配符（`*`/`?`/`[...]`） | ❌ |
| Shard 订阅 | `SSUBSCRIBE shardchannel` | 完全匹配，但只在同 slot 节点传播 | ✅ |

### 0.2 为什么需要 Pub/Sub？

**问题**：多个客户端需要实时接收某类事件通知（如价格变动、系统告警），轮询方式延迟高且浪费连接。

**Pub/Sub 解决方案**：订阅者建立长连接，发布者 PUBLISH 后服务端主动推送，零延迟、零轮询。

### 0.3 为什么需要 Shard Pub/Sub？

**问题**：传统 Pub/Sub 在集群模式下，PUBLISH 消息会广播到**所有节点**（通过 `CLUSTERMSG_TYPE_PUBLISH`），即使某个节点上没有任何订阅者，也会收到消息，造成大量无效网络流量。

**Shard Pub/Sub 解决方案**（Redis 7.0）：channel 通过 CRC16 哈希绑定到特定 slot，SPUBLISH 只向**负责该 slot 的节点**传播，大幅减少集群内广播开销。

### 0.4 核心设计：双向关联

Pub/Sub 的核心数据结构设计是**双向关联**：

```
服务端视角（channel → 订阅者列表）：
  server.pubsub_channels: dict { channel → list<client*> }

客户端视角（客户端 → 已订阅 channel 集合）：
  client.pubsub_channels: dict { channel → NULL }
```

这种双向设计使得：
- **PUBLISH 时**：O(1) 找到 channel 的所有订阅者（服务端视角）
- **客户端断开时**：O(订阅数) 清理所有订阅关系（客户端视角）

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 涉及的数据结构清单

| 结构体/字段 | 源码位置 | 作用 |
|------------|---------|------|
| `pubsubtype` | `pubsub.c:35` | ★ 策略对象，统一 Global/Shard 两种 Pub/Sub 的操作接口 |
| `server.pubsub_channels` | `server.h:1864` | 服务端：channel → 订阅者列表（全局） |
| `server.pubsub_patterns` | `server.h:1865` | 服务端：pattern → 订阅者列表（全局模式订阅） |
| `server.pubsubshard_channels` | `server.h:1868` | 服务端：channel → 订阅者列表（Shard） |
| `client.pubsub_channels` | `server.h:1152` | 客户端：已订阅的 channel 集合（精确） |
| `client.pubsub_patterns` | `server.h:1153` | 客户端：已订阅的 pattern 列表 |
| `client.pubsubshard_channels` | `server.h:1154` | 客户端：已订阅的 shard channel 集合 |
| `cluster->slots_to_channels` | `cluster.h` | Shard Pub/Sub：slot → channel 的 rax 树映射 |

---

### 1.2 `pubsubtype`（`pubsub.c:35`）⭐ 核心设计

**解决什么问题**：Global Pub/Sub 和 Shard Pub/Sub 的操作逻辑几乎完全相同，只是操作的数据结构不同（`server.pubsub_channels` vs `server.pubsubshard_channels`，`client.pubsub_channels` vs `client.pubsubshard_channels`）。如果为两种类型分别写一套函数，代码重复率极高。

**推导过程**：
- 朴素方案：`pubsubSubscribeChannel_global()` + `pubsubSubscribeChannel_shard()` → 代码重复
- 改进方案：用函数指针封装差异，传入策略对象 → `pubsubtype`

**源码**（`pubsub.c:35`）：
```c
typedef struct pubsubtype {
    int shard;                                    // ★ 是否为 Shard 模式（0=Global, 1=Shard）
    dict *(*clientPubSubChannels)(client*);       // ★ 获取客户端订阅 dict 的函数指针
    int (*subscriptionCount)(client*);            // 获取客户端订阅数的函数指针
    dict **serverPubSubChannels;                  // ★ 指向服务端 channel dict 的二级指针
    robj **subscribeMsg;                          // 订阅成功的响应消息（shared 对象）
    robj **unsubscribeMsg;                        // 取消订阅的响应消息（shared 对象）
    robj **messageBulk;                           // 消息推送的类型标识（"message"/"smessage"）
} pubsubtype;
```

| 字段 | 类型 | 含义 | 值 |
|------|------|------|-----|
| `shard` | `int` | 是否为 Shard 模式 | 0（Global）/ 1（Shard） |
| `clientPubSubChannels` | 函数指针 | 返回客户端的订阅 dict | `getClientPubSubChannels` / `getClientPubSubShardChannels` |
| `subscriptionCount` | 函数指针 | 返回客户端订阅数 | `clientSubscriptionsCount` / `clientShardSubscriptionsCount` |
| `serverPubSubChannels` | `dict**` | 服务端 channel dict 的地址 | `&server.pubsub_channels` / `&server.pubsubshard_channels` |
| `subscribeMsg` | `robj**` | 订阅响应消息 | `&shared.subscribebulk` / `&shared.ssubscribebulk` |
| `unsubscribeMsg` | `robj**` | 取消订阅响应消息 | `&shared.unsubscribebulk` / `&shared.sunsubscribebulk` |
| `messageBulk` | `robj**` | 消息类型标识 | `&shared.messagebulk` / `&shared.smessagebulk` |

**sizeof**：`sizeof(pubsubtype)` = 4（shard）+ 4（padding）+ 6×8（指针）= **56 字节**

**两个全局实例**（`pubsub.c:75`）：
```c
pubsubtype pubSubType = {       // Global Pub/Sub 策略
    .shard = 0,
    .clientPubSubChannels = getClientPubSubChannels,
    .subscriptionCount = clientSubscriptionsCount,
    .serverPubSubChannels = &server.pubsub_channels,
    .subscribeMsg = &shared.subscribebulk,
    .unsubscribeMsg = &shared.unsubscribebulk,
    .messageBulk = &shared.messagebulk,
};

pubsubtype pubSubShardType = {  // Shard Pub/Sub 策略
    .shard = 1,
    .clientPubSubChannels = getClientPubSubShardChannels,
    .subscriptionCount = clientShardSubscriptionsCount,
    .serverPubSubChannels = &server.pubsubshard_channels,
    .subscribeMsg = &shared.ssubscribebulk,
    .unsubscribeMsg = &shared.sunsubscribebulk,
    .messageBulk = &shared.smessagebulk,
};
```

**设计决策**：
- **`serverPubSubChannels` 用二级指针（`dict**`）而非 `dict*`**：因为 `server.pubsub_channels` 是一个 `dict*` 变量，需要通过地址传递才能在函数内部通过 `*type.serverPubSubChannels` 访问到最新的指针值（dict 可能被重新分配）
- **`subscribeMsg`/`unsubscribeMsg`/`messageBulk` 用 `robj**`**：同理，`shared.subscribebulk` 是 `robj*` 变量，需要二级指针

---

### 1.3 服务端数据结构（`server.h:1864`）

**`server.pubsub_channels`**（`server.h:1864`）：
```c
dict *pubsub_channels;  // channel(robj*) → list<client*>
```

- **key**：channel 名称（`robj*`，字符串对象）
- **value**：订阅该 channel 的客户端链表（`list*`，元素为 `client*`）
- **创建时机**：`initServer()` 时 `dictCreate()`
- **生命周期**：服务器启动时创建，运行期间动态增删，服务器关闭时销毁
- **设计决策**：value 用 `list` 而非 `dict`，因为订阅者列表需要**顺序遍历**（PUBLISH 时逐个推送），不需要随机访问

**`server.pubsub_patterns`**（`server.h:1865`）：
```c
dict *pubsub_patterns;  // pattern(robj*) → list<client*>
```

- 与 `pubsub_channels` 结构相同，但 key 是 glob 模式字符串
- PUBLISH 时需要遍历**所有** pattern，用 `stringmatchlen` 逐一匹配（O(P×L)，P=模式数，L=channel长度）

**`server.pubsubshard_channels`**（`server.h:1868`）：
```c
dict *pubsubshard_channels;  // shardchannel(robj*) → list<client*>
```

- 与 `pubsub_channels` 结构相同，但只在同 slot 节点间传播

**`client.pubsub_channels`**（`server.h:1152`）：
```c
dict *pubsub_channels;  // channel(robj*) → NULL
```

- **key**：channel 名称，**value 始终为 NULL**
- 本质是一个 **HashSet**（只用 key，不用 value）
- 用途：快速判断客户端是否已订阅某 channel（O(1) 去重）
- 创建时机：`createClient()` 时 `dictCreate()`

**`client.pubsub_patterns`**（`server.h:1153`）：
```c
list *pubsub_patterns;  // list<robj*>（pattern 字符串对象）
```

- 用 `list` 而非 `dict`，因为模式订阅需要**去重检查**（`listSearchKey`），且模式数量通常很少
- 注意：`server.pubsub_patterns` 是 `dict`，`client.pubsub_patterns` 是 `list`，两者类型不同

**`client.pubsubshard_channels`**（`server.h:1154`）：
```c
dict *pubsubshard_channels;  // shardchannel(robj*) → NULL（HashSet）
```

---

### 1.4 `CLIENT_PUBSUB` 标志（`server.h:330`）

```c
#define CLIENT_PUBSUB (1<<18)  // 客户端处于 Pub/Sub 模式
```

**作用**：客户端进入 Pub/Sub 模式后，只允许执行 `SUBSCRIBE`/`UNSUBSCRIBE`/`PSUBSCRIBE`/`PUNSUBSCRIBE`/`PING`/`RESET`/`QUIT` 命令，其他命令返回错误。

**设置时机**：`subscribeCommand`/`psubscribeCommand`/`ssubscribeCommand` 中 `c->flags |= CLIENT_PUBSUB`

**清除时机**：`unsubscribeCommand`/`punsubscribeCommand`/`sunsubscribeCommand` 中，当 `clientTotalPubSubSubscriptionCount(c) == 0` 时清除

**`CLIENT_PUSHING`**（`server.h:367`）：
```c
#define CLIENT_PUSHING (1ULL<<44)  // 正在推送通知
```

**作用**：Pub/Sub 消息是服务端主动推送（push），不是请求-响应模式。`CLIENT_PUSHING` 标志告诉输出缓冲区管理代码"这是推送消息，不要计入请求-响应配对"。

---

## 第 2 部分：算法/流程分析

### 2.1 SUBSCRIBE 订阅流程

#### 整体流程图

```mermaid
sequenceDiagram
    participant C as 客户端
    participant S as Redis 主线程

    C->>S: SUBSCRIBE news sports
    S->>S: subscribeCommand()
    loop 每个 channel
        S->>S: pubsubSubscribeChannel(c, channel, pubSubType)
        S->>S: dictAdd(c->pubsub_channels, channel, NULL)
        S->>S: 查找 server.pubsub_channels[channel]
        alt channel 首次被订阅
            S->>S: listCreate() → 新建订阅者列表
            S->>S: dictAdd(server.pubsub_channels, channel, list)
        end
        S->>S: listAddNodeTail(clients, c)
        S-->>C: ["subscribe", "news", 1]
        S-->>C: ["subscribe", "sports", 2]
    end
    S->>S: c->flags |= CLIENT_PUBSUB
```

#### `pubsubSubscribeChannel`（`pubsub.c:246`）

**解决什么问题**：在客户端和服务端两个方向同时建立订阅关系，并通知客户端订阅成功。

```c
int pubsubSubscribeChannel(client *c, robj *channel, pubsubtype type) {
    dictEntry *de;
    list *clients = NULL;
    int retval = 0;

    /* ★ 方向1：客户端 → channel（HashSet 去重）
     * dictAdd 返回 DICT_OK 表示新增成功（之前未订阅），DICT_ERR 表示已存在 */
    if (dictAdd(type.clientPubSubChannels(c), channel, NULL) == DICT_OK) {
        retval = 1;
        incrRefCount(channel); // ★ channel 对象引用计数+1（客户端 dict 持有一份引用）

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

**设计决策**：
- **`incrRefCount(channel)` 调用两次**：客户端 dict 和服务端 dict 各持有一份引用，防止 channel 对象被提前释放
- **重复订阅返回 0 但不报错**：`dictAdd` 失败时直接跳过，仍然发送订阅成功通知（保持幂等性）
- **`listAddNodeTail`**：订阅者按订阅顺序排列，PUBLISH 时按顺序推送（公平性）

---

### 2.2 PUBLISH 发布流程

#### 整体流程图

```mermaid
flowchart TD
    A["PUBLISH channel message"] --> B["publishCommand()"]
    B --> C{"sentinel 模式？"}
    C -- 是 --> D["sentinelPublishCommand()"]
    C -- 否 --> E["pubsubPublishMessageAndPropagateToCluster()"]
    E --> F["pubsubPublishMessage(channel, message, sharded=0)"]
    F --> G["pubsubPublishMessageInternal(channel, message, pubSubType)"]
    G --> H["查找 server.pubsub_channels[channel]"]
    H --> I{"有精确订阅者？"}
    I -- 是 --> J["遍历订阅者列表\naddReplyPubsubMessage(c, channel, msg)"]
    I -- 否 --> K["跳过"]
    J --> L["遍历 server.pubsub_patterns\n逐一 stringmatchlen 匹配"]
    K --> L
    L --> M{"pattern 匹配？"}
    M -- 是 --> N["addReplyPubsubPatMessage(c, pat, channel, msg)"]
    M -- 否 --> O["跳过"]
    N --> P["返回 receivers 总数"]
    O --> P
    E --> Q{"cluster_enabled？"}
    Q -- 是 --> R["clusterPropagatePublish()\n广播到所有节点"]
    Q -- 否 --> S["forceCommandPropagation(PROPAGATE_REPL)\n写入 AOF/复制"]
```

#### `pubsubPublishMessageInternal`（`pubsub.c:468`）

**解决什么问题**：向所有订阅了指定 channel 的客户端（精确匹配 + 模式匹配）推送消息。

```c
int pubsubPublishMessageInternal(robj *channel, robj *message, pubsubtype type) {
    int receivers = 0;
    dictEntry *de;
    dictIterator *di;
    listNode *ln;
    listIter li;

    /* ★ 阶段1：精确匹配订阅者（O(1) 查找 + O(N) 推送，N=订阅者数） */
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
     * 注意：只有 Global Pub/Sub 才有模式订阅 */
    di = dictGetIterator(server.pubsub_patterns);
    if (di) {
        channel = getDecodedObject(channel); // ★ 确保 channel 是字符串（非整数编码）
        while((de = dictNext(di)) != NULL) {
            robj *pattern = dictGetKey(de);
            list *clients = dictGetVal(de);
            /* ★ glob 模式匹配：stringmatchlen 支持 * ? [...] */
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
    return receivers;
}
```

**设计决策**：
- **精确匹配 O(1) 查找**：`dictFind` 直接定位，高效
- **模式匹配 O(P×L) 遍历**：无法避免，因为模式是任意的，无法建立反向索引；这是 Pub/Sub 模式订阅的性能瓶颈
- **`getDecodedObject`**：channel 可能是整数编码的 robj（如 channel 名为 "123"），`stringmatchlen` 需要字符串，所以先解码
- **`updateClientMemUsageAndBucket`**：每次推送后更新内存统计，防止内存统计滞后

---

### 2.3 UNSUBSCRIBE 取消订阅流程

#### `pubsubUnsubscribeChannel`（`pubsub.c:273`）

**解决什么问题**：从客户端和服务端两个方向同时清理订阅关系，当 channel 无订阅者时释放内存。

```c
int pubsubUnsubscribeChannel(client *c, robj *channel, int notify, pubsubtype type) {
    dictEntry *de;
    list *clients;
    listNode *ln;
    int retval = 0;

    /* ★ 保护 channel 对象：channel 可能就是客户端 dict 中的 key，
     * dictDelete 会 decrRefCount，可能导致 channel 被释放，
     * 后续代码还需要用到 channel，所以先 incrRefCount 保护 */
    incrRefCount(channel);

    /* ★ 方向1：从客户端 dict 中删除 channel */
    if (dictDelete(type.clientPubSubChannels(c), channel) == DICT_OK) {
        retval = 1;

        /* ★ 方向2：从服务端 channel → 订阅者列表中删除该客户端 */
        de = dictFind(*type.serverPubSubChannels, channel);
        serverAssertWithInfo(c, NULL, de != NULL); // 断言：服务端必须存在
        clients = dictGetVal(de);
        ln = listSearchKey(clients, c);
        serverAssertWithInfo(c, NULL, ln != NULL); // 断言：客户端必须在列表中
        listDelNode(clients, ln);

        /* ★ 关键优化：若订阅者列表为空，删除整个 channel 条目
         * 注释说明：这样可以支持创建数百万个 channel 而不会内存泄漏 */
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

**设计决策**：
- **`incrRefCount` 保护**：防止 `dictDelete` 内部 `decrRefCount` 导致 channel 对象被释放，后续代码访问悬空指针
- **空列表立即删除**：注释明确说明"支持创建数百万个 channel"，防止内存泄漏
- **`notify` 参数**：批量取消订阅时（如客户端断开），可以选择不发送通知（`notify=0`），减少无效写操作

---

### 2.4 Shard Pub/Sub 与集群传播

#### Shard Pub/Sub 的 slot 绑定机制

**问题**：Shard Pub/Sub 需要知道 channel 属于哪个 slot，才能只向负责该 slot 的节点传播。

**实现**：`cluster->slots_to_channels`（rax 树），key 格式为 `[slot_high_byte][slot_low_byte][channel_name]`，支持按 slot 前缀快速查找。

```c
// cluster.c:7101
void slotToChannelAdd(sds channel) {
    slotToChannelUpdate(channel, 1); // 在 rax 树中插入 channel
}

void slotToChannelDel(sds channel) {
    slotToChannelUpdate(channel, 0); // 从 rax 树中删除 channel
}
```

**`ssubscribeCommand` 中的 slot 注册**（`pubsub.c:709`）：
```c
void ssubscribeCommand(client *c) {
    for (int j = 1; j < c->argc; j++) {
        /* ★ 只有集群模式下，且该 channel 首次被订阅时，才注册到 slot 映射
         * 条件：server.cluster_enabled & (dictFind(...) == NULL)
         * 注意：这里用 & 而非 &&，是位运算（server.cluster_enabled 是 int，0 或 1） */
        if (server.cluster_enabled &
            (dictFind(*pubSubShardType.serverPubSubChannels, c->argv[j]) == NULL)) {
            slotToChannelAdd(c->argv[j]->ptr);
        }
        pubsubSubscribeChannel(c, c->argv[j], pubSubShardType);
    }
    c->flags |= CLIENT_PUBSUB;
}
```

#### `clusterPropagatePublish`（`cluster.c:3262`）

**解决什么问题**：将 PUBLISH/SPUBLISH 消息传播到集群中的其他节点。

```c
void clusterPropagatePublish(robj *channel, robj *message, int sharded) {
    if (!sharded) {
        /* ★ Global Pub/Sub：广播到所有节点（CLUSTERMSG_TYPE_PUBLISH）
         * NULL 表示广播，不指定目标节点 */
        clusterSendPublish(NULL, channel, message, CLUSTERMSG_TYPE_PUBLISH, 1);
        return;
    }

    /* ★ Shard Pub/Sub：只向负责同一 slot 的节点传播
     * clusterGetNodesServingMySlots 返回与本节点共享 slot 的节点列表 */
    list *nodes_for_slot = clusterGetNodesServingMySlots(server.cluster->myself);
    if (listLength(nodes_for_slot) != 0) {
        listIter li;
        listNode *ln;
        listRewind(nodes_for_slot, &li);
        while((ln = listNext(&li))) {
            clusterNode *node = listNodeValue(ln);
            /* ★ 跳过自身和握手中的节点 */
            if (node->flags & (CLUSTER_NODE_MYSELF|CLUSTER_NODE_HANDSHAKE))
                continue;
            /* ★ CLUSTERMSG_TYPE_PUBLISHSHARD：Shard 专用消息类型 */
            clusterSendPublish(node->link, channel, message, CLUSTERMSG_TYPE_PUBLISHSHARD, 0);
        }
    }
    listRelease(nodes_for_slot);
}
```

**Global vs Shard 集群传播对比**：

| 维度 | Global Pub/Sub | Shard Pub/Sub |
|------|---------------|---------------|
| 传播范围 | 所有节点 | 同 slot 节点 |
| 消息类型 | `CLUSTERMSG_TYPE_PUBLISH` | `CLUSTERMSG_TYPE_PUBLISHSHARD` |
| 目标节点 | NULL（广播） | `clusterGetNodesServingMySlots` |
| 网络开销 | O(节点数) | O(副本数，通常 1-2） |
| 模式订阅 | ✅ 支持 | ❌ 不支持 |

---

### 2.5 RESP2 vs RESP3 消息格式

**`addReplyPubsubMessage`**（`pubsub.c:107`）：

```c
void addReplyPubsubMessage(client *c, robj *channel, robj *msg, robj *message_bulk) {
    uint64_t old_flags = c->flags;
    c->flags |= CLIENT_PUSHING; // ★ 标记为推送模式

    if (c->resp == 2)
        addReply(c, shared.mbulkhdr[3]); // RESP2：*3\r\n（3元素数组）
    else
        addReplyPushLen(c, 3);           // RESP3：>3\r\n（Push 类型，3元素）

    addReply(c, message_bulk);   // "message" 或 "smessage"
    addReplyBulk(c, channel);    // channel 名称
    if (msg) addReplyBulk(c, msg); // 消息内容

    if (!(old_flags & CLIENT_PUSHING)) c->flags &= ~CLIENT_PUSHING;
}
```

**RESP2 vs RESP3 消息格式对比**：

| 协议 | 精确消息格式 | 模式消息格式 |
|------|------------|------------|
| RESP2 | `*3\r\n$7\r\nmessage\r\n$channel\r\n$msg\r\n` | `*4\r\n$8\r\npmessage\r\n$pat\r\n$channel\r\n$msg\r\n` |
| RESP3 | `>3\r\n+message\r\n$channel\r\n$msg\r\n` | `>4\r\n+pmessage\r\n$pat\r\n$channel\r\n$msg\r\n` |

**设计决策**：
- **RESP3 使用 Push 类型（`>`）**：RESP3 区分了"响应"和"推送"，客户端可以在等待命令响应的同时接收推送消息，不会混淆
- **RESP2 使用普通数组（`*`）**：RESP2 没有 Push 类型，客户端需要自己判断是否为 Pub/Sub 消息（通过第一个元素是否为 "message"/"pmessage"）
- **`CLIENT_PUSHING` 标志**：防止推送消息被计入请求-响应配对统计，避免影响命令超时检测

---

### 2.6 `pubsubMemOverhead`（`pubsub.c:744`）

**解决什么问题**：计算客户端 Pub/Sub 订阅关系占用的内存，用于内存统计和 `CLIENT INFO` 命令。

```c
size_t pubsubMemOverhead(client *c) {
    /* 模式订阅：每个 listNode 的内存 */
    size_t mem = listLength(c->pubsub_patterns) * sizeof(listNode);
    /* 全局精确订阅：dictEntry + bucket 指针 */
    mem += dictSize(c->pubsub_channels) * sizeof(dictEntry) +
           dictSlots(c->pubsub_channels) * sizeof(dictEntry*);
    /* Shard 精确订阅：同上 */
    mem += dictSize(c->pubsubshard_channels) * sizeof(dictEntry) +
           dictSlots(c->pubsubshard_channels) * sizeof(dictEntry*);
    return mem;
}
```

---

## 第 3 部分：运行时验证

### 3.1 sizeof 验证程序

```c
// src/md/tmp-file/pubsub/verify_pubsub.c
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

/* 模拟 pubsubtype */
typedef struct {
    int shard;
    void *clientPubSubChannels;
    int (*subscriptionCount)(void*);
    void **serverPubSubChannels;
    void **subscribeMsg;
    void **unsubscribeMsg;
    void **messageBulk;
} pubsubtype_sim;

int main() {
    printf("=== Pub/Sub 数据结构 sizeof 验证 ===\n");
    printf("sizeof(pubsubtype) = %zu\n", sizeof(pubsubtype_sim));
    printf("\n=== 字段偏移量 ===\n");
    printf("pubsubtype.shard                  offset = %zu\n", offsetof(pubsubtype_sim, shard));
    printf("pubsubtype.clientPubSubChannels   offset = %zu\n", offsetof(pubsubtype_sim, clientPubSubChannels));
    printf("pubsubtype.subscriptionCount      offset = %zu\n", offsetof(pubsubtype_sim, subscriptionCount));
    printf("pubsubtype.serverPubSubChannels   offset = %zu\n", offsetof(pubsubtype_sim, serverPubSubChannels));
    printf("pubsubtype.subscribeMsg           offset = %zu\n", offsetof(pubsubtype_sim, subscribeMsg));
    printf("pubsubtype.unsubscribeMsg         offset = %zu\n", offsetof(pubsubtype_sim, unsubscribeMsg));
    printf("pubsubtype.messageBulk            offset = %zu\n", offsetof(pubsubtype_sim, messageBulk));
    return 0;
}
```

### 3.2 验证结果

#### sizeof 验证结果

```
=== Pub/Sub 数据结构 sizeof 验证 ===
sizeof(pubsubtype) = 56

=== 字段偏移量 ===
pubsubtype.shard                  offset = 0
pubsubtype.clientPubSubChannels   offset = 8
pubsubtype.subscriptionCount      offset = 16
pubsubtype.serverPubSubChannels   offset = 24
pubsubtype.subscribeMsg           offset = 32
pubsubtype.unsubscribeMsg         offset = 40
pubsubtype.messageBulk            offset = 48
```

✅ `sizeof(pubsubtype) = 56`：4（shard）+ 4（padding）+ 6×8（指针）= 56 字节

#### redis-cli 功能验证结果

```
=== 1. SUBSCRIBE + PUBLISH 精确匹配 ===
# 终端1：
SUBSCRIBE news
→ ["subscribe", "news", 1]

# 终端2：
PUBLISH news "hello"
→ (integer) 1  ← 1个接收者

# 终端1 收到：
→ ["message", "news", "hello"]
✅ 精确订阅推送正常

=== 2. PSUBSCRIBE 模式匹配 ===
# 终端1：
PSUBSCRIBE news.*
→ ["psubscribe", "news.*", 1]

# 终端2：
PUBLISH news.sports "goal!"
→ (integer) 1

# 终端1 收到：
→ ["pmessage", "news.*", "news.sports", "goal!"]
✅ 模式订阅推送正常（4元素格式）

=== 3. PUBSUB CHANNELS / NUMSUB ===
PUBSUB CHANNELS
→ 1) "news"
PUBSUB NUMSUB news
→ 1) "news"
   2) (integer) 1
✅ 内省命令正常

=== 4. SSUBSCRIBE + SPUBLISH（单机模式）===
SSUBSCRIBE shard_ch
→ ["ssubscribe", "shard_ch", 1]
SPUBLISH shard_ch "shard_msg"
→ (integer) 1
✅ Shard Pub/Sub 单机模式正常
```

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class pubsubtype {
        +int shard
        +clientPubSubChannels() dict*
        +subscriptionCount() int
        +dict** serverPubSubChannels
        +robj** subscribeMsg
        +robj** unsubscribeMsg
        +robj** messageBulk
    }

    class redisServer {
        +dict* pubsub_channels
        +dict* pubsub_patterns
        +dict* pubsubshard_channels
    }

    class client {
        +dict* pubsub_channels
        +list* pubsub_patterns
        +dict* pubsubshard_channels
        +uint64_t flags
        +CLIENT_PUBSUB
        +CLIENT_PUSHING
    }

    class pubsub_channels_dict {
        <<dict>>
        key: channel robj*
        value: list~client*~
    }

    class pubsub_patterns_dict {
        <<dict>>
        key: pattern robj*
        value: list~client*~
    }

    class client_pubsub_channels_dict {
        <<dict HashSet>>
        key: channel robj*
        value: NULL
    }

    class client_pubsub_patterns_list {
        <<list>>
        elements: robj* pattern
    }

    class slots_to_channels {
        <<rax tree>>
        key: slot_hi + slot_lo + channel
        value: NULL
    }

    pubsubtype "2" --> redisServer : pubSubType/pubSubShardType\n引用 server 字段
    pubsubtype --> client : clientPubSubChannels()\n返回客户端 dict

    redisServer "1" --> "1" pubsub_channels_dict : pubsub_channels
    redisServer "1" --> "1" pubsub_patterns_dict : pubsub_patterns
    redisServer "1" --> "1" pubsub_channels_dict : pubsubshard_channels

    client "1" --> "1" client_pubsub_channels_dict : pubsub_channels
    client "1" --> "1" client_pubsub_patterns_list : pubsub_patterns
    client "1" --> "1" client_pubsub_channels_dict : pubsubshard_channels

    pubsub_channels_dict --> client : value list 中包含 client*
    pubsub_patterns_dict --> client : value list 中包含 client*
    client_pubsub_channels_dict --> pubsub_channels_dict : 双向关联\n同一 channel 对象

    slots_to_channels --> pubsub_channels_dict : Shard 模式\nslot→channel 映射
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单与解答

**Q1：Pub/Sub 模式下客户端可以执行哪些命令？**

**A**：`CLIENT_PUBSUB` 标志设置后，`processCommand()` 中会检查命令是否允许在 Pub/Sub 模式下执行（`CMD_PUBSUB` 标志）。允许的命令：`SUBSCRIBE`、`UNSUBSCRIBE`、`PSUBSCRIBE`、`PUNSUBSCRIBE`、`SSUBSCRIBE`、`SUNSUBSCRIBE`、`PING`、`RESET`、`QUIT`。其他命令返回 `-ERR Can't execute 'xxx': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are allowed in this context`。

**Q2：PUBLISH 消息是否写入 AOF？**

**A**：单机模式下，`publishCommand` 调用 `forceCommandPropagation(c, PROPAGATE_REPL)`，只传播到从节点（复制），**不写入 AOF**。原因：Pub/Sub 消息是实时的，重放 AOF 时订阅者已不存在，写入 AOF 没有意义。

**Q3：客户端断开时如何清理订阅关系？**

**A**：`freeClient()` → `pubsubUnsubscribeAllChannels(c, 0)` + `pubsubUnsubscribeAllPatterns(c, 0)` + `pubsubUnsubscribeShardAllChannels(c, 0)`，`notify=0` 表示不发送取消订阅通知（客户端已断开，无法接收）。

**Q4：`server.pubsub_patterns` 为什么用 `dict` 而 `client.pubsub_patterns` 用 `list`？**

**A**：
- `server.pubsub_patterns`（`dict`）：key=pattern，value=订阅者列表。PUBLISH 时需要遍历所有 pattern，用 dict 是因为需要快速查找"某个 pattern 的订阅者列表"（`dictFind`）
- `client.pubsub_patterns`（`list`）：存储客户端订阅的 pattern 列表。用 list 是因为：①模式数量通常很少，list 的 O(N) 查找可接受；②需要顺序遍历（取消所有订阅时）；③`listSearchKey` 去重

**Q5：PUBSUB CHANNELS 命令的时间复杂度？**

**A**：O(N)，N 为当前活跃 channel 数。`channelList` 遍历 `server.pubsub_channels` 的所有 key，若有 pattern 参数则额外做 `stringmatchlen` 匹配。

**Q6：Shard Pub/Sub 中 `server.cluster_enabled & type.shard` 为什么用 `&` 而非 `&&`？**

**A**：`server.cluster_enabled` 是 `int`（0 或 1），`type.shard` 也是 `int`（0 或 1）。用位运算 `&` 和逻辑运算 `&&` 在这里效果相同（因为两个操作数都是 0 或 1），但位运算更简洁。这是 Redis 源码中的一个习惯写法。

**Q7：PUBLISH 的时间复杂度？**

**A**：O(N+M×P)，其中：
- N = 精确订阅该 channel 的客户端数
- M = 服务端 pattern 总数
- P = 每次 `stringmatchlen` 的时间（O(channel长度)）

精确匹配是 O(1) 查找 + O(N) 推送；模式匹配是 O(M×P) 遍历。当 pattern 数量很多时，PUBLISH 性能会下降。

**Q8：`CLIENT_PUSHING` 标志的作用是什么？**

**A**：RESP3 协议中，服务端可以主动向客户端推送消息（Push 类型，`>`）。`CLIENT_PUSHING` 标志告诉输出缓冲区管理代码"当前正在写推送消息"，防止推送消息被误认为是命令响应，影响请求-响应配对统计和超时检测。设置/清除模式：`old_flags = c->flags; c->flags |= CLIENT_PUSHING; ... if (!(old_flags & CLIENT_PUSHING)) c->flags &= ~CLIENT_PUSHING;`（可重入，防止嵌套调用时错误清除标志）。

---

## 第 6 部分：总结

### 6.1 数据结构层面

| 结构体/字段 | 核心设计 | 关键字段 |
|------------|---------|---------|
| `pubsubtype` | 策略模式，统一 Global/Shard 两种操作接口 | `shard`、`serverPubSubChannels`（二级指针） |
| `server.pubsub_channels` | channel → 订阅者列表（dict，value=list） | 服务端视角，PUBLISH 时 O(1) 查找 |
| `server.pubsub_patterns` | pattern → 订阅者列表（dict，value=list） | PUBLISH 时 O(P×L) 遍历匹配 |
| `client.pubsub_channels` | 已订阅 channel 集合（dict，value=NULL，HashSet） | 客户端视角，O(1) 去重 |
| `client.pubsub_patterns` | 已订阅 pattern 列表（list） | 模式数量少，list 足够 |
| `slots_to_channels` | slot → channel 的 rax 树（Shard 专用） | 支持按 slot 前缀快速查找 |

### 6.2 算法层面

| 机制 | 核心算法 | 关键设计决策 |
|------|---------|------------|
| SUBSCRIBE | 双向建立关联（client dict + server dict） | incrRefCount 两次；空列表立即删除 |
| PUBLISH 精确匹配 | O(1) dictFind + O(N) 遍历推送 | getDecodedObject 确保字符串类型 |
| PUBLISH 模式匹配 | O(P×L) 遍历 + stringmatchlen | Shard 模式跳过模式匹配 |
| UNSUBSCRIBE | 双向清理 + incrRefCount 保护 | notify=0 用于客户端断开场景 |
| Shard 传播 | clusterGetNodesServingMySlots + PUBLISHSHARD | 只向同 slot 节点传播，减少广播 |
| RESP2/RESP3 | 精确消息 3 元素，模式消息 4 元素 | RESP3 用 Push 类型（`>`）区分推送 |
| CLIENT_PUSHING | 可重入标志，保护推送消息不被误计 | old_flags 保存+恢复，支持嵌套 |
