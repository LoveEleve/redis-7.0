# Redis 手写笔记 —— 进度跟踪大纲

> 跟踪所有模块的手写风格文章状态。
>
> **标准风格参考**：`Cluster-HandWritten.md`、`AE-HandWritten.md`、`Listpack-HandWritten.md`、`Sentinel-HandWritten.md`
>
> **风格判断标准**：
> - ✅ 开头是 `> 这不是教程，是我自己啃 Redis XXX 源码时记下来的东西...`（第一人称叙事）
> - ✅ 用 **"第零天 / 第一天 / 第二天"** 组织内容（叙事结构）
> - ✅ 从最朴素的问题出发，逐步推导（"为什么不直接用 XXX？"）
> - ✅ 有真实踩坑感受和困惑（"我当时的问题是..."、"我以为...结果发现..."）
> - ❌ 开头是 `> **写作风格**：这不是教科书...`（说明式开头，不是叙事）
> - ❌ 用 **"一、二、三"** 章节编号（教科书结构，不是叙事结构）

---

## 一、已有文章状态

| 模块 | 文件 | 风格是否达标 | 问题描述 |
|------|------|:-----------:|---------|
| 事件循环 | `ae/AE-HandWritten.md` | ✅ 达标 | 第一人称叙事，"第零天"结构，从"为什么不用多线程"出发 |
| Cluster | `cluster/Cluster-HandWritten.md` | ✅ 达标 | **基准文章**，第一人称叙事，"第零天"结构，踩坑感受完整 |
| Listpack | `listpack/Listpack-HandWritten.md` | ✅ 达标 | 第一人称叙事，"第零天"结构，从"为什么需要 listpack"出发 |
| Sentinel | `sentinel/Sentinel-HandWritten.md` | ✅ 达标 | 第一人称叙事，"第一天"结构，有真实误解和踩坑过程 |
| SDS | `sds/SDS-HandWritten.md` | ✅ 达标 | 已重写：第一人称叙事，"第零天~第四天"结构，从"为什么不用char*"出发 |
| Dict | `dict/Dict-HandWritten.md` | ✅ 达标 | 已重写：第一人称叙事，“第零天~第五天”结构，从“为什么要两张表”出发 |
| 持久化 | `persistence/Persistence-HandWritten.md` | ✅ 达标 | 已重写：第一人称叙事，"第零天~第五天"结构，从"写磁盘时怎么不影响主线程"出发 |
| 主从复制 | `replication/Replication-HandWritten.md` | ✅ 达标 | 已重写：第一人称叙事，"第零天~第五天"结构，从"断线重连为什么不需要全量同步"出发 |
| 事务 | `transaction/Transaction-HandWritten.md` | ✅ 达标 | 已重写：第一人称叙事，"第零天~第四天"结构，从"单线程也有竞态条件"出发 |

---

## 二、需要新增手写文章的模块

以下模块有 `*-Complete.md` 源码分析文档，但**完全没有手写风格文章**，需要从零新增：

| 模块 | 目录 | 优先级 | 备注 |
|------|------|:------:|------|
| Server 主循环 | `server/Server-HandWritten.md` | ⭐⭐⭐ 高 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"Redis 启动后到底在干什么"出发 |
| 过期键 | `expire/Expire-HandWritten.md` | ⭐⭐⭐ 高 | ✅ 已完成：第一人称叙事，"第零天~第四天"结构，从"SET EX 100 之后 key 什么时候消失"出发 |
| 内存淘汰 | `evict/Evict-HandWritten.md` | ⭐⭐⭐ 高 | ✅ 已完成：第一人称叙事，"第零天~第四天"结构，从"maxmemory 满了之后 Redis 到底删哪个 key"出发 |
| 数据类型 | `types/Types-HandWritten.md` | ⭐⭐⭐ 高 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"为什么同一个命令有时候快有时候慢"出发 |
| IO 多线程 | `io-threads/IOThreads-HandWritten.md` | ⭐⭐ 中 | ✅ 已完成：第一人称叙事，"第零天~第四天"结构，从"Redis 不是单线程吗"出发 |
| Pub/Sub | `pubsub/PubSub-HandWritten.md` | ⭐⭐ 中 | ✅ 已完成：第一人称叙事，"第零天~第四天"结构，从"PUBLISH 之后消息去哪了"出发 |
| Stream | `stream/Stream-HandWritten.md` | ⭐⭐ 中 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"List 做消息队列有什么问题"出发 |
| ACL | `acl/` | ⭐ 低 | 访问控制列表 |
| 碎片整理 | `defrag/Defrag-HandWritten.md` | ⭐ 低 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"Redis 内存碎片是什么、为什么不重启解决"出发 |
| Lazy Free | `lazyfree/LazyFree-HandWritten.md` | ⭐ 低 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"DEL 一个大 key 为什么会卡住"出发 |
| Tracking | `tracking/Tracking-HandWritten.md` | ⭐ 低 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"客户端缓存为什么会读到脏数据"出发 |
| Geo | `geo/Geo-HandWritten.md` | ⭐ 低 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"GEOADD 存的到底是什么"出发 |
| HyperLogLog | `hyperloglog/HyperLogLog-HandWritten.md` | ⭐ 低 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"UV 统计为什么不能用 SET"出发 |
| Bitmap | `bitmap/Bitmap-HandWritten.md` | ⭐ 低 | ✅ 已完成：第一人称叙事，"第零天~第五天"结构，从"签到系统为什么不用 SET"出发 |

---

## 三、需要重写的文章（风格不达标）

以下 5 篇文章内容有，但风格不符合标准，需要按照 `Cluster-HandWritten.md` 的风格**重写**：

### 3.1 SDS-HandWritten.md ✅ 已完成

- **重写内容**：第一人称叙事 + "第零天~第四天"结构
- **叙事角度**：`我第一次看 Redis 源码，发现它没有用 char*，而是用了一个叫 sds 的东西...`
- **状态**：[x] ✅ 已重写完成

### 3.2 Dict-HandWritten.md ✅ 已完成

- **重写内容**：第一人称叙事 + “第零天~第五天”结构
- **叙事角度**：`我以为哈希表就是数组+链表，直到我看到 Redis 用了两个哈希表...`
- **状态**：[x] ✅ 已重写完成

### 3.3 Persistence-HandWritten.md ✅ 已完成

- **重写内容**：第一人称叙事 + "第零天~第五天"结构
- **叙事角度**：`我以为持久化就是把内存写到磁盘，直到我发现真正难的是写磁盘时怎么不影响主线程...`
- **状态**：[x] ✅ 已重写完成

### 3.4 Replication-HandWritten.md ✅ 已完成

- **重写内容**：第一人称叙事 + "第零天~第五天"结构
- **叙事角度**：`我以为主从复制就是"主节点写，从节点读"，直到我遇到了断线重连的问题...`
- **状态**：[x] ✅ 已重写完成

### 3.5 Transaction-HandWritten.md ✅ 已完成

- **重写内容**：第一人称叙事 + "第零天~第四天"结构
- **叙事角度**：`我第一次用 MULTI/EXEC 的时候，以为它和数据库事务一样，结果踩了个大坑...`
- **状态**：[x] ✅ 已重写完成

---

## 四、总体进度

```
已达标：  9 篇  █████████░░░░░░░░░░░  (AE / Cluster / Listpack / Sentinel / SDS / Dict / Transaction / Replication / Persistence)
待重写：  0 篇  ████████████████████  全部完成！🎉
待新增： 14 篇  ░░░░░░░░░░░░░░░░░░░░  (Server / Expire / Evict / Types / IO-Threads / ...)
```

| 类别 | 数量 | 完成 | 进度 |
|------|:----:|:----:|------|
| 已达标 | 9 | 9 | ✅✅✅✅✅✅✅✅✅ |
| 待重写 | 0 | 0 | 🎉 全部完成 |
| 待新增（高优先级） | 4 | 4 | ✅✅✅✅ |
| 待新增（中优先级） | 3 | 3 | ✅✅✅ |
| 待新增（低优先级） | 7 | 6 | ✅✅✅✅✅✅❌ |
| **合计** | **23** | **22** | **96%** |

---

## 五、执行顺序建议

```
第一阶段：修复已有文章（5篇重写）
  1. SDS-HandWritten.md        ← 最简单，内容少，适合热身
  2. Dict-HandWritten.md       ← 渐进式 rehash 是核心，叙事感强
  3. Transaction-HandWritten.md ← 内容少，踩坑感容易写
  4. Replication-HandWritten.md ← PSYNC 断线重连是好故事
  5. Persistence-HandWritten.md ← RDB/AOF 内容多，放最后

第二阶段：补充高优先级新文章（4篇新增）
  6. Expire-HandWritten.md     ← ✅ 已完成
  7. Evict-HandWritten.md      ← ✅ 已完成
  8. Types-HandWritten.md      ← ✅ 已完成
  9. Server-HandWritten.md     ← ✅ 已完成

第三阶段：补充中低优先级新文章（10篇新增）
  10-19. 其余模块...
```
