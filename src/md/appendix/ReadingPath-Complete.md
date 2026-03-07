# 附录：Redis 7.0 源码阅读路径建议

> **写在前面**：本附录是对整个 Redis 7.0 源码分析旅程的总结与提炼。
> 基于 22 章 + 跨模块视图共 **30 篇完整分析文档**，给出不同目标读者的最优阅读路径。

---

## 一、全局文档地图

### 1.1 文档总览（按模块分类）

| 模块 | 文档路径 | 核心内容 | 难度 |
|------|---------|---------|------|
| **基础设施** | | | |
| 全局架构 | `server/CoreDataStructures-Complete.md` | redisServer/client/redisDb 三大核心结构 | ⭐⭐ |
| SDS | `sds/SDS-Complete.md` | 5种编码、sdsMakeRoomFor、二进制安全 | ⭐⭐ |
| 哈希表 | `dict/dict-Complete.md` | 渐进式 rehash、dictEntry 内存布局 | ⭐⭐⭐ |
| listpack | `listpack/listpack-Complete.md` | 连锁更新、LP_ENCODING_* 编码族 | ⭐⭐⭐ |
| **数据类型** | | | |
| 六大类型 | `types/types-Complete.md` | String/List/Hash/Set/ZSet/Stream 底层实现 | ⭐⭐⭐ |
| Stream | `stream/Stream-Complete.md` | Radix Tree + listpack 双层结构、消费者组 | ⭐⭐⭐⭐ |
| Bitmap | `bitmap/Bitmap-Complete.md` | BITPOS/BITCOUNT 算法、BITFIELD 溢出 | ⭐⭐ |
| HyperLogLog | `hyperloglog/HyperLogLog-Complete.md` | 稀疏/稠密双编码、Ertl 2017 算法 | ⭐⭐⭐⭐ |
| Geo | `geo/Geo-Complete.md` | GeoHash 52-bit、Z曲线、9宫格过滤 | ⭐⭐⭐ |
| **核心机制** | | | |
| 事件循环 | `ae/aeProcessEvents-Complete.md` | epoll + 时间事件、AE_BARRIER | ⭐⭐⭐ |
| 命令处理 | `server/processCommand-Complete.md` | 22项检查链、call() dirty传播、RESP零拷贝 | ⭐⭐⭐⭐ |
| IO多线程 | `io-threads/IOThreads-Complete.md` | 读写分离、任务队列、自旋等待 | ⭐⭐⭐⭐ |
| **持久化** | | | |
| RDB+AOF | `persistence/Persistence-Complete.md` | COW fork、AOF重写、混合持久化 | ⭐⭐⭐⭐ |
| **内存管理** | | | |
| 淘汰策略 | `evict/Evict-Complete.md` | LRU/LFU/8种策略、近似算法 | ⭐⭐⭐ |
| 过期处理 | `expire/Expire-Complete.md` | 惰性+主动双机制、activeExpireCycle | ⭐⭐⭐ |
| 碎片整理 | `defrag/Defrag-Complete.md` | 在线整理、activeDefragCycle、zmalloc | ⭐⭐⭐⭐ |
| **高可用** | | | |
| 主从复制 | `replication/Replication-Complete.md` | PSYNC2、backlog、部分重同步 | ⭐⭐⭐⭐ |
| 集群 | `cluster/Cluster-Complete.md` | 16384槽、Gossip、故障转移 | ⭐⭐⭐⭐⭐ |
| 哨兵 | `sentinel/Sentinel-Complete.md` | 主观/客观下线、Raft选举 | ⭐⭐⭐⭐ |
| **高级特性** | | | |
| 事务+脚本 | `transaction/Transaction-Complete.md` | MULTI/EXEC、Lua eval、WATCH乐观锁 | ⭐⭐⭐ |
| 发布订阅 | `pubsub/PubSub-Complete.md` | 精确订阅+模式订阅、Shard PubSub | ⭐⭐⭐ |
| ACL | `acl/ACL-Complete.md` | 1024-bit位图、多选择器OR语义、时序攻击防护 | ⭐⭐⭐ |
| 客户端缓存 | `tracking/ClientSideCache-Complete.md` | RESP3 tracking、invalidation、bcast模式 | ⭐⭐⭐⭐ |
| **工程实践** | | | |
| 缓存模式 | `cache-patterns/CachePatterns-Complete.md` | 穿透/击穿/雪崩、分布式锁 | ⭐⭐ |
| 生产配置 | `production/ProductionConfig-Complete.md` | 内存/网络/持久化调优参数 | ⭐⭐ |
| 面试题 | `interview/InterviewQA-Complete.md` | 高频考点与源码对应 | ⭐⭐ |
| Redis 7.0新特性 | `new-features/Redis7.0-NewFeatures-Complete.md` | Multi-Part AOF、Shard PubSub、listpack替换ziplist | ⭐⭐⭐ |
| **全局视图** | | | |
| 跨模块数据流 | `cross-module/CrossModule-GlobalView.md` | 全局数据流关联视图 | ⭐⭐⭐⭐ |

---

## 二、按目标读者的阅读路径

### 2.1 路径 A：快速入门（1-2 周）

**目标**：理解 Redis 整体架构，能读懂大部分源码

```mermaid
flowchart LR
    A[全局架构\nCoreDataStructures] --> B[SDS\n字符串基础]
    B --> C[哈希表 dict\n核心容器]
    C --> D[六大数据类型\ntypes-Complete]
    D --> E[事件循环\naeProcessEvents]
    E --> F[命令处理\nprocessCommand]
    F --> G[持久化\nRDB+AOF]
```

**阅读顺序**：

| 顺序 | 文档 | 重点关注 | 预计时间 |
|------|------|---------|---------|
| 1 | `CoreDataStructures-Complete.md` | `redisServer`/`client`/`redisDb` 三大结构 | 2h |
| 2 | `SDS-Complete.md` | 5种编码、`sdsMakeRoomFor` 扩容 | 1.5h |
| 3 | `dict-Complete.md` | 渐进式 rehash、`dictRehash()` 流程 | 2h |
| 4 | `types-Complete.md` | 每种类型的编码转换阈值 | 3h |
| 5 | `aeProcessEvents-Complete.md` | epoll 事件循环、时间事件 | 2h |
| 6 | `processCommand-Complete.md` | 22项检查链、`call()` 函数 | 2h |
| 7 | `Persistence-Complete.md` | COW fork、AOF重写 | 2h |

**总计**：约 14.5 小时

---

### 2.2 路径 B：后端工程师（2-4 周）

**目标**：掌握生产环境调优、故障排查能力

在路径 A 基础上，追加：

```mermaid
flowchart LR
    A[路径A基础] --> B[内存管理\nEvict+Expire]
    B --> C[主从复制\nReplication]
    C --> D[哨兵\nSentinel]
    D --> E[集群\nCluster]
    E --> F[生产配置\nProductionConfig]
    F --> G[缓存模式\nCachePatterns]
    G --> H[面试题\nInterviewQA]
```

**追加阅读顺序**：

| 顺序 | 文档 | 重点关注 | 预计时间 |
|------|------|---------|---------|
| 8 | `Evict-Complete.md` | 8种淘汰策略、LFU 计数器衰减 | 2h |
| 9 | `Expire-Complete.md` | `activeExpireCycle` 双模式 | 1.5h |
| 10 | `Replication-Complete.md` | PSYNC2、部分重同步、backlog | 3h |
| 11 | `Sentinel-Complete.md` | 主观/客观下线、Raft 选举 | 2.5h |
| 12 | `Cluster-Complete.md` | 16384槽分配、Gossip、故障转移 | 4h |
| 13 | `ProductionConfig-Complete.md` | 内存/网络/持久化关键参数 | 1.5h |
| 14 | `CachePatterns-Complete.md` | 三大问题、分布式锁实现 | 1.5h |
| 15 | `InterviewQA-Complete.md` | 高频考点与源码对应 | 2h |

**总计**：路径 A（14.5h）+ 追加（18h）= 约 32.5 小时

---

### 2.3 路径 C：架构师/技术专家（4-8 周）

**目标**：深入理解所有机制，具备二次开发和性能优化能力

在路径 B 基础上，追加：

```mermaid
flowchart LR
    A[路径B基础] --> B[IO多线程\nIOThreads]
    B --> C[listpack\n底层编码]
    C --> D[Stream\n复杂数据结构]
    D --> E[HyperLogLog\n概率算法]
    E --> F[Geo\n地理位置]
    F --> G[ACL\n访问控制]
    G --> H[客户端缓存\nTracking]
    H --> I[碎片整理\nDefrag]
    I --> J[Redis 7.0新特性]
    J --> K[跨模块全局视图]
```

**追加阅读顺序**：

| 顺序 | 文档 | 重点关注 | 预计时间 |
|------|------|---------|---------|
| 16 | `IOThreads-Complete.md` | 读写分离、任务队列、自旋等待 | 2h |
| 17 | `listpack-Complete.md` | LP_ENCODING_* 编码族、连锁更新 | 2h |
| 18 | `Stream-Complete.md` | Radix Tree + listpack、消费者组 | 3h |
| 19 | `HyperLogLog-Complete.md` | 稀疏/稠密双编码、Ertl 2017 | 2.5h |
| 20 | `Geo-Complete.md` | GeoHash 52-bit、Z曲线、9宫格 | 2h |
| 21 | `Transaction-Complete.md` | MULTI/EXEC、Lua eval、WATCH | 2h |
| 22 | `PubSub-Complete.md` | 精确+模式订阅、Shard PubSub | 1.5h |
| 23 | `ACL-Complete.md` | 1024-bit位图、多选择器OR语义 | 2h |
| 24 | `ClientSideCache-Complete.md` | RESP3 tracking、invalidation | 2h |
| 25 | `Defrag-Complete.md` | 在线整理、activeDefragCycle | 2h |
| 26 | `Bitmap-Complete.md` | BITPOS/BITCOUNT 算法 | 1h |
| 27 | `Redis7.0-NewFeatures-Complete.md` | Multi-Part AOF、Shard PubSub | 2h |
| 28 | `CrossModule-GlobalView.md` | 全局数据流关联视图 | 2h |

**总计**：路径 B（32.5h）+ 追加（28h）= 约 60.5 小时

---

## 三、按问题类型的快速查阅索引

### 3.1 性能问题排查

| 问题现象 | 查阅文档 | 关键章节 |
|---------|---------|---------|
| 内存突然暴涨 | `Evict-Complete.md` | 淘汰策略选择、maxmemory-policy |
| 内存碎片率高 | `Defrag-Complete.md` | activeDefragCycle、碎片率计算 |
| 延迟毛刺 | `aeProcessEvents-Complete.md` | 时间事件、beforeSleep |
| 延迟毛刺（持久化） | `Persistence-Complete.md` | fork COW、AOF fsync 策略 |
| 大量过期键堆积 | `Expire-Complete.md` | activeExpireCycle SLOW/FAST 模式 |
| 连接数暴涨 | `IOThreads-Complete.md` | IO线程数配置、连接队列 |
| 命令执行慢 | `processCommand-Complete.md` | 22项检查链、slowlog |

### 3.2 数据一致性问题

| 问题现象 | 查阅文档 | 关键章节 |
|---------|---------|---------|
| 主从数据不一致 | `Replication-Complete.md` | PSYNC2、部分重同步、backlog |
| 集群脑裂 | `Cluster-Complete.md` | 故障转移、min-slaves-to-write |
| 哨兵误切换 | `Sentinel-Complete.md` | 客观下线、quorum 配置 |
| AOF 数据丢失 | `Persistence-Complete.md` | appendfsync 策略、AOF重写 |
| 缓存穿透/击穿/雪崩 | `CachePatterns-Complete.md` | 三大问题解决方案 |

### 3.3 安全与权限问题

| 问题现象 | 查阅文档 | 关键章节 |
|---------|---------|---------|
| 权限控制 | `ACL-Complete.md` | ACLSelectorCheckCmd、三重检查 |
| 分布式锁 | `CachePatterns-Complete.md` | SET NX PX、Lua 释放锁 |
| 客户端缓存一致性 | `ClientSideCache-Complete.md` | tracking、invalidation |

### 3.4 数据结构选型

| 场景 | 推荐结构 | 查阅文档 |
|------|---------|---------|
| 计数/统计（允许误差） | HyperLogLog | `HyperLogLog-Complete.md` |
| 地理位置查询 | Geo（ZSet+GeoHash） | `Geo-Complete.md` |
| 消息队列 | Stream | `Stream-Complete.md` |
| 位图统计 | Bitmap | `Bitmap-Complete.md` |
| 小数据集合 | listpack 编码 | `listpack-Complete.md` |
| 大数据集合 | skiplist/hashtable | `types-Complete.md` |

---

## 四、核心源码文件速查

### 4.1 必读文件（按重要性排序）

```
优先级 ★★★★★（必读）
├── src/server.h          # 所有核心数据结构定义（redisServer/client/redisDb/robj）
├── src/server.c          # 主循环、初始化、命令表
├── src/dict.c            # 哈希表（Redis 最核心的数据结构）
└── src/ae.c              # 事件驱动框架（Reactor 模式）

优先级 ★★★★（重要）
├── src/networking.c      # 网络层、IO多线程、RESP协议
├── src/t_string.c        # String 类型命令
├── src/t_hash.c          # Hash 类型命令
├── src/t_zset.c          # ZSet 类型命令（skiplist 实现）
├── src/rdb.c             # RDB 持久化
├── src/aof.c             # AOF 持久化
└── src/replication.c     # 主从复制

优先级 ★★★（进阶）
├── src/cluster.c         # 集群（最复杂，~5000行）
├── src/sentinel.c        # 哨兵
├── src/evict.c           # 内存淘汰
├── src/expire.c          # 过期键处理
├── src/acl.c             # ACL 访问控制
├── src/listpack.c        # listpack 编码
└── src/sds.c             # SDS 动态字符串

优先级 ★★（专项）
├── src/t_stream.c        # Stream 类型
├── src/geo.c             # Geo 命令
├── src/hyperloglog.c     # HyperLogLog
├── src/bitops.c          # Bitmap 操作
├── src/multi.c           # 事务
├── src/scripting.c       # Lua 脚本
├── src/pubsub.c          # 发布订阅
└── src/tracking.c        # 客户端缓存
```

### 4.2 关键数据结构速查

| 数据结构 | 定义位置 | 核心字段 |
|---------|---------|---------|
| `redisServer` | `server.h:1455` | `db[]`/`el`/`clients`/`aof_buf`/`rdb_child_pid` |
| `client` | `server.h:1089` | `id`/`conn`/`db`/`argv`/`cmd`/`buf`/`reply` |
| `redisDb` | `server.h:922` | `dict`/`expires`/`id` |
| `robj` | `server.h:854` | `type`/`encoding`/`ptr`/`lru`/`refcount` |
| `dict` | `dict.h:79` | `ht_table[2]`/`ht_used[2]`/`rehashidx` |
| `dictEntry` | `dict.h:47` | `key`/`v`（union）/`next` |
| `sdshdr8/16/32/64` | `sds.h` | `len`/`alloc`/`flags`/`buf[]` |
| `listpackEntry` | `listpack.h:55` | `sval`/`slen`/`lval` |
| `zskiplist` | `server.h:1261` | `header`/`tail`/`length`/`level` |
| `aclSelector` | `acl.c:113` | `allowed_commands[16]`/`patterns`/`channels` |

---

## 五、学习方法论总结

### 5.1 三大核心原则

```
程序 = 数据结构 + 算法

原则一：先数据结构，后算法
  → 不理解 dict 的内存布局，就无法真正理解渐进式 rehash
  → 不理解 robj 的 encoding 字段，就无法理解编码转换

原则二：实际验证 > 理论推导
  → 所有结论必须经过 redis-cli / C程序 / GDB 验证
  → 异常值必须追因，绝不敷衍

原则三：问题驱动 > 代码驱动
  → 先问"为什么需要这个机制"，再看"怎么实现的"
  → 先问"不这样做会有什么问题"，再理解设计决策
```

### 5.2 八种阅读方法速查

| 方法 | 适用场景 | 示例 |
|------|---------|------|
| `Read-TopDown` | "这个功能怎么实现的" | 追踪 processCommand 调用链 |
| `Read-BottomUp` | "这个结构体是干嘛的" | 分析 dictEntry 的使用者 |
| `Read-DataFlow` | "这个值怎么算出来的" | 追踪 dirty 计数器的传播 |
| `Read-WhyNot` | "为什么要有这个东西" | 为什么需要渐进式 rehash |
| `Read-Diff` | "A 和 B 有什么区别" | RDB vs AOF 对比 |
| `Read-Layered` | "这段代码太复杂" | 剥离 dictRehash 的日志/断言 |
| `Read-Boundary` | "这个函数需要深入看吗" | 判断 sdslen() 是否需要深入 |
| `Read-Connector` | "这个组件在系统中什么位置" | ae.c 在整体架构中的位置 |

### 5.3 GDB 调试速查

```bash
# 启动 Redis（调试模式）
./src/redis-server --loglevel debug --save "" &

# GDB attach
gdb -p $(pgrep redis-server)

# 常用断点
break dictRehash          # 哈希表 rehash
break processCommand      # 命令处理入口
break activeExpireCycle   # 主动过期
break rdbSave             # RDB 保存
break replicationFeedSlaves  # 主从复制传播

# 查看数据结构
p *server.db[0].dict      # 查看 db0 的 dict
p server.clients->len     # 查看客户端数量
p server.stat_numcommands # 查看命令执行次数

# 使用脚本文件（推荐）
# verify_xxx.gdb
break dictRehash
commands
  printf "rehashidx=%ld, ht_used[0]=%lu\n", d->rehashidx, d->ht_used[0]
  continue
end
run --save ""
```

### 5.4 常见陷阱与注意事项

| 陷阱 | 正确做法 |
|------|---------|
| 只看注释不看代码 | 注释可能过时，以实际代码为准 |
| 只看 server.h 不看 .c 文件 | 结构体定义在 .h，但生命周期在 .c |
| 忽略 encoding 字段 | encoding 决定 ptr 指向什么，必须先确认 |
| 混淆 dict 和 redisDb | redisDb.dict 是 key-value 存储，redisDb.expires 是过期时间 |
| 忽略渐进式 rehash 的双表状态 | rehash 期间读写需要同时查 ht_table[0] 和 ht_table[1] |
| 误以为 AOF 是实时写入 | appendfsync=everysec 时每秒 fsync 一次，不是每命令 |
| 误以为 CLUSTER 是强一致 | Redis Cluster 是最终一致，故障转移期间可能丢数据 |
| 忽略 COW 的内存开销 | fork 后父子进程共享页，写时复制会导致内存翻倍 |

---

## 六、知识图谱：模块间依赖关系

```mermaid
graph TD
    subgraph 基础层
        SDS[SDS 动态字符串]
        DICT[dict 哈希表]
        LP[listpack]
        SKIP[skiplist]
    end

    subgraph 对象层
        ROBJ[robj 对象系统\ntype+encoding+ptr]
        ROBJ --> SDS
        ROBJ --> DICT
        ROBJ --> LP
        ROBJ --> SKIP
    end

    subgraph 数据库层
        DB[redisDb\ndict+expires]
        DB --> ROBJ
        DB --> DICT
    end

    subgraph 服务器层
        SERVER[redisServer\ndb[]+el+clients]
        SERVER --> DB
        AE[ae 事件循环\nepoll/kqueue]
        SERVER --> AE
        NET[networking\nIO多线程]
        SERVER --> NET
    end

    subgraph 命令层
        CMD[processCommand\n22项检查链]
        CMD --> SERVER
        CMD --> DB
        ACL[ACL\n1024-bit位图]
        CMD --> ACL
    end

    subgraph 持久化层
        RDB[RDB\nfork+COW]
        AOF[AOF\nappend+rewrite]
        SERVER --> RDB
        SERVER --> AOF
    end

    subgraph 高可用层
        REPL[主从复制\nPSYNC2]
        SENT[哨兵\nRaft选举]
        CLUS[集群\n16384槽+Gossip]
        SERVER --> REPL
        REPL --> SENT
        REPL --> CLUS
    end

    subgraph 高级特性层
        EVICT[淘汰策略\nLRU/LFU]
        EXPIRE[过期处理\n惰性+主动]
        DEFRAG[碎片整理\n在线整理]
        SERVER --> EVICT
        SERVER --> EXPIRE
        SERVER --> DEFRAG
    end
```

---

## 七、完整分析文档索引（按完成顺序）

| # | 文档 | 完成时间 | 核心发现 |
|---|------|---------|---------|
| 1 | `CoreDataStructures-Complete.md` | 第一章 | redisServer 1384行，client 900行，三大核心结构 |
| 2 | `SDS-Complete.md` | 第三章 | 5种编码，sdshdr8最小3字节，二进制安全 |
| 3 | `dict-Complete.md` | 第四章 | 渐进式rehash，dictEntry v字段union节省内存 |
| 4 | `listpack-Complete.md` | 第六章 | LP_ENCODING_7BIT_UINT最小1字节，连锁更新O(n²) |
| 5 | `types-Complete.md` | 第五章 | 6种类型×多种编码，listpack替换ziplist |
| 6 | `aeProcessEvents-Complete.md` | 第七章 | epoll+时间事件，AE_BARRIER在Redis 7.0未使用 |
| 7 | `processCommand-Complete.md` | 第八章 | 22项检查链，call() dirty传播，RESP零拷贝 |
| 8 | `Persistence-Complete.md` | 第九章 | COW fork，AOF重写，混合持久化 |
| 9 | `Evict-Complete.md` | 第十章 | 8种策略，LFU计数器衰减，近似LRU |
| 10 | `Expire-Complete.md` | 第十一章 | 双字典设计，activeExpireCycle FAST/SLOW |
| 11 | `Replication-Complete.md` | 第十二章 | PSYNC2，backlog环形缓冲区，部分重同步 |
| 12 | `Cluster-Complete.md` | 第十三章 | 16384槽，Gossip协议，故障转移 |
| 13 | `Sentinel-Complete.md` | 第十四章 | 主观/客观下线，Raft选举，ODOWN quorum |
| 14 | `IOThreads-Complete.md` | 第十五章 | 读写分离，任务队列，自旋等待 |
| 15 | `Transaction-Complete.md` | 第十六章 | MULTI/EXEC，Lua eval，WATCH乐观锁 |
| 16 | `PubSub-Complete.md` | 第十七章 | 精确+模式订阅，Shard PubSub（7.0新增） |
| 17 | `ACL-Complete.md` | 第十八章 | 1024-bit位图，多选择器OR语义，时序攻击防护 |
| 18 | `ClientSideCache-Complete.md` | 第十九章 | RESP3 tracking，invalidation，bcast模式 |
| 19 | `ProductionConfig-Complete.md` | 第二十章 | 内存/网络/持久化关键参数 |
| 20 | `InterviewQA-Complete.md` | 第二十一章 | 高频考点与源码对应 |
| 21 | `Redis7.0-NewFeatures-Complete.md` | 第二十二章 | Multi-Part AOF，Shard PubSub，listpack替换ziplist |
| 22 | `CrossModule-GlobalView.md` | 跨模块 | 全局数据流关联视图 |
| 23 | `Stream-Complete.md` | 附加 | Radix Tree+listpack，消费者组，XADD/XREAD |
| 24 | `HyperLogLog-Complete.md` | 附加 | 稀疏/稠密双编码，Ertl 2017，误差<1.5% |
| 25 | `Geo-Complete.md` | 附加 | GeoHash 52-bit，Z曲线，9宫格两阶段过滤 |
| 26 | `Bitmap-Complete.md` | 附加 | BITPOS/BITCOUNT，BITFIELD溢出处理 |
| 27 | `Defrag-Complete.md` | 附加 | 在线碎片整理，activeDefragCycle |
| 28 | `CachePatterns-Complete.md` | 附加 | 缓存三大问题，分布式锁，SET NX PX原子性 |

---

## 八、总结：Redis 7.0 源码分析的核心收获

### 8.1 设计哲学

1. **简单优先**：Redis 选择单线程事件循环而非多线程，用简单性换取可预测性
2. **内存极致优化**：SDS 5种编码、listpack 紧凑存储、dictEntry union 字段——每个字节都精心设计
3. **渐进式思维**：rehash 不一次完成、AOF 重写不阻塞主线程、碎片整理分批执行——避免长时间阻塞
4. **向后兼容**：默认用户 nopass+allcommands、listpack 替换 ziplist 对外透明——升级无感知
5. **可观测性**：INFO 命令、SLOWLOG、ACL LOG、LATENCY——生产环境可诊断

### 8.2 最值得深入的 5 个机制

| 机制 | 为什么值得深入 | 文档 |
|------|-------------|------|
| 渐进式 rehash | 理解"如何在不阻塞的情况下完成大操作"的通用思路 | `dict-Complete.md` |
| COW fork 持久化 | 理解 Linux 写时复制在工程中的实际应用 | `Persistence-Complete.md` |
| PSYNC2 部分重同步 | 理解分布式系统中增量同步的设计 | `Replication-Complete.md` |
| LFU 近似算法 | 理解"用近似换性能"的工程权衡 | `Evict-Complete.md` |
| ACL 1024-bit 位图 | 理解位操作在权限系统中的极致应用 | `ACL-Complete.md` |

### 8.3 一句话总结每个模块

```
SDS        → 二进制安全 + 5种编码 + O(1)长度查询
dict       → 渐进式rehash + 双哈希表 + 链地址法
listpack   → 紧凑连续内存 + 变长编码 + 无指针
ae         → epoll Reactor + 时间事件 + beforeSleep
processCmd → 22项检查 + call() dirty传播 + RESP零拷贝
RDB/AOF    → COW fork + 混合持久化 + appendfsync策略
Evict      → 8种策略 + LFU衰减 + 近似LRU采样
Expire     → 双字典 + 惰性删除 + activeExpireCycle
Replication→ PSYNC2 + backlog环形缓冲 + 部分重同步
Cluster    → 16384槽 + Gossip + 故障转移
Sentinel   → 主观/客观下线 + Raft选举 + ODOWN quorum
IOThreads  → 读写分离 + 任务队列 + 自旋等待
ACL        → 1024-bit位图 + 多选择器OR + 时序攻击防护
HyperLogLog→ 稀疏/稠密双编码 + Ertl 2017 + 误差<1.5%
Geo        → GeoHash 52-bit + Z曲线 + 9宫格两阶段过滤
Stream     → Radix Tree + listpack + 消费者组
```
