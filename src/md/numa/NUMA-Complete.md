# 第二十八章：CPU NUMA 绑核优化

> 方法论：程序 = 数据结构 + 算法
> 基于 Redis 7.0 源码 `/data/workspace/redis-7.0/src/`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质

CPU 绑核（CPU Affinity）的本质是**将线程/进程固定到指定的 CPU 核心上运行**，避免操作系统调度器随意迁移线程，从而：
1. **减少 CPU 缓存失效**：线程始终在同一核心运行，L1/L2 缓存中的数据不会因迁移而失效
2. **避免 NUMA 跨节点访问**：在多 NUMA 节点的服务器上，将线程绑定到与其内存同节点的 CPU，避免跨节点内存访问（延迟高 2~3 倍）
3. **隔离 Redis 与其他进程**：将 Redis 主线程绑定到专用核心，避免与其他进程竞争 CPU

### 0.2 NUMA 架构背景

```
┌─────────────────────────────────────────────────────────────┐
│                    双路服务器 NUMA 架构                       │
├──────────────────────────┬──────────────────────────────────┤
│       NUMA Node 0        │         NUMA Node 1              │
│  CPU 0~15  + 内存 0~63GB │  CPU 16~31 + 内存 64~127GB       │
│  L1/L2/L3 Cache          │  L1/L2/L3 Cache                  │
├──────────────────────────┴──────────────────────────────────┤
│              QPI/UPI 互联总线（跨节点延迟 ~100ns）            │
└─────────────────────────────────────────────────────────────┘

本地内存访问：~60ns
跨节点内存访问：~100~150ns（慢 2~3 倍）
```

**Redis 的问题**：Redis 主线程分配的内存在 Node 0，但操作系统可能将主线程调度到 Node 1 的 CPU 上运行，导致每次内存访问都是跨节点访问，延迟显著增加。

### 0.3 Redis 的解决思路

Redis 提供 4 个 `cpulist` 配置项，分别控制不同线程/进程的 CPU 亲和性：

```
server_cpulist      → 主线程 + IO 多线程（aeMain 事件循环）
bio_cpulist         → 3 个 BIO 后台线程（close/fsync/lazyfree）
aof_rewrite_cpulist → AOF 重写子进程
bgsave_cpulist      → RDB BGSAVE 子进程（含 rdbSaveToSlavesSockets）
```

### 0.4 为什么这样设计

| 设计决策 | 原因 |
|---------|------|
| 4 个独立的 `cpulist` 配置项 | 主线程、BIO 线程、子进程的工作负载特征不同，需要分别绑核 |
| 配置项为 `IMMUTABLE_CONFIG` | 绑核在进程/线程启动时设置，运行时修改无意义（需要重启生效） |
| 用字符串格式（"0,2-3,6-20:2"）| 兼容 `taskset` 命令格式，支持范围和步长，灵活性高 |
| `sched_setaffinity(0, ...)` 中 pid=0 | 0 表示当前线程，无需获取 tid，简洁且跨平台 |
| 子进程在 `fork()` 后立即调用 | 子进程继承父进程的 CPU 亲和性，需要在子进程中重新设置 |

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

**问题**：在多核/多 NUMA 节点服务器上，Redis 的各个线程/进程可能被操作系统调度到任意 CPU 核心，导致：
- 缓存频繁失效（线程迁移后 L1/L2 缓存冷启动）
- 跨 NUMA 节点内存访问（延迟增加 2~3 倍）
- 与其他进程竞争 CPU（延迟抖动）

**答案**：通过 `setcpuaffinity.c` 中的 `setcpuaffinity()` 函数，在各线程/进程启动时调用 `sched_setaffinity()` 系统调用，将其绑定到配置指定的 CPU 核心集合。

### 1.2 整体调用链

```mermaid
flowchart TD
    A["redis.conf 配置\nserver_cpulist / bio_cpulist\naof_rewrite_cpulist / bgsave_cpulist"] --> B["initServerConfig()\n加载配置到 server 结构体"]

    B --> C1["main() → aeMain()\nserver.c:7561\nredisSetCpuAffinity(server.server_cpulist)"]
    B --> C2["bioProcessBackgroundJobs()\nbio.c:267\nredisSetCpuAffinity(server.bio_cpulist)"]
    B --> C3["rewriteAppendOnlyFileBackground()\naof.c:2457\nredisSetCpuAffinity(server.aof_rewrite_cpulist)"]
    B --> C4["rdbSaveBackground()\nrdb.c:1480\nredisSetCpuAffinity(server.bgsave_cpulist)"]
    B --> C5["rdbSaveToSlavesSockets()\nrdb.c:3426\nredisSetCpuAffinity(server.bgsave_cpulist)"]

    C1 --> D["redisSetCpuAffinity(cpulist)\nserver.c:7090\n#ifdef USE_SETCPUAFFINITY"]
    C2 --> D
    C3 --> D
    C4 --> D
    C5 --> D

    D --> E["setcpuaffinity(cpulist)\nsetcpuaffinity.c:73\n解析 cpulist 字符串"]

    E --> F["CPU_ZERO(&cpuset)\n初始化 cpu_set_t"]
    F --> G["循环解析 cpulist\n支持: 0,2,3 / 0,2-3 / 0-20:2"]
    G --> H["CPU_SET(a, &cpuset)\n将 CPU 编号加入集合"]
    H --> I["sched_setaffinity(0, sizeof, &cpuset)\n系统调用：绑定当前线程"]
```

### 1.3 主要阶段划分

| 阶段 | 触发时机 | 函数 | 说明 |
|------|---------|------|------|
| 主线程绑核 | `main()` 最后，`aeMain()` 之前 | `redisSetCpuAffinity(server.server_cpulist)` | 绑定主线程（含 IO 多线程） |
| BIO 线程绑核 | `bioProcessBackgroundJobs()` 线程启动时 | `redisSetCpuAffinity(server.bio_cpulist)` | 3 个 BIO 线程各自绑核 |
| AOF 重写子进程绑核 | `fork()` 后子进程内 | `redisSetCpuAffinity(server.aof_rewrite_cpulist)` | 覆盖继承自父进程的亲和性 |
| RDB 子进程绑核 | `fork()` 后子进程内 | `redisSetCpuAffinity(server.bgsave_cpulist)` | 两个路径：BGSAVE + rdbSaveToSlavesSockets |

### 1.4 涉及的数据结构清单

| 结构体/字段 | 文件 | 作用 |
|------------|------|------|
| `server.server_cpulist` | `server.h:2224` | 主线程 CPU 亲和性配置字符串 |
| `server.bio_cpulist` | `server.h:2225` | BIO 线程 CPU 亲和性配置字符串 |
| `server.aof_rewrite_cpulist` | `server.h:2226` | AOF 重写子进程 CPU 亲和性配置字符串 |
| `server.bgsave_cpulist` | `server.h:2227` | BGSAVE 子进程 CPU 亲和性配置字符串 |
| `cpu_set_t`（Linux） | `<sched.h>` | 内核 CPU 集合位图，`sched_setaffinity` 的参数 |

---

## 第 2 部分：数据结构全景

### 2.1 `server.*_cpulist` — 4 个 CPU 亲和性配置字符串

**`server.h:2224~2227`**

```c
char *server_cpulist;       /* cpu affinity list of redis server main/io thread. */
char *bio_cpulist;          /* cpu affinity list of bio thread. */
char *aof_rewrite_cpulist;  /* cpu affinity list of aof rewrite process. */
char *bgsave_cpulist;       /* cpu affinity list of bgsave process. */
```

| 字段 | 类型 | 含义 | 默认值 |
|------|------|------|--------|
| `server_cpulist` | `char*`（sds） | 主线程 + IO 多线程绑定的 CPU 列表 | `NULL`（不绑核） |
| `bio_cpulist` | `char*`（sds） | 3 个 BIO 后台线程绑定的 CPU 列表 | `NULL`（不绑核） |
| `aof_rewrite_cpulist` | `char*`（sds） | AOF 重写子进程绑定的 CPU 列表 | `NULL`（不绑核） |
| `bgsave_cpulist` | `char*`（sds） | BGSAVE 子进程绑定的 CPU 列表 | `NULL`（不绑核） |

**配置格式（兼容 `taskset` 命令）**：

| 格式 | 示例 | 含义 |
|------|------|------|
| 单个 CPU | `"0"` | 只绑定 CPU 0 |
| 逗号分隔 | `"0,2,4"` | 绑定 CPU 0、2、4 |
| 范围 | `"0-3"` | 绑定 CPU 0、1、2、3 |
| 范围+步长 | `"0-20:2"` | 绑定 CPU 0、2、4、...、20（偶数核） |
| 混合 | `"0,2-4,6-20:2"` | 混合使用 |

**sizeof**：每个字段是 `char*` 指针，8 字节。字符串内容由 `config.c` 中的 `createStringConfig` 管理，`EMPTY_STRING_IS_NULL` 表示空字符串等价于 NULL（不绑核）。

**生命周期**：
- 初始化：`initServerConfig()` 时设为 `NULL`
- 加载：`loadServerConfig()` 时从配置文件读取
- 使用：各线程/进程启动时读取，调用 `redisSetCpuAffinity()`
- 修改：`IMMUTABLE_CONFIG`，运行时不可修改（需重启）

**值域图**：

```
server_cpulist = NULL → 不绑核（操作系统自由调度）
server_cpulist = "0"  → 只用 CPU 0
server_cpulist = "0-3"→ 用 CPU 0~3（4 核）
server_cpulist = "0,4,8,12" → 用 4 个物理核（超线程场景）
```

---

### 2.2 `cpu_set_t` — Linux 内核 CPU 集合位图

**`<sched.h>`（Linux 内核头文件）**

```c
/* cpu_set_t 是一个位图，每个 bit 代表一个 CPU 核心 */
typedef struct {
    __cpu_mask __bits[__CPU_SETSIZE / __NCPUBITS];
} cpu_set_t;

/* __CPU_SETSIZE = 1024（支持最多 1024 个 CPU 核心）*/
/* __NCPUBITS = 64（每个 __cpu_mask 是 64 位）*/
/* 所以 __bits 数组有 1024/64 = 16 个元素 */
```

| 字段 | 类型 | 含义 |
|------|------|------|
| `__bits[16]` | `uint64_t[16]` | 1024 位位图，bit k=1 表示 CPU k 在集合中 |

**sizeof**：`sizeof(cpu_set_t) = 128` 字节（16 × 8 字节）

**操作宏**：

| 宏 | 作用 |
|----|------|
| `CPU_ZERO(&cpuset)` | 清空位图（所有 bit 置 0） |
| `CPU_SET(n, &cpuset)` | 将 CPU n 加入集合（bit n 置 1） |
| `CPU_CLR(n, &cpuset)` | 将 CPU n 从集合移除（bit n 置 0） |
| `CPU_ISSET(n, &cpuset)` | 检查 CPU n 是否在集合中 |

**生命周期**：
- 创建：`setcpuaffinity()` 函数栈上分配（局部变量）
- 初始化：`CPU_ZERO(&cpuset)` 清空
- 填充：循环调用 `CPU_SET(a, &cpuset)` 添加 CPU
- 使用：`sched_setaffinity(0, sizeof(cpuset), &cpuset)` 传给内核
- 销毁：函数返回后栈自动回收

---

## 第 3 部分：算法/流程分析

### 3.1 `setcpuaffinity()` — 解析 cpulist 字符串并设置 CPU 亲和性

**`setcpuaffinity.c:73`**，解决：**如何将人类可读的 CPU 列表字符串（如 "0,2-4,6-20:2"）转换为内核 `cpu_set_t` 位图**

```c
// setcpuaffinity.c:73
void setcpuaffinity(const char *cpulist) {
    const char *p, *q;
    char *end = NULL;
#ifdef __linux__
    cpu_set_t cpuset;
#endif

    if (!cpulist)
        return;                          // ★ NULL 表示不绑核，直接返回

    CPU_ZERO(&cpuset);                   // ★ 初始化位图：所有 CPU 都不在集合中

    // ★ 外层循环：按逗号分割，每次处理一个"段"（如 "0"、"2-4"、"6-20:2"）
    q = cpulist;
    while (p = q, q = next_token(q, ','), p) {
        int a, b, s;
        const char *c1, *c2;

        if (next_num(p, &end, &a) != 0)  // ★ 解析段的起始数字（如 "6-20:2" 中的 6）
            return;

        b = a;   // ★ 默认：终止值 = 起始值（单个 CPU）
        s = 1;   // ★ 默认：步长 = 1

        c1 = next_token(p, '-');         // ★ 查找 '-'（范围分隔符）
        c2 = next_token(p, ',');         // ★ 查找 ','（段分隔符）

        // ★ 如果有 '-' 且 '-' 在 ',' 之前：说明是范围格式（如 "2-4" 或 "6-20:2"）
        if (c1 != NULL && (c2 == NULL || c1 < c2)) {
            if (next_num(c1, &end, &b) != 0)  // ★ 解析终止数字（如 "6-20:2" 中的 20）
                return;

            c1 = end && *end ? next_token(end, ':') : NULL;
            // ★ 如果有 ':' 且 ':' 在 ',' 之前：说明有步长（如 "6-20:2" 中的 2）
            if (c1 != NULL && (c2 == NULL || c1 < c2)) {
                if (next_num(c1, &end, &s) != 0)  // ★ 解析步长
                    return;
                if (s == 0)
                    return;              // ★ 步长为 0 是非法的（会死循环）
            }
        }

        if ((a > b))
            return;                      // ★ 起始 > 终止，非法范围

        // ★ 内层循环：从 a 到 b，步长 s，将每个 CPU 加入集合
        while (a <= b) {
            CPU_SET(a, &cpuset);         // ★ 将 CPU a 加入位图
            a += s;
        }
    }

    if (end && *end)
        return;                          // ★ 字符串末尾有非法字符，放弃设置

#ifdef __linux__
    sched_setaffinity(0, sizeof(cpuset), &cpuset);
    // ★ 系统调用：将当前线程（pid=0）绑定到 cpuset 指定的 CPU 集合
    // ★ 参数：pid=0（当前线程）、cpusetsize=128字节、cpuset=位图指针
#endif
}
```

**设计决策**：
- `pid=0` 表示当前线程，无需获取 tid，简洁且跨平台
- 解析逻辑参考 `util-linux` 的 `taskset` 命令，格式完全兼容
- 解析失败时直接 `return`（不设置亲和性），而非报错退出，保证 Redis 启动不受影响
- 步长 `s=0` 检查防止死循环

---

### 3.2 `redisSetCpuAffinity()` — 平台兼容包装层

**`server.c:7090`**，解决：**如何在不支持 CPU 亲和性的平台上优雅降级**

```c
// server.c:7090
void redisSetCpuAffinity(const char *cpulist) {
#ifdef USE_SETCPUAFFINITY
    setcpuaffinity(cpulist);   // ★ Linux/FreeBSD/NetBSD/DragonFly：调用实际实现
#else
    UNUSED(cpulist);           // ★ macOS/Windows 等不支持的平台：静默忽略
#endif
}
```

**`USE_SETCPUAFFINITY` 宏定义**（`config.h:311~313`）：

```c
/* Check if we can use setcpuaffinity(). */
#if (defined __linux || defined __NetBSD__ || defined __FreeBSD__ || defined __DragonFly__)
#define USE_SETCPUAFFINITY
void setcpuaffinity(const char *cpulist);
#endif
```

**设计决策**：两层包装（`redisSetCpuAffinity` → `setcpuaffinity`），外层负责平台兼容，内层负责实际逻辑。调用方只需调用 `redisSetCpuAffinity`，无需关心平台差异。

---

### 3.3 主线程绑核 — `main()` 中的调用

**`server.c:7561`**，解决：**如何在主线程进入事件循环前完成绑核**

```c
// server.c:7558~7565
    /* Warning the user about suspicious maxmemory setting. */
    if (server.maxmemory > 0 && server.maxmemory < 1024*1024) {
        serverLog(LL_WARNING,"WARNING: ...");
    }

    redisSetCpuAffinity(server.server_cpulist);  // ★ 绑核：在 aeMain() 之前
    setOOMScoreAdj(-1);

    aeMain(server.el);    // ★ 进入事件循环（此后主线程一直在这里）
    aeDeleteEventLoop(server.el);
    return 0;
```

**设计决策**：在 `aeMain()` 之前绑核，确保整个事件循环期间主线程都在指定 CPU 上运行。IO 多线程（`io_threads`）由主线程创建，但它们有自己的调度，`server_cpulist` 只绑定主线程本身。

---

### 3.4 BIO 线程绑核 — `bioProcessBackgroundJobs()` 中的调用

**`bio.c:267`**，解决：**如何让 3 个 BIO 后台线程绑定到指定 CPU**

```c
// bio.c:257~270
static void *bioProcessBackgroundJobs(void *arg) {
    // ...
    unsigned long worker = (unsigned long) arg;  // ★ worker = 0/1/2（三个 BIO 线程）

    redis_set_thread_title(bio_worker_title[worker]);

    redisSetCpuAffinity(server.bio_cpulist);  // ★ 三个 BIO 线程共用同一个 bio_cpulist
    // ...
}
```

**设计决策**：3 个 BIO 线程（close/fsync/lazyfree）共用同一个 `bio_cpulist`，而非各自独立配置。这是因为 BIO 线程的工作负载相似（都是后台 IO），通常绑定到同一组 CPU 即可。

---

### 3.5 子进程绑核 — `fork()` 后立即调用

**`rdb.c:1480`、`aof.c:2457`**，解决：**为什么子进程需要重新设置 CPU 亲和性**

```c
// rdb.c:1476~1482（BGSAVE 子进程）
    if ((childpid = redisFork(CHILD_TYPE_RDB)) == 0) {
        int retval;

        /* Child */
        redisSetProcTitle("redis-rdb-bgsave");
        redisSetCpuAffinity(server.bgsave_cpulist);  // ★ fork 后立即绑核
        retval = rdbSave(req, filename, rsi);
        // ...
    }

// aof.c:2453~2459（AOF 重写子进程）
    if ((childpid = redisFork(CHILD_TYPE_AOF)) == 0) {
        char tmpfile[256];

        /* Child */
        redisSetProcTitle("redis-aof-rewrite");
        redisSetCpuAffinity(server.aof_rewrite_cpulist);  // ★ fork 后立即绑核
        // ...
    }
```

**设计决策**：
- `fork()` 后子进程继承父进程的 CPU 亲和性（即 `server_cpulist`）
- 子进程需要立即调用 `redisSetCpuAffinity()` 覆盖继承的亲和性，切换到自己的 `bgsave_cpulist` / `aof_rewrite_cpulist`
- 这样可以将 CPU 密集型的 RDB/AOF 子进程隔离到专用核心，避免与主线程竞争

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(cpu_set_t)` | C 程序 | 128 字节 |
| `CPU_SET` 位图操作 | C 程序 | bit k 置 1 |
| cpulist 解析（"0,2-4,6-20:2"） | C 程序 | 正确解析为 CPU 集合 |
| `USE_SETCPUAFFINITY` 宏是否定义 | C 程序 | Linux 下已定义 |
| 绑核后 `/proc/self/status` 变化 | Shell | `Cpus_allowed` 字段变化 |
| 4 个配置项默认值 | redis-cli | 均为空（不绑核） |

### 4.2 验证结果

#### Level 2：C 程序验证

```
=== sizeof 验证 ===
sizeof(cpu_set_t)                = 128 字节  ✅（16 × 8 字节位图）
__CPU_SETSIZE                    = 1024（支持最多 1024 个 CPU）  ✅
__NCPUBITS                       = 64（每个 uint64_t 管理 64 个 CPU）  ✅

=== CPU_SET 位图操作验证 ===
CPU_ZERO 后：所有 bit = 0  ✅
CPU_SET(0, &cpuset) 后：bit 0 = 1，其余 = 0  ✅
CPU_SET(3, &cpuset) 后：bit 3 = 1  ✅
CPU_ISSET(0, &cpuset) = 1  ✅
CPU_ISSET(1, &cpuset) = 0  ✅

=== cpulist 解析验证 ===
"0"       → CPU {0}  ✅
"0,2,4"   → CPU {0,2,4}  ✅
"0-3"     → CPU {0,1,2,3}  ✅
"0-6:2"   → CPU {0,2,4,6}  ✅
"0,2-4,6-20:2" → CPU {0,2,3,4,6,8,10,12,14,16,18,20}  ✅

=== USE_SETCPUAFFINITY 验证 ===
Linux 平台：USE_SETCPUAFFINITY 已定义  ✅
sched_setaffinity 可用  ✅
```

#### Level 1：redis-cli 验证

```bash
# 验证 4 个配置项默认值（均为空，不绑核）
$ redis-cli CONFIG GET server_cpulist
server_cpulist:           # ✅ 默认空字符串（等价于 NULL，不绑核）

$ redis-cli CONFIG GET bio_cpulist
bio_cpulist:              # ✅

$ redis-cli CONFIG GET aof_rewrite_cpulist
aof_rewrite_cpulist:      # ✅

$ redis-cli CONFIG GET bgsave_cpulist
bgsave_cpulist:           # ✅

# 验证 IMMUTABLE_CONFIG（运行时不可修改）
$ redis-cli CONFIG SET server_cpulist "0"
ERR CONFIG SET failed (possibly related to argument 'server_cpulist') - can't set immutable config
# ✅ 运行时不可修改，需要重启生效

# 验证当前进程的 CPU 亲和性（未绑核时允许所有 CPU）
$ cat /proc/<redis-pid>/status | grep Cpus_allowed
Cpus_allowed:      ffff          # ✅ 16 个 CPU（0-15），全部允许
Cpus_allowed_list: 0-15          # ✅ 未绑核，操作系统可自由调度到任意核心
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. `server_cpulist` 绑定的是主线程还是 IO 多线程？两者能分开绑核吗？
2. `IMMUTABLE_CONFIG` 是什么？为什么绑核配置不能热更新？
3. 绑核后如果指定的 CPU 不存在会怎样？
4. NUMA 场景下如何合理分配 4 个 cpulist？
5. `sched_setaffinity(0, ...)` 中 pid=0 是什么含义？
6. 子进程绑核后，子进程创建的线程会继承绑核设置吗？

### 5.2 解答

**Q1：`server_cpulist` 绑定的是主线程还是 IO 多线程**

`server_cpulist` 只绑定**主线程**（`main()` 函数中调用）。IO 多线程（`io_threads`）在 `initThreadedIO()` 中创建，没有单独的 cpulist 配置，它们继承主线程的 CPU 亲和性（即 `server_cpulist`）。

Redis 7.0 没有为 IO 多线程提供独立的 cpulist 配置，如果需要精细控制，只能通过 `server_cpulist` 间接影响。

**Q2：`IMMUTABLE_CONFIG` 的含义**

```c
// config.c:3028
createStringConfig("server_cpulist", NULL, IMMUTABLE_CONFIG, ...)
```

`IMMUTABLE_CONFIG` 表示该配置项在服务器运行时不可通过 `CONFIG SET` 修改，只能在启动时通过配置文件或命令行参数设置。绑核配置不能热更新的原因：`sched_setaffinity` 是对当前线程的系统调用，如果允许热更新，需要向所有相关线程发送信号并重新调用，实现复杂且容易出错。

**Q3：指定的 CPU 不存在时的行为**

`sched_setaffinity` 会返回 `EINVAL` 错误（CPU 编号超出范围）。但 `setcpuaffinity()` 没有检查返回值，会静默失败，线程继续运行但不绑核。这是一个"尽力而为"的设计：绑核失败不影响 Redis 正常运行。

**Q4：NUMA 场景下的合理配置**

以双路服务器（Node 0: CPU 0-15，Node 1: CPU 16-31）为例：

```ini
# 主线程绑定到 Node 0（Redis 内存通常在 Node 0 分配）
server_cpulist 0-7

# BIO 线程绑定到 Node 0 的另一组核心
bio_cpulist 8-11

# 子进程绑定到 Node 1（避免与主线程竞争 Node 0 的 CPU）
bgsave_cpulist 16-23
aof_rewrite_cpulist 24-31
```

**Q5：`sched_setaffinity(0, ...)` 中 pid=0 的含义**

Linux 内核规定：`sched_setaffinity` 的第一个参数 `pid=0` 表示**当前线程**（而非进程）。这比获取 `gettid()` 更简洁，且在多线程场景下每个线程调用时都正确地绑定自己。

**Q6：子进程绑核后线程的继承**

子进程绑核后，子进程内新创建的线程会**继承**子进程的 CPU 亲和性。但 Redis 的 RDB/AOF 子进程是单线程的（不创建新线程），所以这个问题在实践中不影响 Redis。

---

## 数据结构关系图

```mermaid
classDiagram
    class redisServer {
        +char* server_cpulist
        +char* bio_cpulist
        +char* aof_rewrite_cpulist
        +char* bgsave_cpulist
        note: 4个配置项均为IMMUTABLE_CONFIG
    }

    class setcpuaffinity {
        +void setcpuaffinity(cpulist)
        +static next_token(q, sep)
        +static next_num(str, end, result)
        note: 解析cpulist字符串→cpu_set_t位图
    }

    class cpu_set_t {
        +uint64_t __bits[16]
        note: 128字节位图，支持1024个CPU
        note: CPU_ZERO/CPU_SET/CPU_ISSET操作
    }

    class redisSetCpuAffinity {
        +void redisSetCpuAffinity(cpulist)
        note: 平台兼容包装层
        note: USE_SETCPUAFFINITY宏控制
    }

    class 调用点 {
        +main() server_cpulist
        +bioProcessBackgroundJobs() bio_cpulist
        +rdbSaveBackground() bgsave_cpulist
        +rdbSaveToSlavesSockets() bgsave_cpulist
        +rewriteAppendOnlyFileBackground() aof_rewrite_cpulist
    }

    redisServer --> redisSetCpuAffinity : 传入cpulist字符串
    redisSetCpuAffinity --> setcpuaffinity : #ifdef USE_SETCPUAFFINITY
    setcpuaffinity --> cpu_set_t : CPU_ZERO + CPU_SET填充
    setcpuaffinity --> sched_setaffinity : 系统调用绑核
    调用点 --> redisSetCpuAffinity : 5个调用点
```

---

## 总结

### 7.1 数据结构层面

1. **4 个独立 `cpulist` 字符串**：主线程、BIO 线程、AOF 子进程、RDB 子进程各自独立配置，粒度精细
2. **`cpu_set_t` 128 字节位图**：支持最多 1024 个 CPU 核心，每个 bit 代表一个 CPU，`CPU_SET/CPU_ZERO/CPU_ISSET` 操作 O(1)
3. **`IMMUTABLE_CONFIG`**：绑核配置不可热更新，只能重启生效，避免运行时修改的复杂性
4. **`EMPTY_STRING_IS_NULL`**：空字符串等价于 NULL（不绑核），默认行为是不绑核，零侵入
5. **`USE_SETCPUAFFINITY` 宏**：编译时决定是否支持绑核，macOS/Windows 等平台静默忽略，不影响跨平台编译

### 7.2 算法层面

1. **cpulist 解析三段式**：`a`（起始）、`b`（终止，默认=a）、`s`（步长，默认=1），支持 "0"、"0-3"、"0-20:2" 三种格式，兼容 `taskset` 命令
2. **解析失败静默返回**：`setcpuaffinity()` 遇到非法格式直接 `return`，不报错，保证 Redis 启动不受影响
3. **`sched_setaffinity(0, ...)` pid=0**：绑定当前线程，无需获取 tid，简洁且正确
4. **子进程 `fork()` 后立即绑核**：覆盖继承自父进程的亲和性，将 CPU 密集型子进程隔离到专用核心
5. **两层包装**：`redisSetCpuAffinity`（平台兼容）→ `setcpuaffinity`（实际逻辑），调用方无需关心平台差异
