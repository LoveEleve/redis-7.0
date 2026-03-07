# Redis ae 事件循环手写笔记

> 这不是教程，是我自己啃 Redis ae 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从0开始——为什么 Redis 不用多线程？

### 我最开始的困惑

我第一次听说 Redis 是单线程的时候，第一反应是：

> **这不是在浪费 CPU 吗？现在服务器都是多核的，单线程只用一个核，其他核全闲着？**

这个问题困扰了我很久，直到我真正去测量了一下 Redis 的性能瓶颈在哪里。

### 测量一下：Redis 的时间花在哪里？

我用 strace 跑了一下 Redis 处理一个 GET 请求的系统调用：

```bash
$ strace -p $(pidof redis-server) -e trace=read,write,epoll_wait -T 2>&1 | head -20

epoll_wait(5, [{EPOLLIN, {u32=8, u64=8}}], 10128, 100) = 1  <0.000023>
read(8, "*2\r\n$3\r\nGET\r\n$5\r\nhello\r\n", 16384) = 24  <0.000008>
write(8, "$5\r\nworld\r\n", 11) = 11  <0.000006>
```

时间分布：
- `epoll_wait`：23μs（等待网络数据到达）
- `read`：8μs（从 socket 读数据）
- 内存查找（dictFind）：< 1μs（不在 strace 里，但可以估算）
- `write`：6μs（发送响应）

**结论**：Redis 处理一个请求，90% 以上的时间花在网络 I/O 上，内存操作只占不到 10%。

这意味着：**Redis 的瓶颈是网络 I/O，不是 CPU 计算**。

### 那多线程有什么问题？

我想了一下，如果 Redis 用多线程：

**问题1：锁竞争**

多个线程同时操作同一个 key，必须加锁。锁竞争的开销可能比操作本身还大：

```
单线程 GET：内存查找 ~100ns
多线程 GET：内存查找 ~100ns + 锁获取/释放 ~200ns + 可能的等待
```

**问题2：上下文切换**

线程切换需要保存/恢复寄存器、刷新 TLB，每次约 1~10μs。如果有 10000 个并发连接，每个连接一个线程，光是线程切换就能把 CPU 吃满。

**问题3：内存开销**

每个线程需要约 1MB 的栈空间。10000 个连接 = 10GB 内存，光是线程栈就把内存用完了。

### 那怎么用单线程处理 10000 个连接？

这就是 **I/O 多路复用**的核心思路：

```
朴素方案（多线程）：
  10000 个连接 → 10000 个线程 → 每个线程阻塞在 read() 等待数据
  问题：10000 个线程，内存和切换开销巨大

I/O 多路复用方案：
  10000 个连接 → 1 个线程 → 用 epoll 监听所有 fd
  哪个 fd 有数据就处理哪个，没数据就等着
```

```
epoll_wait([fd1, fd2, ..., fd10000], timeout=100ms)
→ 返回：[fd3, fd7, fd1024]（这三个有数据可读）
→ 依次处理 fd3、fd7、fd1024
→ 再次调用 epoll_wait 等待
```

这就是 Redis 的核心模型：**单线程 + epoll = Reactor 模式**。

### 整体架构图

```mermaid
flowchart TB
    subgraph "Redis 主线程（单线程）"
        A["aeMain 主循环"] --> B["beforesleep\n处理待写客户端"]
        B --> C["epoll_wait\n等待 I/O 就绪"]
        C --> D["处理文件事件\n调用读/写回调"]
        D --> E["processTimeEvents\n处理定时器（serverCron）"]
        E --> A
    end

    subgraph "内核"
        F["epoll 实例\n监听所有 fd"]
    end

    subgraph "客户端连接"
        G["fd=5 客户端A"]
        H["fd=6 客户端B"]
        I["fd=7 客户端C"]
        J["...fd=10000"]
    end

    C <-->|"epoll_wait/epoll_ctl"| F
    F -.->|"fd 就绪通知"| C
    G & H & I & J -->|"TCP 连接"| F
```

**三个核心问题**，后面几天我会逐一搞清楚：

1. **数据结构**：ae 框架用什么结构管理所有 fd 和回调？（第一天）
2. **主循环**：`aeProcessEvents` 一次循环做什么？（第二天）
3. **定时器**：`serverCron` 怎么被准时触发？（第三天）

---

## 第一天：数据结构——我以为是哈希表，结果是数组

### 我的第一个问题

ae 框架需要管理 10000 个 fd，每个 fd 对应一个读/写回调。

我的第一反应：用哈希表，key=fd，value=回调函数。

然后我去看源码，发现完全不是这样：

```c
// ae.h:95
typedef struct aeEventLoop {
    aeFileEvent *events;  /* 文件事件数组，下标 = fd 号 */
    // ...
} aeEventLoop;
```

**数组！下标就是 fd 号！**

我当时愣了一下。然后想了想，这其实比哈希表更好：

```
哈希表查找：hash(fd) → 找到 bucket → 遍历链表 → O(1) 均摊，但有常数开销
数组查找：events[fd] → 直接取值 → O(1)，零开销

fd 是整数，最大值 = maxclients + 128（通常 10128）
数组大小 = 10128 * sizeof(aeFileEvent) = 10128 * 32 ≈ 320KB
用 320KB 换来 O(1) 的零开销查找，完全值得
```

### 先推导，再看源码

既然要管理所有 fd 的事件，我们需要什么？

```
推导过程：
  需要存每个 fd 的读/写回调 → events[fd] 数组
  需要知道 epoll_wait 返回了哪些就绪 fd → fired[] 数组（预分配，避免每次 malloc）
  需要定时器 → 链表（定时器极少，链表够用）
  需要封装 epoll/kqueue/select 的差异 → apidata 指针
  需要控制循环 → stop 标志
  需要在 epoll_wait 前后做一些事 → beforesleep/aftersleep 回调
```

现在看源码验证：

```c
// ae.h:95
// 解决什么问题：事件循环的顶层容器，管理所有文件事件和时间事件
typedef struct aeEventLoop {
    int maxfd;                  /* ★ 当前注册的最大 fd 号（遍历 events 数组的上界） */
    int setsize;                /* ★ events/fired 数组的大小（= maxclients + 128） */

    long long timeEventNextId;  /* ★ 下一个时间事件的 ID（单调递增，防止重复处理） */

    aeFileEvent *events;        /* ★ 核心：文件事件数组，下标 = fd 号，O(1) 查找
                                 *   大小 = setsize，启动时预分配，不会动态扩容 */
    aeFiredEvent *fired;        /* ★ epoll_wait 返回的就绪事件列表
                                 *   大小 = setsize，预分配，避免每次 epoll_wait 后 malloc */

    aeTimeEvent *timeEventHead; /* ★ 时间事件链表头（定时器）
                                 *   为什么用链表而不是堆？
                                 *   Redis 定时器极少（通常只有 serverCron 一个）
                                 *   链表 O(N) 遍历开销可忽略，堆反而增加复杂度 */

    int stop;                   /* ★ 停止标志：1 = 退出主循环 */
    void *apidata;              /* ★ 平台相关数据（epoll fd + 就绪数组）
                                 *   封装平台差异：Linux 用 epoll，macOS 用 kqueue，其他用 select */

    aeBeforeSleepProc *beforesleep; /* ★ 每次 epoll_wait 前的回调
                                     *   用途：处理待写客户端、AOF flush、IO 线程同步 */
    aeBeforeSleepProc *aftersleep;  /* ★ 每次 epoll_wait 后的回调
                                     *   用途：IO 线程模式下等待 IO 线程完成读取 */
    int flags;
} aeEventLoop;
```

### 我卡住的地方：`fired[]` 和 `events[]` 的关系

我最开始没搞清楚 `fired[]` 和 `events[]` 的关系，以为它们是同一个东西。

后来我画了一张图才搞明白：

```
events[] 数组（静态，启动时分配）：
  events[0] = {mask=0, rfileProc=NULL, ...}  ← fd=0 未注册
  events[1] = {mask=0, rfileProc=NULL, ...}  ← fd=1 未注册
  events[5] = {mask=AE_READABLE, rfileProc=acceptTcpHandler, ...}  ← 监听 fd
  events[8] = {mask=AE_READABLE, rfileProc=readQueryFromClient, ...}  ← 客户端 fd
  ...

fired[] 数组（动态，每次 epoll_wait 后填充）：
  fired[0] = {fd=8, mask=AE_READABLE}  ← 这次 epoll_wait 返回的就绪 fd
  fired[1] = {fd=12, mask=AE_READABLE}
  ...（只有 numevents 个有效）
```

**关系**：`fired[j].fd` 是就绪的 fd，用它去查 `events[fired[j].fd]` 得到回调函数。

### 文件事件：每个 fd 注册什么？

```c
// ae.h:56
// 解决什么问题：存储一个 fd 的读/写回调函数
typedef struct aeFileEvent {
    int mask;                   /* ★ 监听的事件类型：AE_READABLE(1) | AE_WRITABLE(2)
                                 *   mask = 0 表示该 fd 未注册（events 数组初始化为全 0）
                                 *   AE_BARRIER(4)：特殊标志，强制先写后读（AOF always 模式用）*/
    aeFileProc *rfileProc;      /* ★ 可读回调：有数据到达时调用
                                 *   监听 fd：acceptTcpHandler（接受新连接）
                                 *   客户端 fd：readQueryFromClient（读取命令）*/
    aeFileProc *wfileProc;      /* ★ 可写回调：socket 缓冲区可写时调用
                                 *   通常是 sendReplyToClient（发送响应）
                                 *   只在有待写数据时注册，发完就取消注册 */
    void *clientData;           /* ★ 回调的用户数据（通常是 client* 指针） */
} aeFileEvent;
```

### 整体数据结构关系图

```mermaid
classDiagram
    class aeEventLoop {
        +int maxfd
        +int setsize
        +aeFileEvent* events 数组[fd]→回调
        +aeFiredEvent* fired epoll就绪列表
        +aeTimeEvent* timeEventHead 定时器链表
        +void* apidata epoll封装
        +int stop
        +beforesleep()
        +aftersleep()
    }

    class aeFileEvent {
        +int mask READABLE/WRITABLE/BARRIER
        +rfileProc() 读回调
        +wfileProc() 写回调
        +void* clientData
    }

    class aeFiredEvent {
        +int fd 就绪的fd
        +int mask 就绪的事件类型
    }

    class aeTimeEvent {
        +long long id
        +monotime when 到期时间
        +aeTimeProc* timeProc 回调
        +aeTimeEvent* next 链表
        +aeTimeEvent* prev
    }

    class aeApiState {
        +int epfd epoll实例fd
        +epoll_event* events epoll就绪数组
    }

    aeEventLoop "1" --> "N" aeFileEvent : events[fd]数组
    aeEventLoop "1" --> "N" aeFiredEvent : fired[]数组
    aeEventLoop "1" --> "N" aeTimeEvent : 链表
    aeEventLoop "1" --> "1" aeApiState : apidata
```

---

## 第二天：主循环——我以为 epoll_wait 是核心，结果 beforesleep 才是关键

### 我的误解

我最开始以为 `aeProcessEvents` 的核心就是 `epoll_wait`——等待 fd 就绪，然后调用回调。

然后我去看 `beforesleep` 的实现，发现它做的事情比我想象的多得多：

```c
// server.c（beforeSleep 的实现，简化）
void beforeSleep(struct aeEventLoop *eventLoop) {
    // 1. 处理待写客户端（把响应数据写入 socket）
    handleClientsWithPendingWritesUsingThreads();
    // 2. AOF flush（如果配置了 always 模式）
    flushAppendOnlyFile(0);
    // 3. 处理 IO 线程完成的任务
    // 4. 处理 cluster 消息
    // ...
}
```

**我的顿悟**：`beforesleep` 才是 Redis 处理"上一轮积累的工作"的地方。`epoll_wait` 只是等待新事件，真正的"发送响应"是在 `beforesleep` 里做的。

这个设计很聪明：把"发送响应"放在 `beforesleep`（下一轮循环开始前），而不是在读取命令的回调里立刻发送，可以把多个客户端的响应批量发送，减少系统调用次数。

### 源码：`aeProcessEvents()`（`ae.c:357`）

```c
// ae.c:357
// 解决什么问题：一次事件循环，处理所有就绪的文件事件和到期的时间事件
int aeProcessEvents(aeEventLoop *eventLoop, int flags) {
    int processed = 0, numevents;

    if (!(flags & AE_TIME_EVENTS) && !(flags & AE_FILE_EVENTS)) return 0;

    /* ★ Phase 1: beforesleep 回调
     *   在 epoll_wait 之前执行，处理上一轮积累的待写数据
     *   为什么在 epoll_wait 之前？
     *   因为发送响应不需要等待新事件，可以立刻做
     *   而且批量发送比每次读完命令立刻发送更高效 */
    if (eventLoop->beforesleep != NULL && flags & AE_CALL_BEFORE_SLEEP)
        eventLoop->beforesleep(eventLoop);

    /* ★ 计算 epoll_wait 的超时时间
     *   目标：不超过最近定时器的到期时间，确保定时器准时触发
     *   如果 serverCron 还有 80ms 到期，epoll_wait 最多等 80ms */
    long long usUntilTimer = -1;
    if (flags & AE_TIME_EVENTS && !(flags & AE_DONT_WAIT))
        usUntilTimer = usUntilEarliestTimer(eventLoop);

    struct timeval tv, *tvp = NULL;
    if (usUntilTimer >= 0) {
        tv.tv_sec = usUntilTimer / 1000000;
        tv.tv_usec = usUntilTimer % 1000000;
        tvp = &tv;
    } else if (flags & AE_DONT_WAIT) {
        /* ★ AE_DONT_WAIT：不阻塞，立即返回（非阻塞轮询模式） */
        tv.tv_sec = tv.tv_usec = 0;
        tvp = &tv;
    }
    /* ★ tvp == NULL：无限等待（没有定时器时，一直等到有 fd 就绪） */

    /* ★ Phase 2: epoll_wait（核心阻塞点）
     *   将就绪事件写入 eventLoop->fired[] */
    numevents = aeApiPoll(eventLoop, tvp);

    /* ★ Phase 2.5: aftersleep 回调（epoll_wait 返回后立即执行）
     *   IO 线程模式：主线程从 epoll_wait 醒来后，先等 IO 线程完成读取
     *   普通模式：这个回调通常是空的 */
    if (eventLoop->aftersleep != NULL && flags & AE_CALL_AFTER_SLEEP)
        eventLoop->aftersleep(eventLoop);

    /* ★ Phase 3: 处理文件事件
     *   遍历 fired[] 列表，调用每个就绪 fd 的回调 */
    for (int j = 0; j < numevents; j++) {
        int fd = eventLoop->fired[j].fd;
        int mask = eventLoop->fired[j].mask;
        aeFileEvent *fe = &eventLoop->events[fd];  /* ★ O(1) 查找：数组下标 = fd */

        /* ★ 先读后写（默认）：读取请求 → 处理 → 写入响应缓冲区
         *   AE_BARRIER 标志：强制先写后读（AOF always 模式）
         *   为什么 AOF always 需要先写后读？
         *   先把上一个命令的响应发出去，再读下一个命令
         *   确保客户端收到响应时，AOF 已经落盘 */
        int fired_count = 0;
        int invert = fe->mask & AE_BARRIER;

        if (!invert && fe->mask & mask & AE_READABLE) {
            fe->rfileProc(eventLoop, fd, fe->clientData, mask);
            fired_count++;
            fe = &eventLoop->events[fd];  /* ★ 回调可能修改 events，重新获取 */
        }
        if (fe->mask & mask & AE_WRITABLE) {
            if (!fired_count || fe->wfileProc != fe->rfileProc) {
                fe->wfileProc(eventLoop, fd, fe->clientData, mask);
                fired_count++;
            }
        }
        if (invert) {
            fe = &eventLoop->events[fd];
            if ((fe->mask & mask & AE_READABLE) &&
                (!fired_count || fe->wfileProc != fe->rfileProc))
            {
                fe->rfileProc(eventLoop, fd, fe->clientData, mask);
                fired_count++;
            }
        }
        processed++;
    }

    /* ★ Phase 4: 处理时间事件（定时器） */
    if (flags & AE_TIME_EVENTS)
        processed += processTimeEvents(eventLoop);

    return processed;
}
```

### epoll 封装：`aeApiPoll()`（`ae_epoll.c:108`）

我去看 `aeApiPoll` 的实现，发现它只是对 `epoll_wait` 的薄封装：

```c
// ae_epoll.c:108
// 解决什么问题：调用 epoll_wait，将就绪事件转换为 ae 框架的 fired[] 格式
static int aeApiPoll(aeEventLoop *eventLoop, struct timeval *tvp) {
    aeApiState *state = eventLoop->apidata;
    int retval, numevents = 0;

    /* ★ 调用 epoll_wait：阻塞等待，直到有 fd 就绪或超时
     *   超时时间转换：timeval（秒+微秒）→ 毫秒（epoll_wait 的单位）
     *   tvp == NULL → -1（无限等待） */
    retval = epoll_wait(state->epfd, state->events, eventLoop->setsize,
                        tvp ? (tvp->tv_sec*1000 + (tvp->tv_usec+999)/1000) : -1);

    if (retval > 0) {
        numevents = retval;
        for (int j = 0; j < numevents; j++) {
            int mask = 0;
            struct epoll_event *e = state->events + j;

            /* ★ 将 epoll 的事件类型转换为 ae 的 mask
             *   EPOLLERR/EPOLLHUP：同时标记为可读可写，让上层回调处理错误 */
            if (e->events & EPOLLIN)  mask |= AE_READABLE;
            if (e->events & EPOLLOUT) mask |= AE_WRITABLE;
            if (e->events & EPOLLERR) mask |= AE_READABLE | AE_WRITABLE;
            if (e->events & EPOLLHUP) mask |= AE_READABLE | AE_WRITABLE;

            /* ★ 写入 fired[] 列表，供 aeProcessEvents 遍历 */
            eventLoop->fired[j].fd = e->data.fd;
            eventLoop->fired[j].mask = mask;
        }
    } else if (retval == -1 && errno != EINTR) {
        /* ★ EINTR：被信号中断，正常情况（比如收到 SIGTERM），忽略 */
        panic("aeApiPoll: epoll_wait, %s", strerror(errno));
    }
    return numevents;
}
```

**我注意到的细节**：`state->events` 和 `eventLoop->fired[]` 是两个不同的数组。

- `state->events`：epoll 内核填充的原始就绪事件（`struct epoll_event`，包含 epoll 特有的字段）
- `eventLoop->fired[]`：ae 框架自己的格式（只有 fd 和 mask）

这个转换层让 ae 框架完全屏蔽了 epoll 的细节，如果要支持 kqueue（macOS），只需要换一个 `aeApiPoll` 实现。

---

## 第三天：定时器——我以为是精确的，结果是"尽力而为"

### 我踩的坑

我在测试环境里设置了 `hz=10`（serverCron 每 100ms 执行一次），然后用脚本测量实际执行间隔：

```bash
$ redis-cli DEBUG SLEEP 0.05  # 让 Redis 睡 50ms
```

我发现 serverCron 的实际执行间隔有时候是 100ms，有时候是 150ms，有时候是 200ms。

我以为是 bug，去看代码，才发现这是设计：**定时器是"尽力而为"的，不是精确的**。

### 为什么定时器不精确？

`epoll_wait` 的超时时间是根据最近定时器的剩余时间计算的：

```
serverCron 还有 80ms 到期 → epoll_wait 超时 = 80ms
```

但如果在这 80ms 内来了大量客户端请求，`epoll_wait` 立刻返回，处理完所有请求可能花了 50ms，然后再次调用 `epoll_wait`，这时 serverCron 还有 30ms 到期，`epoll_wait` 超时 = 30ms...

如果客户端请求处理时间超过了 100ms（比如一个慢命令），serverCron 就会延迟执行。

**这是 Redis 单线程的代价**：慢命令会影响定时器精度。

### 源码：`processTimeEvents()`（`ae.c:295`）

```c
// ae.c:295
// 解决什么问题：遍历定时器链表，执行所有到期的定时器回调
static int processTimeEvents(aeEventLoop *eventLoop) {
    int processed = 0;
    aeTimeEvent *te;
    long long maxId;

    te = eventLoop->timeEventHead;
    maxId = eventLoop->timeEventNextId - 1;
    monotime now = getMonotonicUs();  /* ★ 使用单调时钟！不用 gettimeofday */

    while (te) {
        long long id;

        /* ★ 删除标记：id = AE_DELETED_EVENT_ID 的定时器需要从链表中移除
         *   为什么不直接删除？
         *   定时器回调中可能会删除其他定时器，直接删除会破坏链表遍历
         *   所以先标记，等遍历到时再真正删除 */
        if (te->id == AE_DELETED_EVENT_ID) {
            aeTimeEvent *next = te->next;
            if (te->prev) te->prev->next = te->next;
            else eventLoop->timeEventHead = te->next;
            if (te->next) te->next->prev = te->prev;
            if (te->finalizerProc) te->finalizerProc(eventLoop, te->clientData);
            zfree(te);
            te = next;
            continue;
        }

        /* ★ 跳过本轮新创建的定时器（id > maxId）
         *   防止定时器回调中创建新定时器导致无限循环
         *   maxId 在循环开始前记录，本轮只处理 id <= maxId 的定时器 */
        if (te->id > maxId) {
            te = te->next;
            continue;
        }

        /* ★ 检查是否到期 */
        if (te->when <= now) {
            id = te->id;
            te->refcount++;
            /* ★ 调用定时器回调（如 serverCron）
             *   返回值：下次触发的间隔毫秒数，AE_NOMORE(-1) = 删除这个定时器 */
            int retval = te->timeProc(eventLoop, id, te->clientData);
            te->refcount--;
            processed++;

            if (retval != AE_NOMORE) {
                /* ★ 周期性定时器：更新下次触发时间
                 *   serverCron 返回 1000/server.hz（毫秒），实现周期触发
                 *   hz=10 → 返回 100ms → 下次触发时间 = now + 100ms */
                te->when = now + retval * 1000;
            } else {
                /* ★ 一次性定时器：标记为删除（下次遍历时真正删除） */
                te->id = AE_DELETED_EVENT_ID;
            }
        }
        te = te->next;
    }
    return processed;
}
```

### 我真正搞懂的地方：为什么用单调时钟？

我第一次看到 `getMonotonicUs()` 时，不知道为什么不用 `gettimeofday()`。

然后我想了一个场景：

```
凌晨 3 点，NTP 同步，系统时间往前跳了 1 小时
→ gettimeofday() 返回的时间突然变小了 1 小时
→ 所有定时器的 when 字段（存的是未来时间）都变成了"1 小时后"
→ 所有定时器立刻到期！
→ serverCron 被疯狂调用，Redis 卡死
```

单调时钟（`CLOCK_MONOTONIC`）只会单调递增，不受 NTP 调整影响。这是一个很小但很重要的细节。

---

## 第四天：一个完整的 GET 请求时间线

学完这些之后，我自己走了一遍 `GET mykey` 的完整流程，把所有知识点串起来：

```mermaid
sequenceDiagram
    participant C as 客户端
    participant E as aeMain 主循环
    participant B as beforesleep
    participant P as epoll_wait
    participant R as readQueryFromClient
    participant S as serverCron

    Note over E: T=0ms，进入主循环

    E->>B: beforesleep()
    Note over B: 处理上一轮待写客户端（发送响应）
    Note over B: AOF flush（如果需要）

    E->>P: epoll_wait(timeout=80ms)
    Note over P: 阻塞等待...

    C->>P: 发送 "GET mykey\r\n"
    Note over P: fd=8 变为可读，立即返回
    P-->>E: fired[0]={fd=8, mask=AE_READABLE}

    E->>R: events[8].rfileProc(fd=8)
    Note over R: read(8, buf) 读取命令
    Note over R: processCommand → lookupKeyRead
    Note over R: dictFind(db->dict, "mykey") → O(1)
    Note over R: addReply：把 "$5\r\nworld\r\n" 写入 client->buf
    Note over R: 注册 fd=8 的 AE_WRITABLE（下次循环发送）

    Note over E: processTimeEvents：serverCron 还没到期，跳过

    Note over E: 回到循环顶部

    E->>B: beforesleep()
    Note over B: handleClientsWithPendingWritesUsingThreads
    Note over B: 发现 fd=8 有待写数据
    Note over B: write(8, "$5\r\nworld\r\n") 发送响应
    Note over B: 取消 fd=8 的 AE_WRITABLE 注册

    C-->>C: 收到响应 "world"

    E->>P: epoll_wait(timeout=20ms)
    Note over P: 等待...

    Note over P: 20ms 后超时（serverCron 到期）
    P-->>E: numevents=0

    E->>S: processTimeEvents → serverCron()
    Note over S: 清理过期 key、检查持久化、更新统计...
    Note over S: 返回 100ms，更新下次触发时间
```

**关键细节**：响应不是在 `readQueryFromClient` 里发送的，而是在下一轮循环的 `beforesleep` 里发送的。这个"延迟发送"的设计让 Redis 可以批量处理多个客户端的响应，减少系统调用次数。

---

## 第五天：我没想到的细节

### 细节1：`AE_BARRIER` 标志——先写后读

我在看 `aeProcessEvents` 的时候，发现有个 `AE_BARRIER` 标志，强制先处理写事件再处理读事件。

我当时不理解为什么需要这个。

后来看了 AOF always 模式的代码，才明白：

```
正常顺序（先读后写）：
  读取命令 → 处理 → 写入响应缓冲区 → 下次循环发送响应

AOF always 模式需要的顺序（先写后读）：
  发送上一个命令的响应 → 读取下一个命令
  
  为什么？
  AOF always 模式要求：命令执行后，AOF 落盘，然后才能发送响应
  如果先读后写，客户端可能在 AOF 落盘前就收到响应
  先写后读确保：发送响应时，AOF 已经落盘
```

### 细节2：`fe = &eventLoop->events[fd]` 为什么要重新获取？

我在看 `aeProcessEvents` 的时候，发现处理完读事件后，有一行：

```c
fe = &eventLoop->events[fd];  // 回调可能修改 events，重新获取
```

我当时觉得多此一举——`fe` 已经指向 `events[fd]` 了，为什么要重新赋值？

然后我想了一下：`rfileProc` 回调（比如 `readQueryFromClient`）可能会调用 `aeDeleteFileEvent` 删除这个 fd 的事件，或者调用 `aeCreateFileEvent` 修改这个 fd 的 mask。

如果不重新获取 `fe`，后面的 `fe->mask & mask & AE_WRITABLE` 判断就会用旧的 mask，可能错误地触发写回调。

这是一个很小但很重要的防御性编程细节。

---

## 我学完之后的几个感悟

**感悟1：ae 框架的核心是"用数组替代哈希表"**

`events[fd]` 数组是整个 ae 框架最核心的设计。fd 是整数，用数组下标直接索引，O(1) 零开销。这个设计在 Redis 的很多地方都有体现——用数组替代哈希表，用下标替代指针。

**感悟2：beforesleep 才是"真正的工作"**

我最开始以为 `epoll_wait` 是主循环的核心，但实际上 `beforesleep` 做的事情更多——发送响应、AOF flush、IO 线程同步。`epoll_wait` 只是"等待新事件"，真正的工作在 `beforesleep` 里。

**感悟3：单调时钟是一个容易忽略的细节**

`getMonotonicUs()` 而不是 `gettimeofday()`，这个细节在代码里只有一行，但背后是对 NTP 时间跳变的防御。这种"防御性设计"在 Redis 源码里随处可见。

**感悟4：单线程的代价是慢命令影响所有人**

`KEYS *`、`SORT`、大 `LRANGE` 这些慢命令会阻塞整个事件循环，导致其他客户端的请求延迟，定时器也会延迟触发。这就是为什么 Redis 文档反复强调"不要在生产环境用 KEYS *"。

---

## 还没搞懂的地方

- [ ] IO 线程模式（`io-threads`）：`aftersleep` 里的 IO 线程同步是怎么工作的？
- [ ] `aeApiCreate()` 的完整初始化流程：epoll fd 是什么时候创建的？
- [ ] `aeWait()` 函数：它和 `aeProcessEvents` 有什么区别？什么时候用？
- [ ] `AE_DONT_WAIT` 标志：什么场景下需要非阻塞轮询？

→ 这些在 [`aeProcessEvents-Complete.md`](./aeProcessEvents-Complete.md) 里有完整分析
