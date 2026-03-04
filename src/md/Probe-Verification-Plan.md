# Redis 7.0 源码探针验证计划

> **目标**：通过 `printf` / `serverLog` / GDB 等探针手段，对已分析的核心结论进行实际运行验证，达到技术专家级别的理解深度。
>
> **原则**：理论推导 < 实际验证。每个核心结论必须有运行时数据支撑。

---

## 验证方法说明

| 方法 | 工具 | 适用场景 |
|------|------|---------|
| **printf 探针** | 直接在源码中插入 `printf` / `fprintf(stderr, ...)` | 快速验证函数调用路径、变量值 |
| **serverLog 探针** | 使用 Redis 原生 `serverLog(LL_WARNING, "[PROBE] ...")` | 验证生产路径上的逻辑，有时间戳 |
| **redis-cli 验证** | `OBJECT ENCODING`、`DEBUG OBJECT`、`INFO` 命令 | 验证外部可观测行为 |
| **GDB 脚本** | `.gdb` 脚本文件 + `gdb -batch -x` | 运行时断点、变量值、调用栈 |
| **strace** | `strace -p <pid>` | 系统调用级别验证（IO/网络） |

---

## P0：必须验证（最核心结论）

### 1. Dict 渐进式 Rehash

**文档**：[dict-Complete.md](dict/dict-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 1.1 | 负载因子 ≥ 1（无 BGSAVE）时触发扩容 | printf 探针 + redis-cli | ⬜ 待验证 |
| 1.2 | 负载因子 ≥ 5（有 BGSAVE/BGREWRITEAOF）时才触发扩容 | printf 探针 + fork 验证 | ⬜ 待验证 |
| 1.3 | `dictRehash()` 每次最多访问 `n*10` 个空 bucket | printf 探针（记录 empty_visits） | ⬜ 待验证 |
| 1.4 | `serverCron` 中 `incrementallyRehash()` 每次 1ms 时间片 | serverLog 探针 + 时间戳 | ⬜ 待验证 |
| 1.5 | rehash 期间读写同时查 ht[0] 和 ht[1] | printf 探针（dictFind 路径） | ⬜ 待验证 |

**探针文件**：`dict/tmp-file/probe_rehash.c`（待创建）

---

### 2. rdbSaveRio 编码选择

**文档**：[Persistence-Complete.md](persistence/Persistence-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 2.1 | 整数值可用 `RDB_ENC_INT8/16/32` 编码时优先使用整数编码 | printf 探针（rdbSaveRawString） | ⬜ 待验证 |
| 2.2 | 字符串长度 ≥ 20 且 `rdbcompression=yes` 时尝试 LZF 压缩 | printf 探针（lzf_compress 调用） | ⬜ 待验证 |
| 2.3 | LZF 压缩后比原始更大时，回退到原始字符串 | printf 探针（压缩前后长度对比） | ⬜ 待验证 |
| 2.4 | RDB 保存时 `server.dirty` 不会被重置 | serverLog 探针（dirty 值变化） | ⬜ 待验证 |

**探针文件**：`persistence/tmp-file/probe_rdb.c`（待创建）

---

### 3. replicationFeedSlaves 调用时机

**文档**：[Replication-Complete.md](replication/Replication-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 3.1 | 每次写命令执行后，在 `call()` 中通过 `propagate()` 调用 | printf 探针（call → propagate 路径） | ⬜ 待验证 |
| 3.2 | 传播的是原始命令字节（RESP 格式），不是解析后的结构 | printf 探针（打印传播内容） | ⬜ 待验证 |
| 3.3 | `repl_backlog` 环形缓冲区写入时机 | printf 探针（feedReplicationBacklog） | ⬜ 待验证 |
| 3.4 | PSYNC 部分重同步：slave 的 replid + offset 匹配时走增量 | serverLog 探针 + redis-cli INFO replication | ⬜ 待验证 |

**探针文件**：`replication/tmp-file/probe_repl.c`（待创建）

---

### 4. Evict 候选池构建

**文档**：[Evict-Complete.md](evict/Evict-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 4.1 | `evictionPoolPopulate()` 每次随机采样 `maxmemory-samples`（默认5）个 key | printf 探针（采样次数） | ⬜ 待验证 |
| 4.2 | 候选池按 idle 时间升序排列，最多 `EVPOOL_SIZE=16` 个候选 | printf 探针（打印候选池内容） | ⬜ 待验证 |
| 4.3 | LRU 模式：idle = `LRU_CLOCK - lru`（近似时钟差） | printf 探针（idle 值计算） | ⬜ 待验证 |
| 4.4 | LFU 模式：idle = 255 - `LFUDecrAndReturn()`（频率越高 idle 越小） | printf 探针（LFU counter 变化） | ⬜ 待验证 |
| 4.5 | 淘汰触发条件：`used_memory > maxmemory` | serverLog 探针 + redis-cli INFO memory | ⬜ 待验证 |

**探针文件**：`evict/tmp-file/probe_evict.c`（待创建）

---

## P1：重要验证（深度理解必须）

### 5. clusterProcessPacket 消息类型分发

**文档**：[Cluster-Complete.md](cluster/Cluster-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 5.1 | PING/PONG/MEET 消息走 gossip 路径，更新节点状态 | serverLog 探针（消息类型打印） | ⬜ 待验证 |
| 5.2 | FAIL 消息触发主观下线标记 | serverLog 探针（PFAIL → FAIL 转换） | ⬜ 待验证 |
| 5.3 | MOVED 重定向：客户端请求错误节点时返回 MOVED | redis-cli 验证（cluster 模式） | ⬜ 待验证 |
| 5.4 | 哈希槽计算：`CRC16(key) % 16384` | printf 探针（keyHashSlot 函数） | ⬜ 待验证 |

**探针文件**：`tmp-file/cluster/probe_cluster.c`（待创建）

---

### 6. AE 事件循环 epoll_wait 超时计算

**文档**：[aeProcessEvents-Complete.md](ae/aeProcessEvents-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 6.1 | `epoll_wait` 超时 = 最近定时器到期时间（毫秒精度） | printf 探针（tvp 值打印） | ⬜ 待验证 |
| 6.2 | 无定时器时 `epoll_wait` 超时为 -1（永久阻塞） | printf 探针（shortest == NULL 分支） | ⬜ 待验证 |
| 6.3 | IO 事件先于时间事件处理（`AE_CALL_BEFORE_SLEEP` 回调） | printf 探针（beforeSleep 调用时机） | ⬜ 待验证 |

**探针文件**：`ae/tmp-file/probe_ae.c`（待创建）

---

### 7. Expire 定期删除采样逻辑

**文档**：[Expire-Complete.md](expire/Expire-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 7.1 | 每次采样 `ACTIVE_EXPIRE_CYCLE_LOOKUPS_PER_LOOP=20` 个 key | printf 探针（采样计数） | ⬜ 待验证 |
| 7.2 | 过期率 > 25% 时继续循环（timelimit 内） | printf 探针（expired/num 比率） | ⬜ 待验证 |
| 7.3 | 惰性删除：`expireIfNeeded()` 在每次 key 访问时调用 | printf 探针（expireIfNeeded 调用路径） | ⬜ 待验证 |
| 7.4 | 定期删除时间限制：`ACTIVE_EXPIRE_CYCLE_SLOW` 模式 25ms | printf 探针（timelimit 值） | ⬜ 待验证 |

**探针文件**：`tmp-file/expire/probe_expire.c`（待创建）

---

### 8. IO Threads 任务分发阈值

**文档**：[IOThreads-Complete.md](io-threads/IOThreads-Complete.md)

**待验证结论**：

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 8.1 | 客户端数 < `io_threads_num * 2` 时不启用多线程（单线程处理） | printf 探针（stopThreadedIOIfNeeded） | ⬜ 待验证 |
| 8.2 | 读线程只读数据到 querybuf，不解析命令 | printf 探针（readQueryFromClient 路径） | ⬜ 待验证 |
| 8.3 | 写线程只发送 reply，主线程负责命令执行 | printf 探针（writeToClient 路径） | ⬜ 待验证 |

**探针文件**：`tmp-file/io-threads/probe_io_threads.c`（待创建）

---

## P2：锦上添花（完整性验证）

### 9. SDS 类型升级路径

**文档**：[SDS-Complete.md](sds/SDS-Complete.md)

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 9.1 | `sdshdr5` → `sdshdr8`：字符串长度 > 31 时升级 | printf 探针（sdsReqType 函数） | ⬜ 待验证 |
| 9.2 | `sdshdr8` → `sdshdr16`：长度 > 255 时升级 | printf 探针（类型选择分支） | ⬜ 待验证 |
| 9.3 | 扩容阈值：< 1MB 时 2 倍，≥ 1MB 时 +1MB | printf 探针（sdsMakeRoomFor） | ⬜ 待验证 |

---

### 10. Listpack 编码转换

**文档**：[listpack-Complete.md](listpack/listpack-Complete.md)

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 10.1 | Hash：元素数 > 128 或单个值 > 64 字节时转 hashtable | redis-cli `OBJECT ENCODING` | ⬜ 待验证 |
| 10.2 | ZSet：元素数 > 128 或单个值 > 64 字节时转 skiplist | redis-cli `OBJECT ENCODING` | ⬜ 待验证 |
| 10.3 | List：元素数 > 128 或单个值 > 64 字节时转 quicklist | redis-cli `OBJECT ENCODING` | ⬜ 待验证 |

---

### 11. WATCH CAS 乐观锁

**文档**：[Transaction-Complete.md](transaction/Transaction-Complete.md)

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 11.1 | WATCH 的 key 被修改后，EXEC 返回 nil（事务取消） | redis-cli 验证（两个客户端） | ⬜ 待验证 |
| 11.2 | `touchWatchedKey()` 在每次写命令后调用，标记 dirty | printf 探针（touchWatchedKey） | ⬜ 待验证 |

---

### 12. processCommand 核心路径

**文档**：[processCommand-Complete.md](server/processCommand-Complete.md)

| # | 结论 | 验证方法 | 状态 |
|---|------|---------|------|
| 12.1 | `lookupCommand()` 使用 dict 查找，O(1) 复杂度 | printf 探针（命令查找路径） | ⬜ 待验证 |
| 12.2 | 写命令执行后 `server.dirty++` | printf 探针（dirty 值变化） | ⬜ 待验证 |
| 12.3 | `call()` 中依次执行：命令 → propagate → slowlog → latency | printf 探针（call 函数各阶段） | ⬜ 待验证 |

---

## 验证进度总览

| 优先级 | 模块 | 结论数 | 已验证 | 进度 |
|--------|------|--------|--------|------|
| 🔴 P0 | Dict Rehash | 5 | 0 | ⬜ 0% |
| 🔴 P0 | rdbSaveRio 编码 | 4 | 0 | ⬜ 0% |
| 🔴 P0 | replicationFeedSlaves | 4 | 0 | ⬜ 0% |
| 🔴 P0 | Evict 候选池 | 5 | 0 | ⬜ 0% |
| 🟡 P1 | clusterProcessPacket | 4 | 0 | ⬜ 0% |
| 🟡 P1 | AE epoll_wait 超时 | 3 | 0 | ⬜ 0% |
| 🟡 P1 | Expire 定期删除 | 4 | 0 | ⬜ 0% |
| 🟡 P1 | IO Threads 分发 | 3 | 0 | ⬜ 0% |
| 🟢 P2 | SDS 类型升级 | 3 | 0 | ⬜ 0% |
| 🟢 P2 | Listpack 编码转换 | 3 | 0 | ⬜ 0% |
| 🟢 P2 | WATCH CAS | 2 | 0 | ⬜ 0% |
| 🟢 P2 | processCommand | 3 | 0 | ⬜ 0% |
| **合计** | **12 模块** | **43** | **0** | **⬜ 0%** |

---

## 验证执行顺序

```
第一阶段（P0）：
  1. Dict Rehash          → SET 几千个 key 即可触发，最直观
  2. rdbSaveRio 编码      → BGSAVE 一次即可观察
  3. replicationFeedSlaves → 需要主从环境（一主一从）
  4. Evict 候选池         → 设置 maxmemory 后写满触发

第二阶段（P1）：
  5. Expire 定期删除      → 批量设置过期 key 触发
  6. AE epoll_wait 超时   → 观察 epoll_wait 参数
  7. IO Threads 分发      → 需要开启 io-threads 配置
  8. clusterProcessPacket → 需要集群环境（3主3从）

第三阶段（P2）：
  9-12. 各模块补充验证
```

---

## 探针代码规范

```c
/* ===== PROBE START: <模块>-<结论编号> ===== */
fprintf(stderr, "[PROBE][<模块>] <描述>: <变量>=<格式>\n", <变量>);
/* ===== PROBE END ===== */
```

**清理规范**：验证完成后，所有探针代码必须删除或注释掉，保持源码干净。

---

## 文件组织

```
src/md/
├── Probe-Verification-Plan.md          ← 本文件（总大纲）
├── dict/tmp-file/
│   └── probe_rehash.c                  ← Dict Rehash 探针
├── persistence/tmp-file/
│   └── probe_rdb.c                     ← RDB 编码探针
├── replication/tmp-file/
│   └── probe_repl.c                    ← Replication 探针
├── evict/tmp-file/
│   └── probe_evict.c                   ← Evict 探针
└── ...
```

---

*最后更新：2026-03-04*
