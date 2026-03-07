
# Redis IO 线程架构深度对比：7.0 vs 8.0

> **分析基准**：`remotes/github/7.0`（Redis 7.0.15）vs `unstable`（Redis 8.0 开发主干）  
> **核心文件**：7.0 → `src/networking.c:4050-4430`；8.0 → `src/iothread.c`（810行）

---

## 目录

1. [先问问题：为什么要改？](#一先问问题为什么要改)
2. [7.0 IO 线程：Fan-out/Fan-in 模型](#二70-io-线程fan-outfan-in-模型)
3. [8.0 IO 线程：独立事件循环模型](#三80-io-线程独立事件循环模型)
4. [核心数据结构对比](#四核心数据结构对比)
5. [完整流程对比（源码级）](#五完整流程对比源码级)
6. [线程同步机制对比](#六线程同步机制对比)
7. [客户端生命周期对比](#七客户端生命周期对比)
8. [架构关系图](#八架构关系图)
9. [总结](#九总结)

---

## 一、先问问题：为什么要改？

### 1.1 Redis 7.0 IO 线程的根本问题

Redis 7.0 的 IO 线程是"**半吊子多线程**"——IO 线程没有自己的事件循环，完全依赖主线程驱动：

```
Redis 7.0 的问题：

主线程 epoll 触发 → 主线程决定"要不要用 IO 线程" → 主线程分发任务给 IO 线程
→ IO 线程做完 → 主线程忙等（自旋）确认完成 → 主线程继续

问题1：IO 线程是"工具人"，没有自主性，主线程必须等它们
问题2：主线程自旋等待（busy-wait）浪费 CPU
问题3：客户端连接不固定绑定到某个 IO 线程，每次都要重新分配
问题4：IO 线程数量少时（< io_threads_num*2 个待写客户端），直接关闭 IO 线程
问题5：全局 io_threads_op 变量控制所有 IO 线程的操作模式（READ/WRITE），无法并发
```

**一句话总结**：7.0 的 IO 线程是"批处理工具"，8.0 的 IO 线程是"独立工作者"。

---

## 二、7.0 IO 线程：Fan-out/Fan-in 模型

### 2.1 核心数据结构（7.0）

**`networking.c:4050-4058`**（`remotes/github/7.0`）：

```c
/* 全局变量，不在任何结构体中 */
pthread_t io_threads[IO_THREADS_MAX_NUM];           /* 线程句柄数组 */
pthread_mutex_t io_threads_mutex[IO_THREADS_MAX_NUM]; /* 每个线程一把锁（用于启停）*/
threads_pending io_threads_pending[IO_THREADS_MAX_NUM]; /* 原子计数器（待处理客户端数）*/
int io_threads_op;  /* ★ 全局操作模式：IO_THREADS_OP_IDLE/READ/WRITE */
                    /* 注意：源码注释里有 TODO: should access to this be atomic??! */
                    /* 这是一个已知的设计缺陷！ */

list *io_threads_list[IO_THREADS_MAX_NUM]; /* 每个线程的客户端列表 */
```

**关键设计缺陷**：
- `io_threads_op` 是普通 `int`，不是原子变量，源码注释里作者自己都打了 `TODO`
- 所有 IO 线程共享同一个 `io_threads_op`，同一时刻只能全部做 READ 或全部做 WRITE

### 2.2 IOThreadMain（7.0）

**`networking.c:4070`**（`remotes/github/7.0`）：

```c
void *IOThreadMain(void *myid) {
    long id = (unsigned long)myid;
    /* ... 设置线程名、CPU 亲和性 ... */

    while(1) {
        /* ★ 阶段1：忙等（自旋 100万次）检查是否有任务 */
        for (int j = 0; j < 1000000; j++) {
            if (getIOPendingCount(id) != 0) break;
        }

        /* ★ 阶段2：如果还是没任务，用 mutex 阻塞（真正睡眠）*/
        if (getIOPendingCount(id) == 0) {
            pthread_mutex_lock(&io_threads_mutex[id]);   /* 主线程持有锁时，这里阻塞 */
            pthread_mutex_unlock(&io_threads_mutex[id]);
            continue;
        }

        /* ★ 阶段3：有任务，处理 io_threads_list[id] 中的所有客户端 */
        listIter li;
        listNode *ln;
        listRewind(io_threads_list[id], &li);
        while((ln = listNext(&li))) {
            client *c = listNodeValue(ln);
            if (io_threads_op == IO_THREADS_OP_WRITE) {
                writeToClient(c, 0);          /* 发送响应 */
            } else if (io_threads_op == IO_THREADS_OP_READ) {
                readQueryFromClient(c->conn); /* 读取请求 */
            } else {
                serverPanic("io_threads_op value is unknown");
            }
        }
        listEmpty(io_threads_list[id]);
        setIOPendingCount(id, 0); /* ★ 通知主线程：我做完了 */
    }
}
```

**设计分析**：
- 先自旋 100 万次（约 1ms），再真正睡眠——这是"低延迟 vs 低 CPU 占用"的权衡
- 没有事件循环，只是一个 `while(1)` 轮询
- 处理完后通过原子计数器 `setIOPendingCount(id, 0)` 通知主线程

### 2.3 主线程如何驱动 IO 线程（7.0）

**写路径**（`networking.c:4221`，`handleClientsWithPendingWritesUsingThreads`）：

```c
int handleClientsWithPendingWritesUsingThreads(void) {
    /* ★ 步骤1：检查是否需要 IO 线程（待写客户端 < io_threads_num*2 则不用）*/
    if (server.io_threads_num == 1 || stopThreadedIOIfNeeded()) {
        return handleClientsWithPendingWrites(); /* 退化为单线程 */
    }

    /* ★ 步骤2：启动 IO 线程（如果还没启动）*/
    if (!server.io_threads_active) startThreadedIO();

    /* ★ 步骤3：Fan-out：把 clients_pending_write 按轮询分配给各 IO 线程 */
    listRewind(server.clients_pending_write, &li);
    int item_id = 0;
    while((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        /* 副本客户端（replica）强制分配给线程0（主线程），避免数据竞争 */
        if (getClientType(c) == CLIENT_TYPE_SLAVE) {
            listAddNodeTail(io_threads_list[0], c);
            continue;
        }
        int target_id = item_id % server.io_threads_num; /* 轮询分配 */
        listAddNodeTail(io_threads_list[target_id], c);
        item_id++;
    }

    /* ★ 步骤4：设置全局操作模式，并通过原子计数器"发令枪"启动 IO 线程 */
    io_threads_op = IO_THREADS_OP_WRITE;
    for (int j = 1; j < server.io_threads_num; j++) {
        int count = listLength(io_threads_list[j]);
        setIOPendingCount(j, count); /* IO 线程看到 count > 0 就开始工作 */
    }

    /* ★ 步骤5：主线程自己也处理 io_threads_list[0] 的客户端 */
    listRewind(io_threads_list[0], &li);
    while((ln = listNext(&li))) {
        client *c = listNodeValue(ln);
        writeToClient(c, 0);
    }
    listEmpty(io_threads_list[0]);

    /* ★ 步骤6：Fan-in：主线程忙等，直到所有 IO 线程完成 */
    while(1) {
        unsigned long pending = 0;
        for (int j = 1; j < server.io_threads_num; j++)
            pending += getIOPendingCount(j); /* 轮询所有线程的计数器 */
        if (pending == 0) break;             /* 全部为0才退出 */
    }

    io_threads_op = IO_THREADS_OP_IDLE; /* 重置全局状态 */
    /* ... 后处理：安装 write handler ... */
}
```

**Fan-out/Fan-in 时序图**：

```
主线程                    IO线程1              IO线程2
  │                          │                    │
  │ 分发客户端到列表           │                    │
  │ setIOPendingCount(1,N)──►│ 开始处理            │
  │ setIOPendingCount(2,M)───────────────────────►│ 开始处理
  │ 自己处理 list[0]          │                    │
  │                          │ setIOPendingCount=0 │
  │                          │ setIOPendingCount=0◄│
  │◄─── 忙等直到全部为0 ──────┘────────────────────┘
  │ 继续后处理
```

### 2.4 启停机制（7.0）

**`networking.c:4170-4183`**：

```c
void startThreadedIO(void) {
    serverAssert(server.io_threads_active == 0);
    /* 释放所有 IO 线程的 mutex，让它们从 pthread_mutex_lock 中醒来 */
    for (int j = 1; j < server.io_threads_num; j++)
        pthread_mutex_unlock(&io_threads_mutex[j]);
    server.io_threads_active = 1;
}

void stopThreadedIO(void) {
    handleClientsWithPendingReadsUsingThreads(); /* 先处理完剩余读任务 */
    serverAssert(server.io_threads_active == 1);
    /* 锁住所有 IO 线程的 mutex，让它们在 pthread_mutex_lock 处阻塞 */
    for (int j = 1; j < server.io_threads_num; j++)
        pthread_mutex_lock(&io_threads_mutex[j]);
    server.io_threads_active = 0;
}
```

**设计问题**：
- 用 mutex 做启停控制，语义不清晰（mutex 本来是用来保护临界区的，这里被滥用为信号量）
- 每次客户端数量少于阈值就停止 IO 线程，频繁启停有开销

---

## 三、8.0 IO 线程：独立事件循环模型

### 3.1 核心设计思想

**8.0 的根本改变**：每个 IO 线程有自己的 `aeEventLoop`，客户端的 fd 注册到 IO 线程的事件循环中，IO 线程**自主**处理读写事件，不再依赖主线程分发。

```
Redis 8.0 的设计：

IO线程1 (aeEventLoop)          IO线程2 (aeEventLoop)
  ├── client-A fd (epoll)         ├── client-C fd (epoll)
  ├── client-B fd (epoll)         ├── client-D fd (epoll)
  └── notifier fd (eventfd)       └── notifier fd (eventfd)
         ↑                               ↑
         │ 通知                          │ 通知
主线程 (aeEventLoop)
  ├── server fd (accept)
  ├── notifier-1 fd (来自IO线程1的通知)
  ├── notifier-2 fd (来自IO线程2的通知)
  └── timer (serverCron)
```

### 3.2 IOThread 结构体（8.0）

**`server.h:1472`**（`unstable`）：

```c
typedef struct __attribute__((aligned(CACHE_LINE_SIZE))) {  /* ★ 对齐到 cache line，避免 false sharing */
    uint8_t id;                                 /* IO 线程 ID（0=主线程，1~N=IO线程）*/
    pthread_t tid;                              /* pthread 句柄 */
    redisAtomic int paused;                     /* 暂停状态机：UNPAUSED/PAUSING/PAUSED/RESUMING */
    redisAtomic int running;                    /* 1=正在运行事件循环，0=即将睡眠 */
    aeEventLoop *el;                            /* ★ 独立的事件循环！每个 IO 线程一个 */
    list *pending_clients;                      /* 主线程发来的待接管客户端 */
    list *processing_clients;                   /* 正在处理的客户端（从 pending 移入）*/
    eventNotifier *pending_clients_notifier;    /* ★ 主线程→IO线程的通知（eventfd/pipe）*/
    pthread_mutex_t pending_clients_mutex;      /* 保护 pending_clients 列表 */
    list *pending_clients_to_main_thread;       /* IO线程→主线程的待交还客户端 */
    list *clients;                              /* IO 线程当前管理的所有客户端 */
} IOThread;
```

**`__attribute__((aligned(CACHE_LINE_SIZE)))` 的意义**：
- 每个 `IOThread` 结构体对齐到 cache line（通常 64 bytes）
- 防止不同 IO 线程的结构体共享同一 cache line，避免 false sharing 导致的性能下降

### 3.3 IOThreadMain（8.0）

**`iothread.c:706`**（`unstable`）：

```c
void *IOThreadMain(void *ptr) {
    IOThread *t = ptr;
    char thdname[16];
    snprintf(thdname, sizeof(thdname), "io_thd_%d", t->id);
    redis_set_thread_title(thdname);
    redisSetCpuAffinity(server.server_cpulist);
    makeThreadKillable();

    /* ★ 注册 beforeSleep 和 afterSleep 回调 */
    aeSetBeforeSleepProc(t->el, IOThreadBeforeSleep);
    aeSetAfterSleepProc(t->el, IOThreadAfterSleep);

    /* ★ 直接运行事件循环！和主线程一样 */
    aeMain(t->el);
    return NULL;
}
```

**对比 7.0**：
- 7.0：`while(1) { 自旋等待; 处理列表; 设置计数器; }`
- 8.0：`aeMain(t->el)` — 和主线程完全一样的事件循环！

### 3.4 IOThreadBeforeSleep（8.0）

**`iothread.c:620`**（`unstable`）：

```c
void IOThreadBeforeSleep(struct aeEventLoop *el) {
    IOThread *t = el->privdata[0];

    /* ★ 处理 TLS 等连接类型的 pending 数据 */
    connTypeProcessPendingData(el);
    int dont_sleep = connTypeHasPendingData(el);

    /* ★ 处理主线程发来的新客户端（无需通知，直接检查）*/
    if (processClientsFromMainThread(t) > 0) {
        dont_sleep = 1; /* 有新客户端，不睡眠，继续处理 */
    }

    if (!dont_sleep) {
        /* ★ 设置 running=0，表示即将睡眠
         * 主线程看到 running=0 时，必须通过 eventfd 通知才能唤醒 IO 线程 */
        atomicSetWithSync(t->running, 0);
        /* ★ 再次检查（防止 TOCTOU 竞态）：
         * 在设置 running=0 之前，主线程可能已经发来了新客户端但没有通知 */
        processClientsFromMainThread(t);
    }
    aeSetDontWait(t->el, dont_sleep);

    /* ★ 检查是否被主线程暂停（pause/resume 机制）*/
    handlePauseAndResume(t);

    /* ★ 把已处理完的客户端发回主线程（批量发送，减少通知次数）*/
    sendPendingClientsToMainThreadIfNeeded(t, 0);
}
```

### 3.5 initThreadedIO（8.0）

**`iothread.c:720`**（`unstable`）：

```c
void initThreadedIO(void) {
    if (server.io_threads_num <= 1) return;
    server.io_threads_active = 1; /* ★ 8.0 启动就是 active，不像 7.0 那样动态启停 */

    prefetchCommandsBatchInit(); /* ★ 初始化内存预取批处理 */

    for (int i = 1; i < server.io_threads_num; i++) {
        IOThread *t = &IOThreads[i];
        t->id = i;

        /* ★ 为每个 IO 线程创建独立的事件循环 */
        t->el = aeCreateEventLoop(server.maxclients + CONFIG_FDSET_INCR);
        t->el->privdata[0] = t;

        /* ★ 初始化各种列表 */
        t->pending_clients = listCreate();
        t->processing_clients = listCreate();
        t->pending_clients_to_main_thread = listCreate();
        t->clients = listCreate();

        atomicSetWithSync(t->paused, IO_THREAD_UNPAUSED);
        atomicSetWithSync(t->running, 0);

        /* ★ 使用 ADAPTIVE mutex（Linux GLIBC 特有）：
         * 先自旋，自旋失败再真正阻塞，比普通 mutex 更高效 */
        pthread_mutexattr_t *attr = NULL;
        #if defined(__linux__) && defined(__GLIBC__)
        attr = zmalloc(sizeof(pthread_mutexattr_t));
        pthread_mutexattr_init(attr);
        pthread_mutexattr_settype(attr, PTHREAD_MUTEX_ADAPTIVE_NP);
        #endif
        pthread_mutex_init(&t->pending_clients_mutex, attr);

        /* ★ 创建 eventNotifier（eventfd 或 pipe）
         * 主线程通过这个 fd 通知 IO 线程有新客户端 */
        t->pending_clients_notifier = createEventNotifier();

        /* ★ 在 IO 线程的事件循环中注册 notifier fd 的读事件
         * 当主线程写入 eventfd，IO 线程的 epoll 会触发 handleClientsFromMainThread */
        aeCreateFileEvent(t->el,
            getReadEventFd(t->pending_clients_notifier),
            AE_READABLE, handleClientsFromMainThread, t);

        /* ★ 创建定时器（CONFIG_DEFAULT_HZ 次/秒）
         * 用于 IOThreadClientsCron：定期把长时间未处理的客户端交还主线程 */
        aeCreateTimeEvent(t->el, 1, IOThreadCron, t, NULL);

        /* ★ 创建 IO 线程，直接运行 aeMain */
        pthread_create(&t->tid, NULL, IOThreadMain, (void*)t);

        /* ★ 主线程侧的数据结构 */
        mainThreadPendingClientsToIOThreads[i] = listCreate();
        mainThreadPendingClients[i] = listCreate();
        mainThreadProcessingClients[i] = listCreate();
        pthread_mutex_init(&mainThreadPendingClientsMutexes[i], attr);

        /* ★ 在主线程的事件循环中注册 IO 线程的通知 fd
         * 当 IO 线程写入 eventfd，主线程的 epoll 会触发 handleClientsFromIOThread */
        mainThreadPendingClientsNotifiers[i] = createEventNotifier();
        aeCreateFileEvent(server.el,
            getReadEventFd(mainThreadPendingClientsNotifiers[i]),
            AE_READABLE, handleClientsFromIOThread, t);
    }
}
```

---

## 四、核心数据结构对比

### 4.1 全局变量 vs 结构体

| 维度 | Redis 7.0 | Redis 8.0 |
|------|-----------|-----------|
| 线程状态存储 | 全局数组（`io_threads[]`、`io_threads_mutex[]`、`io_threads_pending[]`）| `IOThread` 结构体数组（`IOThreads[]`）|
| 操作模式 | 全局 `int io_threads_op`（READ/WRITE/IDLE）| 无全局模式，每个 IO 线程独立 |
| 客户端列表 | 全局 `list *io_threads_list[]` | `IOThread.clients`（IO线程管理）+ 多个 pending 列表 |
| 事件循环 | 无（IO 线程没有事件循环）| `IOThread.el`（每个 IO 线程独立）|
| 线程通信 | 原子计数器 `io_threads_pending[]` | `eventNotifier`（eventfd/pipe）|
| 线程启停 | mutex 锁/解锁（语义滥用）| `paused` 原子状态机（4个状态）|
| cache 优化 | 无 | `__attribute__((aligned(CACHE_LINE_SIZE)))` |

### 4.2 client 结构体新增字段（8.0）

**`server.h:1325`**（`unstable`）：

```c
typedef struct client {
    uint64_t id;
    uint64_t flags;         /* 原有 CLIENT_* 标志 */
    connection *conn;
    uint8_t tid;            /* ★ 新增：绑定的 IO 线程 ID（0=主线程）*/
    uint8_t running_tid;    /* ★ 新增：当前运行在哪个线程（用于安全检查）*/
    uint8_t io_flags;       /* ★ 新增：IO 线程专用标志（见下表）*/
    uint8_t read_error;     /* ★ 新增：读错误标志 */
    /* ... 其余字段不变 ... */
    listNode *io_thread_client_list_node; /* ★ 新增：在 IO 线程 clients 列表中的节点 */
};
```

**`io_flags` 的 6 个标志位**（`server.h:442`）：

| 标志 | 值 | 含义 |
|------|----|------|
| `CLIENT_IO_READ_ENABLED` | `1<<0` | IO 线程可以读取此客户端的 socket |
| `CLIENT_IO_WRITE_ENABLED` | `1<<1` | IO 线程可以写入此客户端的 socket |
| `CLIENT_IO_PENDING_COMMAND` | `1<<2` | IO 线程已读取完整命令，等待主线程执行 |
| `CLIENT_IO_REUSABLE_QUERYBUFFER` | `1<<3` | 使用可复用的查询缓冲区 |
| `CLIENT_IO_CLOSE_ASAP` | `1<<4` | IO 线程请求主线程尽快关闭此客户端 |
| `CLIENT_IO_PENDING_CRON` | `1<<5` | 需要主线程执行 cron 任务 |

**为什么需要 `tid` 和 `running_tid` 两个字段？**

```
tid：客户端"归属"的 IO 线程（长期绑定）
running_tid：客户端"当前运行"在哪个线程（可能临时在主线程）

场景：IO 线程读取到完整命令 → 把客户端交给主线程执行命令
  此时：tid = 1（归属 IO 线程1）
        running_tid = 0（当前在主线程执行）

执行完毕后：主线程把客户端还给 IO 线程1
  此时：tid = 1
        running_tid = 1（回到 IO 线程1）
```

### 4.3 eventNotifier 结构

**`eventnotifier.h`**（`unstable`）：

```c
typedef struct eventNotifier {
#ifdef HAVE_EVENT_FD
    int efd;        /* Linux eventfd（优先使用，单个 fd，读写同一个）*/
#else
    int pipefd[2];  /* 管道（兼容非 Linux 平台，pipefd[0]=读端，pipefd[1]=写端）*/
#endif
} eventNotifier;
```

**为什么用 eventfd 而不是 pipe？**
- `eventfd`：单个 fd，读写同一个，内核开销更小
- `pipe`：需要两个 fd，有额外的内核缓冲区
- `eventfd` 是 Linux 特有的，所以有 `#ifdef HAVE_EVENT_FD` 兼容处理

---

## 五、完整流程对比（源码级）

### 5.1 新客户端连接流程

**Redis 7.0**：
```
主线程 accept → 创建 client → 注册到主线程 epoll
→ 主线程 epoll 触发 readQueryFromClient
→ 如果 io_threads_do_reads=yes，放入 clients_pending_read
→ 下一个 beforeSleep 中，主线程批量分发给 IO 线程处理
```

**Redis 8.0**（`networking.c:1405`）：
```c
/* 主线程 accept 后 */
if (server.io_threads_num > 1) assignClientToIOThread(c); /* ★ 立即分配给 IO 线程 */
```

**`assignClientToIOThread`**（`iothread.c:155`）：
```c
void assignClientToIOThread(client *c) {
    serverAssert(c->tid == IOTHREAD_MAIN_THREAD_ID);

    /* ★ 找客户端数量最少的 IO 线程（负载均衡）*/
    int min_id = 0, min = INT_MAX;
    for (int i = 1; i < server.io_threads_num; i++) {
        if (server.io_threads_clients_num[i] < min) {
            min = server.io_threads_clients_num[i];
            min_id = i;
        }
    }

    /* ★ 更新归属关系 */
    server.io_threads_clients_num[c->tid]--;
    c->tid = min_id;
    c->running_tid = min_id;
    server.io_threads_clients_num[min_id]++;

    /* ★ 为 IO 线程客户端分配 deferred_objects 数组（延迟释放对象用）*/
    c->deferred_objects = zmalloc(sizeof(robj*) * CLIENT_MAX_DEFERRED_OBJECTS);

    /* ★ 从主线程事件循环解绑，禁用读写 */
    connUnbindEventLoop(c->conn);
    c->io_flags &= ~(CLIENT_IO_READ_ENABLED | CLIENT_IO_WRITE_ENABLED);

    /* ★ 放入待发送给 IO 线程的列表（在 beforeSleep 中实际发送）*/
    listAddNodeTail(mainThreadPendingClientsToIOThreads[c->tid], c);
}
```

**对比**：
- 7.0：客户端始终在主线程 epoll 中，IO 线程只是临时借用
- 8.0：客户端**永久迁移**到 IO 线程的 epoll 中，主线程只在需要时临时借用

### 5.2 读取请求流程

**Redis 7.0**（`networking.c:4310`，`handleClientsWithPendingReadsUsingThreads`）：

```
每次 beforeSleep：
1. 主线程把 clients_pending_read 按轮询分配给 io_threads_list[]
2. 设置 io_threads_op = IO_THREADS_OP_READ
3. 设置各线程的 pending count（发令枪）
4. 主线程自己处理 io_threads_list[0]
5. 主线程忙等所有 IO 线程完成（pending count 全为0）
6. 主线程统一处理所有客户端的命令（processPendingCommandAndInputBuffer）
```

**Redis 8.0**：

```
IO 线程自主处理：
1. 客户端 fd 注册在 IO 线程的 epoll 中
2. IO 线程 epoll 触发 → readQueryFromClient（IO 线程直接调用）
3. 读取完整命令后，设置 CLIENT_IO_PENDING_COMMAND
4. 把客户端放入 pending_clients_to_main_thread
5. IOThreadBeforeSleep 中批量通知主线程
6. 主线程 epoll 触发 handleClientsFromIOThread → processClientsFromIOThread
7. 主线程执行命令（processPendingCommandAndInputBuffer）
```

### 5.3 发送响应流程

**Redis 7.0**：
```
主线程执行命令 → 把客户端放入 clients_pending_write
→ 下一个 beforeSleep：主线程分发给 IO 线程
→ IO 线程调用 writeToClient
→ 主线程忙等完成
→ 主线程安装 write handler（如果还有未发完的数据）
```

**Redis 8.0**（`iothread.c:580`，`processClientsFromMainThread`）：
```c
/* IO 线程接收主线程还回来的客户端后 */
if (clientHasPendingReplies(c)) {
    writeToClient(c, 0);  /* ★ IO 线程直接发送响应 */
    if (clientHasPendingReplies(c)) {
        /* ★ 还有未发完的数据，在 IO 线程的事件循环中安装 write handler */
        connSetWriteHandler(c->conn, sendReplyToClient);
    }
}
```

**关键区别**：
- 7.0：write handler 安装在主线程的 epoll 中
- 8.0：write handler 安装在 IO 线程的 epoll 中，IO 线程自主处理后续写入

---

## 六、线程同步机制对比

### 6.1 7.0 的同步：原子计数器 + mutex

```
启动 IO 线程：
  主线程 pthread_mutex_unlock(io_threads_mutex[j]) → IO 线程从 mutex_lock 中醒来

停止 IO 线程：
  主线程 pthread_mutex_lock(io_threads_mutex[j]) → IO 线程在 mutex_lock 处阻塞

分发任务：
  主线程 setIOPendingCount(j, count) → IO 线程自旋检测到 count > 0 开始工作

等待完成：
  主线程 while(getIOPendingCount(j) != 0) {} → 忙等（CPU 浪费！）
```

**问题**：
1. mutex 被滥用为信号量，语义混乱
2. 主线程忙等（busy-wait）浪费 CPU
3. 全局 `io_threads_op` 不是原子变量（源码 TODO 注释）

### 6.2 8.0 的同步：eventfd + 原子状态机

**通知机制**（`eventnotifier.c`）：

```c
int triggerEventNotifier(struct eventNotifier *en) {
#ifdef HAVE_EVENT_FD
    uint64_t u = 1;
    return write(en->efd, &u, sizeof(uint64_t)); /* ★ 写 eventfd，触发 epoll 事件 */
#else
    char buf[1] = {0};
    return write(en->pipefd[1], buf, 1);         /* 写 pipe */
#endif
}
```

**暂停/恢复机制**（`iothread.c:220`）：

```c
/* 主线程调用 pauseIOThread(id)：
 * 1. 设置 IOThreads[id].paused = IO_THREAD_PAUSING
 * 2. 触发 eventfd 唤醒 IO 线程
 * 3. 忙等直到 paused == IO_THREAD_PAUSED */

/* IO 线程在 IOThreadBeforeSleep 中调用 handlePauseAndResume：
 * 1. 检测到 paused == IO_THREAD_PAUSING
 * 2. 设置 paused = IO_THREAD_PAUSED（通知主线程：我已暂停）
 * 3. 自旋等待 paused == IO_THREAD_RESUMING
 * 4. 设置 paused = IO_THREAD_UNPAUSED（通知主线程：我已恢复）*/

void handlePauseAndResume(IOThread *t) {
    int paused;
    atomicGetWithSync(t->paused, paused);
    if (paused == IO_THREAD_PAUSING) {
        atomicSetWithSync(t->paused, IO_THREAD_PAUSED);   /* 告诉主线程：我暂停了 */
        while (paused != IO_THREAD_RESUMING) {
            atomicGetWithSync(t->paused, paused);          /* 等待主线程恢复信号 */
        }
        atomicSetWithSync(t->paused, IO_THREAD_UNPAUSED); /* 告诉主线程：我恢复了 */
    }
}
```

**暂停状态机**：

```
IO_THREAD_UNPAUSED (0)
    │ 主线程设置 PAUSING + 触发 eventfd
    ▼
IO_THREAD_PAUSING (1)
    │ IO 线程在 BeforeSleep 检测到，设置 PAUSED
    ▼
IO_THREAD_PAUSED (2)  ← 主线程忙等到这里，然后做安全操作
    │ 主线程操作完成，设置 RESUMING
    ▼
IO_THREAD_RESUMING (3)
    │ IO 线程检测到，设置 UNPAUSED
    ▼
IO_THREAD_UNPAUSED (0)
```

**为什么需要 pause/resume？**

主线程有时需要直接操作 IO 线程管理的客户端（如修改事件处理器、调整事件循环大小），这些操作不是线程安全的。通过 pause/resume 确保 IO 线程在安全点（`BeforeSleep`）暂停，主线程完成操作后再恢复。

### 6.3 running 标志的 TOCTOU 防护

**`iothread.c:637`**（`unstable`）：

```c
if (!dont_sleep) {
    atomicSetWithSync(t->running, 0); /* 设置 running=0，表示即将睡眠 */

    /* ★ 关键：设置 running=0 之后，再次检查是否有新客户端
     * 防止以下竞态：
     *   T1: 主线程检查 running=1，决定不发通知，直接把客户端放入列表
     *   T2: IO 线程设置 running=0，进入睡眠
     *   结果：客户端在列表中，但 IO 线程睡着了，没人处理！
     * 解决：设置 running=0 后再检查一次，如果有新客户端就不睡眠 */
    processClientsFromMainThread(t);
}
```

---

## 七、客户端生命周期对比

### 7.1 7.0 客户端生命周期

```
accept → 主线程 epoll 管理 → 每次 beforeSleep 临时借给 IO 线程 → IO 线程处理完归还
                                                                    ↑
                                                              客户端始终属于主线程
```

### 7.2 8.0 客户端生命周期

```
accept（主线程）
    │
    ▼ assignClientToIOThread（负载均衡选择 IO 线程）
    │
    ▼ 迁移到 IO 线程（connRebindEventLoop + connSetReadHandler）
    │
    ▼ IO 线程自主处理读写事件
    │
    ├── 读到完整命令 → enqueuePendingClientsToMainThread → 主线程执行命令
    │                                                          │
    │                                                          ▼ 执行完毕
    │                                                    processClientsFromMainThread
    │                                                          │
    │                                                          ▼ 还给 IO 线程
    │                                                    connRebindEventLoop(t->el)
    │
    ├── 需要 cron 处理 → CLIENT_IO_PENDING_CRON → 主线程处理后还给 IO 线程
    │
    └── 需要关闭 → CLIENT_IO_CLOSE_ASAP → 主线程 freeClient
```

### 7.3 哪些客户端必须由主线程处理？

**`iothread.c:145`**（`unstable`）：

```c
int isClientMustHandledByMainThread(client *c) {
    if (c->flags & (CLIENT_CLOSE_ASAP |  /* 即将关闭 */
                    CLIENT_MASTER |       /* 主从复制的 master 连接 */
                    CLIENT_SLAVE |        /* 副本客户端 */
                    CLIENT_PUBSUB |       /* 发布订阅客户端 */
                    CLIENT_MONITOR |      /* MONITOR 命令客户端 */
                    CLIENT_BLOCKED |      /* 阻塞中的客户端（BLPOP 等）*/
                    CLIENT_UNBLOCKED |    /* 刚解除阻塞的客户端 */
                    CLIENT_TRACKING |     /* 客户端缓存追踪 */
                    CLIENT_LUA_DEBUG |    /* Lua 调试 */
                    CLIENT_LUA_DEBUG_SYNC))
    {
        return 1;
    }
    return 0;
}
```

**为什么这些客户端必须在主线程？**
- `CLIENT_SLAVE`：复制缓冲区是全局共享的，IO 线程访问会有数据竞争
- `CLIENT_BLOCKED`：解除阻塞时主线程会直接写入响应
- `CLIENT_TRACKING`：key 失效通知由主线程发送

---

## 八、架构关系图

### 8.1 Redis 7.0 IO 线程架构

```mermaid
graph TD
    subgraph 主线程
        MT[主线程 aeEventLoop]
        MT --> EPOLL[epoll\n所有客户端fd]
        MT --> BS[beforeSleep]
        BS --> FO[Fan-out\n分发到 io_threads_list]
        BS --> FI[Fan-in\n忙等 pending_count=0]
    end

    subgraph IO线程1
        IT1[IOThreadMain\nwhile 1 自旋]
        IT1 --> R1[readQueryFromClient\n或 writeToClient]
        R1 --> PC1[setIOPendingCount=0]
    end

    subgraph IO线程2
        IT2[IOThreadMain\nwhile 1 自旋]
        IT2 --> R2[readQueryFromClient\n或 writeToClient]
        R2 --> PC2[setIOPendingCount=0]
    end

    FO -->|setIOPendingCount=N| IT1
    FO -->|setIOPendingCount=M| IT2
    PC1 -->|原子计数器| FI
    PC2 -->|原子计数器| FI

    style MT fill:#f9f,stroke:#333
    style IT1 fill:#bbf,stroke:#333
    style IT2 fill:#bbf,stroke:#333
```

### 8.2 Redis 8.0 IO 线程架构

```mermaid
graph TD
    subgraph 主线程
        MT[主线程 aeEventLoop]
        MT --> ACCEPT[accept\n新连接]
        MT --> NOTIF1[notifier-1 fd\nhandleClientsFromIOThread]
        MT --> NOTIF2[notifier-2 fd\nhandleClientsFromIOThread]
        MT --> TIMER[serverCron]
        ACCEPT -->|assignClientToIOThread| ASSIGN[负载均衡分配]
    end

    subgraph IO线程1 aeEventLoop
        IT1[IOThread 1\naeMain]
        IT1 --> EPOLL1[epoll\nclient-A fd\nclient-B fd]
        IT1 --> NOTIF_IN1[notifier fd\nhandleClientsFromMainThread]
        IT1 --> TIMER1[IOThreadCron\n定时器]
        EPOLL1 -->|读事件| READ1[readQueryFromClient]
        READ1 -->|完整命令| ENQUEUE1[enqueuePendingClientsToMainThread]
        ENQUEUE1 -->|triggerEventNotifier| NOTIF1
    end

    subgraph IO线程2 aeEventLoop
        IT2[IOThread 2\naeMain]
        IT2 --> EPOLL2[epoll\nclient-C fd\nclient-D fd]
        IT2 --> NOTIF_IN2[notifier fd\nhandleClientsFromMainThread]
        EPOLL2 -->|读事件| READ2[readQueryFromClient]
        READ2 -->|完整命令| ENQUEUE2[enqueuePendingClientsToMainThread]
        ENQUEUE2 -->|triggerEventNotifier| NOTIF2
    end

    ASSIGN -->|triggerEventNotifier| NOTIF_IN1
    NOTIF1 -->|processClientsFromIOThread\n执行命令| MT
    MT -->|sendPendingClientsToIOThreads\n还给IO线程| NOTIF_IN1

    style MT fill:#f9f,stroke:#333
    style IT1 fill:#bbf,stroke:#333
    style IT2 fill:#bbf,stroke:#333
```

### 8.3 数据结构关系图

```mermaid
classDiagram
    class IOThread {
        +uint8_t id
        +pthread_t tid
        +redisAtomic int paused
        +redisAtomic int running
        +aeEventLoop *el
        +list *pending_clients
        +list *processing_clients
        +eventNotifier *pending_clients_notifier
        +pthread_mutex_t pending_clients_mutex
        +list *pending_clients_to_main_thread
        +list *clients
    }

    class eventNotifier {
        +int efd (Linux eventfd)
        +int pipefd[2] (其他平台)
        +triggerEventNotifier()
        +handleEventNotifier()
    }

    class client {
        +uint8_t tid (归属IO线程)
        +uint8_t running_tid (当前运行线程)
        +uint8_t io_flags
        +listNode *io_thread_client_list_node
        +connection *conn
    }

    class aeEventLoop {
        +aeFileEvent *events
        +aeFiredEvent *fired
        +aeBeforeSleepProc *beforesleep
        +aeAfterSleepProc *aftersleep
        +void *privdata[4]
    }

    IOThread --> aeEventLoop : el
    IOThread --> eventNotifier : pending_clients_notifier
    IOThread --> client : clients list
    aeEventLoop --> client : fd注册
    client --> IOThread : tid/running_tid
```

---

## 九、总结

### 9.1 核心差异一览

| 维度 | Redis 7.0 | Redis 8.0 | 本质区别 |
|------|-----------|-----------|---------|
| **IO 线程角色** | 工具人（被主线程驱动）| 独立工作者（自主事件循环）| 主动 vs 被动 |
| **事件循环** | 无，`while(1)` 自旋 | 独立 `aeEventLoop`（`aeMain`）| 有无自主性 |
| **客户端归属** | 始终属于主线程 | 永久绑定到 IO 线程 | 临时借用 vs 长期归属 |
| **客户端分配** | 每次 beforeSleep 轮询分配 | 连接时一次性分配（负载均衡）| 动态 vs 静态 |
| **线程通信** | 原子计数器（忙等）| eventfd/pipe（epoll 驱动）| 轮询 vs 事件驱动 |
| **主线程等待** | 忙等（busy-wait）| 无需等待（事件驱动）| CPU 浪费 vs 高效 |
| **启停机制** | mutex 锁/解锁（语义滥用）| 原子状态机（4状态）| 粗糙 vs 精确 |
| **线程安全** | 全局 `io_threads_op` 非原子（TODO）| `io_flags` + `running_tid` 精确控制 | 有缺陷 vs 严谨 |
| **cache 优化** | 无 | `CACHE_LINE_SIZE` 对齐 | 无 vs 有 |
| **定时任务** | 无 | `IOThreadCron`（定期交还长时间客户端）| 无 vs 有 |
| **内存预取** | 无 | `prefetchIOThreadCommands`（批量预取）| 无 vs 有 |

### 9.2 算法层面

**7.0 的 Fan-out/Fan-in 模式**：
- 优点：实现简单，主线程完全掌控
- 缺点：主线程忙等浪费 CPU；全局操作模式限制并发；客户端每次重新分配

**8.0 的独立事件循环模式**：
- 优点：IO 线程真正并行；主线程不需要等待；客户端固定绑定减少迁移开销
- 代价：实现复杂（多个 pending 列表、pause/resume 状态机、TOCTOU 防护）

### 9.3 一句话总结

> **Redis 7.0 的 IO 线程是"临时工"——主线程每次批量分发任务，等它们做完再收回；  
> Redis 8.0 的 IO 线程是"正式员工"——每人有自己的事件循环，客户端长期归属，主线程只在执行命令时临时借用。**
