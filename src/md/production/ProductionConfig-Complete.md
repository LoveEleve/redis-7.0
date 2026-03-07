# 第二十章：生产环境关键配置与调优 完整分析

> **方法论**：每个配置项 = 源码字段 + 触发逻辑 + 为什么这样设置

---

## 第 0 部分：核心原理 ⭐

### 0.1 解决什么问题

Redis 默认配置面向开发环境，生产环境需要在以下四个维度做针对性调优：

| 维度 | 默认配置的问题 | 调优目标 |
|------|--------------|---------|
| **内存** | 无上限、淘汰策略不合理、碎片不整理 | 控制内存上限、选对淘汰策略、自动整理碎片 |
| **持久化** | RDB 间隔过长、AOF 未开启 | 数据安全与性能的平衡 |
| **网络** | backlog 太小、无超时、单线程 IO | 高并发下不丢连接、充分利用多核 |
| **可观测性** | 慢日志阈值过高、延迟监控未开启 | 快速发现性能瓶颈 |

### 0.2 配置与源码的对应关系

每个配置项在源码中都有对应的 `server` 结构体字段，通过 `config.c` 中的配置解析器映射：

```
redis.conf 配置项
    → config.c 解析
    → server.h 中 redisServer 结构体字段
    → 各模块读取字段执行逻辑
```

---

## 第 1 部分：内存优化配置

### 1.1 maxmemory + maxmemory-policy：内存上限与淘汰策略

**源码字段**（`server.h:1817-1820`）：
```c
unsigned long long maxmemory;   /* Max number of memory bytes to use */
int maxmemory_policy;           /* Policy for key eviction */
int maxmemory_samples;          /* Precision of random sampling */
```

**8 种淘汰策略的源码定义**（`server.h:529-536`）：
```c
#define MAXMEMORY_VOLATILE_LRU    ((0<<8)|MAXMEMORY_FLAG_LRU)   // 只淘汰有过期时间的key，LRU
#define MAXMEMORY_VOLATILE_LFU    ((1<<8)|MAXMEMORY_FLAG_LFU)   // 只淘汰有过期时间的key，LFU
#define MAXMEMORY_VOLATILE_TTL    (2<<8)                         // 只淘汰有过期时间的key，TTL最小的先淘汰
#define MAXMEMORY_VOLATILE_RANDOM (3<<8)                         // 只淘汰有过期时间的key，随机
#define MAXMEMORY_ALLKEYS_LRU     ((4<<8)|MAXMEMORY_FLAG_LRU|MAXMEMORY_FLAG_ALLKEYS)  // 所有key，LRU
#define MAXMEMORY_ALLKEYS_LFU     ((5<<8)|MAXMEMORY_FLAG_LFU|MAXMEMORY_FLAG_ALLKEYS)  // 所有key，LFU
#define MAXMEMORY_ALLKEYS_RANDOM  ((6<<8)|MAXMEMORY_FLAG_ALLKEYS)// 所有key，随机
#define MAXMEMORY_NO_EVICTION     (7<<8)                         // 不淘汰，写满报错
```

**策略选择指南**：

| 业务场景 | 推荐策略 | 原因 |
|---------|---------|------|
| 纯缓存（所有key可丢） | `allkeys-lru` | 淘汰最久未访问的，命中率最高 |
| 缓存+持久化混用 | `volatile-lru` | 只淘汰有TTL的缓存key，保留持久化key |
| 热点数据明显 | `allkeys-lfu` | LFU 比 LRU 更能保留真正热点 |
| 数据不能丢 | `noeviction` | 写满报错，由业务层处理 |

### 1.2 maxmemory-samples：近似 LRU/LFU 的精度

**为什么是"近似"**：Redis 不维护全局 LRU 链表（代价太高），而是**随机采样 N 个 key，从中选最优的淘汰**。

**源码核心**（`evict.c:146-220`）：
```c
void evictionPoolPopulate(int dbid, dict *sampledict, dict *keydict,
                          struct evictionPoolEntry *pool) {
    int j, k, count;
    dictEntry *samples[server.maxmemory_samples];  // ★ 采样数组大小 = maxmemory_samples

    // 从字典中随机取 maxmemory_samples 个 key
    count = dictGetSomeKeys(sampledict, samples, server.maxmemory_samples);

    for (j = 0; j < count; j++) {
        unsigned long long idle;
        // ...
        if (server.maxmemory_policy & MAXMEMORY_FLAG_LRU) {
            idle = estimateObjectIdleTime(o);    // ★ LRU：idle越大越优先淘汰
        } else if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
            idle = 255 - LFUDecrAndReturn(o);   // ★ LFU：频率越低越优先淘汰（取反）
        } else if (server.maxmemory_policy == MAXMEMORY_VOLATILE_TTL) {
            idle = ULLONG_MAX - (long)dictGetVal(de); // ★ TTL：剩余时间越短越优先
        }

        // 将 idle 值插入 eviction pool（大小固定为 EVPOOL_SIZE=16，保持有序）
        // pool 是跨多次调用的全局候选池，每次补充新样本
        k = 0;
        while (k < EVPOOL_SIZE && pool[k].key && pool[k].idle < idle) k++;
        // ... 插入排序逻辑
    }
}
```

**精度与 CPU 的权衡**：

| maxmemory-samples | 精度 | CPU 消耗 | 推荐场景 |
|-------------------|------|---------|---------|
| 3 | 低 | 极低 | 对淘汰精度不敏感 |
| **5（默认）** | **中** | **低** | **通用场景** |
| 10 | 接近真实 LRU | 中 | 对命中率要求高 |
| 20+ | 接近真实 LRU | 高 | 不推荐 |

### 1.3 数据结构编码阈值：内存与性能的平衡

**Hash 编码转换触发点**（`t_hash.c:50-57, 197-228`）：
```c
// 添加字段时检查 value 长度
if (len > server.hash_max_listpack_value) {
    hashTypeConvert(o, OBJ_ENCODING_HT);  // ★ 单个value超过64字节 → 转hashtable
}
// 添加字段后检查总数量
if (hashTypeLength(o) > server.hash_max_listpack_entries) {
    hashTypeConvert(o, OBJ_ENCODING_HT);  // ★ 字段数超过128 → 转hashtable
}
```

**listpack（紧凑编码）vs hashtable 的内存差异**：
- listpack：连续内存，无指针开销，100个字段约节省 60-70% 内存
- hashtable：每个 dictEntry 有 3 个指针（24字节），内存开销大

**List 编码阈值（负数含义）**（`quicklist.c:45-58`）：
```c
// list-max-listpack-size 负数对应的每节点最大字节数
static const size_t optimization_level[] = {4096, 8192, 16384, 32768, 65536};
// -1 → 4KB，-2 → 8KB（默认），-3 → 16KB，-4 → 32KB，-5 → 64KB

void quicklistSetFill(quicklist *quicklist, int fill) {
    if (fill < -5) fill = -5;   // ★ 最小 -5（64KB）
    quicklist->fill = fill;
}

// 判断是否可以继续向当前节点追加
if (fill >= 0)
    return count < fill;        // ★ 正数：按元素个数限制
size_t offset = (-fill) - 1;
if (sz <= optimization_level[offset]) return 1; // ★ 负数：按字节大小限制
```

**为什么默认 -2（8KB）**：单个 quicklist 节点 8KB，既能保证 listpack 的内存紧凑性，又不会因节点过大导致 realloc 时的内存抖动。

### 1.4 activedefrag：主动内存碎片整理

**碎片产生原因**：Redis 频繁分配/释放不同大小的内存块，jemalloc 的 size class 机制导致实际分配内存 > 使用内存。

**触发条件**（`defrag.c:1070-1100`）：
```c
void computeDefragCycles() {
    size_t frag_bytes;
    float frag_pct = getAllocatorFragmentation(&frag_bytes);

    // 双重门槛：碎片率 AND 碎片字节数都要超过阈值才启动
    if (!server.active_defrag_running) {
        if (frag_pct < server.active_defrag_threshold_lower ||  // ★ 碎片率 < 10% 不启动
            frag_bytes < server.active_defrag_ignore_bytes)     // ★ 碎片 < 100MB 不启动
            return;
    }

    // 自适应 CPU 占用：碎片率越高，分配的 CPU 越多（线性插值）
    int cpu_pct = INTERPOLATE(frag_pct,
            server.active_defrag_threshold_lower,   // 10%
            server.active_defrag_threshold_upper,   // 100%
            server.active_defrag_cycle_min,         // 1%  CPU
            server.active_defrag_cycle_max);        // 25% CPU
    // ★ 只允许增大 aggressiveness，不允许减小（避免频繁切换）
    if (cpu_pct > server.active_defrag_running) {
        server.active_defrag_running = cpu_pct;
    }
}
```

**关键设计**：`active_defrag_running` 只增不减——一旦开始整理，不会因为碎片率短暂下降就停止，避免频繁启停。

**配置参数含义**：

| 参数 | 默认值 | 含义 |
|------|--------|------|
| `active-defrag-ignore-bytes` | 100mb | 碎片字节数低于此值不整理（避免小碎片浪费CPU） |
| `active-defrag-threshold-lower` | 10 | 碎片率低于10%不整理 |
| `active-defrag-threshold-upper` | 100 | 碎片率达到100%时用最大CPU |
| `active-defrag-cycle-min` | 1 | 整理时最少占用1% CPU |
| `active-defrag-cycle-max` | 25 | 整理时最多占用25% CPU |

---

## 第 2 部分：持久化配置

### 2.1 appendfsync：AOF 刷盘策略

**三种策略对比**：

| 策略 | 刷盘时机 | 数据安全 | 性能 | 推荐场景 |
|------|---------|---------|------|---------|
| `always` | 每条命令后立即 fsync | 最安全（最多丢1条） | 最差（每次写都阻塞） | 金融级数据安全 |
| **`everysec`（推荐）** | **每秒 fsync 一次** | **最多丢1秒数据** | **好** | **通用生产环境** |
| `no` | 由 OS 决定（通常30s） | 最差 | 最好 | 不推荐 |

**`everysec` 的实现**（`aof.c:1230-1245`）：
```c
// flushAppendOnlyFile() 中的 fsync 判断
try_fsync:
    /* Don't fsync if no-appendfsync-on-rewrite is set to yes
     * and there are children doing I/O in the background. */
    if (server.aof_no_fsync_on_rewrite && hasActiveChildProcess())
        return;  // ★ BGSAVE/BGREWRITEAOF 期间跳过 fsync，避免 IO 竞争
```

### 2.2 no-appendfsync-on-rewrite：重写期间跳过 fsync

**为什么需要**：BGREWRITEAOF 子进程在后台大量写磁盘，此时主进程的 AOF fsync 会与子进程 IO 竞争，导致主进程阻塞（`fsync` 系统调用可能等待磁盘 IO 完成）。

**源码判断**（`aof.c:1235`）：
```c
if (server.aof_no_fsync_on_rewrite && hasActiveChildProcess())
    return;  // ★ 有子进程（BGSAVE/BGREWRITEAOF）时跳过 fsync
```

**风险**：重写期间如果宕机，最多丢失重写期间（可能几分钟）的数据。生产环境通常开启（`yes`），因为磁盘 IO 竞争的阻塞风险更大。

### 2.3 aof-use-rdb-preamble：混合持久化

**解决什么问题**：纯 AOF 重启时需要重放所有命令，数据量大时恢复极慢（几十分钟）。

**源码实现**（`aof.c:2378-2390`）：
```c
// BGREWRITEAOF 时的写入逻辑
if (server.aof_use_rdb_preamble) {
    // ★ 先用 RDB 格式写入全量快照（二进制，加载快）
    if (rdbSaveRio(SLAVE_REQ_NONE, &aof, &error,
                   RDBFLAGS_AOF_PREAMBLE, NULL) == C_ERR) goto werr;
} else {
    // 纯 AOF 格式（文本命令，加载慢）
    if (rewriteAppendOnlyFileRio(&aof) == C_ERR) goto werr;
}
// 之后新增的命令继续以 AOF 格式追加
```

**混合持久化文件结构**：
```
[RDB 二进制快照] + [AOF 增量命令]
     ↑                  ↑
  快速加载全量数据    重放少量增量命令
```

**恢复速度对比**：
- 纯 AOF：重放所有命令，10GB 数据可能需要 30+ 分钟
- 混合持久化：加载 RDB（秒级）+ 重放少量 AOF（秒级）

### 2.4 repl-diskless-sync：无盘复制

**传统复制的问题**：Master 先将 RDB 写到磁盘，再发给 Slave，磁盘 IO 是瓶颈。

**无盘复制**（`replication.c:850`）：
```c
// 判断是否使用 socket 直传
socket_target = (server.repl_diskless_sync ||
                 req & SLAVE_REQ_RDB_MASK) &&
                (mincapa & SLAVE_CAPA_EOF);
// ★ repl_diskless_sync=yes 且 slave 支持 EOF 协议 → 直接通过 socket 发送 RDB
```

**适用场景**：磁盘 IO 慢但网络带宽充足时（如云环境 SSD 不够快但内网带宽大）。

**repl-diskless-sync-delay**：等待 N 秒再开始传输，目的是让多个 Slave 同时连接时可以共享一次 RDB 传输（而不是每个 Slave 单独触发一次 fork）。

---

## 第 3 部分：网络与连接配置

### 3.1 tcp-backlog：连接队列深度

**源码检查**（`server.c:2247-2257`）：
```c
/* Check that server.tcp_backlog can be actually enforced in Linux
 * according to the value of /proc/sys/net/core/somaxconn */
void checkTcpBacklogSettings(void) {
    FILE *fp = fopen("/proc/sys/net/core/somaxconn","r");
    // ...
    if (somaxconn > 0 && somaxconn < server.tcp_backlog) {
        serverLog(LL_WARNING,
            "WARNING: The TCP backlog setting of %d cannot be enforced "
            "because /proc/sys/net/core/somaxconn is set to the lower "
            "value of %d.", server.tcp_backlog, somaxconn);
    }
}
```

**为什么需要同步调整系统参数**：`tcp-backlog` 是 Redis 调用 `listen(fd, backlog)` 时传入的值，但 Linux 内核会取 `min(backlog, somaxconn)`，所以必须同时调整：
```bash
echo 511 > /proc/sys/net/core/somaxconn
# 或永久生效：
echo "net.core.somaxconn = 511" >> /etc/sysctl.conf
```

**backlog 的作用**：TCP 三次握手完成但还未被 `accept()` 的连接放在 backlog 队列。高并发瞬间连接数激增时，backlog 太小会导致连接被内核直接拒绝（`Connection refused`）。

### 3.2 io-threads：多线程 IO

**源码定义**（`networking.c:4037`）：
```c
#define IO_THREADS_MAX_NUM 128  // ★ 最大支持128个IO线程
```

**自动降级机制**（`networking.c:4196-4210`）：
```c
int stopThreadedIOIfNeeded(void) {
    int pending = listLength(server.clients_pending_write);

    if (server.io_threads_num == 1) return 1;  // 单线程模式直接返回

    // ★ 待写客户端数 < io_threads_num * 2 时，自动降级为单线程
    // 原因：线程切换开销 > 多线程收益，低并发时单线程更快
    if (pending < (server.io_threads_num * 2)) {
        if (server.io_threads_active) stopThreadedIO();
        return 1;
    } else {
        return 0;
    }
}
```

**关键设计**：IO 线程只负责**读取请求和发送响应**，命令的**执行**仍然在主线程（保证单线程语义）。

**配置建议**：

| CPU 核数 | io-threads 推荐值 | 说明 |
|---------|-----------------|------|
| 4核 | 2-3 | 留1核给主线程和OS |
| 8核 | 4-6 | 不超过核数-2 |
| 16核+ | 8（上限） | 官方建议不超过8 |

**注意**：`io-threads-do-reads yes` 开启后，读取请求也由 IO 线程处理，进一步减轻主线程压力，但会增加复杂度（需要 pipeline 场景才有明显收益）。

### 3.3 tcp-keepalive：连接保活

**作用**：检测死连接（客户端崩溃但未发 FIN 包）。设置为 300 表示每 300 秒发一次 TCP keepalive 探测包，避免大量僵尸连接占用 `maxclients` 配额。

---

## 第 4 部分：慢日志与延迟监控

### 4.1 slowlog：慢日志

**源码实现**（`slowlog.c:123-130`）：
```c
void slowlogPushEntryIfNeeded(client *c, robj **argv, int argc,
                               long long duration) {
    if (server.slowlog_log_slower_than < 0) return;  // ★ 负数 = 禁用慢日志
    if (duration >= server.slowlog_log_slower_than)  // ★ 执行时间 >= 阈值才记录
        listAddNodeHead(server.slowlog,
                        slowlogCreateEntry(c, argv, argc, duration));
    // 超过 slowlog_max_len 时删除最旧的记录
    while (listLength(server.slowlog) > server.slowlog_max_len)
        listDelNode(server.slowlog, listLast(server.slowlog));
}
```

**slowlogEntry 结构**（`slowlog.c:48-95`）：
```c
slowlogEntry *slowlogCreateEntry(client *c, robj **argv, int argc,
                                  long long duration) {
    slowlogEntry *se = zmalloc(sizeof(*se));
    // ...
    se->time = time(NULL);       // ★ 命令执行的时间戳
    se->duration = duration;     // ★ 执行耗时（微秒）
    se->id = server.slowlog_entry_id++;
    se->peerid = sdsnew(getClientPeerId(c));  // ★ 客户端地址
    se->cname = c->name ? sdsnew(c->name->ptr) : sdsempty(); // ★ 客户端名称
    return se;
}
```

**注意**：`slowlog-log-slower-than` 单位是**微秒**（μs），`10000` = 10ms。

**常用诊断**：
```bash
SLOWLOG GET 10    # 查看最近10条慢日志
SLOWLOG LEN       # 查看慢日志总数
SLOWLOG RESET     # 清空慢日志
```

### 4.2 latency-monitor：延迟监控

**与慢日志的区别**：
- 慢日志：记录**命令执行**耗时，单位微秒
- 延迟监控：记录**各类事件**（命令执行、AOF fsync、fork、RDB 加载等）的延迟，单位毫秒

**源码实现**（`latency.c:79-110`）：
```c
void latencyAddSample(const char *event, mstime_t latency) {
    struct latencyTimeSeries *ts = dictFetchValue(server.latency_events, event);

    // 懒创建时间序列
    if (ts == NULL) {
        ts = zmalloc(sizeof(*ts));
        ts->idx = 0;
        ts->max = 0;
        memset(ts->samples, 0, sizeof(ts->samples));
        dictAdd(server.latency_events, zstrdup(event), ts);
    }

    if (latency > ts->max) ts->max = latency;  // ★ 记录历史最大值

    // ★ 同一秒内只保留最大值（节省内存）
    prev = (ts->idx + LATENCY_TS_LEN - 1) % LATENCY_TS_LEN;
    if (ts->samples[prev].time == now) {
        if (latency > ts->samples[prev].latency)
            ts->samples[prev].latency = latency;
        return;
    }
    // 环形缓冲区存储，LATENCY_TS_LEN = 160 个样本
    ts->samples[ts->idx].time = now;
    ts->samples[ts->idx].latency = latency;
    ts->idx++;
}
```

**监控的事件类型**：
```bash
LATENCY LATEST          # 所有事件的最新延迟
LATENCY HISTORY command # 某个事件的历史延迟
LATENCY RESET           # 重置延迟统计
```

### 4.3 latency-tracking（Redis 7.0 新增）

**与 latency-monitor 的区别**：
- `latency-monitor`：记录超过阈值的事件（离散采样）
- `latency-tracking`：记录**所有命令**的延迟分布（百分位数统计）

**配置**：
```bash
latency-tracking yes
latency-tracking-info-percentiles "50 99 99.9"  # P50/P99/P99.9
```

**查看**：
```bash
LATENCY GRAPH command   # 延迟图表
INFO latencystats       # 百分位数统计
```

---

## 第 5 部分：系统级配置

### 5.1 vm.overcommit_memory = 1

**源码检查**（`syscheck.c:138-165`）：
```c
/* When overcommit memory is disabled Linux will kill the forked child
 * of a background save if we don't have enough free memory to satisfy
 * double the current memory usage even though the forked child uses
 * copy-on-write to reduce its actual memory usage. */
int checkOvercommit(sds *error_msg) {
    FILE *fp = fopen("/proc/sys/vm/overcommit_memory","r");
    // ...
    if (strtol(buf, NULL, 10) != 1) {
        *error_msg = sdsnew(
            "Memory overcommit must be enabled! Without it, a background "
            "save or replication may fail under low memory condition. "
            // jemalloc 场景下即使内存充足也可能失败
            "Being disabled, it can also cause failures without low memory "
            "condition, see https://github.com/jemalloc/jemalloc/issues/1328."
        );
        return -1;
    }
}
```

**为什么必须设置**：
- Redis BGSAVE/BGREWRITEAOF 会 `fork()` 子进程
- `fork()` 时 Linux 需要为子进程预留与父进程等量的虚拟内存（即使 COW 实际不会用那么多）
- `overcommit_memory=0`（默认）：Linux 检查是否有足够物理内存，没有则拒绝 fork → BGSAVE 失败
- `overcommit_memory=1`：允许过量分配，fork 总是成功，实际内存按需分配（COW）

### 5.2 关闭 THP（透明大页）

**源码检查**（`server.c:6116-6145`）：
```c
static int THPDisable(void) {
    int ret = -EINVAL;
    if (!server.disable_thp) return ret;
#ifdef PR_SET_THP_DISABLE
    ret = prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);  // ★ Redis 7.0 可自动禁用 THP
#endif
    return ret;
}

void linuxMemoryWarnings(void) {
    if (checkTHPEnabled(&err_msg) < 0) {
        server.thp_enabled = 1;
        if (THPDisable() == 0) {
            server.thp_enabled = 0;  // ★ 自动禁用成功
        } else {
            serverLog(LL_WARNING, "WARNING %s", err_msg);  // ★ 失败则警告
        }
    }
}
```

**为什么 THP 对 Redis 有害**：
- THP 将内存页从 4KB 扩大到 2MB
- Redis fork 时 COW（写时复制）的粒度变为 2MB
- 任何一个 key 的修改都会触发 2MB 的内存复制（而不是 4KB）
- 导致 BGSAVE 期间内存暴涨（可能翻倍）+ 延迟抖动

**Redis 7.0 改进**：可以通过 `disable-thp yes` 配置让 Redis 自动调用 `prctl(PR_SET_THP_DISABLE)` 禁用 THP（仅对 Redis 进程生效，不影响系统其他进程）。

---

## 整体流程图

```mermaid
flowchart TD
    A[Redis 启动] --> B[linuxMemoryWarnings]
    B --> B1[checkOvercommit\nsyscheck.c:138]
    B --> B2[checkTHPEnabled\nserver.c:6137]
    B2 --> B3{THP 开启?}
    B3 -->|是| B4[THPDisable\nprctl PR_SET_THP_DISABLE]
    B3 -->|否| C

    A --> C[主循环 beforeSleep/serverCron]
    C --> D{内存超 maxmemory?}
    D -->|是| E[performEvictions\nevict.c]
    E --> E1[evictionPoolPopulate\n采样 maxmemory_samples 个key]
    E1 --> E2[按策略计算 idle 值\nLRU/LFU/TTL]
    E2 --> E3[从 pool 中选 idle 最大的淘汰]

    C --> F{active_defrag_enabled?}
    F -->|是| G[computeDefragCycles\n计算自适应 CPU 占用]
    G --> H[activeDefragCycle\n增量整理碎片]

    C --> I[flushAppendOnlyFile]
    I --> I1{aof_no_fsync_on_rewrite\n且有子进程?}
    I1 -->|是| I2[跳过 fsync\n避免 IO 竞争]
    I1 -->|否| I3[按 appendfsync 策略执行 fsync]

    C --> J[slowlogPushEntryIfNeeded\n命令执行后检查耗时]
    J --> J1{duration >= slowlog_log_slower_than?}
    J1 -->|是| J2[记录到 server.slowlog 链表]

    C --> K[stopThreadedIOIfNeeded]
    K --> K1{pending < io_threads_num*2?}
    K1 -->|是| K2[降级为单线程 IO]
    K1 -->|否| K3[保持多线程 IO]
```

---

## 数据结构关系图

```mermaid
classDiagram
    class redisServer {
        +unsigned long long maxmemory
        +int maxmemory_policy
        +int maxmemory_samples
        +int active_defrag_enabled
        +int active_defrag_running
        +size_t active_defrag_ignore_bytes
        +int active_defrag_threshold_lower
        +int active_defrag_threshold_upper
        +int active_defrag_cycle_min
        +int active_defrag_cycle_max
        +int aof_no_fsync_on_rewrite
        +int aof_use_rdb_preamble
        +int repl_diskless_sync
        +int repl_diskless_sync_delay
        +long long slowlog_log_slower_than
        +unsigned long slowlog_max_len
        +list* slowlog
        +long long latency_monitor_threshold
        +int latency_tracking_enabled
        +int io_threads_num
        +int io_threads_do_reads
        +int io_threads_active
        +int tcp_backlog
        +int thp_enabled
    }

    class evictionPoolEntry {
        +unsigned long long idle
        +sds key
        +sds cached
        +int dbid
    }

    class slowlogEntry {
        +long long id
        +time_t time
        +long long duration
        +robj** argv
        +int argc
        +sds peerid
        +sds cname
    }

    class latencyTimeSeries {
        +int idx
        +mstime_t max
        +latencySample samples[160]
    }

    class latencySample {
        +time_t time
        +mstime_t latency
    }

    redisServer "1" --> "16" evictionPoolEntry : eviction pool\n(EVPOOL_SIZE=16)
    redisServer "1" --> "N" slowlogEntry : slowlog链表
    redisServer "1" --> "N" latencyTimeSeries : latency_events字典
    latencyTimeSeries "1" --> "160" latencySample : 环形缓冲区
```

---

## 八、生产环境 Checklist（含源码依据）

| 配置项 | 推荐值 | 源码依据 | 原因 |
|--------|--------|---------|------|
| `maxmemory` | 物理内存的 70-80% | `server.h:1817` | 留余量给 fork COW |
| `maxmemory-policy` | `allkeys-lru` 或 `volatile-lru` | `server.h:529-536` | 按业务选择 |
| `maxmemory-samples` | 10（高命中率场景） | `evict.c:148` | 精度与CPU的平衡 |
| `activedefrag yes` | yes | `defrag.c:1070` | 自动整理碎片 |
| `appendonly yes` | yes | `aof.c` | 数据安全 |
| `appendfsync everysec` | everysec | `aof.c:1235` | 性能与安全平衡 |
| `no-appendfsync-on-rewrite yes` | yes | `aof.c:1235` | 避免重写期间IO竞争 |
| `aof-use-rdb-preamble yes` | yes | `aof.c:2378` | 加速重启恢复 |
| `repl-diskless-sync yes` | yes（云环境） | `replication.c:850` | 磁盘IO慢时用网络直传 |
| `tcp-backlog 511` | 511 | `server.c:2257` | 同步调整 somaxconn |
| `io-threads` | CPU核数-1，≤8 | `networking.c:4037` | 多核利用 |
| `slowlog-log-slower-than 10000` | 10000μs | `slowlog.c:125` | 10ms以上记录 |
| `latency-monitor-threshold 100` | 100ms | `latency.c:82` | 延迟事件监控 |
| `vm.overcommit_memory=1` | 1 | `syscheck.c:143` | 避免fork失败 |
| 关闭 THP | `disable-thp yes` | `server.c:6125` | 避免COW内存暴涨 |
| `bind 127.0.0.1` | 127.0.0.1 | 安全 | 禁止公网直接访问 |
| `requirepass` | 强密码 | 安全 | 认证保护 |
| `rename-command FLUSHALL ""` | 禁用 | 安全 | 防误操作 |

---

## 九、总结

### 9.1 数据结构层面

- **eviction pool**（`evictionPoolEntry[16]`）：固定大小的候选淘汰池，跨多次采样累积，避免每次都从头采样，是近似 LRU 精度的关键
- **slowlog**（`list *slowlog`）：链表存储，头插法，超长时删尾，O(1) 插入
- **latencyTimeSeries**（环形缓冲区 160 个样本）：同一秒内只保留最大值，节省内存

### 9.2 算法层面

- **近似 LRU/LFU**：随机采样 N 个 key → 计算 idle 值 → 插入有序 pool → 选 pool 中 idle 最大的淘汰。精度由 `maxmemory-samples` 控制，默认 5 已接近真实 LRU
- **自适应碎片整理**：双重门槛（碎片率 + 碎片字节数）触发，CPU 占用随碎片率线性增长，只增不减避免频繁切换
- **IO 线程自动降级**：待写客户端数 < `io_threads_num * 2` 时自动切回单线程，低并发时避免线程切换开销
- **混合持久化**：AOF 重写时先写 RDB 快照再追加 AOF 增量，重启恢复从秒级变为秒级（而非分钟级）
