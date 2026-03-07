# Redis IO 多线程手写笔记

> 这不是教程，是我自己啃 Redis IO 多线程源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——Redis 不是单线程吗？

### 我最开始的问题

我用了很久 Redis，一直有一个根深蒂固的认知：

> **Redis 是单线程的。**

这个认知来自面试题——"Redis 为什么快？因为单线程，没有锁竞争"。

直到有一天，我在生产环境里遇到了一个奇怪的现象：

```bash
$ top -H -p $(pgrep redis-server)
  PID  COMMAND         %CPU
12345  redis-server     85.2   ← 主线程
12346  redis-server      8.1   ← 这是什么？
12347  redis-server      7.9   ← 这又是什么？
12348  redis-server      0.1   ← 还有这个？
```

Redis 进程里有 4 个线程！

我当时的第一反应是：**是不是我的 Redis 版本有问题？**

结果我去查了一下，发现这是 Redis 6.0 引入的 **IO 多线程**特性，而且我们的配置文件里确实有：

```
io-threads 4
io-threads-do-reads yes
```

这让我开始重新思考：Redis 的"单线程"到底是什么意思？

### 重新理解"单线程"

我去看了源码，发现 Redis 其实从来都不是"完全单线程"的。

即使在 Redis 6.0 之前，也有 3 个后台线程（BIO 线程）在跑：

```
Redis 进程的线程组成（6.0 之前）：
  主线程：事件循环 + 命令执行 + 网络 IO（全部）
  BIO 线程0：异步 close(fd)
  BIO 线程1：异步 fsync AOF
  BIO 线程2：异步 lazyfree（内存释放）
```

所以"单线程"的准确说法是：**命令执行是单线程的**。

Redis 6.0 加的 IO 多线程，是在这个基础上，把**网络 IO（read/write 系统调用）**也多线程化了：

```
Redis 进程的线程组成（6.0 之后，io-threads 4）：
  主线程（线程0）：事件循环 + 命令执行 + 协调 IO 线程
  IO 线程1：并发 read/write 系统调用
  IO 线程2：并发 read/write 系统调用
  IO 线程3：并发 read/write 系统调用
  BIO 线程0：异步 close(fd)
  BIO 线程1：异步 fsync AOF
  BIO 线程2：异步 lazyfree
```

### 为什么要多线程 IO？

我当时想：Redis 命令执行很快（微秒级），为什么还需要多线程 IO？

我推导了一下：

```
单线程 Redis 的处理流程：
  epoll_wait() → read() → 解析命令 → 执行命令 → write()
                  ↑                                  ↑
              [网络IO，受带宽限制]              [网络IO，受带宽限制]
                              ↑
                        [命令执行，受CPU限制]
```

当 Redis 部署在高带宽（10Gbps+）机器上：
- 单线程 `read()` 速度跟不上网卡接收速度
- 大量 `write()` 系统调用串行执行，浪费多核 CPU
- **网络 IO 成为瓶颈，不是命令执行**

Redis 的解法很聪明：**命令执行仍在主线程（保证数据安全），网络 IO 可以多线程并发**。

> **我踩的第一个坑**：我以为 `io-threads-do-reads yes` 是默认开启的。
> 结果发现默认是 `no`——默认只有**写**（发送响应）是多线程的，**读**（接收请求）还是单线程。
> 原因是读操作多线程化收益不如写操作明显，而且增加了复杂度。

---

## 第一天：搞懂 `threads_pending`——为什么要 Cache-line 对齐？

### 我以为原子变量就够了

我第一次看到 `threads_pending` 的定义时，觉得它很奇怪：

```c
// networking.c:4046
typedef struct __attribute__((aligned(CACHE_LINE_SIZE))) threads_pending {
    redisAtomic unsigned long value;
} threads_pending;
```

我的第一反应是：为什么要 `__attribute__((aligned(CACHE_LINE_SIZE)))`？

直接用 `redisAtomic unsigned long` 不就行了？

### 伪共享（False Sharing）

我去查了一下，发现这是为了解决**伪共享**问题。

CPU 的 cache 是以 **cache line** 为单位操作的（x86 上是 64 字节）。

如果多个线程的变量在同一个 cache line 上：

```
内存布局（没有对齐）：
  [线程0的pending(8B)][线程1的pending(8B)][线程2的pending(8B)][线程3的pending(8B)]
  ←────────────────────── 同一个 cache line（64B）──────────────────────────────→

线程1 修改自己的 pending：
  → CPU 需要独占这个 cache line
  → 通知其他 CPU 核心：你们的 cache line 失效了
  → 线程0、2、3 下次访问自己的 pending，都要重新从内存加载
  → 即使它们根本没有修改对方的数据！
```

这就是**伪共享**：多个线程共享同一个 cache line，互相干扰，导致大量 cache miss。

Redis 的解法：让每个线程的 `pending` 独占一个 cache line：

```c
// CACHE_LINE_SIZE = 64（x86）或 128（Apple M1/M2）
typedef struct __attribute__((aligned(CACHE_LINE_SIZE))) threads_pending {
    redisAtomic unsigned long value;  // 8 字节
    // 剩余 56 字节自动填充（padding）
} threads_pending;

// sizeof(threads_pending) = 64（不是 8！）
```

**实测验证**：

```bash
$ cat src/md/tmp-file/io-threads/verify_io_threads.c | grep -A5 "sizeof"
# 输出：sizeof(threads_pending) = 64 (expected=64, cache-line aligned) ✅
```

> **我没想到的**：128 个 IO 线程的 `pending` 数组，总共占用 `128 × 64 = 8192 字节`（8KB）。
> 如果不对齐，只需要 `128 × 8 = 1024 字节`（1KB）。
> 为了消除伪共享，多用了 7KB 内存——这是 Redis 典型的"用空间换性能"。

### `io_threads_op` 的线程安全疑问

我在看源码时，发现了一个有趣的 TODO 注释：

```c
// networking.c:4053
int io_threads_op;  /* IO threads operation */
// ★ 源码原注释：TODO: should access to this be atomic??!
```

作者自己都打了问号！

我仔细分析了一下，发现这里其实是安全的，但依赖了一个隐式保证：

```
主线程的操作顺序：
  ① io_threads_op = IO_THREADS_OP_WRITE  ← 普通写（非原子）
  ② setIOPendingCount(j, count)          ← 原子写（__ATOMIC_SEQ_CST）

IO 线程的操作顺序：
  ③ 自旋感知 pending != 0               ← 原子读（__ATOMIC_SEQ_CST）
  ④ 读取 io_threads_op                  ← 普通读
```

关键在于：`setIOPendingCount` 使用了**顺序一致性**原子写（`__ATOMIC_SEQ_CST`）。

根据 C11 内存模型，这个原子写会建立 happens-before 关系：主线程在 `setIOPendingCount` 之前的所有写操作（包括 `io_threads_op = ...`），对于在 `getIOPendingCount` 之后读取 `io_threads_op` 的 IO 线程，都是**可见的**。

所以虽然 `io_threads_op` 本身不是原子变量，但其可见性由 `pending` 的原子操作**隐式保证**。

在 x86 的强内存模型（TSO）下，这实际上是安全的。但在 ARM 等弱内存序平台上，存在理论上的数据竞争风险——这就是作者打 TODO 的原因。

---

## 第二天：搞懂 Fan-out/Fan-in——主线程怎么协调 IO 线程？

### 我以为 IO 线程是"常驻工作者"

我最开始以为 IO 线程的工作模式是这样的：

```
IO 线程（我以为的）：
  while(1) {
      从全局队列取一个客户端
      处理它
  }
```

结果我去看源码，发现完全不是这样。

Redis 用的是 **Fan-out/Fan-in** 模式：

```
每次事件循环：

主线程                              IO 线程（1~N）
  │                                     │
  │ ① 收集所有待写客户端                  │  ← 自旋等待 pending != 0
  │ ② Fan-out：轮询分发到各线程列表        │
  │ ③ 设置 io_threads_op = WRITE         │
  │ ④ setIOPendingCount(j, count) ──────→│  ← 感知到 pending，开始处理
  │ ⑤ 主线程也处理线程0的份               │  处理 io_threads_list[id]
  │ ⑥ Fan-in：自旋等待所有 pending=0 ←──│  setIOPendingCount(id, 0)
  │ ⑦ 安装写事件处理器（未写完的）         │
```

### IO 线程的主循环——自旋 + mutex 混合策略

IO 线程的主循环（`IOThreadMain`，`networking.c:4070`）：

```c
void *IOThreadMain(void *myid) {
    long id = (unsigned long)myid;

    while(1) {
        /* ① 自旋等待：最多循环 100万次检查 pending 是否非零 */
        for (int j = 0; j < 1000000; j++) {
            if (getIOPendingCount(id) != 0) break;  // ★ 有任务，跳出自旋
        }

        /* ② 自旋结束后仍为0：通过 mutex 阻塞（主线程持有锁） */
        if (getIOPendingCount(id) == 0) {
            pthread_mutex_lock(&io_threads_mutex[id]);    // ★ 阻塞
            pthread_mutex_unlock(&io_threads_mutex[id]);  // ★ 解锁后继续循环
            continue;
        }

        /* ③ 处理任务列表 */
        listIter li;
        listNode *ln;
        listRewind(io_threads_list[id], &li);
        while((ln = listNext(&li))) {
            client *c = listNodeValue(ln);
            if (io_threads_op == IO_THREADS_OP_WRITE) {
                writeToClient(c, 0);           // ★ 写模式：发送响应
            } else if (io_threads_op == IO_THREADS_OP_READ) {
                readQueryFromClient(c->conn);  // ★ 读模式：接收请求
            }
        }
        listEmpty(io_threads_list[id]);  // ★ 清空任务列表

        /* ④ 原子清零 pending，通知主线程 Fan-in 完成 */
        setIOPendingCount(id, 0);
    }
}
```

**为什么自旋 100 万次，而不是直接用条件变量？**

```
条件变量唤醒：
  pthread_cond_signal → 内核调度 → 线程恢复运行
  延迟：~1-5 微秒（需要内核介入）

原子变量自旋：
  for (j = 0; j < 1000000; j++) { if (pending != 0) break; }
  延迟：~0.1-1 微秒（纯用户态，无内核介入）
```

Redis 的 IO 线程处理的是**高频、低延迟**场景（每次事件循环都可能触发），自旋的低延迟优势远大于 CPU 浪费。

**为什么自旋结束后还要用 mutex 阻塞？**

自旋 100 万次大概需要 ~1ms。如果 1ms 内没有任务，说明当前是低并发场景，继续自旋会白白浪费 CPU。

这时候主线程会调用 `stopThreadedIO()`，持有 `io_threads_mutex[id]`，IO 线程自旋结束后尝试 `pthread_mutex_lock` 就会阻塞——直到主线程调用 `startThreadedIO()` 解锁。

> **我踩的坑**：`io_threads_mutex` 不是用来保护数据的，而是用来**控制线程启停**的。
> 这和我平时用 mutex 的方式完全不同——平时 mutex 是"保护临界区"，这里是"控制线程生命周期"。

### Fan-out 写操作——`handleClientsWithPendingWritesUsingThreads`

Fan-out 的核心逻辑（`networking.c:4218`）：

```c
int handleClientsWithPendingWritesUsingThreads(void) {
    int processed = listLength(server.clients_pending_write);
    if (processed == 0) return 0;

    /* ① 降级判断：pending 太少，退化为单线程 */
    if (server.io_threads_num == 1 || stopThreadedIOIfNeeded()) {
        return handleClientsWithPendingWrites();  // ★ 单线程处理
    }

    /* ② 按需启动 IO 线程 */
    if (!server.io_threads_active) startThreadedIO();

    /* ③ Fan-out：轮询分发 */
    listIter li; listNode *ln;
    listRewind(server.clients_pending_write, &li);
    int item_id = 0;
    while((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        c->flags &= ~CLIENT_PENDING_WRITE;

        /* ★ 复制客户端（slave）始终由主线程（线程0）处理
         * 原因：复制缓冲区是全局共享的，多线程访问不安全 */
        if (getClientType(c) == CLIENT_TYPE_SLAVE) {
            listAddNodeTail(io_threads_list[0], c);
            continue;
        }

        /* ★ 轮询分发：item_id % io_threads_num */
        int target_id = item_id % server.io_threads_num;
        listAddNodeTail(io_threads_list[target_id], c);
        item_id++;
    }

    /* ④ 设置操作类型，原子写入 pending（唤醒 IO 线程） */
    io_threads_op = IO_THREADS_OP_WRITE;
    for (int j = 1; j < server.io_threads_num; j++) {
        int count = listLength(io_threads_list[j]);
        setIOPendingCount(j, count);  // ★ 非零值唤醒 IO 线程
    }

    /* ⑤ 主线程（线程0）也处理自己的那份 */
    listRewind(io_threads_list[0], &li);
    while((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        writeToClient(c, 0);
    }
    listEmpty(io_threads_list[0]);

    /* ⑥ Fan-in：自旋等待所有 IO 线程 pending 归零 */
    while(1) {
        unsigned long pending = 0;
        for (int j = 1; j < server.io_threads_num; j++)
            pending += getIOPendingCount(j);
        if (pending == 0) break;  // ★ 所有线程完成
    }
    io_threads_op = IO_THREADS_OP_IDLE;

    /* ⑦ 安装写事件处理器（仍有未写完的数据） */
    listRewind(server.clients_pending_write, &li);
    while((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        if (clientHasPendingReplies(c))
            installClientWriteHandler(c);  // ★ 注册 writable 事件，下次继续写
    }
    listEmpty(server.clients_pending_write);
    return processed;
}
```

**我没想到的设计细节**：

1. **主线程也参与处理**：线程0（主线程）不只是协调者，它也处理自己那份客户端（`io_threads_list[0]`）。这样 4 个线程（含主线程）都在干活，没有浪费。

2. **复制客户端强制走线程0**：`getClientType(c) == CLIENT_TYPE_SLAVE` 的客户端，不参与轮询分发，直接放到 `io_threads_list[0]`（主线程处理）。原因是写路径会访问全局复制缓冲区（`server.repl_backlog`），不是线程安全的。

3. **降级阈值 = 线程数 × 2**：`stopThreadedIOIfNeeded` 的判断条件是 `pending < io_threads_num * 2`。如果只有 3 个客户端，4 个线程去处理，线程调度开销比收益还大，不如单线程。

### 自适应启停

```c
// networking.c:4200
int stopThreadedIOIfNeeded(void) {
    int pending = listLength(server.clients_pending_write);
    if (server.io_threads_num == 1) return 1;
    if (pending < (server.io_threads_num * 2)) {  // ★ 阈值：线程数 × 2
        if (server.io_threads_active) stopThreadedIO();
        return 1;
    } else {
        return 0;
    }
}
```

**实测验证**（插桩日志）：

```
# 空闲时：
[INSTRUMENT] stopThreadedIOIfNeeded: pending=0 < threshold=8, degrade to single-thread

# 压测时（50并发）：
[INSTRUMENT] Fan-out WRITE: pending=30 threads=4
[INSTRUMENT] Fan-out: thread[1] assigned 8 clients
[INSTRUMENT] Fan-out: thread[2] assigned 7 clients
[INSTRUMENT] Fan-out: thread[3] assigned 7 clients
[INSTRUMENT] Fan-out: thread[0](main) assigned 8 clients
```

---

## 第三天：搞懂线程安全——IO 线程为什么不会踩数据？

### 我最担心的问题

当我知道 IO 线程会调用 `readQueryFromClient` 时，我立刻想到一个问题：

> **IO 线程在读取客户端数据，主线程在执行命令——它们会不会同时访问同一个 `client` 结构体？**

如果会，那就需要加锁，加锁就有竞争，竞争就有性能损失……

我去仔细看了源码，发现 Redis 用了一个非常优雅的设计来避免这个问题。

### 时序隔离——三个阶段严格不重叠

Redis 的 IO 多线程安全性，来自**时序上的严格隔离**：

```
阶段1：主线程 Fan-out（分发）
  主线程将 client 放入 io_threads_list[j]
  → 设置 io_threads_op
  → setIOPendingCount(j, count)（原子写，非零）
  → 主线程进入 Fan-in 自旋等待

阶段2：IO 线程处理（并发）
  IO 线程感知到 pending 非零
  → 处理 io_threads_list[id] 中的 client
  → setIOPendingCount(id, 0)（原子写，清零）

阶段3：主线程 Fan-in 后（串行）
  主线程感知到所有 pending=0
  → 继续执行命令（processPendingCommandAndInputBuffer）
  → 此时 IO 线程已经完成，不再访问 client
```

**关键保证**：
- 阶段1 和阶段2 之间：原子写 `pending` 建立 happens-before 关系
- 阶段2 和阶段3 之间：主线程自旋等待 `pending=0`，确保 IO 线程全部完成后才继续
- **同一时刻，每个 `client` 只被一个线程访问**（Fan-out 时轮询分发，无重复）

### 读操作的线程安全

读操作（`io-threads-do-reads yes`）的 Fan-in 后，主线程还需要串行执行命令：

```c
// networking.c:4346（Fan-in 后的命令执行）
while(listLength(server.clients_pending_read)) {
    ln = listFirst(server.clients_pending_read);
    client *c = listNodeValue(ln);
    listDelNode(server.clients_pending_read, ln);
    c->pending_read_list_node = NULL;  // ★ 清零，表示已从 pending_read 列表移除

    if (processPendingCommandAndInputBuffer(c) == C_ERR) continue;  // ★ 主线程执行命令

    /* IO 线程可能已经产生了响应，检查是否需要加入写队列 */
    if (!(c->flags & CLIENT_PENDING_WRITE) && clientHasPendingReplies(c))
        putClientInPendingWriteQueue(c);
}
```

**读操作 vs 写操作的差异**：

| 维度 | 写操作 Fan-in 后 | 读操作 Fan-in 后 |
|------|----------------|----------------|
| 主线程还需要做什么 | 安装写事件处理器（未写完的） | 串行执行命令 |
| 原因 | 命令已在之前执行完 | IO 线程只做 read+解析，不执行命令 |
| 复制客户端处理 | 强制走线程0 | 不需要特殊处理（读路径安全） |

> **我没想到的**：读操作不需要把复制客户端排除在外。
> 原因是 `readQueryFromClient` 只操作 `c->querybuf`（每个 client 私有），不访问全局复制缓冲区。
> 而写操作的 `writeToClient` 会访问全局复制缓冲区，所以复制客户端必须走主线程。

---

## 第四天：搞懂 BIO——那 3 个后台线程在干什么？

### 我以为 BIO 和 IO 线程是一回事

我最开始以为 BIO 线程就是 IO 多线程的一部分。

结果我发现它们完全不同：

| 维度 | IO 线程（6.0 新增） | BIO 线程（很早就有） |
|------|-------------------|-------------------|
| 数量 | 0~127（可配置） | 固定 3 个 |
| 职责 | 并发 read/write 系统调用 | 异步 close/fsync/lazyfree |
| 唤醒机制 | 原子变量自旋（低延迟） | 条件变量（低 CPU 占用） |
| 任务频率 | 高频（每次事件循环） | 低频（偶尔触发） |
| 与主线程关系 | Fan-out/Fan-in，主线程等待完成 | 异步，主线程不等待 |

### BIO 解决什么问题？

某些 IO 操作可能阻塞主线程很久：

```
close(fd)：
  如果文件系统有 dirty page，close 可能触发 flush
  → 阻塞时间：几毫秒到几百毫秒

fsync(aof_fd)：
  强制把 AOF 缓冲区刷到磁盘
  → 阻塞时间：几毫秒到几十毫秒（取决于磁盘速度）

free(large_object)：
  释放一个 100MB 的 Hash
  → 阻塞时间：几毫秒（遍历所有 entry 逐个释放）
```

这些操作如果在主线程执行，会导致 Redis 延迟飙升。

BIO 的解法：把这些操作**异步化**，主线程只是提交任务，BIO 线程在后台慢慢执行。

### BIO 的同步机制——条件变量

BIO 线程的主循环（`bioProcessBackgroundJobs`，`bio.c:173`）：

```c
void *bioProcessBackgroundJobs(void *arg) {
    unsigned long type = (unsigned long) arg;  // 任务类型（0/1/2）

    pthread_mutex_lock(&bio_mutex[type]);  // ★ 持有锁进入循环
    while(1) {
        /* ① 队列为空：条件变量等待（释放锁，让主线程能提交任务） */
        if (listLength(bio_jobs[type]) == 0) {
            pthread_cond_wait(&bio_newjob_cond[type], &bio_mutex[type]);
            continue;
        }

        /* ② 取出队头任务，释放锁（允许主线程继续提交） */
        ln = listFirst(bio_jobs[type]);
        job = ln->value;
        pthread_mutex_unlock(&bio_mutex[type]);

        /* ③ 执行任务（不持有锁，主线程可并发提交新任务） */
        if (type == BIO_CLOSE_FILE) {
            if (job->fd_args.need_fsync) redis_fsync(job->fd_args.fd);
            close(job->fd_args.fd);  // ★ 异步 close
        } else if (type == BIO_AOF_FSYNC) {
            redis_fsync(job->fd_args.fd);  // ★ 异步 fsync AOF
        } else if (type == BIO_LAZY_FREE) {
            job->free_args.free_fn(job->free_args.free_args);  // ★ 异步释放内存
        }
        zfree(job);

        /* ④ 重新持有锁，从队列删除，广播步进信号 */
        pthread_mutex_lock(&bio_mutex[type]);
        listDelNode(bio_jobs[type], ln);
        bio_pending[type]--;
        pthread_cond_broadcast(&bio_step_cond[type]);  // ★ 通知等待者
    }
}
```

**为什么 BIO 用条件变量，而 IO 线程用自旋？**

```
IO 线程：
  任务频率：高（每次事件循环都可能有写任务）
  等待时间：极短（主线程很快就会分发任务）
  → 自旋 100万次（~1ms）等待，低延迟，值得

BIO 线程：
  任务频率：低（close/fsync 不频繁）
  等待时间：可能很长（几秒甚至几分钟没有任务）
  → 条件变量等待，不占 CPU，值得
```

### `bio_job` 的 union 设计

BIO 有 3 种任务类型，参数各不相同：

```c
// bio.c:79
typedef union bio_job {
    struct {
        int fd;                  // ★ 文件描述符
        unsigned need_fsync:1;   // ★ 关闭前是否需要 fsync（1bit 位域）
    } fd_args;                   // 用于 BIO_CLOSE_FILE 和 BIO_AOF_FSYNC

    struct {
        lazy_free_fn *free_fn;   // ★ 释放函数指针
        void *free_args[];       // ★ 柔性数组，存放释放参数
    } free_args;                 // 用于 BIO_LAZY_FREE
} bio_job;
```

**我没想到的**：`bio_job` 的大小是**可变的**。

- `BIO_CLOSE_FILE` / `BIO_AOF_FSYNC`：`sizeof(bio_job) = 8 字节`（fd=4B + 位域=4B）
- `BIO_LAZY_FREE`：`zmalloc(sizeof(*job) + sizeof(void*) * arg_count)`，随参数数量增长

```
arg_count=1（如 dbDelete）：8 + 8×1 = 16 字节
arg_count=2（如 listTypeRelease）：8 + 8×2 = 24 字节
arg_count=4（如 zsetTypeRelease）：8 + 8×4 = 40 字节
```

### 验证：用 redis-cli 观察 IO 多线程

```bash
# 启动 Redis（开启 IO 多线程）
$ ./src/redis-server --port 6379 --save "" --io-threads 4 --io-threads-do-reads yes --daemonize yes

# === 验证 IO 线程配置 ===
$ ./src/redis-cli CONFIG GET io-threads
# → io-threads: 4

$ ./src/redis-cli CONFIG GET io-threads-do-reads
# → io-threads-do-reads: yes

# === 验证 IO 线程统计 ===
$ ./src/redis-cli INFO stats | grep io_threads
# → io_threads_active:0（空闲时，IO 线程已停止）

# 用 redis-benchmark 压测
$ ./src/redis-benchmark -p 6379 -c 50 -n 100000 -q
# → SET: 约 200000 requests/sec（多线程 IO 提升明显）

# 压测期间查看 IO 线程状态
$ ./src/redis-cli INFO stats | grep io_threads
# → io_threads_active:1（压测时，IO 线程已激活）

# === 验证 BIO 线程（lazyfree）===
$ ./src/redis-cli DEBUG SET-ACTIVE-EXPIRE 0  # 关闭主动过期，避免干扰
$ ./src/redis-cli HSET bighash $(seq 1 1000 | xargs -I{} echo "field{} value{}")
$ ./src/redis-cli OBJECT ENCODING bighash
# → hashtable（大 Hash，lazyfree 时需要遍历释放）

$ ./src/redis-cli UNLINK bighash  # UNLINK = 异步删除（触发 BIO_LAZY_FREE）
# → 主线程立刻返回，BIO 线程在后台释放内存

$ ./src/redis-cli INFO stats | grep lazyfree
# → lazyfree_pending_objects:0（BIO 线程已完成释放）

# === 验证 IO 线程自适应启停 ===
$ ./src/redis-cli INFO stats | grep io_threads_active
# → io_threads_active:0（空闲时自动停止，不占 CPU）

# 单个请求
$ ./src/redis-cli SET k1 v1
$ ./src/redis-cli INFO stats | grep io_threads_active
# → io_threads_active:0（单个请求 pending=1 < 4*2=8，仍然单线程）
```

---

## 总结：三个最容易混淆的点

1. **IO 多线程 ≠ 命令执行多线程**
   - IO 线程只做 `read()`/`write()` 系统调用
   - 命令执行始终在主线程（单线程，无需加锁）
   - 这是 Redis 保证数据安全的核心设计

2. **`io_threads_mutex` 不是保护数据的，是控制线程启停的**
   - 初始化时 lock → IO 线程启动后阻塞
   - `startThreadedIO` 时 unlock → IO 线程恢复运行
   - `stopThreadedIO` 时 lock → IO 线程下次自旋结束后阻塞

3. **BIO 线程和 IO 线程是两套完全不同的机制**
   - IO 线程：高频、低延迟、自旋唤醒、主线程等待完成（同步）
   - BIO 线程：低频、可接受延迟、条件变量唤醒、主线程不等待（异步）

### 想深入看源码？

- IO 多线程完整分析（Fan-out/Fan-in + BIO + 线程安全证明）→ [`IOThreads-Complete.md`](./IOThreads-Complete.md)
- 事件循环（aeProcessEvents 完整分析）→ `ae/AE-HandWritten.md`
- 命令处理流水线 → `server/Server-HandWritten.md`
