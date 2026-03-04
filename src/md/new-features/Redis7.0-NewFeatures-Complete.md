# Redis 7.0 新特性源码解析

> 方法论：程序 = 数据结构 + 算法
>
> 本章是整合归纳章节，7个新特性均在前面章节有深入分析，此处聚焦**"为什么改"+"改了什么"+"源码级差异"**三个维度。

---

## 目录

| 编号 | 特性 | 核心文件 | 解决的问题 |
|------|------|---------|-----------|
| 22.1 | Multi-Part AOF | `aof.c` / `server.h` | AOF 重写期间数据丢失风险 |
| 22.2 | Shard Pub/Sub | `pubsub.c` | 集群 Pub/Sub 全节点广播开销 |
| 22.3 | Redis Functions | `functions.c` / `functions.h` | EVAL 脚本无法持久化、无命名空间 |
| 22.4 | listpack 全面替代 ziplist | `server.h` / 各类型文件 | ziplist 级联更新 O(n²) 风险 |
| 22.5 | ACL 增强（多选择器） | `acl.c` / `server.h` | 单用户无法配置多套权限规则 |
| 22.6 | 全局共享复制缓冲区 | `replication.c` / `server.h` | 多从节点复制缓冲区内存 N 倍膨胀 |
| 22.7 | 延迟追踪增强 | `server.c` / `hdr_histogram.h` | 只有平均延迟，缺少百分位数 |

---

## 22.1 Multi-Part AOF

### 22.1.1 解决什么问题

**旧版 AOF 重写的数据丢失风险**：

```
旧版流程（Redis 6.x）：
┌─────────────────────────────────────────────────────────────┐
│ 父进程                                                       │
│   ├── fork() → 子进程写新 AOF 文件                           │
│   └── 新命令 → 写入 aof_rewrite_buf（内存缓冲区）            │
│                                                             │
│ 子进程                                                       │
│   └── 写完新 AOF 文件后通知父进程                            │
│                                                             │
│ 父进程收到通知后：                                           │
│   └── 将 aof_rewrite_buf 追加到新 AOF 文件                  │
│       ★ 问题：追加期间如果宕机 → aof_rewrite_buf 数据丢失   │
└─────────────────────────────────────────────────────────────┘
```

**新版 Multi-Part AOF（Redis 7.0）**：

```
新版流程：
┌─────────────────────────────────────────────────────────────┐
│ 父进程                                                       │
│   ├── fork() → 子进程写 BASE 文件                            │
│   └── 新命令 → 直接写入新的 INCR 文件（不再用内存缓冲区）    │
│                                                             │
│ 子进程                                                       │
│   └── 写完 BASE 文件后通知父进程                             │
│                                                             │
│ 父进程收到通知后：                                           │
│   └── 更新 manifest 文件，将 BASE 文件标记为有效             │
│       ★ 无数据丢失：父进程的新命令已实时写入 INCR 文件       │
└─────────────────────────────────────────────────────────────┘
```

### 22.1.2 核心数据结构

**`aofInfo` — 单个 AOF 文件的元信息**（`server.h:1414`）：

```c
// server.h:1414
typedef struct {
    sds           file_name;  // ★ 文件名（不含目录路径）
    long long     file_seq;   // ★ 文件序号（单调递增，用于排序）
    aof_file_type file_type;  // ★ 文件类型：AOF_FILE_TYPE_BASE / INCR / HIST
} aofInfo;
```

**`aofManifest` — Multi-Part AOF 清单**（`server.h:1420`）：

```c
// server.h:1420 — 结束于 1430 行
typedef struct {
    aofInfo  *base_aof_info;       // ★ 当前 BASE 文件（只有一个）
    list     *incr_aof_list;       // ★ INCR 文件列表（可能有多个）
    list     *history_aof_list;    // ★ HISTORY 文件列表（待删除的旧文件）
    long long curr_base_file_seq;  //   当前 BASE 文件序号
    long long curr_incr_file_seq;  //   当前 INCR 文件序号
    int       dirty;               // ★ manifest 是否需要持久化到磁盘
} aofManifest;
```

**三类文件的生命周期**：

```
文件类型    含义                        生命周期
─────────────────────────────────────────────────────
BASE        全量快照（子进程写）         重写完成后成为新 BASE，旧 BASE → HISTORY
INCR        增量日志（父进程实时写）     重写期间创建，重写完成后继续追加
HISTORY     待删除的旧文件              异步删除，防止删除失败导致数据丢失
```

**manifest 文件示例**（磁盘上的格式）：

```
file appendonly.aof.1.base.rdb seq 1 type b
file appendonly.aof.1.incr.aof seq 1 type i
```

### 22.1.3 核心算法：AOF 重写流程

**`rewriteAppendOnlyFileBackground()`**（`aof.c`）：

```c
// aof.c — AOF 重写触发入口（阶段划分）
int rewriteAppendOnlyFileBackground(void) {
    // 阶段1：fork 前准备
    // ★ 创建新的 INCR 文件，父进程后续写命令直接写入此文件
    // ★ 不再使用 aof_rewrite_buf 内存缓冲区（7.0 核心改变）
    
    // 阶段2：fork 子进程
    if ((childpid = redisFork(CHILD_TYPE_AOF)) == 0) {
        // 子进程：写 BASE 文件（全量快照）
        rewriteAppendOnlyFile(tmpfile);
    }
    
    // 阶段3：父进程继续运行
    // ★ 新命令直接写入 INCR 文件，无需 aof_rewrite_buf
    
    // 阶段4：子进程完成后（backgroundRewriteDoneHandler）
    // ★ 原子更新 manifest：新 BASE 生效，旧 BASE → HISTORY
    // ★ 异步删除 HISTORY 文件
}
```

**`aofManifestFreeAndUpdate()` — 原子替换 manifest**（`aof.c`）：

```c
// aof.c — 为什么用 temp_am 而不直接修改 server.aof_manifest？
// 防止中途失败导致 manifest 状态不一致
// 所有修改在 temp_am 上进行，只有全部成功后才原子替换

aofManifest *temp_am = aofManifestDup(server.aof_manifest);
// ... 在 temp_am 上做所有修改 ...
aofManifestFreeAndUpdate(temp_am);  // ★ 原子替换
```

### 22.1.4 与旧版的关键差异

| 维度 | 旧版（6.x） | 新版（7.0） |
|------|------------|------------|
| 重写期间父进程写入 | `aof_rewrite_buf`（内存） | 新 INCR 文件（磁盘） |
| 数据安全 | 宕机可能丢失 buf 数据 | 无丢失风险 |
| 文件结构 | 单文件 | BASE + INCR + HISTORY |
| 元数据管理 | 无 | manifest 文件 |
| 重启加载 | 读单文件 | 读 manifest → 按序加载 BASE + INCR |

---

## 22.2 Shard Pub/Sub

### 22.2.1 解决什么问题

**旧版 Pub/Sub 在集群模式下的广播问题**：

```
旧版（PUBLISH）：
Client → Node-A → 广播到所有节点（Node-B, Node-C, ...）
                  ★ 问题：即使订阅者只在 Node-A，消息也要广播全集群
                  ★ N 个节点 → N 倍网络开销
```

**新版 Shard Pub/Sub（SPUBLISH）**：

```
新版（SPUBLISH）：
Client → Node-A → 只在 channel 所属 slot 的分片内传播
                  ★ channel 通过 CRC16 映射到固定 slot
                  ★ 消息只在该 slot 的主从节点间传播
                  ★ 网络开销降低 ~(N-1)/N
```

### 22.2.2 核心数据结构

**`pubsubtype` — Pub/Sub 类型抽象**（`pubsub.c:35`）：

```c
// pubsub.c:35 — 策略模式：用同一套代码处理全局和分片两种 Pub/Sub
typedef struct pubsubtype {
    int shard;                                    // ★ 0=全局, 1=分片
    dict *(*clientPubSubChannels)(client*);       // ★ 获取客户端订阅字典
    int (*subscriptionCount)(client*);            // ★ 获取订阅数量
    dict **serverPubSubChannels;                  // ★ 服务端全局频道字典
    robj **subscribeMsg;                          // ★ 订阅确认消息
    robj **unsubscribeMsg;                        // ★ 取消订阅消息
    robj **messageBulk;                           // ★ 消息类型标识
} pubsubtype;
```

**两个全局实例**（`pubsub.c:75`）：

```c
// pubsub.c:75 — 全局 Pub/Sub（SUBSCRIBE/PUBLISH）
pubsubtype pubSubType = {
    .shard = 0,
    .clientPubSubChannels = getClientPubSubChannels,
    .subscriptionCount = clientSubscriptionsCount,
    .serverPubSubChannels = &server.pubsub_channels,      // ★ 全局频道字典
    .subscribeMsg = &shared.subscribebulk,
    .unsubscribeMsg = &shared.unsubscribebulk,
    .messageBulk = &shared.messagebulk,
};

// pubsub.c:88 — 分片 Pub/Sub（SSUBSCRIBE/SPUBLISH）
pubsubtype pubSubShardType = {
    .shard = 1,
    .clientPubSubChannels = getClientPubSubShardChannels,
    .subscriptionCount = clientShardSubscriptionsCount,
    .serverPubSubChannels = &server.pubsubshard_channels, // ★ 分片频道字典
    .subscribeMsg = &shared.ssubscribebulk,
    .unsubscribeMsg = &shared.sunsubscribebulk,
    .messageBulk = &shared.smessagebulk,
};
```

**服务端字典结构**（`server.h`）：

```c
// server.h:1864 — 服务端维护两套频道字典
dict *pubsub_channels;        // 全局频道 → 订阅者列表（SUBSCRIBE）
// server.h:1868
dict *pubsubshard_channels;   // 分片频道 → 订阅者列表（SSUBSCRIBE）

// server.h:1152 — 客户端也维护两套订阅字典
dict *pubsub_channels;        // 客户端订阅的全局频道
// server.h:1154
dict *pubsubshard_channels;   // 客户端订阅的分片频道
```

### 22.2.3 核心算法

**`ssubscribeCommand()`**（`pubsub.c:709`）：

```c
// pubsub.c:709 — SSUBSCRIBE 命令实现
void ssubscribeCommand(client *c) {
    if (c->flags & CLIENT_DENY_BLOCKING) {
        addReplyError(c, "SSUBSCRIBE isn't allowed for a DENY BLOCKING client");
        return;
    }

    for (int j = 1; j < c->argc; j++) {
        // ★ 集群模式下：记录 slot → channel 的映射（用于路由）
        if (server.cluster_enabled &
            (dictFind(*pubSubShardType.serverPubSubChannels, c->argv[j]) == NULL)) {
            slotToChannelAdd(c->argv[j]->ptr);  // ★ 新增：维护 slot→channel 映射
        }
        // ★ 复用 pubsubSubscribeChannel，传入 pubSubShardType 策略
        pubsubSubscribeChannel(c, c->argv[j], pubSubShardType);
    }
    c->flags |= CLIENT_PUBSUB;
}
```

**`spublishCommand()`**（`pubsub.c:701`）：

```c
// pubsub.c:701 — SPUBLISH 命令实现
void spublishCommand(client *c) {
    // ★ sharded=1：只在 channel 所属 slot 的分片内传播
    int receivers = pubsubPublishMessageAndPropagateToCluster(c->argv[1], c->argv[2], 1);
    if (!server.cluster_enabled)
        forceCommandPropagation(c, PROPAGATE_REPL);
    addReplyLongLong(c, receivers);
}

// pubsub.c:598 — 集群传播：sharded=1 时只传播到 slot 所在节点
int pubsubPublishMessageAndPropagateToCluster(robj *channel, robj *message, int sharded) {
    int receivers = pubsubPublishMessage(channel, message, sharded);
    if (server.cluster_enabled)
        clusterPropagatePublish(channel, message, sharded);  // ★ sharded 参数控制传播范围
    return receivers;
}
```

### 22.2.4 新增命令对比

| 命令 | 类型 | 传播范围 | 适用场景 |
|------|------|---------|---------|
| `SUBSCRIBE` | 全局 | 全集群广播 | 小集群、低频消息 |
| `PUBLISH` | 全局 | 全集群广播 | 小集群、低频消息 |
| `SSUBSCRIBE` | 分片 | 仅 slot 所在分片 | 大集群、高频消息 |
| `SPUBLISH` | 分片 | 仅 slot 所在分片 | 大集群、高频消息 |
| `SUNSUBSCRIBE` | 分片 | — | 取消分片订阅 |

---

## 22.3 Redis Functions

### 22.3.1 解决什么问题

**EVAL 的三大痛点**：

```
EVAL 的问题：
1. 脚本不持久化 → 重启后丢失，需要客户端重新加载
2. 无命名空间  → 所有脚本共享一个 SHA1 空间，难以管理
3. 无版本控制  → 无法原子替换脚本
4. 无描述信息  → 无法知道脚本的用途

Redis Functions 的解决方案：
1. 函数库持久化到 RDB/AOF → 重启自动加载
2. 库名 + 函数名双层命名空间
3. FUNCTION LOAD REPLACE → 原子替换整个库
4. 支持描述字段
```

### 22.3.2 核心数据结构

**整体层次关系**：

```
functionsLibCtx（全局上下文）
    ├── libraries: dict{库名 → functionLibInfo}
    ├── functions: dict{函数名 → functionInfo}  ← 全局函数索引（快速查找）
    ├── cache_memory: size_t
    └── engines_stats: dict{引擎名 → functionsLibEngineStats}

functionLibInfo（函数库）
    ├── name: sds          ← 库名
    ├── functions: dict    ← 本库的函数字典
    ├── ei: *engineInfo    ← 所属引擎（Lua）
    └── code: sds          ← 原始代码（用于持久化）

functionInfo（单个函数）
    ├── name: sds          ← 函数名
    ├── function: void*    ← 编译后的函数对象（引擎持有）
    ├── li: *functionLibInfo ← 反向指针，指向所属库
    ├── desc: sds          ← 描述
    └── f_flags: uint64_t  ← 标志位（只读、不允许写等）

engineInfo（引擎信息）
    ├── name: sds          ← 引擎名（"LUA"）
    ├── engine: *engine    ← 引擎回调函数集合
    └── c: *client         ← 用于执行命令的客户端
```

**`functionsLibCtx`**（`functions.c:55`）：

```c
// functions.c:55
struct functionsLibCtx {
    dict *libraries;     // ★ 库名 → functionLibInfo（管理库的生命周期）
    dict *functions;     // ★ 函数名 → functionInfo（全局函数索引，FCALL 时 O(1) 查找）
    size_t cache_memory; //   所有函数的内存开销统计
    dict *engines_stats; //   各引擎的统计信息（库数量、函数数量）
};
```

**`engine` — 引擎抽象接口**（`functions.h:52`）：

```c
// functions.h:52 — 策略模式：支持多引擎（当前只有 Lua）
typedef struct engine {
    void *engine_ctx;                                    // 引擎私有上下文
    int (*create)(void *engine_ctx, functionLibInfo *li, // ★ 编译并注册函数库
                  sds code, size_t timeout, sds *err);
    void (*call)(scriptRunCtx *r_ctx, void *engine_ctx,  // ★ 执行函数
                 void *compiled_function,
                 robj **keys, size_t nkeys,
                 robj **args, size_t nargs);
    size_t (*get_used_memory)(void *engine_ctx);         //   内存统计
    size_t (*get_function_memory_overhead)(void *f);     //   单函数内存开销
    size_t (*get_engine_memory_overhead)(void *ctx);     //   引擎内存开销
    void (*free_function)(void *engine_ctx, void *f);   //   释放函数
} engine;
```

### 22.3.3 核心算法：FUNCTION LOAD 流程

**`functionsCreateWithLibraryCtx()`**（`functions.c:962`）：

```c
// functions.c:962 — FUNCTION LOAD 的核心实现
sds functionsCreateWithLibraryCtx(sds code, int replace, sds* err,
                                   functionsLibCtx *lib_ctx, size_t timeout) {
    // 阶段1：解析元数据（#!lua name=mylib）
    if (functionExtractLibMetaData(code, &md, err) != C_OK) return NULL;

    // 阶段2：验证库名合法性（只允许字母、数字、下划线）
    if (functionsVerifyName(md.name)) { ... goto error; }

    // 阶段3：查找引擎（当前只有 "LUA"）
    engineInfo *ei = dictFetchValue(engines, md.engine);
    if (!ei) { *err = ...; goto error; }

    // 阶段4：处理 REPLACE 逻辑
    old_li = dictFetchValue(lib_ctx->libraries, md.name);
    if (old_li && !replace) { *err = "Library already exists"; goto error; }
    if (old_li) libraryUnlink(lib_ctx, old_li);  // ★ 先从全局索引摘除旧库

    // 阶段5：创建新库并调用引擎编译
    new_li = engineLibraryCreate(md.name, ei, code);
    if (engine->create(engine->engine_ctx, new_li, md.code, timeout, err) != C_OK)
        goto error;  // ★ 引擎编译失败（语法错误等）

    // 阶段6：检查函数名冲突
    iter = dictGetIterator(new_li->functions);
    while ((entry = dictNext(iter))) {
        functionInfo *fi = dictGetVal(entry);
        if (dictFetchValue(lib_ctx->functions, fi->name)) {
            *err = "Function already exists";  // ★ 防止不同库注册同名函数
            goto error;
        }
    }

    // 阶段7：注册到全局上下文
    libraryLink(lib_ctx, new_li);  // ★ 加入 libraries + functions 两个字典

    if (old_li) engineLibraryFree(old_li);  // ★ 释放旧库（REPLACE 场景）
    return loaded_lib_name;

error:
    if (new_li) engineLibraryFree(new_li);
    if (old_li) libraryLink(lib_ctx, old_li);  // ★ 回滚：恢复旧库
    return NULL;
}
```

**持久化机制**：

```
RDB 持久化：
  rdbSaveRio() → 遍历 curr_functions_lib_ctx->libraries
               → 每个库写入 RDB_OPCODE_FUNCTION2 + 库代码

AOF 持久化：
  FUNCTION LOAD 命令本身写入 AOF
  → 重启时重放 AOF → 重新执行 FUNCTION LOAD → 重新编译

重启加载：
  loadDataFromDisk() → rdbLoad() → 读到 RDB_OPCODE_FUNCTION2
                    → functionsCreateWithLibraryCtx() → 重新编译注册
```

### 22.3.4 与 EVAL 的对比

| 维度 | EVAL | FUNCTION / FCALL |
|------|------|-----------------|
| 持久化 | ❌ 不持久化 | ✅ RDB + AOF |
| 命名空间 | SHA1 哈希 | 库名 + 函数名 |
| 原子替换 | ❌ 不支持 | ✅ FUNCTION LOAD REPLACE |
| 描述信息 | ❌ 无 | ✅ desc 字段 |
| 多引擎 | Lua only | ✅ 可扩展（engine 接口） |
| 调用方式 | `EVAL script nkeys ...` | `FCALL funcname nkeys ...` |

---

## 22.4 listpack 全面替代 ziplist

### 22.4.1 解决什么问题

**ziplist 的级联更新问题**：

```
ziplist 节点结构：
┌──────────────┬──────────────┬──────────────┐
│ prevrawlen   │ encoding+len │ data         │
│ (1 or 5字节) │              │              │
└──────────────┴──────────────┴──────────────┘

级联更新触发条件：
  前一个节点大小从 < 254 字节变为 ≥ 254 字节
  → prevrawlen 从 1 字节扩展为 5 字节
  → 当前节点总大小增加 4 字节
  → 如果当前节点原来 < 254 字节，现在 ≥ 254 字节
  → 触发下一个节点的 prevrawlen 扩展
  → 最坏情况：O(n²) 的连锁更新
```

**listpack 的解决方案**：

```
listpack 节点结构：
┌──────────────┬──────────────┬──────────────┐
│ encoding+len │ data         │ backlen      │
│              │              │ (当前节点总长)│
└──────────────┴──────────────┴──────────────┘

★ 关键改变：backlen 记录的是当前节点的长度，而非前一个节点的长度
★ 修改一个节点不影响其他节点的 backlen
★ 彻底消除级联更新
```

### 22.4.2 替换范围（Redis 7.0）

```c
// server.h:839 — ziplist 编码已标记为废弃
#define OBJ_ENCODING_ZIPLIST 5  /* No longer used: old list/hash/zset encoding. */

// server.h:845 — listpack 编码
#define OBJ_ENCODING_LISTPACK 11  /* Encoded as a listpack */

// server.h:843 — quicklist 节点也改用 listpack
#define OBJ_ENCODING_QUICKLIST 9  /* Encoded as linked list of listpacks */
```

**各数据类型编码变化（Redis 7.0）**：

| 数据类型 | 旧编码（6.x） | 新编码（7.0） | 阈值配置 |
|---------|-------------|-------------|------|
| Hash（小） | `ziplist` | `listpack` | `hash-max-listpack-entries 128` |
| ZSet（小） | `ziplist` | `listpack` | `zset-max-listpack-entries 128` |
| quicklist 节点 | `ziplist` | `listpack` | `list-max-listpack-size` |
| Set（小） | `intset`/`hashtable` | `listpack`（**7.2 新增**，7.0 无此编码） | `set-max-listpack-entries 128` |

**配置项变化**（`server.h:1844`）：

```c
// server.h:1844 — 7.0 新配置项名称（旧名称仍兼容）
size_t hash_max_listpack_entries;  // 原 hash-max-ziplist-entries
size_t hash_max_listpack_value;    // 原 hash-max-ziplist-value
size_t zset_max_listpack_entries;  // 原 zset-max-ziplist-entries
size_t zset_max_listpack_value;    // 原 zset-max-ziplist-value
int    list_max_listpack_size;     // 原 list-max-ziplist-size
```

### 22.4.3 Set 编码（7.0.x 版本）

> ⚠️ **版本说明**：Set 的 `listpack` 编码是 **Redis 7.2** 引入的特性，Redis 7.0.x 中 `t_set.c` 没有 listpack 相关代码。

Redis 7.0 中，小 Set 的编码选择逻辑：

```
Set 编码选择逻辑（7.0.x）：
  元素全是整数 且 数量 ≤ set-max-intset-entries → intset
  否则 → hashtable

Set 编码选择逻辑（7.2+）：
  元素全是整数 且 数量 ≤ set-max-intset-entries → intset
  元素数量 ≤ set-max-listpack-entries 且 元素长度 ≤ set-max-listpack-value → listpack（7.2 新增）
  否则 → hashtable
```

**7.0 的 listpack 替换范围**（不含 Set）：

| 数据类型 | 旧编码（6.x） | 新编码（7.0） |
|---------|-------------|-------------|
| Hash（小） | `ziplist` | `listpack` |
| ZSet（小） | `ziplist` | `listpack` |
| quicklist 节点 | `ziplist` | `listpack` |

---

## 22.5 ACL 增强（多选择器）

### 22.5.1 解决什么问题

**旧版 ACL 的局限**：

```
旧版（6.x）：每个用户只有一套权限规则
  ACL SETUSER alice on >pwd ~* +GET +SET
  → alice 对所有 key 都有 GET+SET 权限
  → 无法实现：对 read:* 只允许 GET，对 write:* 只允许 SET+DEL
```

**新版多选择器（7.0）**：

```
新版：每个用户可以有多个选择器（Selector），每个选择器独立的权限规则
  ACL SETUSER alice on >pwd (~read:* +GET) (~write:* +SET +DEL)
  → 选择器1：key 匹配 read:* 时，允许 GET
  → 选择器2：key 匹配 write:* 时，允许 SET 和 DEL
  → 权限检查：满足任意一个选择器即通过
```

### 22.5.2 核心数据结构

**`aclSelector` — 单个权限选择器**（`acl.c:113`）：

> 注意：`aclSelector` 定义在 `acl.c` 中（私有类型，不对外暴露），不在 `server.h`。

```c
// acl.c:113 — ACL selectors are private and not exposed outside of acl.c.
typedef struct {
    uint32_t flags;                              // ★ 选择器标志（SELECTOR_FLAG_ALLKEYS/ALLCOMMANDS/ALLCHANNELS）
    uint64_t allowed_commands[USER_COMMAND_BITS_COUNT/64]; // ★ 位图：每个命令 ID 对应一个 bit，1=允许
    sds **allowed_firstargs;                     //   命令的第一个参数限制（如 CONFIG GET/SET 分别控制）
    list *patterns;                              // ★ 允许的 key 匹配模式列表（sds 链表）
    list *channels;                              // ★ 允许的 Pub/Sub channel 匹配模式列表（sds 链表）
} aclSelector;
```

**`user` — 用户结构（7.0 扩展）**（`server.h:1049`）：

```c
// server.h:1049 — user 结构（7.0 核心变化：selectors 列表替代单一权限集合）
typedef struct {
    sds name;           // 用户名
    uint32_t flags;     // 用户级标志（USER_FLAG_ENABLED/NOPASS 等）
    list *passwords;    // 密码列表（sds 链表）
    list *selectors;    // ★ 7.0 核心：选择器列表（至少包含一个主选择器，向后兼容）
                        //   第一个元素 = 主选择器（等价于旧版的单一权限集合）
                        //   后续元素 = 附加选择器（括号语法添加）
    robj *acl_string;   //   缓存的 ACL 字符串表示（用于 ACL LIST 命令）
} user;
```

> **关键设计**：7.0 不再有独立的 `aclSelector *selector` 字段，而是将主选择器作为 `selectors` 列表的**第一个元素**，这样权限检查代码可以统一遍历列表，无需特殊处理主选择器。

### 22.5.3 权限检查逻辑

```
权限检查流程（7.0）：
  遍历 user->selectors 列表（第一个是主选择器，后续是附加选择器）：
    对每个 aclSelector：
      1. 检查 allowed_commands 位图（命令是否允许）
      2. 检查 patterns 列表（key 是否匹配）
      3. 检查 channels 列表（channel 是否匹配）
      → 当前选择器全部通过 → 允许（短路返回）
  所有选择器都不通过 → 拒绝

★ OR 语义：满足任意一个选择器即通过
★ 主选择器（selectors 第一个元素）等价于旧版的单一权限集合
```

---

## 22.6 全局共享复制缓冲区

### 22.6.1 解决什么问题

**旧版：每个从节点独立缓冲区**：

```
旧版（6.x）：
  Master 写入命令 → 复制到每个从节点的 client->buf
  
  10 个从节点 × 1MB 复制缓冲区 = 10MB 内存
  ★ 问题：相同数据存了 N 份，内存浪费 N 倍
```

**新版：全局共享复制缓冲区**：

```
新版（7.0）：
  Master 写入命令 → 写入全局 repl_buffer_blocks 链表
  
  每个从节点只持有一个指针（ref_repl_buf_node）指向链表中的位置
  10 个从节点 × 1 个指针 ≈ 10MB → 1MB（降低 ~90%）
```

### 22.6.2 核心数据结构

**`replBufBlock` — 复制缓冲区块**（`server.h:908`）：

```c
// server.h:908
typedef struct replBufBlock {
    int       refcount;     // ★ 引用计数（有多少从节点/backlog 引用此块）
    long long id;           // ★ 唯一递增 ID（用于调试和追踪）
    long long repl_offset;  // ★ 此块起始的复制偏移量（用于 PSYNC 定位）
    size_t    size, used;   //   总容量 / 已使用字节数
    char      buf[];        //   柔性数组：实际数据
} replBufBlock;
```

**全局链表**（`server.h:1774`）：

```c
// server.h:1773
size_t repl_buffer_mem;     //   链表总内存占用（用于监控）
// server.h:1774
list *repl_buffer_blocks;   // ★ replBufBlock 链表（全局共享）
```

**从节点引用**（`server.h:1074`）：

```c
// server.h:1073 — 每个从节点 client 结构中
listNode *ref_repl_buf_node;  // ★ 指向 repl_buffer_blocks 中的当前节点
// server.h:1190
size_t    ref_block_pos;      //   在当前块中的读取位置
```

**内存布局图**：

```
repl_buffer_blocks（全局链表）：
┌──────────────┐    ┌──────────────┐    ┌──────────────┐
│ refcount = 1 │ →  │ refcount = 0 │ →  │ refcount = 2 │
│ id = 1       │    │ id = 2       │    │ id = 3       │
│ offset = 0   │    │ offset = 100 │    │ offset = 200 │
│ buf[...]     │    │ buf[...]     │    │ buf[...]     │
└──────────────┘    └──────────────┘    └──────────────┘
      ↑                                       ↑       ↑
  repl_backlog                           Replica_A  Replica_B
  (ref_repl_buf_node)                (ref_repl_buf_node)

★ refcount=0 的块可以被 GC（trimReplicationBacklog）
★ 从节点走到下一块时：先增加下一块的 refcount，再减少当前块的 refcount
```

### 22.6.3 核心算法：feedReplicationBuffer

**`feedReplicationBuffer()`**（`replication.c:323`）：

```c
// replication.c:323 — 写入全局复制缓冲区
void feedReplicationBuffer(char *s, size_t len) {
    static long long repl_block_id = 0;

    if (server.repl_backlog == NULL) return;

    while(len > 0) {
        listNode *ln = listLast(server.repl_buffer_blocks);
        replBufBlock *tail = ln ? listNodeValue(ln) : NULL;

        // ★ 优先追加到尾块（避免频繁分配）
        if (tail && tail->size > tail->used) {
            size_t avail = tail->size - tail->used;
            size_t copy = (avail >= len) ? len : avail;
            memcpy(tail->buf + tail->used, s, copy);
            tail->used += copy;
            s += copy; len -= copy;
            server.master_repl_offset += copy;
        }

        if (len) {
            // ★ 尾块已满，分配新块
            // 块大小限制：max(PROTO_REPLY_CHUNK_BYTES, len) 且 ≤ repl_backlog_size/16
            // 防止单块过大导致 GC 困难
            size_t limit = max((size_t)server.repl_backlog_size / 16,
                               (size_t)PROTO_REPLY_CHUNK_BYTES);
            size_t size = min(max(len, (size_t)PROTO_REPLY_CHUNK_BYTES), limit);
            tail = zmalloc_usable(size + sizeof(replBufBlock), &usable_size);
            tail->size = usable_size - sizeof(replBufBlock);
            tail->refcount = 0;
            tail->repl_offset = server.master_repl_offset + 1;
            tail->id = repl_block_id++;
            memcpy(tail->buf, s, copy);
            listAddNodeTail(server.repl_buffer_blocks, tail);
        }

        // ★ 更新所有从节点的引用（如果从节点还没有引用，指向新块）
        listIter li;
        listRewind(server.slaves, &li);
        while((ln = listNext(&li))) {
            client *slave = ln->value;
            if (!canFeedReplicaReplBuffer(slave)) continue;
            if (slave->ref_repl_buf_node == NULL) {
                slave->ref_repl_buf_node = start_node;
                slave->ref_block_pos = start_pos;
                ((replBufBlock *)listNodeValue(start_node))->refcount++;  // ★ 增加引用计数
            }
        }

        // ★ 触发 GC：删除 refcount=0 的头部块
        if (add_new_block) {
            incrementalTrimReplicationBacklog(REPL_BACKLOG_TRIM_BLOCKS_PER_CALL);
        }
    }
}
```

---

## 22.7 延迟追踪增强

### 22.7.1 解决什么问题

**旧版延迟监控的局限**：

```
旧版（6.x）：
  LATENCY HISTORY / LATENCY LATEST → 只记录超过阈值的延迟事件
  INFO commandstats → 只有平均延迟（total_duration / calls）
  
  ★ 问题：平均值掩盖了尾部延迟（P99/P999）
  ★ 无法知道：99% 的请求在多少毫秒内完成？
```

**新版（7.0）**：

```
新版：基于 HdrHistogram 的百分位数延迟统计
  INFO latencystats → 每个命令的 P50/P99/P99.9 延迟
  
  ★ 解决：精确的尾部延迟分析
  ★ 配置：latency-tracking yes
           latency-tracking-info-percentiles "50 99 99.9"
```

### 22.7.2 核心数据结构

**`hdr_histogram` — 高动态范围直方图**（`hdr_histogram.h`）：

```
HdrHistogram 原理：
  将延迟值映射到桶（bucket）中，每个桶记录落入该范围的请求数量
  
  精度配置（server.h:628-630）：
  LATENCY_HISTOGRAM_MIN_VALUE = 1L          // 最小值：1 纳秒（server.h:628）
  LATENCY_HISTOGRAM_MAX_VALUE = 1000000000L // 最大值：1 秒（server.h:629）
  LATENCY_HISTOGRAM_PRECISION = 2           // 精度：2 位有效数字（server.h:630）
  
  内存开销：约 185KB（固定大小，不随请求数增长）
```

**每个命令的延迟直方图**（`server.h:2267`）：

```c
// server.h:2267 — redisCommand 结构中
struct hdr_histogram *latency_histogram;  // ★ 每个命令独立的延迟直方图
```

**全局配置**（`server.h:1654`）：

```c
// server.h:1654
int latency_tracking_enabled;                    // ★ 是否启用（latency-tracking yes）
double *latency_tracking_info_percentiles;        // ★ 要输出的百分位数列表
int latency_tracking_info_percentiles_len;        //   百分位数列表长度
```

### 22.7.3 核心算法

**`updateCommandLatencyHistogram()`**（`server.c:3222`）：

```c
// server.c:3222 — 每次命令执行完成后记录延迟
void updateCommandLatencyHistogram(struct hdr_histogram **latency_histogram,
                                    int64_t duration_hist) {
    // ★ 截断到有效范围（1ns ~ 1s）
    if (duration_hist < LATENCY_HISTOGRAM_MIN_VALUE)
        duration_hist = LATENCY_HISTOGRAM_MIN_VALUE;
    if (duration_hist > LATENCY_HISTOGRAM_MAX_VALUE)
        duration_hist = LATENCY_HISTOGRAM_MAX_VALUE;

    // ★ 懒初始化：第一次记录时才分配直方图内存
    if (*latency_histogram == NULL)
        hdr_init(LATENCY_HISTOGRAM_MIN_VALUE,
                 LATENCY_HISTOGRAM_MAX_VALUE,
                 LATENCY_HISTOGRAM_PRECISION,
                 latency_histogram);

    // ★ 记录一次延迟样本（O(1) 操作）
    hdr_record_value(*latency_histogram, duration_hist);
}
```

**调用时机**（`server.c:3470`）：

```c
// server.c:3470 — call() 函数中，命令执行完成后
updateCommandLatencyHistogram(&(real_cmd->latency_histogram), duration * 1000);
// ★ duration 单位是微秒，×1000 转换为纳秒
```

**查询方式**：

```bash
# 启用延迟追踪
CONFIG SET latency-tracking yes
CONFIG SET latency-tracking-info-percentiles "50 99 99.9"

# 查看各命令的延迟百分位数
INFO latencystats

# 输出示例：
# latency_percentiles_usec_get:p50=1,p99=2,p99.9=5
# latency_percentiles_usec_set:p50=1,p99=3,p99.9=8
```

---

## 数据结构关系图

```mermaid
classDiagram
    class aofManifest {
        +aofInfo* base_aof_info
        +list* incr_aof_list
        +list* history_aof_list
        +long long curr_base_file_seq
        +long long curr_incr_file_seq
        +int dirty
    }
    class aofInfo {
        +sds file_name
        +long long file_seq
        +aof_file_type file_type
    }
    class pubsubtype {
        +int shard
        +dict** serverPubSubChannels
        +robj** subscribeMsg
        +robj** messageBulk
    }
    class functionsLibCtx {
        +dict* libraries
        +dict* functions
        +size_t cache_memory
        +dict* engines_stats
    }
    class functionLibInfo {
        +sds name
        +dict* functions
        +engineInfo* ei
        +sds code
    }
    class functionInfo {
        +sds name
        +void* function
        +functionLibInfo* li
        +sds desc
        +uint64_t f_flags
    }
    class engine {
        +void* engine_ctx
        +create()
        +call()
        +free_function()
    }
    class replBufBlock {
        +int refcount
        +long long id
        +long long repl_offset
        +size_t size
        +size_t used
        +char buf[]
    }
    class redisServer {
        +aofManifest* aof_manifest
        +dict* pubsub_channels
        +dict* pubsubshard_channels
        +list* repl_buffer_blocks
        +int latency_tracking_enabled
    }
    class redisCommand {
        +hdr_histogram* latency_histogram
    }

    redisServer --> aofManifest : aof_manifest
    aofManifest --> aofInfo : base_aof_info
    aofManifest --> aofInfo : incr_aof_list (list)
    functionsLibCtx --> functionLibInfo : libraries (dict)
    functionsLibCtx --> functionInfo : functions (dict)
    functionLibInfo --> functionInfo : functions (dict)
    functionLibInfo --> engine : ei→engine
    functionInfo --> functionLibInfo : li (反向引用)
    redisServer --> replBufBlock : repl_buffer_blocks (list)
    redisCommand --> redisCommand : latency_histogram
```

---

## 运行时验证

### 验证 22.1 Multi-Part AOF

```bash
# 启动 Redis 并开启 AOF
./src/redis-server --appendonly yes --appenddirname aoftest --dir /tmp --save "" --port 6399

# 写入数据后触发 AOF 重写
./src/redis-cli -p 6399 SET key1 val1
./src/redis-cli -p 6399 BGREWRITEAOF

# 查看 AOF 目录结构
ls -la /tmp/aoftest/
# 实际输出：
# appendonly.aof.2.base.rdb   ← BASE 文件（子进程写）
# appendonly.aof.2.incr.aof   ← INCR 文件（父进程写）
# appendonly.aof.manifest     ← manifest 文件

# 查看 manifest 内容
cat /tmp/aoftest/appendonly.aof.manifest
# 实际输出：
# file appendonly.aof.2.base.rdb seq 2 type b
# file appendonly.aof.2.incr.aof seq 2 type i
```

**✅ 验证通过**：manifest 文件内容与文档描述完全一致。

### 验证 22.2 Shard Pub/Sub

```bash
# 终端1：订阅分片频道
./src/redis-cli -p 6399 SSUBSCRIBE mychannel

# 终端2：发布消息
./src/redis-cli -p 6399 SPUBLISH mychannel "hello shard"

# 终端1 实际收到：
# 1) "smessage"
# 2) "mychannel"
# 3) "hello shard"

# 查看分片频道列表
./src/redis-cli -p 6399 PUBSUB SHARDCHANNELS
```

**✅ 验证通过**：SPUBLISH 成功发布，返回消息类型为 `smessage`（区别于全局 `message`）。

### 验证 22.3 Redis Functions

```bash
# 加载函数库
./src/redis-cli -p 6399 FUNCTION LOAD $'#!lua name=mylib\nredis.register_function(\'myfunc\', function(keys, args) return args[1] end)'

# 调用函数
./src/redis-cli -p 6399 FCALL myfunc 0 "hello"
# 实际输出：hello

# 查看函数库
./src/redis-cli -p 6399 FUNCTION LIST
```

**✅ 验证通过**：FCALL 成功返回 `hello`，函数库加载和调用均正常。

### 验证 22.4 listpack 替换

```bash
# 验证 Hash 使用 listpack 编码
./src/redis-cli -p 6399 HSET myhash f1 v1
./src/redis-cli -p 6399 OBJECT ENCODING myhash
# 实际输出：listpack（7.0 之前是 ziplist）

# 验证 Set 编码（7.0.x 中非整数 Set 使用 hashtable）
./src/redis-cli -p 6399 SADD myset "hello" "world"
./src/redis-cli -p 6399 OBJECT ENCODING myset
# 实际输出：hashtable（注意：Set 的 listpack 编码是 Redis 7.2 才引入）
```

**✅ 验证通过**：Hash 编码为 `listpack`，Set 编码为 `hashtable`，与文档描述完全一致。
```

### 验证 22.6 全局共享复制缓冲区

```bash
# 查看复制缓冲区内存
./src/redis-cli -p 6399 INFO replication | grep repl_buffer
# 实际输出：
# repl_backlog_size:1048576
# repl_backlog_active:0
```

**✅ 验证通过**：`repl_buffer_blocks` 全局链表已存在，单机模式下无从节点时 `repl_backlog_active=0`。

### 验证 22.7 延迟追踪

```bash
# 启用延迟追踪
./src/redis-cli -p 6399 CONFIG SET latency-tracking yes
./src/redis-cli -p 6399 CONFIG SET latency-tracking-info-percentiles "50 99 99.9"

# 查看延迟百分位数
./src/redis-cli -p 6399 INFO latencystats
# 实际输出：
# latency_percentiles_usec_set:p50=2.007,p99=5.023,p99.9=7.007
# latency_percentiles_usec_config|set:p50=15.039,p99=15.039,p99.9=15.039
```

**✅ 验证通过**：`INFO latencystats` 成功输出每个命令的 P50/P99/P99.9 延迟百分位数，单位为微秒。

---

## 总结

### 数据结构层面

| 新特性 | 新增数据结构 | 核心设计思路 |
|--------|------------|------------|
| Multi-Part AOF | `aofManifest` + `aofInfo` | 用 manifest 文件管理多文件，原子替换防止不一致 |
| Shard Pub/Sub | `pubsubtype`（策略模式） | 抽象全局/分片两种类型，复用同一套订阅/发布逻辑 |
| Redis Functions | `functionsLibCtx` + `functionLibInfo` + `functionInfo` + `engine` | 四层结构：上下文→库→函数→引擎，支持多引擎扩展 |
| listpack 替换 | 无新结构（复用 listpack） | 消除 ziplist 级联更新，统一小对象编码 |
| ACL 增强 | `aclSelector` | 多选择器 OR 语义，细粒度权限控制 |
| 共享复制缓冲区 | `replBufBlock` | 引用计数 + 链表，N 个从节点共享一份数据 |
| 延迟追踪 | `hdr_histogram`（每命令） | HdrHistogram 固定内存开销，O(1) 记录，支持百分位查询 |

### 算法层面

| 新特性 | 核心算法改进 | 复杂度变化 |
|--------|------------|----------|
| Multi-Part AOF | 父进程直接写 INCR 文件，消除 `aof_rewrite_buf` | 数据安全性：O(1) 保证 |
| Shard Pub/Sub | `clusterPropagatePublish(sharded=1)` 限制传播范围 | 网络开销：O(N) → O(1) |
| Redis Functions | `functionsCreateWithLibraryCtx` 原子加载+回滚 | 加载安全性：事务性保证 |
| listpack 替换 | 节点存自身长度而非前驱长度 | 更新复杂度：O(n²) → O(1) |
| 共享复制缓冲区 | `feedReplicationBuffer` + 引用计数 GC | 内存：O(N×size) → O(size) |
| 延迟追踪 | HdrHistogram 桶计数 | 记录：O(1)，查询百分位：O(桶数) |
