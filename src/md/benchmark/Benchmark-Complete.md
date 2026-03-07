# 第二十三章：性能压测与调优实战

> 方法论：程序 = 数据结构 + 算法
> 基于 Redis 7.0 源码 `/data/workspace/redis-7.0/src/redis-benchmark.c`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质

`redis-benchmark` 的本质是一个**异步事件驱动的多客户端压测框架**：

- 复用 Redis 自身的 `ae` 事件循环（`ae.c`）
- 用 `hiredis` 非阻塞连接模拟 N 个并发客户端
- 通过 `writeHandler → readHandler` 的事件回调驱动请求/响应循环
- 用 `HdrHistogram` 高精度直方图统计延迟分布

### 0.2 为什么需要它

Redis 是单线程命令处理，性能瓶颈不在 Redis 本身，而在：
1. **网络 RTT**：每次 SET/GET 都要一个 RTT，客户端等待时 Redis 空转
2. **系统调用开销**：每个请求一次 `write()` + 一次 `read()`
3. **连接数**：连接数不足时无法打满 Redis 的处理能力

`redis-benchmark` 通过**并发客户端 + Pipeline** 解决这三个问题，给出 Redis 在当前硬件/配置下的真实吞吐上限。

### 0.3 怎么解决

```
多客户端并发（-c 50）
    ↓
每个客户端 Pipeline N 个请求（-P 16）
    ↓
ae 事件循环驱动异步 I/O（writeHandler → readHandler）
    ↓
HdrHistogram 记录每个请求的延迟（微秒精度）
    ↓
showLatencyReport 输出 p50/p95/p99/max + 吞吐量
```

### 0.4 为什么这样设计

| 设计决策 | 原因 |
|---------|------|
| 复用 `ae` 事件循环 | 不引入额外依赖，与 Redis 服务端行为完全一致 |
| `hiredis` 非阻塞连接 | 单线程驱动 N 个客户端，避免线程切换开销 |
| `HdrHistogram` | O(1) 记录、O(1) 查询任意百分位，比排序数组快得多 |
| `--threads` 多线程模式 | 突破单 ae 循环的 fd 上限，支持集群模式多节点并发 |
| `__rand_int__` 占位符 | 运行时替换随机 key，避免全部命中同一个 key 导致结果失真 |

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

**问题**：如何在不修改 Redis 服务端的情况下，准确测量 Redis 在当前环境下的最大吞吐量和延迟分布？

**答案**：模拟真实客户端行为（并发连接 + Pipeline），用事件驱动异步 I/O 最大化压测强度，用高精度直方图统计延迟。

### 1.2 整体调用链

```mermaid
flowchart TD
    A["main()"] --> B["parseOptions()"]
    B --> C{"argc > 0?"}
    C -->|"自定义命令"| D["benchmark(title, cmd, len)"]
    C -->|"默认测试套件"| E["循环执行 PING/SET/GET/..."]
    E --> D

    D --> F["hdr_init() 初始化直方图"]
    D --> G["createClient() 创建首个客户端"]
    G --> H["createMissingClients() 补齐 numclients 个客户端"]
    H --> I{"num_threads > 0?"}
    I -->|"单线程模式"| J["aeMain(config.el)"]
    I -->|"多线程模式"| K["startBenchmarkThreads()"]
    K --> L["execBenchmarkThread() × N"]
    L --> M["aeMain(thread->el)"]

    J --> N["writeHandler() 发送请求"]
    M --> N
    N --> O["readHandler() 接收响应"]
    O --> P["hdr_record_value() 记录延迟"]
    P --> Q["clientDone() 请求完成"]
    Q --> R{"requests_finished >= requests?"}
    R -->|"否"| S["resetClient() 复用连接"]
    S --> N
    R -->|"是"| T["aeStop()"]
    T --> U["showLatencyReport() 输出报告"]
```

### 1.3 主要阶段划分

| 阶段 | 函数 | 说明 |
|------|------|------|
| 初始化 | `main()` | 设置默认参数，创建 ae 事件循环 |
| 参数解析 | `parseOptions()` | 解析 -c/-n/-P/-r/-t 等参数 |
| 客户端创建 | `createClient()` + `createMissingClients()` | 建立非阻塞连接，注册 writeHandler |
| 压测执行 | `aeMain()` → `writeHandler` → `readHandler` | 事件驱动的请求/响应循环 |
| 延迟统计 | `hdr_record_value()` | 微秒精度记录每个请求延迟 |
| 报告输出 | `showLatencyReport()` | 输出吞吐量 + 延迟百分位分布 |

### 1.4 涉及的数据结构清单

| 结构体 | 文件 | 作用 |
|--------|------|------|
| `config`（全局静态结构体） | `redis-benchmark.c:83` | 全局压测配置与运行时状态 |
| `struct _client`（typedef `client`） | `redis-benchmark.c:131` | 单个压测客户端的状态 |
| `benchmarkThread` | `redis-benchmark.c:155` | 多线程模式下的线程封装 |
| `clusterNode` | `redis-benchmark.c:162` | 集群模式下的节点信息 |
| `redisConfig` | `redis-benchmark.c:183` | 从服务端读取的配置（save/appendonly） |
| `hdr_histogram` | `hdr_histogram.h` | 高精度延迟直方图 |

---

## 第 2 部分：数据结构全景

### 2.1 `config` 全局配置结构体

**`redis-benchmark.c:83`**

```c
static struct config {
    aeEventLoop *el;                    // ★ 主事件循环（单线程模式使用）
    cliConnInfo conn_info;              // 连接信息（host/port/auth/dbnum）
    const char *hostsocket;             // Unix socket 路径（NULL 表示 TCP）
    int tls;                            // 是否启用 TLS
    struct cliSSLconfig sslconfig;      // TLS 配置
    int numclients;                     // ★ 并发客户端数（-c，默认 50）
    redisAtomic int liveclients;        // ★ 当前存活客户端数（原子变量）
    int requests;                       // ★ 总请求数（-n，默认 100000）
    redisAtomic int requests_issued;    // ★ 已发出请求数（原子变量）
    redisAtomic int requests_finished;  // ★ 已完成请求数（原子变量）
    redisAtomic int previous_requests_finished; // 上一秒完成数（计算瞬时 RPS）
    int last_printed_bytes;             // 上次打印的字节数（用于清行）
    long long previous_tick;            // 上一次 showThroughput 的时间戳
    int keysize;                        // key 大小（未使用，保留字段）
    int datasize;                       // ★ value 大小（-d，默认 3 字节）
    int randomkeys;                     // ★ 是否随机 key（-r）
    int randomkeys_keyspacelen;         // 随机 key 的空间大小
    int keepalive;                      // ★ 是否复用连接（-k，默认 1）
    int pipeline;                       // ★ Pipeline 深度（-P，默认 1）
    long long start;                    // 压测开始时间（毫秒）
    long long totlatency;               // 总耗时（毫秒）
    const char *title;                  // 当前测试名称（如 "SET"）
    list *clients;                      // 所有客户端链表
    int quiet;                          // 安静模式（-q）
    int csv;                            // CSV 输出模式（--csv）
    int loop;                           // 循环模式（-l）
    int idlemode;                       // 空闲连接模式（-I）
    sds input_dbnumstr;                 // DB 编号字符串
    char *tests;                        // 指定测试集合（-t）
    int stdinarg;                       // 从 stdin 读取最后一个参数（-x）
    int precision;                      // 延迟精度（--precision，默认 3）
    int num_threads;                    // ★ 线程数（--threads，默认 0=单线程）
    struct benchmarkThread **threads;   // 线程数组
    int cluster_mode;                   // 集群模式（--cluster）
    int cluster_node_count;             // 集群节点数
    struct clusterNode **cluster_nodes; // 集群节点数组
    struct redisConfig *redis_config;   // 从服务端读取的配置
    struct hdr_histogram* latency_histogram;          // ★ 全局延迟直方图
    struct hdr_histogram* current_sec_latency_histogram; // 当前秒延迟直方图（瞬时 RPS）
    redisAtomic int is_fetching_slots;  // 是否正在拉取 slot 配置
    redisAtomic int is_updating_slots;  // 是否正在更新 slot 配置
    redisAtomic int slots_last_update;  // slot 配置最后更新时间
    int enable_tracking;                // 是否启用 CLIENT TRACKING（--enable-tracking）
    pthread_mutex_t liveclients_mutex;  // liveclients 的互斥锁（多线程模式）
    pthread_mutex_t is_updating_slots_mutex; // slot 更新的互斥锁
    int resp3;                          // 是否使用 RESP3 协议（-3）
} config;
```

**sizeof**：约 400 字节（含指针、原子变量、mutex）

**关键字段生命周期**：

| 字段 | 初始化 | 更新 | 读取 |
|------|--------|------|------|
| `requests_finished` | `benchmark()` 置 0 | `readHandler()` 原子递增 | `showLatencyReport()` / `clientDone()` |
| `liveclients` | `createClient()` 原子递增 | `freeClient()` 原子递减 | `createMissingClients()` / `showThroughput()` |
| `latency_histogram` | `benchmark()` 调用 `hdr_init()` | `readHandler()` 调用 `hdr_record_value()` | `showLatencyReport()` |
| `start` | `benchmark()` 调用 `mstime()` | 不更新 | `showLatencyReport()` 计算总耗时 |

---

### 2.2 `struct _client`（单个压测客户端）

**`redis-benchmark.c:131`**

```c
typedef struct _client {
    redisContext *context;  // ★ hiredis 连接上下文（非阻塞）
    sds obuf;               // ★ 输出缓冲区（存放 pipeline 中的所有请求）
    char **randptr;         // ★ 指向 obuf 中 __rand_int__ 占位符的指针数组
    size_t randlen;         // randptr 数组中有效指针数量
    size_t randfree;        // randptr 数组中空闲槽位数量
    char **stagptr;         // 指向 obuf 中 {tag} 占位符的指针数组（集群模式）
    size_t staglen;         // stagptr 有效数量
    size_t stagfree;        // stagptr 空闲数量
    size_t written;         // ★ obuf 中已写入网络的字节数
    long long start;        // ★ 当前请求的发送时间（微秒）
    long long latency;      // ★ 当前请求的延迟（微秒，-1 表示未收到第一个字节）
    int pending;            // ★ 待接收的响应数（pipeline 深度 + prefix 命令数）
    int prefix_pending;     // 待接收的前缀命令响应数（AUTH/SELECT/HELLO）
    int prefixlen;          // 前缀命令在 obuf 中的字节长度
    int thread_id;          // 所属线程 ID（-1 表示主线程）
    struct clusterNode *cluster_node; // 集群模式下对应的节点
    int slots_last_update;  // 最后一次 slot 更新时间
} *client;
```

**sizeof**：约 120 字节

**关键字段生命周期**：

| 字段 | 初始化 | 更新 | 读取 |
|------|--------|------|------|
| `obuf` | `createClient()` 构建完整 pipeline 请求 | `resetClient()` 不重建（复用） | `writeHandler()` 逐字节写入 |
| `written` | `createClient()` 置 0 | `writeHandler()` 累加已写字节数 | `writeHandler()` 判断是否写完 |
| `start` | `writeHandler()` 首次写入时记录 `ustime()` | 不更新 | `readHandler()` 计算延迟 |
| `latency` | `createClient()` 置 -1 | `readHandler()` 首次读到数据时计算 `ustime()-start` | `hdr_record_value()` 记录到直方图 |
| `pending` | `createClient()` 置 `pipeline + prefix_pending` | `readHandler()` 每收到一个响应递减 | `readHandler()` 判断是否全部完成 |

**值域图（`latency` 字段）**：

```
latency = -1          → 请求已发出，尚未收到第一个字节
latency = 0           → 极快响应（< 1 微秒，理论上不可能）
latency = 100~500     → 正常本地延迟（100~500 微秒）
latency > 1000000     → 超过 1 秒，异常（被截断到 CONFIG_LATENCY_HISTOGRAM_MAX_VALUE）
```

---

### 2.3 `benchmarkThread`（多线程封装）

**`redis-benchmark.c:155`**

```c
typedef struct benchmarkThread {
    int index;          // ★ 线程索引（0, 1, 2, ...）
    pthread_t thread;   // POSIX 线程句柄
    aeEventLoop *el;    // ★ 每个线程独立的 ae 事件循环
} benchmarkThread;
```

**sizeof**：`4 + 4(padding) + 8 + 8 = 24` 字节

**设计决策**：每个线程有独立的 `aeEventLoop`，避免多线程共享 epoll fd 的竞争问题。线程间只通过原子变量（`requests_finished`/`liveclients`）共享状态。

---

### 2.4 `hdr_histogram`（高精度延迟直方图）

**`hdr_histogram.h`**（第三方库，集成在 Redis 源码中）

**核心思想**：将延迟值映射到对数分桶（log-linear buckets），每个桶记录落入该范围的请求数量。

| 参数 | 值 | 含义 |
|------|-----|------|
| `CONFIG_LATENCY_HISTOGRAM_MIN_VALUE` | `10L` | 最小值 10 微秒 |
| `CONFIG_LATENCY_HISTOGRAM_MAX_VALUE` | `3000000L` | 最大值 3 秒（微秒） |
| `config.precision` | `3`（默认） | 有效数字位数（精度） |

**为什么用 HdrHistogram 而不是排序数组**：
- O(1) 记录（无需排序）
- O(1) 查询任意百分位（直接查桶）
- 内存固定（不随请求数增长）
- 支持原子操作（多线程模式下 `hdr_record_value_atomic()`）

---

## 第 3 部分：算法/流程分析

### 3.1 `benchmark()` — 单次测试的完整生命周期

**`redis-benchmark.c:990`**，解决：**如何驱动一次完整的压测（从初始化到报告输出）**

```c
// redis-benchmark.c:990
static void benchmark(const char *title, char *cmd, int len) {
    client c;

    config.title = title;                    // ★ 设置当前测试名称（用于报告输出）
    config.requests_issued = 0;              // ★ 重置已发出请求计数
    config.requests_finished = 0;            // ★ 重置已完成请求计数
    config.previous_requests_finished = 0;
    config.last_printed_bytes = 0;

    // ★ 初始化 HdrHistogram：范围 [10us, 3s]，精度 3 位有效数字
    hdr_init(
        CONFIG_LATENCY_HISTOGRAM_MIN_VALUE,
        CONFIG_LATENCY_HISTOGRAM_MAX_VALUE,
        config.precision,
        &config.latency_histogram);
    hdr_init(
        CONFIG_LATENCY_HISTOGRAM_MIN_VALUE,
        CONFIG_LATENCY_HISTOGRAM_INSTANT_MAX_VALUE,
        config.precision,
        &config.current_sec_latency_histogram);  // ★ 瞬时直方图（每 250ms 重置）

    if (config.num_threads) initBenchmarkThreads();  // ★ 多线程模式：创建线程

    // ★ 创建第一个客户端（建立非阻塞连接，注册 writeHandler）
    int thread_id = config.num_threads > 0 ? 0 : -1;
    c = createClient(cmd, len, NULL, thread_id);
    createMissingClients(c);  // ★ 以第一个客户端为模板，补齐 numclients 个客户端

    config.start = mstime();  // ★ 记录压测开始时间
    if (!config.num_threads) aeMain(config.el);      // ★ 单线程：主线程驱动事件循环
    else startBenchmarkThreads();                     // ★ 多线程：启动所有线程并等待完成
    config.totlatency = mstime() - config.start;     // ★ 计算总耗时

    showLatencyReport();   // ★ 输出报告
    freeAllClients();      // ★ 释放所有客户端
    if (config.threads) freeBenchmarkThreads();
    if (config.current_sec_latency_histogram) hdr_close(config.current_sec_latency_histogram);
    if (config.latency_histogram) hdr_close(config.latency_histogram);
}
```

**设计决策**：每次 `benchmark()` 调用都重新初始化直方图，确保不同测试（SET/GET/HSET）的延迟数据互不干扰。

---

### 3.2 `createClient()` — 建立非阻塞连接并构建 Pipeline 请求

**`redis-benchmark.c:~700`**，解决：**如何构建一个包含 N 个 Pipeline 请求的客户端**

```c
// redis-benchmark.c:~700（核心片段）
static client createClient(char *cmd, size_t len, client from, int thread_id) {
    client c = zmalloc(sizeof(struct _client));

    // ★ 建立非阻塞 TCP 连接（不等待连接完成，立即返回）
    c->context = redisConnectNonBlock(ip, port);

    // ★ 构建 obuf：前缀命令（AUTH/SELECT/HELLO）+ N 个 pipeline 请求
    c->obuf = sdsempty();
    if (config.conn_info.auth) {
        // 添加 AUTH 命令到 obuf 前缀
        c->prefix_pending++;
    }
    c->prefixlen = sdslen(c->obuf);  // ★ 记录前缀长度，后续复用时跳过前缀

    if (from) {
        // ★ 从已有客户端克隆（复用 obuf 内容，只调整 randptr 偏移）
        c->obuf = sdscatlen(c->obuf,
            from->obuf + from->prefixlen,
            sdslen(from->obuf) - from->prefixlen);
    } else {
        // ★ 全新构建：将同一个命令重复 pipeline 次，填满 obuf
        for (j = 0; j < config.pipeline; j++)
            c->obuf = sdscatlen(c->obuf, cmd, len);
    }

    c->written = 0;
    c->pending = config.pipeline + c->prefix_pending;  // ★ 待接收响应数 = pipeline + 前缀命令数
    c->latency = -1;  // ★ -1 表示尚未收到第一个字节

    // ★ 扫描 obuf，找到所有 __rand_int__ 占位符，记录指针位置
    if (config.randomkeys) {
        char *p = c->obuf;
        while ((p = strstr(p, "__rand_int__")) != NULL) {
            c->randptr[c->randlen++] = p;
            p += 12;
        }
    }

    // ★ 注册 writeHandler（连接建立后立即触发写事件）
    aeCreateFileEvent(el, c->context->fd, AE_WRITABLE, writeHandler, c);
    listAddNodeTail(config.clients, c);
    atomicIncr(config.liveclients, 1);
    return c;
}
```

**设计决策**：
- `from != NULL` 时克隆客户端，避免重复解析命令字符串，`createMissingClients()` 用此方式批量创建
- `randptr` 存储占位符指针而非偏移量，`randomizeClientKey()` 直接通过指针原地替换，零拷贝

---

### 3.3 `writeHandler()` — 发送请求

**`redis-benchmark.c:599`**，解决：**如何在非阻塞 socket 上可靠地发送 Pipeline 请求**

```c
// redis-benchmark.c:599
static void writeHandler(aeEventLoop *el, int fd, void *privdata, int mask) {
    client c = privdata;

    if (c->written == 0) {
        // ★ 首次写入：记录请求开始时间，随机化 key
        if (config.randomkeys) randomizeClientKey(c);
        if (config.cluster_mode && c->staglen > 0) setClusterKeyHashTag(c);
        c->start = ustime();   // ★ 记录发送时间（微秒精度）
        c->latency = -1;       // ★ 重置延迟标记
    }

    const ssize_t buflen = sdslen(c->obuf);
    const ssize_t writeLen = buflen - c->written;  // ★ 还有多少字节未发送
    if (writeLen > 0) {
        void *ptr = c->obuf + c->written;
        while(1) {
            // ★ 乐观写：先尝试写，失败再处理（避免先 poll 再写的额外系统调用）
            const ssize_t nwritten = cliWriteConn(c->context, ptr, writeLen);
            if (nwritten != writeLen) {
                if (nwritten == -1 && errno != EAGAIN) {
                    freeClient(c);  // ★ 真正的错误，释放客户端
                    return;
                } else if (nwritten > 0) {
                    c->written += nwritten;  // ★ 部分写入，记录进度，等待下次 writable 事件
                    return;
                }
                // nwritten == -1 && errno == EAGAIN：继续循环等待
            } else {
                // ★ 全部写入完成：切换为等待读事件
                aeDeleteFileEvent(el, c->context->fd, AE_WRITABLE);
                aeCreateFileEvent(el, c->context->fd, AE_READABLE, readHandler, c);
                return;
            }
        }
    }
}
```

**设计决策**：
- `c->written` 记录已写字节数，支持**部分写入**（内核缓冲区满时 `write()` 可能只写一部分）
- 乐观写策略：先写再检查，比先 `poll` 再写少一次系统调用
- 写完后立即切换为 `AE_READABLE`，不再监听写事件（避免 epoll 空转）

---

### 3.4 `readHandler()` — 接收响应并记录延迟

**`redis-benchmark.c:486`**，解决：**如何处理 Pipeline 响应并精确记录延迟**

```c
// redis-benchmark.c:486
static void readHandler(aeEventLoop *el, int fd, void *privdata, int mask) {
    client c = privdata;

    // ★ 只在第一次读事件时计算延迟（服务端已发出响应的时刻）
    // 注意：解析开销不计入延迟，只计网络 RTT + 服务端处理时间
    if (c->latency < 0) c->latency = ustime() - (c->start);

    if (redisBufferRead(c->context) != REDIS_OK) {
        fprintf(stderr, "Error: %s\n", c->context->errstr);
        exit(1);
    } else {
        while(c->pending) {
            if (redisGetReply(c->context, &reply) != REDIS_OK) { exit(1); }
            if (reply != NULL) {
                // ★ 跳过前缀命令（AUTH/SELECT/HELLO）的响应
                if (c->prefix_pending > 0) {
                    c->prefix_pending--;
                    c->pending--;
                    if (c->prefixlen > 0) {
                        // ★ 从 obuf 中移除前缀，调整 randptr 指针偏移
                        sdsrange(c->obuf, c->prefixlen, -1);
                        for (j = 0; j < c->randlen; j++)
                            c->randptr[j] -= c->prefixlen;
                        c->prefixlen = 0;
                    }
                    continue;
                }

                // ★ 原子递增完成计数，记录延迟到直方图
                atomicGetIncr(config.requests_finished, requests_finished, 1);
                if (requests_finished < config.requests) {
                    if (config.num_threads == 0) {
                        hdr_record_value(config.latency_histogram, (long)c->latency);
                        hdr_record_value(config.current_sec_latency_histogram, (long)c->latency);
                    } else {
                        // ★ 多线程模式：使用原子版本（内部用 CAS 保证线程安全）
                        hdr_record_value_atomic(config.latency_histogram, (long)c->latency);
                        hdr_record_value_atomic(config.current_sec_latency_histogram, (long)c->latency);
                    }
                }

                c->pending--;
                if (c->pending == 0) {
                    clientDone(c);  // ★ 所有 pipeline 响应都收到了
                    break;
                }
            }
        }
    }
}
```

**设计决策**：
- 延迟 = 第一个字节到达时间 - 发送时间，不包含 hiredis 解析时间，更准确反映网络 + 服务端处理时间
- 多线程模式用 `hdr_record_value_atomic()`，单线程用 `hdr_record_value()`，避免不必要的原子操作开销

---

### 3.5 `showLatencyReport()` — 输出压测报告

**`redis-benchmark.c:874`**，解决：**如何从 HdrHistogram 中提取有意义的延迟统计数据**

```c
// redis-benchmark.c:874
static void showLatencyReport(void) {
    // ★ 吞吐量 = 完成请求数 / 总耗时（秒）
    const float reqpersec = (float)config.requests_finished /
                            ((float)config.totlatency / 1000.0f);

    // ★ 从 HdrHistogram 提取各百分位延迟（微秒 → 毫秒）
    const float p0   = hdr_min(config.latency_histogram) / 1000.0f;   // 最小值
    const float p50  = hdr_value_at_percentile(config.latency_histogram, 50.0) / 1000.0f;
    const float p95  = hdr_value_at_percentile(config.latency_histogram, 95.0) / 1000.0f;
    const float p99  = hdr_value_at_percentile(config.latency_histogram, 99.0) / 1000.0f;
    const float p100 = hdr_max(config.latency_histogram) / 1000.0f;   // 最大值
    const float avg  = hdr_mean(config.latency_histogram) / 1000.0f;  // 平均值

    // ★ 输出格式：完整模式 / 安静模式（-q）/ CSV 模式（--csv）
    if (!config.quiet && !config.csv) {
        printf("====== %s ======\n", config.title);
        printf("  %d requests completed in %.2f seconds\n", ...);
        printf("  host configuration \"save\": %s\n", config.redis_config->save);
        printf("  host configuration \"appendonly\": %s\n", config.redis_config->appendonly);
        // ★ 输出完整百分位分布（每个不同的累计计数都输出一行）
        hdr_iter_percentile_init(&iter, config.latency_histogram, 1);
        while (hdr_iter_next(&iter)) { ... }
        // ★ 输出线性分布（每 100us 一个桶，超过 2ms 后改为每 1ms 一个桶）
        hdr_iter_linear_init(&iter, config.latency_histogram, 100);
        while (hdr_iter_next(&iter)) { ... }
        printf("  throughput summary: %.2f requests per second\n", reqpersec);
        printf("    %9s %9s %9s %9s %9s %9s\n", "avg", "min", "p50", "p95", "p99", "max");
    }
}
```

**设计决策**：报告中自动打印服务端的 `save` 和 `appendonly` 配置，提醒用户当前持久化设置对性能的影响。

---

### 3.6 `showThroughput()` — 实时吞吐量显示

**`redis-benchmark.c:1660`**，解决：**如何在压测过程中实时显示当前 RPS**

```c
// redis-benchmark.c:1660（注册为 ae 时间事件，每 250ms 触发一次）
int showThroughput(struct aeEventLoop *eventLoop, long long id, void *clientData) {
    // ★ 多线程模式：只有 index=0 的线程输出（避免重复打印）
    if (thread != NULL && thread->index != 0) return SHOW_THROUGHPUT_INTERVAL;

    const float dt = (float)(current_tick - config.start) / 1000.0;
    const float rps = (float)requests_finished / dt;  // ★ 整体平均 RPS

    // ★ 瞬时 RPS = 本次间隔内完成的请求数 / 间隔时间
    const float instantaneous_dt = (float)(current_tick - config.previous_tick) / 1000.0;
    const float instantaneous_rps = (float)(requests_finished - previous_requests_finished) / instantaneous_dt;

    printf("%s: rps=%.1f (overall: %.1f) avg_msec=%.3f (overall: %.3f)\r",
           config.title, instantaneous_rps, rps,
           hdr_mean(config.current_sec_latency_histogram) / 1000.0f,
           hdr_mean(config.latency_histogram) / 1000.0f);

    hdr_reset(config.current_sec_latency_histogram);  // ★ 重置瞬时直方图
    return SHOW_THROUGHPUT_INTERVAL;  // ★ 返回 250ms，ae 会在 250ms 后再次触发
}
```

**设计决策**：`\r` 回车符覆盖当前行（不换行），实现原地刷新效果。`current_sec_latency_histogram` 每 250ms 重置，显示的是瞬时平均延迟而非累计平均延迟。

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(config)` | C 程序 | 约 400 字节 |
| `sizeof(struct _client)` | C 程序 | 约 120 字节 |
| `sizeof(benchmarkThread)` | C 程序 | 24 字节 |
| 默认参数值 | redis-benchmark --help | numclients=50, requests=100000, datasize=3 |
| Pipeline 效果 | redis-benchmark -P 1 vs -P 16 | P=16 吞吐量约为 P=1 的 5~10 倍 |
| 随机 key 效果 | redis-benchmark -r 100000 | key 分布在 100000 个不同 key 上 |
| 持久化影响 | AOF on vs off | AOF on 吞吐量下降约 20~50% |
| 多线程效果 | --threads 4 | 吞吐量约为单线程的 2~3 倍 |

### 4.2 验证结果

#### Level 2：C 程序验证（sizeof）

```
=== sizeof 验证 ===
sizeof(benchmarkThread)          = 24  ✅
sizeof(redisConfig)              = 16  ✅
SHOW_THROUGHPUT_INTERVAL         = 250 ms  ✅
CONFIG_LATENCY_HISTOGRAM_MIN_VALUE = 10 us  ✅
CONFIG_LATENCY_HISTOGRAM_MAX_VALUE = 3000000 us (3s)  ✅
MAX_THREADS                      = 500  ✅
RANDPTR_INITIAL_SIZE             = 8  ✅
```

#### Level 1：redis-benchmark 实际运行验证

**基准测试（-q 安静模式，-n 50000）**：
```bash
$ ./src/redis-benchmark -q -n 50000 -t ping,set,get
PING_INLINE: 78740.16 requests per second, p50=0.319 msec  ✅
PING_MBULK:  65530.80 requests per second, p50=0.383 msec  ✅
SET:         66401.06 requests per second, p50=0.383 msec  ✅
GET:         67114.09 requests per second, p50=0.375 msec  ✅
```

**Pipeline 对比（P=1 vs P=16）**：
```bash
$ ./src/redis-benchmark -q -n 50000 -t set -P 1
SET: 73421.44 requests per second, p50=0.351 msec

$ ./src/redis-benchmark -q -n 50000 -t set -P 16
SET: 694444.50 requests per second, p50=1.039 msec
# ★ 实测提升：694444 / 73421 ≈ 9.4 倍！Pipeline 效果显著
```

**AOF 持久化影响（实测）**：
```bash
# AOF off（默认）
SET: 76335.88 requests per second, p50=0.319 msec

# AOF everysec
$ redis-cli CONFIG SET appendonly yes && CONFIG SET appendfsync everysec
SET: 71942.45 requests per second, p50=0.375 msec  # ★ 下降约 6%（fsync 异步，影响小）

# AOF always（每次写盘）
$ redis-cli CONFIG SET appendfsync always
SET: 11865.21 requests per second, p50=4.175 msec  # ★ 下降约 80%！p50 延迟从 0.3ms 涨到 4.2ms
```

**随机 key 验证（-r 100000）**：
```bash
$ ./src/redis-benchmark -q -n 50000 -t set -r 100000
SET: 69252.08 requests per second, p50=0.367 msec
$ redis-cli DBSIZE
39330  # ★ 50000 次请求产生了 39330 个不同 key，证明随机化生效
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. `__rand_int__` 是如何被替换的？替换后 obuf 长度会变化吗？
2. Pipeline 模式下，延迟是怎么计算的？是第一个响应还是最后一个？
3. `--threads` 和 Redis 服务端的 `io-threads` 有什么关系？
4. 为什么 `PING_INLINE` 和 `PING_MBULK` 性能有差异？
5. `-r` 参数的 keyspace 大小对性能有什么影响？
6. `hdr_record_value` 超过 `MAX_VALUE` 时怎么处理？
7. 为什么 `showLatencyReport` 要打印服务端的 `save` 和 `appendonly` 配置？
8. `createMissingClients` 为什么用 `from` 克隆而不是重新创建？

### 5.2 解答

**Q1：`__rand_int__` 替换机制**

`randomizeClientKey()` 直接通过 `randptr` 数组中存储的指针，原地写入 12 字节的随机数字符串（`__rand_int__` 恰好是 12 字节）。替换是**原地替换**，obuf 长度不变，零拷贝。

```c
// redis-benchmark.c:421
static void randomizeClientKey(client c) {
    size_t i;
    for (i = 0; i < c->randlen; i++) {
        char *p = c->randptr[i];
        // ★ 原地写入 12 字节随机数，不改变 obuf 长度
        snprintf(p, 12, "%012lld", (long long)genrand64_int64() % config.randomkeys_keyspacelen);
    }
}
```

**Q2：Pipeline 延迟计算**

延迟 = **第一个响应字节到达时间** - **第一个请求字节发送时间**。Pipeline 中所有请求共享同一个 `latency` 值（在 `readHandler` 的第一次调用时计算），这反映的是整个 Pipeline 批次的端到端延迟，而非单个命令的延迟。

**Q3：`--threads` vs `io-threads`**

| 参数 | 位置 | 作用 |
|------|------|------|
| `--threads N` | redis-benchmark（客户端） | 创建 N 个线程，每个线程有独立的 ae 循环，用于集群模式多节点并发 |
| `io-threads N` | redis-server（服务端） | 服务端 IO 多线程，用于并行处理多个客户端的读写 |

两者相互独立，可以同时使用。

**Q4：`PING_INLINE` vs `PING_MBULK` 差异**

- `PING_INLINE`：发送 `PING\r\n`（6 字节），服务端用 inline 解析器处理
- `PING_MBULK`：发送 `*1\r\n$4\r\nPING\r\n`（14 字节），服务端用 RESP 解析器处理

MBULK 格式更长，网络传输字节更多，但解析更快（RESP 解析器有长度前缀，无需扫描分隔符）。实际差异很小（< 5%）。

**Q5：`-r` keyspace 大小的影响**

- keyspace 小（如 `-r 100`）：大量 key 命中 Redis 内部 dict 的同一个 bucket，可能触发 rehash，影响性能
- keyspace 大（如 `-r 1000000`）：key 分布均匀，更接近生产环境，但内存占用更大
- 不加 `-r`：所有请求操作同一个 key（`key:__rand_int__` 不随机），测试的是最优情况（热点 key 全在 CPU cache 中）

**Q6：超过 `MAX_VALUE` 的处理**

```c
// readHandler 中
hdr_record_value(config.latency_histogram,
    (long)c->latency <= CONFIG_LATENCY_HISTOGRAM_MAX_VALUE
    ? (long)c->latency
    : CONFIG_LATENCY_HISTOGRAM_MAX_VALUE);  // ★ 截断到最大值，不丢弃
```

超过 3 秒的延迟被截断到 3 秒记录，不会丢失这个请求的统计，但会低估极端延迟。

**Q7：打印服务端配置的原因**

提醒用户：当前压测结果是在特定持久化配置下得到的。`save` 和 `appendonly` 对性能影响显著（AOF always 可能让吞吐量下降 80%），不打印配置容易导致误判。

**Q8：`createMissingClients` 克隆的原因**

克隆比重新创建快得多：
- 不需要重新解析命令字符串（`redisFormatCommand`）
- 不需要重新扫描 `__rand_int__` 占位符（直接复制 `randptr` 偏移量）
- 只需要 `sdscatlen` 复制 obuf 内容 + 调整指针偏移

---

## 数据结构关系图

```mermaid
classDiagram
    class config {
        +aeEventLoop *el
        +int numclients
        +int requests
        +redisAtomic requests_finished
        +int pipeline
        +int num_threads
        +benchmarkThread **threads
        +hdr_histogram *latency_histogram
        +hdr_histogram *current_sec_latency_histogram
        +list *clients
    }

    class _client {
        +redisContext *context
        +sds obuf
        +char **randptr
        +size_t written
        +long long start
        +long long latency
        +int pending
        +int thread_id
    }

    class benchmarkThread {
        +int index
        +pthread_t thread
        +aeEventLoop *el
    }

    class hdr_histogram {
        +int64_t lowest_trackable_value
        +int64_t highest_trackable_value
        +int32_t significant_figures
        +int64_t total_count
        +int64_t *counts
    }

    class redisConfig {
        +sds save
        +sds appendonly
    }

    config "1" --> "N" _client : clients链表
    config "1" --> "N" benchmarkThread : threads数组
    config "1" --> "1" hdr_histogram : latency_histogram
    config "1" --> "1" hdr_histogram : current_sec_latency_histogram
    config "1" --> "1" redisConfig : redis_config
    benchmarkThread "1" --> "1" aeEventLoop : el（独立事件循环）
    _client "1" --> "1" redisContext : context（hiredis连接）
```

---

## 总结

### 7.1 数据结构层面

1. **全局 `config` 结构体**：单例模式，所有状态集中管理。原子变量（`requests_finished`/`liveclients`）保证多线程安全，无需全局锁
2. **`struct _client` 的 `obuf` 预构建**：Pipeline 请求在 `createClient()` 时一次性构建完整，压测过程中只做原地替换（`randptr`），零拷贝
3. **`benchmarkThread` 独立 `aeEventLoop`**：每个线程有独立的 epoll fd，避免多线程共享 epoll 的竞争，线程间只通过原子变量通信
4. **`HdrHistogram` 的对数分桶**：O(1) 记录 + O(1) 查询任意百分位，内存固定，支持原子操作，是高并发延迟统计的最优选择
5. **`randptr` 指针数组**：存储占位符在 obuf 中的绝对地址，原地替换时无需重新扫描字符串，O(1) 随机化

### 7.2 算法层面

1. **事件驱动的请求/响应循环**：`writeHandler → readHandler` 的 ae 事件回调，单线程驱动 50 个并发客户端，CPU 利用率极高
2. **乐观写策略**：`writeHandler` 先写再检查 EAGAIN，比先 poll 再写少一次系统调用，在高吞吐场景下效果显著
3. **延迟计算时机**：在 `readHandler` 第一次触发时计算（而非最后一次），精确反映网络 RTT + 服务端处理时间，不包含 hiredis 解析开销
4. **瞬时 RPS 与整体 RPS 分离**：`current_sec_latency_histogram` 每 250ms 重置，`latency_histogram` 全程累计，两者分别用于实时显示和最终报告
5. **克隆客户端**：`createMissingClients` 用 `from` 参数克隆，避免重复解析命令和扫描占位符，批量创建 50 个客户端的开销可忽略不计
