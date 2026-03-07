# Redis 持久化手写笔记

> 这不是教程，是我自己啃 Redis 持久化源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——为什么 Redis 需要持久化？

### 我最开始的问题

我第一次接触 Redis 持久化的时候，脑子里只有一个问题：

> **Redis 不是内存数据库吗？持久化不就是把内存写到磁盘上吗？有什么好研究的？**

这个问题问错了方向。我后来才明白，持久化真正难的不是"怎么写磁盘"，而是"**写磁盘的时候怎么不影响主线程处理请求**"。

### 内存数据库的致命弱点

Redis 把所有数据存在内存里，这带来了极高的读写性能。但代价是：

```
服务器断电 → 内存清空 → 所有数据丢失
进程崩溃   → 内存清空 → 所有数据丢失
```

对于纯缓存场景，数据丢失可以接受（从数据库重新加载）。但很多场景下 Redis 被当作主存储使用，数据丢失是不可接受的。

### 我推导出来的两种思路

既然要持久化，最朴素的方案是什么？

**思路一：定期快照（我最先想到的）**

```
每隔一段时间，把内存中所有数据序列化到磁盘
优点：恢复快（直接反序列化），文件紧凑
缺点：可能丢失最后一次快照后的数据
     （比如每 5 分钟一次快照，最多丢 5 分钟数据）
```

**思路二：操作日志（我后来想到的）**

```
每条写命令都追加到日志文件
优点：数据安全性高（最多丢 1 条命令）
缺点：文件大（记录了所有操作），恢复慢（需要重放所有命令）
```

**我没想到的：两者都要，还有混合模式**

Redis 的选择是：
- **RDB**：定期全量快照（思路一）
- **AOF**：记录每条写命令（思路二）
- **混合持久化**（Redis 7.0 默认）：AOF 重写时 BASE 文件用 RDB 格式，兼顾速度和安全

| 方案 | 最多丢失数据 | 恢复速度 | 文件大小 |
|------|------------|---------|---------|
| RDB | 几分钟 | 最快 | 最小 |
| AOF（always） | 0 | 最慢 | 最大 |
| AOF（everysec） | 1 秒 | 慢 | 大 |
| 混合持久化 | 1 秒 | 快 | 中等 |

---

## 第一天：搞懂 RDB——fork() 是关键

### 我以为 BGSAVE 是用线程做的

我最开始以为，BGSAVE 就是开一个后台线程，遍历所有 key，序列化写磁盘。

结果我去看源码，发现用的是 **`fork()` 子进程**，不是线程。

我当时的反应是：**为什么不用线程？线程更轻量啊。**

我想了一下，发现线程方案有个致命问题：

```
线程共享内存
子线程遍历数据时，主线程可能同时修改数据
→ 需要加锁
→ 加锁会严重影响主线程性能
→ 不可接受
```

`fork()` 的方案：

```
fork() 后子进程有独立的地址空间
子进程看到的是 fork() 时刻的内存快照（COW 保证）
子进程遍历数据时，主线程可以随意修改内存
→ 不需要加锁
→ 主线程性能不受影响
```

**COW（写时复制）是关键**：

```
fork() 时不复制内存，父子进程共享同一份物理内存
父进程修改某个内存页时，才复制这一页（写时复制）
子进程看到的永远是 fork() 时刻的快照
```

### 我踩的坑：BGSAVE 期间内存会翻倍

我以为 COW 很完美，没有任何代价。

结果我在生产环境里发现，BGSAVE 期间内存使用量会显著上升，有时候会翻倍。

原因：

```
BGSAVE 期间，父进程（主线程）继续处理写请求
每次写请求修改内存页 → 触发 COW → 复制这一页
如果写入量很大，大量内存页被复制
→ 内存使用量 = 原始数据 + 被修改的页的副本
→ 极端情况下接近翻倍
```

**Redis 的应对**：BGSAVE 期间提高 rehash 阈值（`updateDictResizePolicy()`），避免 rehash 触发大量内存页修改，减少 COW 开销。

### 源码：`rdbSaveBackground()`（`rdb.c`）

```c
// rdb.c
// 解决什么问题：在后台子进程中生成 RDB 文件，不阻塞主线程
int rdbSaveBackground(int req, char *filename, rdbSaveInfo *rsi) {
    pid_t childpid;

    /* ★ 检查是否已有子进程在运行（BGSAVE/BGREWRITEAOF 不能同时进行） */
    if (hasActiveChildProcess()) return C_ERR;

    /* ★ 记录 dirty 计数（fork 前的修改次数），用于判断 RDB 是否包含最新数据 */
    server.dirty_before_bgsave = server.dirty;
    server.lastbgsave_try = time(NULL);

    /* ★ 打开子进程通信管道（子进程完成后通过管道通知父进程） */
    openChildInfoPipe();

    /* ★ fork() 创建子进程 */
    if ((childpid = redisFork(CHILD_TYPE_RDB)) == 0) {
        /* ★ 子进程分支 */
        int retval;
        /* ★ 子进程不需要处理客户端连接，关闭监听 socket */
        closeListeningSockets(0);
        redisSetProcTitle("redis-rdb-bgsave");

        /* ★ 核心：生成 RDB 文件
         *   此时子进程看到的是 fork() 时刻的内存快照（COW 保证）
         *   主线程的任何修改都不会影响子进程看到的数据 */
        retval = rdbSave(req, filename, rsi);

        if (retval == C_OK) {
            sendChildCowInfo(CHILD_INFO_TYPE_RDB_COW_SIZE, "RDB");
        }
        exitFromChild((retval == C_OK) ? 0 : 1);  // ★ 子进程退出
    } else {
        /* ★ 父进程分支：记录子进程 PID，继续处理客户端请求 */
        if (childpid == -1) {
            closeChildInfoPipe();
            serverLog(LL_WARNING, "Can't save in background: fork: %s", strerror(errno));
            return C_ERR;
        }
        serverLog(LL_NOTICE, "Background saving started by pid %d", childpid);
        server.rdb_save_time_start = time(NULL);
        server.rdb_child_pid = childpid;  // ★ 记录子进程 PID
        /* ★ BGSAVE 期间提高 rehash 阈值（避免 COW 开销过大）
         *   正常阈值：负载因子 > 1 触发 rehash
         *   BGSAVE 期间：负载因子 > 5 才触发 rehash
         *   原因：rehash 会修改大量内存页，触发 COW，导致内存使用量暴增 */
        updateDictResizePolicy();
        return C_OK;
    }
    return C_OK;
}
```

### RDB 自动触发条件

```c
// server.c（serverCron 内部）
// 解决什么问题：检查是否满足自动触发 BGSAVE 的条件
for (j = 0; j < server.saveparamslen; j++) {
    struct saveparam *sp = server.saveparams + j;

    /* ★ 条件：在 sp->seconds 秒内，有 sp->changes 次修改
     *   默认配置（三选一，满足任意一个就触发）：
     *   save 3600 1    → 1小时内有1次修改
     *   save 300 100   → 5分钟内有100次修改
     *   save 60 10000  → 1分钟内有10000次修改 */
    if (server.dirty >= sp->changes &&
        server.unixtime - server.lastsave > sp->seconds &&
        (server.unixtime - server.lastbgsave_try > CONFIG_BGSAVE_RETRY_DELAY ||
         server.lastbgsave_status == C_OK))
    {
        serverLog(LL_NOTICE, "%d changes in %d seconds. Saving...",
            sp->changes, (int)sp->seconds);
        rdbSaveBackground(SLAVE_REQ_NONE, server.rdb_filename, rsiptr);
        break;
    }
}
```

---

## 第二天：搞懂 AOF——每条命令都记录

### 我以为 AOF 就是直接写文件

我最开始以为，AOF 就是每条命令执行完，直接 `write()` 到文件。

结果我去看源码，发现是**两步走**：

```
Step 1: 命令执行后，追加到 server.aof_buf（内存缓冲区）
Step 2: 事件循环结束前，flushAppendOnlyFile() 把 aof_buf 写入磁盘
```

我当时的反应是：**为什么要多一个缓冲区？直接写不行吗？**

直接写的问题：

```
每条命令直接写磁盘 = 每条命令一次 write() 系统调用
系统调用有开销（约 1μs）
高并发下：10 万 QPS × 1μs = 100ms 额外延迟
→ 不可接受
```

先缓冲到内存，批量写入：

```
N 条命令 → 追加到 aof_buf（内存操作，极快）
事件循环结束 → 一次 write() 把所有命令写入磁盘
→ 系统调用次数从 N 次降到 1 次
```

### 我踩的坑：fsync 策略的选择

我以为 `write()` 就等于写到磁盘了。

结果我发现，`write()` 只是写到**内核缓冲区**，不是磁盘。内核会在合适的时机把缓冲区刷到磁盘（通常几秒内）。

如果进程崩溃，内核缓冲区里的数据还在，不会丢失。
但如果**服务器断电**，内核缓冲区里的数据就丢了。

要保证数据真正写到磁盘，需要调用 `fsync()`。

**AOF 的三种 fsync 策略**：

| 策略 | 行为 | 最多丢失数据 | 性能 |
|------|------|------------|------|
| `always` | 每条命令都 fsync | 0（最安全） | 最慢（每次写都等磁盘） |
| `everysec` | 每秒 fsync 一次 | 1 秒的数据 | 中等（**推荐**） |
| `no` | 由 OS 决定何时 fsync | 可能丢失较多 | 最快 |

**为什么默认是 `everysec`？**

`always` 模式每条命令都要等磁盘写完，磁盘 fsync 约 1~10ms，QPS 上限约 100~1000，完全无法接受。`everysec` 每秒一次 fsync，最多丢 1 秒数据，性能接近 `no` 模式，是最佳权衡。

### 源码：`feedAppendOnlyFile()`（`aof.c`）

```c
// aof.c
// 解决什么问题：将执行过的写命令追加到 aof_buf，等待批量写盘
void feedAppendOnlyFile(int dictid, robj **argv, int argc) {
    sds buf = sdsempty();

    /* ★ 如果当前数据库不是上次 AOF 记录的数据库，先写 SELECT 命令
     *   原因：AOF 重放时需要知道命令在哪个数据库执行
     *   如果不写 SELECT，重放时所有命令都在 db0 执行，数据错乱 */
    if (dictid != server.aof_selected_db) {
        char seldb[64];
        snprintf(seldb, sizeof(seldb), "%d", dictid);
        buf = sdscatprintf(buf, "*2\r\n$6\r\nSELECT\r\n$%lu\r\n%s\r\n",
            (unsigned long)strlen(seldb), seldb);
        server.aof_selected_db = dictid;
    }

    /* ★ 将命令序列化为 RESP 格式（Redis 序列化协议）
     *   例如 SET key value → "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n"
     *   为什么用 RESP 格式？因为 AOF 重放时直接用 redis-cli 就能重放 */
    buf = catAppendOnlyGenericCommand(buf, argc, argv);

    /* ★ 追加到 aof_buf（内存缓冲区）
     *   不立即写盘，等 flushAppendOnlyFile() 批量写
     *   aof_state == AOF_WAIT_REWRITE：AOF 重写期间也要追加，
     *   等重写完成后合并到新文件 */
    if (server.aof_state == AOF_ON ||
        (server.aof_state == AOF_WAIT_REWRITE && server.child_type == CHILD_TYPE_AOF))
    {
        server.aof_buf = sdscatlen(server.aof_buf, buf, sdslen(buf));
    }

    sdsfree(buf);
}
```

### 源码：`flushAppendOnlyFile()`（`aof.c`）

```c
// aof.c
// 解决什么问题：将 aof_buf 写入磁盘，根据 fsync 策略决定是否立即 fsync
void flushAppendOnlyFile(int force) {
    ssize_t nwritten;
    int sync_in_progress = 0;
    mstime_t latency;

    if (sdslen(server.aof_buf) == 0) {
        /* ★ aof_buf 为空：检查是否需要 fsync（everysec 模式下可能需要） */
        if (server.aof_fsync == AOF_FSYNC_EVERYSEC &&
            server.aof_fsync_offset != server.aof_current_size &&
            server.unixtime > server.aof_last_fsync &&
            !(sync_in_progress = aofFsyncInProgress())) {
            goto try_fsync;
        }
        return;
    }

    if (server.aof_fsync == AOF_FSYNC_EVERYSEC)
        sync_in_progress = aofFsyncInProgress();

    /* ★ everysec 模式：如果上次 fsync 在 2 秒内，且有后台 fsync 在进行，延迟写入
     *   为什么是 2 秒而不是 1 秒？给后台 fsync 一点缓冲时间，避免频繁等待
     *   超过 2 秒强制写入：宁可阻塞也不能让数据丢失风险继续扩大 */
    if (server.aof_fsync == AOF_FSYNC_EVERYSEC && !force) {
        if (sync_in_progress) {
            if (server.aof_flush_postponed_start == 0) {
                server.aof_flush_postponed_start = server.unixtime;
                return;  // ★ 延迟写入，等后台 fsync 完成
            } else if (server.unixtime - server.aof_flush_postponed_start < 2) {
                return;  // ★ 延迟不超过 2 秒
            }
            /* ★ 延迟超过 2 秒：强制写入（宁可阻塞也不能再等了） */
            server.aof_delayed_fsync++;
            serverLog(LL_NOTICE, "Asynchronous AOF fsync is taking too long (disk is busy?). "
                "Writing the AOF buffer without waiting for fsync to complete "
                "this may slow down Redis.");
        }
    }

    /* ★ 核心：write() 系统调用，将 aof_buf 写入内核缓冲区
     *   注意：write() 不等于写到磁盘，只是写到内核缓冲区
     *   真正写到磁盘需要 fsync() */
    latencyStartMonitor(latency);
    nwritten = aofWrite(server.aof_fd, server.aof_buf, sdslen(server.aof_buf));
    latencyEndMonitor(latency);

    server.aof_current_size += nwritten;

    /* ★ 清空 aof_buf（写入成功后） */
    if (sdslen(server.aof_buf) != nwritten) {
        server.aof_buf = sdsrange(server.aof_buf, nwritten, -1);
    } else {
        sdsclear(server.aof_buf);
    }

try_fsync:
    /* ★ 根据 fsync 策略决定是否立即 fsync */
    if (server.aof_no_fsync_on_rewrite && hasActiveChildProcess()) return;

    if (server.aof_fsync == AOF_FSYNC_ALWAYS) {
        /* ★ always 模式：每次都 fsync（最安全，最慢）
         *   每次 write() 后立即 fsync，确保数据真正写到磁盘 */
        latencyStartMonitor(latency);
        redis_fsync(server.aof_fd);
        latencyEndMonitor(latency);
        server.aof_fsync_offset = server.aof_current_size;
        server.aof_last_fsync = server.unixtime;
    } else if ((server.aof_fsync == AOF_FSYNC_EVERYSEC &&
                server.unixtime > server.aof_last_fsync)) {
        /* ★ everysec 模式：距上次 fsync 超过 1 秒，提交后台 fsync 任务
         *   后台线程执行 fsync，不阻塞主线程
         *   这就是为什么 everysec 性能接近 no 模式 */
        if (!sync_in_progress) {
            aof_background_fsync(server.aof_fd);  // ★ 后台线程执行 fsync
            server.aof_fsync_offset = server.aof_current_size;
        }
        server.aof_last_fsync = server.unixtime;
    }
}
```

---

## 第三天：搞懂 AOF 重写——文件越来越大怎么办？

### 我以为 AOF 重写就是压缩文件

我最开始以为，AOF 重写就是把 AOF 文件里重复的命令合并一下，比如把 100 次 `INCR counter` 合并成一条 `SET counter 100`。

结果我去看源码，发现 AOF 重写的本质是：**遍历当前内存中的所有 key，生成最小化的命令集合**，完全不看旧的 AOF 文件。

**为什么不看旧 AOF 文件？**

```
旧 AOF 文件可能有几 GB，读取和解析代价太大
而且旧 AOF 文件里有大量已经被覆盖的命令（比如 SET key 1, SET key 2, SET key 3...）
直接从内存生成最终状态，比从 AOF 文件推导快得多
```

### 我没想到的：Redis 7.0 的 Multi-Part AOF

我以为 AOF 重写就是生成一个新文件，然后替换旧文件。

结果我去看 Redis 7.0 的源码，发现引入了 **Multi-Part AOF**，完全改变了文件结构。

**旧方案（Redis 7.0 之前）的问题**：

```
重写期间：
  旧 AOF 文件：记录重写前的所有命令（继续追加）
  新 AOF 文件（重写中）：记录当前内存快照
  aof_rewrite_buf：记录重写期间的新命令（需要额外缓冲）

重写完成后：
  把 aof_rewrite_buf 追加到新 AOF 文件
  rename(新AOF文件, 旧AOF文件)  ← 原子替换
  但 rename 之前还有一段时间不是原子的！
```

**Redis 7.0 的 Multi-Part AOF**：

```
BASE 文件：内存快照（RDB 格式，加载快）
INCR 文件：重写期间的新命令（持续追加，不需要 aof_rewrite_buf）
manifest 清单：记录当前使用哪些文件

重写完成后：
  更新 manifest：BASE = 新文件，INCR = 新的空文件
  manifest 更新是原子的（rename）
  不需要 aof_rewrite_buf！
```

**为什么 BASE 文件用 RDB 格式？**

```
RDB 格式是二进制序列化，加载速度比 AOF 快 10 倍以上
Redis 重启时先加载 BASE（RDB），再重放 INCR（AOF）
比纯 AOF 重放快得多
```

### 验证：观察 Multi-Part AOF 文件结构

```bash
# 启动 Redis，开启 AOF
$ ./src/redis-server --port 6379 --appendonly yes --save "" --daemonize yes

# 执行一些写操作
$ ./src/redis-cli -p 6379 SET key1 val1
$ ./src/redis-cli -p 6379 SET key2 val2

# 查看 AOF 目录结构
$ ls -la appendonlydir/
# appendonly.aof.1.base.rdb   ← BASE 文件（RDB 格式，内存快照）
# appendonly.aof.1.incr.aof   ← INCR 文件（AOF 格式，增量命令）
# appendonly.aof.manifest     ← 清单文件（记录当前使用哪些文件）

# 查看 manifest 文件内容
$ cat appendonlydir/appendonly.aof.manifest
# file appendonly.aof.1.base.rdb seq 1 type b
# file appendonly.aof.1.incr.aof seq 1 type i

# 查看 INCR 文件内容（RESP 格式）
$ cat appendonlydir/appendonly.aof.1.incr.aof
# *3\r\n$3\r\nSET\r\n$4\r\nkey1\r\n$4\r\nval1\r\n
# *3\r\n$3\r\nSET\r\n$4\r\nkey2\r\n$4\r\nval2\r\n
```

---

## 第四天：搞懂数据结构——持久化状态存在哪里？

### 我以为持久化状态很简单

我最开始以为，持久化状态就是几个标志位：是否开启 RDB、是否开启 AOF、子进程 PID。

结果我去看 `server.h`，发现持久化相关的字段有几十个。

### 先推导需要什么字段

```
RDB 需要：
  子进程 PID → server.rdb_child_pid
  上次保存时间 → server.lastsave
  上次保存状态 → server.lastbgsave_status
  fork 前的 dirty 计数 → server.dirty_before_bgsave
  触发条件配置 → server.saveparams（数组）

AOF 需要：
  AOF 文件描述符 → server.aof_fd
  AOF 缓冲区 → server.aof_buf（sds 字符串）
  AOF 当前大小 → server.aof_current_size
  上次 fsync 时间 → server.aof_last_fsync
  fsync 策略 → server.aof_fsync
  AOF 状态 → server.aof_state（OFF/ON/WAIT_REWRITE）

Multi-Part AOF 需要：
  manifest 文件路径 → server.aof_manifest
  BASE 文件信息 → aofManifest.base_aof_info
  INCR 文件列表 → aofManifest.incr_aof_list
```

### `saveparam`：RDB 触发条件

```c
// server.h
// 解决什么问题：存储一条 save 配置（在 N 秒内有 M 次修改就触发 BGSAVE）
struct saveparam {
    time_t seconds;   /* ★ 时间窗口（秒）
                       *   例如 save 300 100 → seconds = 300 */
    int changes;      /* ★ 修改次数阈值
                       *   例如 save 300 100 → changes = 100 */
};
```

**触发逻辑**：`server.dirty >= changes && (now - server.lastsave) > seconds`

### `aofManifest`：Multi-Part AOF 清单

```c
// aof.h
// 解决什么问题：记录当前 AOF 由哪些文件组成（BASE + INCR 列表）
typedef struct aofManifest {
    aofInfo *base_aof_info;   /* ★ BASE 文件信息（只有一个）
                               *   包含文件名、序号、类型（b=base） */
    list *incr_aof_list;      /* ★ INCR 文件列表（可能有多个）
                               *   正常情况只有一个，重写期间可能有两个 */
    list *history_aof_list;   /* ★ 历史文件列表（等待删除的旧文件）
                               *   重写完成后，旧文件先放这里，确认新文件可用后再删除 */
    long long curr_base_file_seq; /* ★ 当前 BASE 文件序号（单调递增）
                                   *   每次重写后 +1 */
    long long curr_incr_file_seq; /* ★ 当前 INCR 文件序号（单调递增）
                                   *   每次重写后 +1 */
    int dirty;                /* ★ manifest 是否有未保存的修改
                               *   1 = 需要写回磁盘 */
} aofManifest;
```

**manifest 文件格式**：

```
file appendonly.aof.1.base.rdb seq 1 type b
file appendonly.aof.1.incr.aof seq 1 type i
```

每行一个文件，`type b` = BASE，`type i` = INCR，`type h` = HISTORY（待删除）。

---

## 第五天：把所有东西串起来——一次完整的持久化时间线

### 我想搞清楚的问题

我想知道：从 Redis 启动，到数据安全落盘，再到重启恢复，Redis 内部到底发生了什么？

### 完整时间线：写入 + 持久化

```
T=0s    Redis 启动，加载持久化数据：
        → 检查 manifest 文件（Multi-Part AOF）
        → 加载 BASE 文件（RDB 格式，反序列化所有 key-value）
        → 重放 INCR 文件（AOF 格式，逐条执行命令）
        → 数据恢复完成，开始接受请求
        ↓
T=1s    客户端执行 SET key1 val1：
        → processCommand() 执行命令
        → feedAppendOnlyFile()：序列化为 RESP，追加到 aof_buf
        → 命令执行完成，返回 OK
        ↓
T=1s+   事件循环结束（beforeSleep）：
        → flushAppendOnlyFile()：
          write(aof_fd, aof_buf)  ← 写入内核缓冲区
          aof_buf 清空
        ↓
T=2s    后台 fsync 线程（everysec 模式）：
        → fsync(aof_fd)  ← 数据真正写到磁盘
        → 数据安全！
        ↓
T=60s   serverCron 检查 RDB 触发条件：
        → dirty=10000 >= 10000，距上次 save > 60s
        → rdbSaveBackground() 触发
        → fork() 创建子进程
        ↓
T=60s+  子进程：遍历所有 key，序列化为 RDB 格式，写入临时文件
        父进程：继续处理请求，写命令追加到 aof_buf
        ↓
T=65s   子进程完成：
        → rename(temp.rdb, dump.rdb)（原子替换）
        → 通过管道通知父进程
        → 子进程退出
        ↓
T=65s   父进程检测到子进程退出：
        → server.dirty -= server.dirty_before_bgsave
        → server.lastsave = time(NULL)
        → updateDictResizePolicy()（恢复正常 rehash 阈值）
```

### 完整时间线：AOF 重写

```
T=0s    AOF 文件增长到触发阈值（默认 64MB，或上次重写后增长 100%）：
        → bgrewriteaofCommand() 触发
        → fork() 创建子进程
        ↓
T=0s+   子进程：
        → 遍历所有 key，生成最小化命令集合
        → 写入新的 BASE 文件（RDB 格式）
        父进程：
        → 继续处理请求，写命令追加到 aof_buf
        → aof_buf 同时写入当前 INCR 文件（保证数据不丢）
        ↓
T=5s    子进程完成：
        → 通知父进程
        ↓
T=5s+   父进程更新 manifest：
        → 新 BASE 文件 = 子进程生成的文件
        → 新 INCR 文件 = 空文件（重写后的增量从这里开始）
        → 旧文件移到 history_aof_list（等待删除）
        → rename(新manifest, manifest)（原子更新）
        → 删除旧文件
        ↓
        AOF 重写完成！文件大小大幅缩小
```

### 验证：用 redis-cli 观察持久化状态

```bash
# 查看持久化状态
$ ./src/redis-cli -p 6379 INFO persistence
# rdb_changes_since_last_save:0      ← dirty 计数
# rdb_last_bgsave_status:ok          ← 上次 BGSAVE 状态
# rdb_last_bgsave_time_sec:2         ← 上次 BGSAVE 耗时
# aof_enabled:1                      ← AOF 是否开启
# aof_rewrite_in_progress:0          ← 是否正在重写
# aof_current_size:196               ← AOF 当前大小（字节）
# aof_base_size:0                    ← 上次重写后的大小
# aof_pending_rewrite:0              ← 是否有待执行的重写

# 手动触发 BGSAVE
$ ./src/redis-cli -p 6379 BGSAVE
# Background saving started

# 手动触发 AOF 重写
$ ./src/redis-cli -p 6379 BGREWRITEAOF
# Background append only file rewriting started
```

---

## 总结：三个最重要的设计决策

| 决策 | 原因 | 源码位置 |
|------|------|---------|
| BGSAVE 用 `fork()` + COW | 子进程天然拥有内存快照，无需加锁，主线程不受影响 | `rdb.c rdbSaveBackground` |
| AOF 先写 `aof_buf` 再批量刷盘 | 减少系统调用次数，提高吞吐量 | `aof.c feedAppendOnlyFile` |
| Multi-Part AOF + manifest | 解决旧版 AOF 重写时文件切换不原子的问题，BASE 用 RDB 格式加快恢复 | `aof.c` |

### 两个最容易忽略的细节

1. **BGSAVE 期间提高 rehash 阈值**：`updateDictResizePolicy()` 在 BGSAVE 期间把 rehash 阈值从 1 提高到 5，避免 COW 导致内存使用量翻倍
2. **`everysec` 模式的 2 秒延迟**：如果后台 fsync 还在进行，最多延迟 2 秒再写入，超过 2 秒强制写入（宁可阻塞也不能让数据丢失风险继续扩大）

### 想深入看源码？

- 完整数据结构字段分析（6项标准）→ [`Persistence-Complete.md`](./Persistence-Complete.md) 第1部分
- `rdbSave()` 序列化格式详解 → `Persistence-Complete.md` 第2.3节
- GDB 验证数据（fork/COW/aof_buf 状态）→ `Persistence-Complete.md` 第3部分
