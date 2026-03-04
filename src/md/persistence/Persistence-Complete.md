# Redis 7.0 持久化机制完整分析

> 基于 Redis 7.0 源码分析
> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么？

Redis 持久化的本质是：**将内存中的数据集快照（RDB）或写操作日志（AOF）写入磁盘，使 Redis 重启后能恢复数据**。

### 0.2 为什么需要？

Redis 是内存数据库，进程崩溃或服务器断电后内存数据全部丢失。持久化解决的核心问题是：**如何在性能与数据安全之间取得平衡**。

- **RDB**：定期全量快照，恢复快，但可能丢失最后一次快照后的数据
- **AOF**：记录每条写命令，数据安全性高，但文件大、恢复慢
- **混合持久化（7.0 默认）**：AOF 重写时 BASE 文件用 RDB 格式，兼顾恢复速度和数据安全

### 0.3 怎么解决？

1. **RDB**：`fork()` 子进程，利用 COW（写时复制）在不阻塞父进程的情况下生成快照
2. **AOF**：每条写命令追加到 `server.aof_buf`，事件循环结束前 `flushAppendOnlyFile()` 写盘
3. **Multi-Part AOF（7.0 新特性）**：将 AOF 拆分为 BASE + INCR + HISTORY 三类文件，通过 manifest 清单管理，解决了旧版 AOF 重写时文件切换不原子的问题

### 0.4 为什么这样设计？

| 设计决策 | 为什么 X 而不是 Y |
|---------|-----------------|
| BGSAVE 用 fork() 而非线程 | fork() 后子进程天然拥有父进程内存快照（COW），无需加锁；线程共享内存需要加锁，影响性能 |
| AOF 先写 buf 再批量刷盘 | 每条命令直接 fsync 性能极差（AOF_FSYNC_ALWAYS 模式）；先缓冲再批量写，减少系统调用次数 |
| Multi-Part AOF 用 manifest 清单 | 旧版 AOF 重写完成后用 rename() 原子替换，但 INCR 文件中的新命令会丢失；manifest 清单让 BASE+INCR 文件组合原子切换 |
| 混合持久化 BASE 用 RDB 格式 | 纯 AOF 格式的 BASE 文件加载时需逐条重放命令，速度慢；RDB 格式直接反序列化对象，加载速度快 10 倍以上 |

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 数据结构清单

| 结构名 | 源码位置 | 核心作用 |
|--------|----------|----------|
| `rio` | `rio.h:struct _rio` | 统一 IO 抽象层，支持文件/内存/socket/fd 四种后端 |
| `rdbSaveInfo` | `server.h:1357` | RDB 保存/加载时传递复制相关元数据 |
| `aofInfo` | `server.h:1414` | 描述单个 AOF 文件（文件名、序号、类型） |
| `aofManifest` | `server.h:1420` | Multi-Part AOF 清单，管理 BASE/INCR/HISTORY 三类文件 |
| `saveparam` | `server.h` | 自动触发 BGSAVE 的条件（seconds + changes） |
| `redisServer` 持久化字段 | `server.h:1659~1714` | 服务器全局持久化状态（aof_buf、dirty、lastsave 等） |

---

### 1.2 `rio` — 统一 IO 抽象层

#### 问题推导

**问题**：RDB 需要写文件，主从复制需要写 socket，AOF 重写需要写内存 buffer，三种场景的 IO 操作完全不同，如何统一？

**需要什么信息？**
- 需要统一的 read/write/tell/flush 接口
- 需要支持 CRC64 校验和的自动计算
- 需要支持限速（max_processing_chunk）防止单次写入过大阻塞
- 不同后端（文件/内存/socket/fd）有各自的私有状态

**推导出的结构**：带函数指针的多态结构体 + union 存储后端私有状态

#### 真实数据结构

```c
// rio.h（完整结构）
struct _rio {
    /* 函数指针：多态接口 */
    size_t (*read)(struct _rio *, void *buf, size_t len);
    size_t (*write)(struct _rio *, const void *buf, size_t len);
    off_t  (*tell)(struct _rio *);
    int    (*flush)(struct _rio *);
    void   (*update_cksum)(struct _rio *, const void *buf, size_t len);

    /* 公共状态 */
    uint64_t cksum, flags;          /* CRC64 校验和 + 错误标志 */
    size_t   processed_bytes;       /* 已读/写字节数 */
    size_t   max_processing_chunk;  /* 单次最大读写块大小（限速用） */

    /* 后端私有状态（union，只有一个生效） */
    union {
        struct { sds ptr; off_t pos; } buffer;          /* 内存 buffer */
        struct { FILE *fp; off_t buffered; off_t autosync; } file;  /* 文件 */
        struct { connection *conn; off_t pos; sds buf;
                 size_t read_limit; size_t read_so_far; } conn;     /* socket */
        struct { int fd; off_t pos; sds buf; } fd;      /* 文件描述符 */
    } io;
};
typedef struct _rio rio;
```

**推导 vs 实际**：与推导完全一致。函数指针实现 C 语言多态，union 节省内存（只有当前后端的字段有效）。

#### 完整分析

**字段含义**：

| 字段 | 类型 | 含义 |
|------|------|------|
| `read/write/tell/flush` | 函数指针 | 多态接口，由 `rioInitWithFile/Buffer/Conn/Fd` 初始化时赋值 |
| `update_cksum` | 函数指针 | CRC64 校验和更新函数，RDB 保存时设为 `rioGenericUpdateChecksum`，不需要时为 NULL |
| `cksum` | uint64_t | 累积的 CRC64 校验和，写入 RDB 文件末尾 |
| `flags` | uint64_t | `RIO_FLAG_READ_ERROR`(1) / `RIO_FLAG_WRITE_ERROR`(2) |
| `processed_bytes` | size_t | 已处理字节数，用于进度回调和限速判断 |
| `max_processing_chunk` | size_t | 单次最大处理块，0 表示不限制；RDB 增量 fsync 时设为 `REDIS_AUTOSYNC_BYTES`(4MB = 1024*1024*4) |
| `io.file.autosync` | off_t | 每写入 autosync 字节后自动 fsync，防止 page cache 积压 |

**sizeof**：**112 bytes**（C 程序实测，含 union 中最大成员 conn 的 32 字节）

**创建位置**：栈上分配，由 `rioInitWithFile(&rdb, fp)` 等函数初始化，不需要 malloc

**关键字段生命周期**：
- `cksum`：`rdbSaveRio()` 开始时为 0，每次 `rioWrite()` 调用 `update_cksum` 累积，最终写入文件末尾 8 字节
- `processed_bytes`：每次 `rioWrite/rioRead` 后累加，用于 `rdbLoadProgressCallback()` 进度上报

#### 设计决策

- **为什么用函数指针而不是 if-else？** 调用方（rdbSaveRio 等）无需关心底层是文件还是 socket，代码更简洁，且可以在运行时切换后端
- **为什么 update_cksum 可以为 NULL？** AOF 不需要 CRC64，设为 NULL 后 `rioWrite` 跳过校验和计算，零开销

---

### 1.3 `rdbSaveInfo` — RDB 复制元数据

#### 问题推导

**问题**：RDB 文件不仅用于本地持久化，还用于主从复制的全量同步。从节点加载 RDB 后需要知道从哪个复制偏移量继续增量同步，这些信息存在哪里？

**推导出的结构**：一个小结构体，保存复制 ID 和偏移量，嵌入 RDB 文件的 AUX 字段

#### 真实数据结构

```c
// server.h:1357
typedef struct rdbSaveInfo {
    /* 保存和加载时都用 */
    int repl_stream_db;     /* 主节点当前选中的 DB，用于 master client 的 SELECT */

    /* 仅加载时用 */
    int repl_id_is_set;     /* repl_id 是否有效 */
    char repl_id[CONFIG_RUN_ID_SIZE+1];  /* 复制 ID（40字节十六进制字符串） */
    long long repl_offset;  /* 复制偏移量 */
} rdbSaveInfo;

#define RDB_SAVE_INFO_INIT {-1,0,"0000000000000000000000000000000000000000",-1}
```

**sizeof**：`4 + 4 + 41 + 8 = 57` 字节（含对齐约 64 字节）

**创建位置**：`rdbPopulateSaveInfo()` 填充，栈上分配，传给 `rdbSave/rdbSaveBackground`

**关键字段生命周期**：
- 保存时：`rdbSaveInfoAuxFields()` 将 `repl_id` 和 `repl_offset` 写入 RDB 文件的 AUX 字段
- 加载时：`rdbLoadRioWithLoadingCtx()` 从 AUX 字段读取，存入 `rsi`，供复制模块使用

---

### 1.4 `aofInfo` — 单个 AOF 文件描述符

#### 问题推导

**问题**：Multi-Part AOF 有多个文件（BASE + 多个 INCR + 多个 HISTORY），每个文件需要记录哪些信息？

**推导出的结构**：文件名 + 序号 + 类型，三个字段足够

#### 真实数据结构

```c
// server.h:1414
typedef struct {
    sds           file_name;  /* 文件名（不含目录路径） */
    long long     file_seq;   /* 文件序号（单调递增，用于排序和命名） */
    aof_file_type file_type;  /* 文件类型：'b'=BASE, 'h'=HISTORY, 'i'=INCR */
} aofInfo;

typedef enum {
    AOF_FILE_TYPE_BASE  = 'b',  /* BASE 文件：最近一次重写的快照 */
    AOF_FILE_TYPE_HIST  = 'h',  /* HISTORY 文件：重写成功后待删除的旧文件 */
    AOF_FILE_TYPE_INCR  = 'i',  /* INCR 文件：重写后的增量命令 */
} aof_file_type;
```

**sizeof**：`8(sds) + 8(long long) + 4(enum) = 20` 字节（含对齐约 24 字节）

**创建位置**：`aofInfoCreate()` 分配，在 `aofLoadManifestFromFile()` 解析 manifest 时创建，或在 `getNewBaseFileNameAndMarkPreAsHistory()` 等函数中创建

**关键字段生命周期**：
- `file_seq`：单调递增，`curr_base_file_seq` 和 `curr_incr_file_seq` 分别追踪
- `file_type`：在 `backgroundRewriteDoneHandler()` 中，旧 INCR 文件被 `markRewrittenIncrAofAsHistory()` 改为 HISTORY 类型

---

### 1.5 `aofManifest` — Multi-Part AOF 清单 ⭐

#### 问题推导

**问题**：Multi-Part AOF 有多个文件，Redis 重启时如何知道哪些文件需要加载、加载顺序是什么？AOF 重写时如何原子切换文件集合？

**需要什么信息？**
- 需要知道当前的 BASE 文件是哪个（只有一个）
- 需要知道所有 INCR 文件（可能有多个，按序号顺序加载）
- 需要知道待删除的 HISTORY 文件（重写成功后异步删除）
- 需要知道当前序号（生成新文件名用）
- 需要知道内存状态是否与磁盘一致（是否需要持久化 manifest）

**推导出的结构**：一个 BASE 指针 + 两个链表（INCR 和 HISTORY）+ 两个序号计数器 + 脏标志

#### 真实数据结构

```c
// server.h:1420
typedef struct {
    aofInfo     *base_aof_info;       /* BASE 文件信息，NULL 表示没有 BASE 文件 */
    list        *incr_aof_list;       /* INCR AOF 链表（重写失败时可能有多个） */
    list        *history_aof_list;    /* HISTORY AOF 链表（等待 BIO 线程异步删除） */
    long long   curr_base_file_seq;   /* 当前 BASE 文件序号 */
    long long   curr_incr_file_seq;   /* 当前 INCR 文件序号 */
    int         dirty;                /* 1=内存与磁盘不一致，需要立即持久化 manifest */
} aofManifest;
```

**推导 vs 实际**：与推导完全一致。`incr_aof_list` 是链表而非单指针，是因为 AOF 重写失败时旧 INCR 文件不会立即删除，可能积累多个。

**sizeof**：`8 + 8 + 8 + 8 + 8 + 4 = 44` 字节（含对齐约 48 字节）

**创建位置**：`aofManifestCreate()` 分配，在 `aofLoadManifestFromDisk()` 中从磁盘加载，保存在 `server.aof_manifest`

**关键字段生命周期**：

| 字段 | 谁设置 | 何时设置 | 谁读取 |
|------|--------|---------|--------|
| `base_aof_info` | `getNewBaseFileNameAndMarkPreAsHistory()` | BGREWRITEAOF 完成时 | `loadAppendOnlyFiles()` 加载时 |
| `incr_aof_list` | `openNewIncrAofForAppend()` | 每次 BGREWRITEAOF 开始前 | `loadAppendOnlyFiles()` 加载时 |
| `history_aof_list` | `markRewrittenIncrAofAsHistory()` | BGREWRITEAOF 完成时 | `aofDelHistoryFiles()` 删除时 |
| `dirty` | 各修改函数 | manifest 内存状态变化时置 1 | `persistAofManifest()` 持久化后清 0 |

**manifest 文件格式**（`appendonly.aof.manifest`）：
```
file appendonly.aof.2.base.rdb seq 2 type b
file appendonly.aof.4.incr.aof seq 4 type i
file appendonly.aof.1.incr.aof seq 1 type h
```

#### 设计决策

- **为什么 INCR 用链表而不是单指针？** 重写失败时旧 INCR 文件不能立即删除（可能还在写入），需要保留多个 INCR 文件，加载时按序号顺序全部重放
- **为什么有 dirty 标志？** manifest 修改后必须立即持久化到磁盘，否则重启后文件集合状态不一致；dirty=1 触发 `persistAofManifest()` 同步写盘

---

### 1.6 `saveparam` — 自动 BGSAVE 触发条件

#### 真实数据结构

```c
// server.h（grep 定位）
struct saveparam {
    time_t seconds;   /* 时间窗口（秒） */
    int changes;      /* 最少变更次数 */
};
```

**含义**：`save 900 1` 表示 900 秒内有 1 次变更就触发 BGSAVE。`server.saveparams` 是数组，`server.saveparamslen` 是长度。

**触发逻辑**（`server.c:1341`）：
```c
if (server.dirty >= sp->changes &&
    server.unixtime - server.lastsave > sp->seconds &&
    (server.unixtime - server.lastbgsave_try > CONFIG_BGSAVE_RETRY_DELAY ||
     server.lastbgsave_status == C_OK))
```

---

### 1.7 `redisServer` 持久化相关字段

#### RDB 相关字段（`server.h:1685~1714`）

```c
long long dirty;                /* 上次 SAVE 后的变更次数（写命令计数） */
long long dirty_before_bgsave;  /* BGSAVE 开始时的 dirty 值（用于失败回滚） */
char *rdb_filename;             /* RDB 文件名（默认 "dump.rdb"） */
int rdb_checksum;               /* 是否启用 CRC64 校验（默认 1） */
time_t lastsave;                /* 上次成功 SAVE 的 Unix 时间戳 */
time_t lastbgsave_try;          /* 上次尝试 BGSAVE 的时间（用于重试间隔） */
time_t rdb_save_time_last;      /* 上次 RDB 保存耗时 */
time_t rdb_save_time_start;     /* 当前 RDB 保存开始时间 */
int rdb_child_type;             /* RDB_CHILD_TYPE_DISK(1) 或 RDB_CHILD_TYPE_SOCKET(2) */
int lastbgsave_status;          /* C_OK 或 C_ERR */
int rdb_save_incremental_fsync; /* 是否增量 fsync（每 4MB 一次，REDIS_AUTOSYNC_BYTES）server.h:1685 */
```

#### AOF 相关字段（`server.h:1659~1692`）

```c
int aof_state;                  /* AOF_OFF(0)/AOF_ON(1)/AOF_WAIT_REWRITE(2) */
int aof_fsync;                  /* AOF_FSYNC_NO(0)/ALWAYS(1)/EVERYSEC(2) */
char *aof_filename;             /* AOF 文件基础名（默认 "appendonly.aof"） */
char *aof_dirname;              /* AOF 目录名（默认 "appendonlydir"） */
int aof_no_fsync_on_rewrite;    /* 重写期间是否跳过 fsync */
int aof_rewrite_perc;           /* 触发重写的增长百分比（默认 100，即翻倍） */
off_t aof_rewrite_min_size;     /* 触发重写的最小文件大小（默认 64MB） */
off_t aof_rewrite_base_size;    /* 上次重写时的文件大小（计算增长率用） */
off_t aof_current_size;         /* 当前 AOF 总大小（BASE + 所有 INCR） */
off_t aof_last_incr_size;       /* 当前 INCR 文件大小 */
off_t aof_last_incr_fsync_offset; /* 已请求 fsync 的 INCR 文件偏移量 */
int aof_rewrite_scheduled;      /* 是否有待执行的重写（BGSAVE 结束后执行） */
sds aof_buf;                    /* AOF 写缓冲区（事件循环结束前刷盘） */
int aof_fd;                     /* 当前 INCR AOF 文件描述符 */
int aof_selected_db;            /* AOF 中最后一次 SELECT 的 DB 编号 */
time_t aof_flush_postponed_start; /* 推迟 flush 的开始时间（EVERYSEC 模式） */
time_t aof_last_fsync;          /* 上次 fsync 的 Unix 时间戳 */
int aof_use_rdb_preamble;       /* BASE 文件是否用 RDB 格式（默认 1） */
aofManifest *aof_manifest;      /* Multi-Part AOF 清单指针 */
```

**关键字段生命周期**：

| 字段 | 谁设置 | 何时 | 谁读取 |
|------|--------|------|--------|
| `dirty` | 每条写命令执行后 `+1` | `call()` 中 `dirty` 差值累加 | `serverCron()` 判断是否触发 BGSAVE |
| `aof_buf` | `feedAppendOnlyFile()` 追加 | 每条写命令执行后 | `flushAppendOnlyFile()` 写盘后清空 |
| `aof_state` | `startAppendOnly()/stopAppendOnly()` | 配置变更或重写完成 | `feedAppendOnlyFile()` 判断是否追加 |
| `aof_fd` | `openNewIncrAofForAppend()` | 每次 BGREWRITEAOF 开始前 | `aofWrite()` 写入 |

---

## 第 2 部分：算法/流程分析

### 2.1 核心流程概览

```mermaid
flowchart TD
    subgraph RDB保存流程
        A[写命令执行] -->|dirty++| B[serverCron检查saveparams]
        B -->|条件满足| C[rdbSaveBackground]
        C -->|fork子进程| D[子进程: rdbSave]
        D --> E[rdbSaveRio: 写magic+AUX+DB数据+EOF+CRC64]
        E --> F[fflush+fsync+rename原子替换]
        F --> G[父进程: backgroundSaveDoneHandler]
        G -->|dirty -= dirty_before_bgsave| H[更新lastsave]
    end

    subgraph AOF写入流程
        I[写命令执行] -->|call后| J[feedAppendOnlyFile]
        J -->|RESP格式| K[追加到aof_buf]
        K -->|事件循环结束前| L[flushAppendOnlyFile]
        L -->|aofWrite| M[写入aof_fd]
        M -->|ALWAYS: 立即fsync| N[redis_fsync]
        M -->|EVERYSEC: 后台fsync| O[aof_background_fsync]
        M -->|NO: 不fsync| P[由OS决定]
    end

    subgraph AOF重写流程
        Q[BGREWRITEAOF] --> R[rewriteAppendOnlyFileBackground]
        R -->|openNewIncrAofForAppend| S[父进程打开新INCR文件]
        R -->|fork子进程| T[子进程: rewriteAppendOnlyFile]
        T -->|写临时BASE文件| U[temp-rewriteaof-bg-PID.aof]
        U -->|exitFromChild| V[父进程: backgroundRewriteDoneHandler]
        V -->|rename临时文件| W[新BASE文件生效]
        V -->|markRewrittenIncrAofAsHistory| X[旧INCR→HISTORY]
        V -->|persistAofManifest| Y[更新manifest文件]
        Y -->|aofDelHistoryFiles| Z[BIO线程异步删除HISTORY]
    end
```

---

### 2.2 RDB 保存流程：`rdbSave()` + `rdbSaveBackground()`

#### 解决什么问题？

将内存中所有数据库的数据序列化为 RDB 格式写入磁盘文件，同时保证：
1. **原子性**：先写临时文件，成功后 `rename()` 原子替换，避免写到一半崩溃导致文件损坏
2. **非阻塞**：`BGSAVE` 通过 `fork()` 在子进程中执行，父进程继续服务请求

#### 源码位置：`rdb.c:1393~1465`（rdbSave）、`rdb.c:1466~1500`（rdbSaveBackground）

#### `rdbSaveBackground()` 真实源码 + 逐行注释

```c
// rdb.c:1466
int rdbSaveBackground(int req, char *filename, rdbSaveInfo *rsi) {
    pid_t childpid;

    if (hasActiveChildProcess()) return C_ERR;  // ★ 已有子进程（RDB/AOF重写）则拒绝，同一时刻只允许一个子进程
    server.stat_rdb_saves++;                     // ★ 统计计数

    server.dirty_before_bgsave = server.dirty;   // ★ 记录 fork 前的 dirty 值，用于 BGSAVE 完成后计算实际变更数
    server.lastbgsave_try = time(NULL);          // ★ 记录尝试时间，用于重试间隔判断

    if ((childpid = redisFork(CHILD_TYPE_RDB)) == 0) {
        /* ===== 子进程路径 ===== */
        int retval;
        redisSetProcTitle("redis-rdb-bgsave");   // ★ 修改进程名，便于 ps 识别
        redisSetCpuAffinity(server.bgsave_cpulist); // ★ CPU 亲和性设置
        retval = rdbSave(req, filename, rsi);    // ★ 核心：执行实际的 RDB 保存
        if (retval == C_OK) {
            sendChildCowInfo(CHILD_INFO_TYPE_RDB_COW_SIZE, "RDB"); // ★ 向父进程报告 COW 内存消耗
        }
        exitFromChild((retval == C_OK) ? 0 : 1); // ★ 退出子进程（不用 exit()，避免 atexit 钩子）
    } else {
        /* ===== 父进程路径 ===== */
        if (childpid == -1) {
            server.lastbgsave_status = C_ERR;
            serverLog(LL_WARNING, "Can't save in background: fork: %s", strerror(errno));
            return C_ERR;
        }
        serverLog(LL_NOTICE, "Background saving started by pid %ld", (long) childpid);
        server.rdb_save_time_start = time(NULL); // ★ 记录开始时间
        server.rdb_child_type = RDB_CHILD_TYPE_DISK; // ★ 标记子进程类型为磁盘 RDB
        return C_OK;                             // ★ 父进程立即返回，不阻塞
    }
    return C_OK;
}
```

#### `rdbSave()` 真实源码 + 逐行注释

```c
// rdb.c:1393
int rdbSave(int req, char *filename, rdbSaveInfo *rsi) {
    char tmpfile[256];
    FILE *fp = NULL;
    rio rdb;
    int error = 0;

    snprintf(tmpfile, 256, "temp-%d.rdb", (int) getpid()); // ★ 临时文件名含 PID，避免多进程冲突
    fp = fopen(tmpfile, "w");
    if (!fp) { /* ... 错误处理 ... */ return C_ERR; }

    rioInitWithFile(&rdb, fp);   // ★ 初始化 rio，绑定文件后端
    startSaving(RDBFLAGS_NONE);  // ★ 设置 server.loading=1，更新统计

    if (server.rdb_save_incremental_fsync)
        rioSetAutoSync(&rdb, REDIS_AUTOSYNC_BYTES); // ★ 每 4MB 自动 fsync（REDIS_AUTOSYNC_BYTES=4MB），防止 page cache 积压导致最终 fsync 阻塞

    if (rdbSaveRio(req, &rdb, &error, RDBFLAGS_NONE, rsi) == C_ERR) {
        errno = error;
        goto werr; // ★ 写入失败跳到错误处理
    }

    if (fflush(fp)) { goto werr; }   // ★ 刷用户态缓冲区到内核
    if (fsync(fileno(fp))) { goto werr; } // ★ 强制刷内核缓冲区到磁盘（数据安全关键步骤）
    if (fclose(fp)) { fp = NULL; goto werr; }
    fp = NULL;

    /* ★ 原子替换：rename() 是原子操作，要么成功要么失败，不会出现半截文件 */
    if (rename(tmpfile, filename) == -1) {
        unlink(tmpfile);
        stopSaving(0);
        return C_ERR;
    }
    if (fsyncFileDir(filename) == -1) { goto werr; } // ★ fsync 目录，确保 rename 持久化（目录项更新也需要 fsync）

    serverLog(LL_NOTICE, "DB saved on disk");
    server.dirty = 0;                    // ★ 重置 dirty 计数（注意：BGSAVE 完成后在父进程中用 dirty -= dirty_before_bgsave）
    server.lastsave = time(NULL);        // ★ 更新最后保存时间
    server.lastbgsave_status = C_OK;
    stopSaving(1);
    return C_OK;

werr:
    if (fp) fclose(fp);
    unlink(tmpfile);  // ★ 删除临时文件，避免残留
    stopSaving(0);
    return C_ERR;
}
```

#### 设计决策

- **为什么 dirty 在子进程中清零，父进程中用减法？** 子进程 `fork()` 后有独立的内存空间，子进程中 `server.dirty = 0` 不影响父进程。父进程在 `backgroundSaveDoneHandlerDisk()` 中执行 `server.dirty -= server.dirty_before_bgsave`，这样 BGSAVE 期间父进程新增的写操作不会被错误清零
- **为什么要 fsyncFileDir？** `rename()` 只保证文件内容原子替换，但目录项的更新（inode 指向新文件）可能还在 page cache 中，`fsyncFileDir()` 确保目录项也落盘

---

### 2.3 RDB 文件格式：`rdbSaveRio()` 专项深挖

#### 解决什么问题？

定义 RDB 文件的二进制格式，使 Redis 能够将内存数据序列化为紧凑的二进制文件，并在重启时快速反序列化。核心挑战：**如何在文件紧凑性、加载速度、主从复制兼容性之间取得平衡**。

#### 阶段划分（`rdb.c:1323`，函数体约 48 行，但调用链深）

| 阶段 | 函数 | 写入内容 | 设计目的 |
|------|------|---------|---------|
| 1 | `rdbWriteRaw` | 9字节魔数 `REDIS0010` | 文件标识 + 版本号 |
| 2 | `rdbSaveInfoAuxFields` | AUX 字段（元数据） | 主从复制恢复、调试信息 |
| 3 | `rdbSaveModulesAux` | 模块 AUX 数据（BEFORE） | 模块扩展点 |
| 4 | `rdbSaveFunctions` | Lua/JS 函数库 | Redis 7.0 新增 |
| 5 | `rdbSaveDb` × N | 每个 DB 的所有 key-value | 核心数据 |
| 6 | `rdbSaveType(EOF)` | 1字节 `0xFF` | 结束标志 |
| 7 | `rioWrite(cksum)` | 8字节 CRC64 | 完整性校验 |

#### `rdbSaveRio()` 完整源码逐行注释（`rdb.c:1323`）

```c
// rdb.c:1323
int rdbSaveRio(int req, rio *rdb, int *error, int rdbflags, rdbSaveInfo *rsi) {
    char magic[10];
    uint64_t cksum;
    long key_counter = 0;
    int j;

    /* ★ 启用 CRC64 校验和计算：将 update_cksum 函数指针设为 rioGenericUpdateChecksum。
     *    之后每次调用 rioWrite() 都会自动累积校验和到 rdb->cksum。
     *    如果 rdb_checksum=0（禁用），update_cksum 保持 NULL，rioWrite 跳过校验和计算。
     *    设计：用函数指针而非 if-else，调用方无需关心是否启用校验，零开销切换。
     */
    if (server.rdb_checksum)
        rdb->update_cksum = rioGenericUpdateChecksum;

    /* ★ 写魔数：固定 9 字节 "REDIS0010"
     *    格式："REDIS" + 4位十进制版本号（RDB_VERSION=10 → "0010"）
     *    为什么是 9 字节而不是 10？snprintf 写了 9 个有效字符 + 1 个 '\0'，
     *    rdbWriteRaw 只写 9 字节（不含 '\0'）。
     */
    snprintf(magic, sizeof(magic), "REDIS%04d", RDB_VERSION);
    if (rdbWriteRaw(rdb, magic, 9) == -1) goto werr;

    /* ★ 写 AUX 字段（元数据）：redis-ver, redis-bits, ctime, used-mem 等
     *    AUX 字段必须在所有 DB 数据之前写入，加载时先读取元数据再读数据。
     *    如果 rsi != NULL（主从复制场景），还会写入 repl-id 和 repl-offset，
     *    从节点加载 RDB 后可以直接用这些信息做 PSYNC，无需全量同步。
     */
    if (rdbSaveInfoAuxFields(rdb, rdbflags, rsi) == -1) goto werr;

    /* ★ 写模块 AUX 数据（BEFORE_RDB 时机）
     *    req 参数控制是否跳过：SLAVE_REQ_RDB_EXCLUDE_DATA 表示只要函数库，不要数据
     *    （用于 SYNC 时只传输函数库的场景）
     */
    if (!(req & SLAVE_REQ_RDB_EXCLUDE_DATA) &&
        rdbSaveModulesAux(rdb, REDISMODULE_AUX_BEFORE_RDB) == -1) goto werr;

    /* ★ 写 Functions（Redis 7.0 新增的 Lua/JS 函数库）
     *    SLAVE_REQ_RDB_EXCLUDE_FUNCTIONS：从节点请求不包含函数库时跳过
     */
    if (!(req & SLAVE_REQ_RDB_EXCLUDE_FUNCTIONS) &&
        rdbSaveFunctions(rdb) == -1) goto werr;

    /* ★ 遍历所有 DB（0 ~ server.dbnum-1），逐个写入
     *    SLAVE_REQ_RDB_EXCLUDE_DATA：只传函数库模式，跳过所有 DB 数据
     */
    if (!(req & SLAVE_REQ_RDB_EXCLUDE_DATA)) {
        for (j = 0; j < server.dbnum; j++) {
            if (rdbSaveDb(rdb, j, rdbflags, &key_counter) == -1) goto werr;
        }
    }

    if (!(req & SLAVE_REQ_RDB_EXCLUDE_DATA) &&
        rdbSaveModulesAux(rdb, REDISMODULE_AUX_AFTER_RDB) == -1) goto werr;

    /* ★ 写 EOF 操作码（0xFF）：标志数据区结束
     *    加载时遇到 0xFF 就停止读取 key-value，开始读 CRC64
     */
    if (rdbSaveType(rdb, RDB_OPCODE_EOF) == -1) goto werr;

    /* ★ 写 CRC64 校验和（8字节）
     *    rdb->cksum 是整个文件写入过程中累积的校验和（每次 rioWrite 都更新）。
     *    memrev64ifbe：大端机器上需要字节序转换（RDB 文件用小端存储 CRC64）。
     *    注意：写 CRC64 本身不会更新校验和（因为 rioWrite 会更新，但加载时
     *    会把文件末尾 8 字节当作校验和读取，而不是继续累积）。
     */
    cksum = rdb->cksum;
    memrev64ifbe(&cksum);
    if (rioWrite(rdb, &cksum, 8) == 0) goto werr;
    return C_OK;

werr:
    if (error) *error = errno;
    return C_ERR;
}
```

#### `rdbSaveInfoAuxFields()` 深挖：AUX 字段的写入顺序设计（`rdb.c:1162`）

```c
// rdb.c:1162
int rdbSaveInfoAuxFields(rio *rdb, int rdbflags, rdbSaveInfo *rsi) {
    int redis_bits = (sizeof(void*) == 8) ? 64 : 32;  // ★ 检测 64/32 位系统
    int aof_base = (rdbflags & RDBFLAGS_AOF_PREAMBLE) != 0;  // ★ 是否是 AOF 混合模式的 RDB 前缀

    /* ★ 固定元数据（无论是否有主从复制，都写入）
     *    写入顺序有意义：redis-ver 必须第一个写，因为加载时需要先知道版本号
     *    才能决定如何解析后续字段（不同版本的 AUX 字段可能不同）
     */
    if (rdbSaveAuxFieldStrStr(rdb, "redis-ver", REDIS_VERSION) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "redis-bits", redis_bits) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "ctime", time(NULL)) == -1) return -1;
    if (rdbSaveAuxFieldStrInt(rdb, "used-mem", zmalloc_used_memory()) == -1) return -1;

    /* ★ 主从复制元数据（仅当 rsi != NULL 时写入）
     *    rsi 由 rdbSave() 的调用方传入：
     *    - BGSAVE 触发的 RDB：rsi 包含当前的 repl_stream_db/repl_id/repl_offset
     *    - 主节点发送 RDB 给从节点：rsi 包含主节点的复制状态
     *    从节点加载 RDB 后，用这些信息初始化自己的复制状态，
     *    下次断线重连时可以直接用 repl-id + repl-offset 做 PSYNC，避免全量同步
     */
    if (rsi) {
        if (rdbSaveAuxFieldStrInt(rdb, "repl-stream-db", rsi->repl_stream_db) == -1) return -1;
        if (rdbSaveAuxFieldStrStr(rdb, "repl-id", server.replid) == -1) return -1;
        if (rdbSaveAuxFieldStrInt(rdb, "repl-offset", server.master_repl_offset) == -1) return -1;
    }

    /* ★ AOF 混合模式标志：aof-base=1 表示这个 RDB 是 AOF 文件的前缀部分
     *    加载时需要知道这个标志，以便在 RDB 数据后继续读取 AOF 增量数据
     */
    if (rdbSaveAuxFieldStrInt(rdb, "aof-base", aof_base) == -1) return -1;
    return 1;
}
```

**AUX 字段的二进制格式**（每个字段都是一个 `0xFA key value` 三元组）：

```
0xFA                    ← RDB_OPCODE_AUX（1字节）
<length-encoded string> ← key（如 "redis-ver"）
<length-encoded string> ← value（如 "7.0.15"）
```

**设计决策：为什么 `redis-ver` 必须第一个写？**

加载 RDB 时，`rdbLoadRio()` 遇到 `0xFA` 就读取 AUX 字段。如果 `redis-ver` 不是第一个，加载器在读到版本号之前就可能遇到它不认识的字段（新版本新增的字段），无法判断是否应该报错还是忽略。`redis-ver` 第一个写，加载器可以立即知道文件版本，决定后续字段的解析策略。

#### `rdbSaveLen()` 变长编码深挖：为什么这样设计（`rdb.c:163`）

```c
// rdb.c:163
int rdbSaveLen(rio *rdb, uint64_t len) {
    unsigned char buf[2];
    size_t nwritten;

    if (len < (1<<6)) {
        /* ★ 6位长度（0~63）：1字节
         *    格式：[00 xxxxxx]（高2位=00，低6位=长度）
         *    覆盖场景：绝大多数短字符串（key 名通常 < 64 字节）
         */
        buf[0] = (len & 0xFF) | (RDB_6BITLEN << 6);  // RDB_6BITLEN=0
        if (rdbWriteRaw(rdb, buf, 1) == -1) return -1;
        nwritten = 1;
    } else if (len < (1<<14)) {
        /* ★ 14位长度（64~16383）：2字节
         *    格式：[01 xxxxxx] [yyyyyyyy]（高2位=01，后14位=长度）
         *    覆盖场景：中等长度字符串（value 通常 < 16KB）
         */
        buf[0] = ((len >> 8) & 0xFF) | (RDB_14BITLEN << 6);  // RDB_14BITLEN=1
        buf[1] = len & 0xFF;
        if (rdbWriteRaw(rdb, buf, 2) == -1) return -1;
        nwritten = 2;
    } else if (len <= UINT32_MAX) {
        /* ★ 32位长度：5字节（1字节标志 + 4字节大端长度）
         *    格式：[10 000000] [4字节大端整数]
         *    注意：这里用大端（htonl），与 CRC64 的小端不同！
         *    原因：历史遗留，RDB 格式在不同字段用了不同字节序
         */
        buf[0] = RDB_32BITLEN;  // = 0x80
        if (rdbWriteRaw(rdb, buf, 1) == -1) return -1;
        uint32_t len32 = htonl(len);
        if (rdbWriteRaw(rdb, &len32, 4) == -1) return -1;
        nwritten = 1 + 4;
    } else {
        /* ★ 64位长度：9字节（1字节标志 + 8字节大端长度）
         *    覆盖场景：超大 value（如 > 4GB 的 Stream）
         */
        buf[0] = RDB_64BITLEN;  // = 0x81
        if (rdbWriteRaw(rdb, buf, 1) == -1) return -1;
        len = htonu64(len);
        if (rdbWriteRaw(rdb, &len, 8) == -1) return -1;
        nwritten = 1 + 8;
    }
    return nwritten;
}
```

**变长编码节省空间的量化分析**：

| 长度范围 | 变长编码字节数 | 固定 8 字节编码 | 节省 |
|---------|-------------|--------------|------|
| 0~63 | **1字节** | 8字节 | 87.5% |
| 64~16383 | **2字节** | 8字节 | 75% |
| 16384~4GB | **5字节** | 8字节 | 37.5% |
| >4GB | **9字节** | 8字节 | -12.5%（极少见） |

对于典型 Redis 数据（key 长度 < 64，value 长度 < 16384），变长编码将长度字段从 8 字节压缩到 1~2 字节，节省大量空间。

**特殊编码（高2位=11）**：

| 编码值 | 含义 | 字节数 |
|-------|------|--------|
| `0xC0` (11 000000) | INT8 整数编码 | 2（标志+1字节整数） |
| `0xC1` (11 000001) | INT16 整数编码 | 3 |
| `0xC2` (11 000010) | INT32 整数编码 | 5 |
| `0xC3` (11 000011) | LZF 压缩字符串 | 变长 |

#### `rdbSaveDb()` 深挖：RESIZEDB 和 COW 优化（`rdb.c:1247`）

```c
// rdb.c:1247
ssize_t rdbSaveDb(rio *rdb, int dbid, int rdbflags, long *key_counter) {
    dictIterator *di;
    dictEntry *de;
    ssize_t written = 0;
    ssize_t res;
    static long long info_updated_time = 0;
    char *pname = (rdbflags & RDBFLAGS_AOF_PREAMBLE) ? "AOF rewrite" : "RDB";

    redisDb *db = server.db + dbid;
    dict *d = db->dict;
    if (dictSize(d) == 0) return 0;  // ★ 空 DB 直接跳过，不写 SELECTDB opcode
    di = dictGetSafeIterator(d);     // ★ 安全迭代器：允许迭代过程中修改 dict（BGSAVE 子进程不需要，但统一用安全迭代器）

    /* ★ 写 SELECTDB opcode + DB 编号
     *    格式：0xFE <length-encoded dbid>
     *    加载时遇到 0xFE 就知道后续 key-value 属于哪个 DB
     */
    if ((res = rdbSaveType(rdb, RDB_OPCODE_SELECTDB)) < 0) goto werr;
    written += res;
    if ((res = rdbSaveLen(rdb, dbid)) < 0) goto werr;
    written += res;

    /* ★ 写 RESIZEDB opcode + dict_size + expires_size
     *    格式：0xFB <dict_size> <expires_size>
     *    设计目的：加载时预先知道 DB 的大小，可以一次性分配足够的 dict 容量，
     *    避免渐进式 rehash 的开销。这是 Redis 4.0 引入的优化，
     *    加载速度提升约 20%（减少了 rehash 次数）。
     */
    uint64_t db_size = dictSize(db->dict);
    uint64_t expires_size = dictSize(db->expires);
    if ((res = rdbSaveType(rdb, RDB_OPCODE_RESIZEDB)) < 0) goto werr;
    written += res;
    if ((res = rdbSaveLen(rdb, db_size)) < 0) goto werr;
    written += res;
    if ((res = rdbSaveLen(rdb, expires_size)) < 0) goto werr;
    written += res;

    /* ★ 遍历 DB 中的所有 key-value */
    while((de = dictNext(di)) != NULL) {
        sds keystr = dictGetKey(de);
        robj key, *o = dictGetVal(de);
        long long expire;
        size_t rdb_bytes_before_key = rdb->processed_bytes;  // ★ 记录写入前的字节数

        initStaticStringObject(key, keystr);  // ★ 栈上创建临时 robj，避免堆分配
        expire = getExpire(db, &key);
        if ((res = rdbSaveKeyValuePair(rdb, &key, o, expire, dbid)) < 0) goto werr;
        written += res;

        /* ★ COW（Copy-On-Write）优化：BGSAVE 子进程写完一个对象后，
         *    调用 dismissObject() 提示 OS 释放该对象的物理内存页。
         *    原理：BGSAVE 是 fork 出的子进程，与父进程共享内存页（COW）。
         *    子进程写完某个对象后，这个对象的内存页对子进程已无用，
         *    通过 madvise(MADV_DONTNEED) 告诉 OS 可以回收这些页，
         *    减少子进程的内存占用，降低 COW 触发概率（父进程修改数据时
         *    不需要复制子进程已经释放的页）。
         */
        size_t dump_size = rdb->processed_bytes - rdb_bytes_before_key;
        if (server.in_fork_child) dismissObject(o, dump_size);

        /* ★ 每 1024 个 key 检查一次是否需要更新子进程进度信息
         *    避免每个 key 都调用 mstime()（系统调用开销）
         *    每秒更新一次进度，父进程通过 pipe 读取进度显示在 INFO 中
         */
        if (((*key_counter)++ & 1023) == 0) {
            long long now = mstime();
            if (now - info_updated_time >= 1000) {
                sendChildInfo(CHILD_INFO_TYPE_CURRENT_INFO, *key_counter, pname);
                info_updated_time = now;
            }
        }
    }

    dictReleaseIterator(di);
    return written;

werr:
    dictReleaseIterator(di);
    return -1;
}
```

#### CRC64 校验和的写入时机分析

```
写入流程：
  rdbSaveRio 开始
    ↓
  rdb->update_cksum = rioGenericUpdateChecksum  ← 启用校验和累积
    ↓
  每次 rioWrite() 调用：
    if (rdb->update_cksum) rdb->update_cksum(rdb, buf, len)
    → 累积到 rdb->cksum
    ↓
  写完所有数据（包括 0xFF EOF opcode）
    ↓
  cksum = rdb->cksum  ← 此时 cksum 包含了从魔数到 EOF 的所有字节的校验和
  memrev64ifbe(&cksum)  ← 大端机器转字节序
  rioWrite(rdb, &cksum, 8)  ← 写入文件末尾
    ↓
  注意：写 CRC64 本身也会触发 update_cksum，但加载时不会把 CRC64 字节
  纳入校验计算（加载器在读到 EOF opcode 后停止累积，单独读取最后 8 字节比较）
```

**设计决策：为什么 CRC64 在 EOF opcode 之后而不是之前？**

如果 CRC64 在 EOF 之前，加载器需要先读完所有数据才能知道 CRC64 的位置（因为数据是变长的）。放在文件末尾，加载器可以在读完所有数据后直接读取最后 8 字节做校验，无需两次遍历文件。

#### RDB 文件完整二进制布局

```
┌─────────────────────────────────────────────────────────────┐
│ "REDIS0010"  (9 bytes)  魔数 + 版本号                        │
├─────────────────────────────────────────────────────────────┤
│ 0xFA "redis-ver"  "7.0.x"    AUX: Redis 版本（必须第一个）   │
│ 0xFA "redis-bits" 64         AUX: 系统位数                  │
│ 0xFA "ctime"      <时间戳>   AUX: 创建时间                  │
│ 0xFA "used-mem"   <字节数>   AUX: 内存使用量                 │
│ 0xFA "repl-id"    <40字节>   AUX: 复制 ID（有主从时才有）    │
│ 0xFA "repl-offset" <偏移量>  AUX: 复制偏移量（有主从时才有） │
│ 0xFA "aof-base"   0/1        AUX: 是否是 AOF 混合模式前缀   │
├─────────────────────────────────────────────────────────────┤
│ 0xFE <dbid>                  SELECTDB: 切换到 DB 0          │
│ 0xFB <dict_size> <exp_size>  RESIZEDB: 预分配 dict 容量     │
│ [0xFC <8字节毫秒时间戳>]      EXPIRETIME_MS（可选）          │
│ [0xF8 <LRU空闲时间>]         IDLE（可选，LRU 模式）          │
│ [0xF9 <LFU频率>]             FREQ（可选，LFU 模式）          │
│ <type> <key> <value>         key-value 对（重复）            │
│ ...                                                         │
│ 0xFE <dbid>                  SELECTDB: 切换到 DB 1（如有）  │
│ 0xFB <dict_size> <exp_size>  RESIZEDB                       │
│ <type> <key> <value>         ...                            │
├─────────────────────────────────────────────────────────────┤
│ 0xFF                         EOF opcode                     │
│ <8字节 CRC64>                 校验和（小端序）               │
└─────────────────────────────────────────────────────────────┘
```

---

### 2.4 AOF 写入流程：`feedAppendOnlyFile()` + `flushAppendOnlyFile()`

#### 解决什么问题？

将每条写命令以 RESP 格式追加到 AOF 文件，保证 Redis 重启后能通过重放命令恢复数据。核心挑战：**如何在数据安全性和写入性能之间取得平衡**。

#### 源码位置：`aof.c:1309`（feedAppendOnlyFile）、`aof.c:1062`（flushAppendOnlyFile）

#### `feedAppendOnlyFile()` 真实源码 + 逐行注释

```c
// aof.c:1309
void feedAppendOnlyFile(int dictid, robj **argv, int argc) {
    sds buf = sdsempty();

    /* ★ 时间戳注解（aof-timestamp-enabled 配置，默认关闭） */
    if (server.aof_timestamp_enabled) {
        sds ts = genAofTimestampAnnotationIfNeeded(0);
        if (ts != NULL) { buf = sdscatsds(buf, ts); sdsfree(ts); }
    }

    /* ★ 如果当前 DB 与 AOF 中最后一次 SELECT 的 DB 不同，先写 SELECT 命令 */
    if (dictid != server.aof_selected_db) {
        char seldb[64];
        snprintf(seldb, sizeof(seldb), "%d", dictid);
        buf = sdscatprintf(buf, "*2\r\n$6\r\nSELECT\r\n$%lu\r\n%s\r\n",
            (unsigned long)strlen(seldb), seldb);
        server.aof_selected_db = dictid; // ★ 更新 AOF 中的当前 DB
    }

    /* ★ 将命令序列化为 RESP 格式追加到 buf */

    buf = catAppendOnlyGenericCommand(buf, argc, argv);

    /* ★ 追加到 server.aof_buf（事件循环结束前统一刷盘） */
    if (server.aof_state == AOF_ON ||
        (server.aof_state == AOF_WAIT_REWRITE && server.child_type == CHILD_TYPE_AOF))
    {
        server.aof_buf = sdscatlen(server.aof_buf, buf, sdslen(buf));
    }
    // ★ 注意：AOF_WAIT_REWRITE 且没有 AOF 子进程时，命令不写入 aof_buf
    // 这是因为此时还没有 INCR 文件，等 BGREWRITEAOF 完成后再开始追加

    sdsfree(buf);
}
```

#### `flushAppendOnlyFile()` 核心逻辑（分层剥离后）

```c
// aof.c:1062
void flushAppendOnlyFile(int force) {
    ssize_t nwritten;

    /* ★ 快速路径：buf 为空时，仅在需要时补一次 fsync */
    if (sdslen(server.aof_buf) == 0) {
        if (server.aof_fsync == AOF_FSYNC_EVERYSEC &&
            server.aof_last_incr_fsync_offset != server.aof_last_incr_size &&
            server.unixtime > server.aof_last_fsync &&
            !(sync_in_progress = aofFsyncInProgress())) {
            goto try_fsync; // ★ 上一秒有数据写入但还没 fsync，补一次
        }
        return;
    }

    /* ★ EVERYSEC 模式：如果后台 fsync 还在进行，最多推迟 2 秒 */
    if (server.aof_fsync == AOF_FSYNC_EVERYSEC && !force) {
        if (sync_in_progress) {
            if (server.aof_flush_postponed_start == 0) {
                server.aof_flush_postponed_start = server.unixtime;
                return; // ★ 第一次推迟，记录时间后返回
            } else if (server.unixtime - server.aof_flush_postponed_start < 2) {
                return; // ★ 推迟不超过 2 秒
            }
            /* ★ 超过 2 秒必须强制写入，即使 fsync 还没完成 */
            server.aof_delayed_fsync++;
        }
    }

    /* ★ 核心写入：将 aof_buf 写入 aof_fd（当前 INCR 文件） */
    nwritten = aofWrite(server.aof_fd, server.aof_buf, sdslen(server.aof_buf));

    /* ★ 写入成功后更新大小统计 */
    server.aof_current_size += nwritten;
    server.aof_last_incr_size += nwritten;

    /* ★ 复用 buf：小于 4KB 时 sdsclear（保留内存），否则 sdsfree（释放内存） */
    if ((sdslen(server.aof_buf) + sdsavail(server.aof_buf)) < 4000) {
        sdsclear(server.aof_buf);
    } else {
        sdsfree(server.aof_buf);
        server.aof_buf = sdsempty();
    }

try_fsync:
    if (server.aof_no_fsync_on_rewrite && hasActiveChildProcess()) return; // ★ 重写期间跳过 fsync

    if (server.aof_fsync == AOF_FSYNC_ALWAYS) {
        /* ★ ALWAYS 模式：每次写入后立即 fdatasync（不刷元数据，比 fsync 快） */
        if (redis_fsync(server.aof_fd) == -1) {
            serverLog(LL_WARNING, "Can't persist AOF for fsync error...");
            exit(1); // ★ ALWAYS 模式下 fsync 失败直接退出，因为已向客户端承诺数据持久化
        }
        server.aof_last_incr_fsync_offset = server.aof_last_incr_size;
        server.aof_last_fsync = server.unixtime;
    } else if (server.aof_fsync == AOF_FSYNC_EVERYSEC &&
               server.unixtime > server.aof_last_fsync) {
        if (!sync_in_progress) {
            aof_background_fsync(server.aof_fd); // ★ EVERYSEC 模式：提交给 BIO 线程异步 fsync
            server.aof_last_incr_fsync_offset = server.aof_last_incr_size;
        }
        server.aof_last_fsync = server.unixtime;
    }
    /* ★ NO 模式：不调用 fsync，完全依赖 OS 的 page cache 刷盘策略 */
}
```

**三种 fsync 策略对比**：

| 策略 | 调用时机 | 最大数据丢失 | 性能影响 | 适用场景 |
|------|---------|------------|---------|---------|
| `AOF_FSYNC_NO` | 从不 | 取决于 OS（通常 30s） | 最高 | 对数据安全要求低 |
| `AOF_FSYNC_EVERYSEC` | 每秒一次（BIO 线程） | 最多 1 秒 | 中（默认） | 生产环境推荐 |
| `AOF_FSYNC_ALWAYS` | 每条命令 | 0（最多 1 条） | 最低（磁盘 IOPS 瓶颈） | 金融级数据安全 |

#### 设计决策

- **为什么先写 buf 再批量刷盘，而不是直接写文件？** 减少系统调用次数。高并发时每秒可能有数万条命令，每条都 write() 会产生大量系统调用开销；先缓冲到 `aof_buf`，事件循环结束前一次性 write()
- **为什么 EVERYSEC 模式最多推迟 2 秒？** 如果后台 fsync 一直没完成（磁盘 IO 繁忙），无限推迟会导致 `aof_buf` 无限增长，内存溢出；2 秒是经验值，超过后强制写入

---

### 2.5 AOF 重写流程：`rewriteAppendOnlyFileBackground()` + `backgroundRewriteDoneHandler()`

#### 解决什么问题？

AOF 文件随时间增长，同一个 key 可能有大量历史命令（如 `INCR counter` 执行了 100 万次）。AOF 重写将当前内存状态压缩为最小命令集，减小文件体积，加速重启恢复。

#### 源码位置：`aof.c:2431`（rewriteAppendOnlyFileBackground）、`aof.c:2572`（backgroundRewriteDoneHandler）

#### `rewriteAppendOnlyFileBackground()` 真实源码 + 逐行注释

```c
// aof.c:2431
int rewriteAppendOnlyFileBackground(void) {
    pid_t childpid;

    if (hasActiveChildProcess()) return C_ERR; // ★ 同一时刻只允许一个子进程

    /* ★ 确保 AOF 目录存在（Multi-Part AOF 需要独立目录） */
    if (dirCreateIfMissing(server.aof_dirname) == -1) { /* ... */ return C_ERR; }

    server.aof_selected_db = -1;  // ★ 强制下次 feedAppendOnlyFile 写 SELECT 命令
    flushAppendOnlyFile(1);       // ★ 强制刷盘当前 aof_buf，确保 INCR 文件完整

    /* ★ 关键：在 fork 之前打开新的 INCR 文件
     * 父进程 fork 后继续写新 INCR 文件，子进程写临时 BASE 文件
     * 这样父进程的新写入不会丢失 */
    if (openNewIncrAofForAppend() != C_OK) { /* ... */ return C_ERR; }

    server.stat_aof_rewrites++;
    if ((childpid = redisFork(CHILD_TYPE_AOF)) == 0) {
        /* ===== 子进程路径 ===== */
        char tmpfile[256];
        redisSetProcTitle("redis-aof-rewrite");
        snprintf(tmpfile, 256, "temp-rewriteaof-bg-%d.aof", (int) getpid());
        if (rewriteAppendOnlyFile(tmpfile) == C_OK) {
            /* ★ 子进程将当前内存状态写入临时 BASE 文件（RDB 格式或 AOF 格式） */
            sendChildCowInfo(CHILD_INFO_TYPE_AOF_COW_SIZE, "AOF rewrite");
            exitFromChild(0);
        } else {
            exitFromChild(1);
        }
    } else {
        /* ===== 父进程路径 ===== */
        if (childpid == -1) { /* ... */ return C_ERR; }
        server.aof_rewrite_scheduled = 0;
        server.aof_rewrite_time_start = time(NULL);
        return C_OK; // ★ 父进程立即返回，继续服务请求，新写入追加到新 INCR 文件
    }
    return C_OK;
}
```

#### `backgroundRewriteDoneHandler()` 核心逻辑 + 逐行注释

```c
// aof.c:2572
void backgroundRewriteDoneHandler(int exitcode, int bysignal) {
    if (!bysignal && exitcode == 0) {
        /* ===== 重写成功路径 ===== */
        char tmpfile[256];
        snprintf(tmpfile, 256, "temp-rewriteaof-bg-%d.aof", (int)server.child_pid);

        /* ★ 复制一份 manifest 用于修改（不直接修改 server.aof_manifest，失败时可回滚） */
        aofManifest *temp_am = aofManifestDup(server.aof_manifest);

        /* ★ 获取新 BASE 文件名，并将旧 BASE 文件标记为 HISTORY 类型 */
        sds new_base_filename = getNewBaseFileNameAndMarkPreAsHistory(temp_am);
        sds new_base_filepath = makePath(server.aof_dirname, new_base_filename);

        /* ★ 原子 rename：将临时 BASE 文件重命名为正式 BASE 文件 */
        if (rename(tmpfile, new_base_filepath) == -1) {
            /* 失败：回滚 temp_am，不更新 server.aof_manifest */
            aofManifestFree(temp_am);
            server.stat_aofrw_consecutive_failures++;
            goto cleanup;
        }

        /* ★ 如果是首次开启 AOF（AOF_WAIT_REWRITE 状态），还需要 rename 临时 INCR 文件 */
        if (server.aof_state == AOF_WAIT_REWRITE) {
            sds temp_incr_aof_name = getTempIncrAofName();
            sds new_incr_filename = getNewIncrAofName(temp_am);
            if (rename(temp_incr_filepath, new_incr_filepath) == -1) {
                bg_unlink(new_base_filepath); // ★ 回滚：删除已 rename 的 BASE 文件
                /* ... 清理 ... */
                goto cleanup;
            }
        }

        /* ★ 将 incr_aof_list 中的旧 INCR 文件标记为 HISTORY（等待异步删除） */
        markRewrittenIncrAofAsHistory(temp_am);

        /* ★ 持久化新的 manifest 到磁盘（原子写入） */
        if (persistAofManifest(temp_am) == C_ERR) {
            bg_unlink(new_base_filepath);
            /* ... 清理 ... */
            goto cleanup;
        }

        /* ★ 所有操作成功，原子更新 server.aof_manifest */
        aofManifestFreeAndUpdate(temp_am);

        /* ★ 更新大小统计（仅当 AOF 未关闭时） */
        if (server.aof_state != AOF_OFF) {
            server.aof_current_size = getAppendOnlyFileSize(new_base_filename, NULL) + server.aof_last_incr_size;
            server.aof_rewrite_base_size = server.aof_current_size;
        }

        /* ★ 异步删除 HISTORY 文件（BIO 线程，不阻塞主线程） */
        aofDelHistoryFiles();

        server.aof_lastbgrewrite_status = C_OK;
        server.stat_aofrw_consecutive_failures = 0;

        /* ★ 如果是首次开启 AOF，切换状态 AOF_WAIT_REWRITE → AOF_ON */
        if (server.aof_state == AOF_WAIT_REWRITE)
            server.aof_state = AOF_ON;
    }
    /* ... 失败路径 ... */
cleanup:
    aofRemoveTempFile(server.child_pid);
    if (server.aof_state == AOF_WAIT_REWRITE) {
        sdsfree(server.aof_buf);
        server.aof_buf = sdsempty();
        aofDelTempIncrAofFile();
    }
}
```

#### 设计决策

- **为什么 fork 之前先打开新 INCR 文件？** 如果 fork 之后再打开，父进程在 fork 到打开新文件之间的写命令会丢失（既不在旧 INCR 文件中，也不在新 INCR 文件中）。先打开新 INCR 文件，fork 后父进程的所有新写入都追加到新 INCR 文件，子进程写 BASE 文件，两者互不干扰
- **为什么用 temp_am 而不直接修改 server.aof_manifest？** 防止中途失败导致 manifest 状态不一致。所有修改在 temp_am 上进行，只有全部成功后才用 `aofManifestFreeAndUpdate()` 原子替换

---

### 2.6 COW 写时复制机制

#### 解决什么问题？

`fork()` 后子进程需要读取父进程的内存数据（生成快照），但父进程同时在处理写请求修改内存。如何让子进程看到 fork 时刻的内存快照，同时不阻塞父进程？

#### 原理

Linux 的 `fork()` 使用 COW（Copy-On-Write）机制：
1. `fork()` 后父子进程共享所有内存页（只读映射）
2. 父进程写某个内存页时，OS 触发缺页中断，复制该页给父进程，子进程仍看到原始页
3. 子进程始终看到 fork 时刻的内存快照

```
fork() 时刻：
父进程内存页 ──────────────────────────────────────────
                    ↑ 共享（只读）
子进程内存页 ──────────────────────────────────────────

父进程写 page A 后：
父进程内存页 [page A'] [page B] [page C] ...  ← page A 被复制
子进程内存页 [page A ] [page B] [page C] ...  ← 仍看到原始 page A
```

#### COW 内存监控

```c
// rdb.c:1482~1484（子进程中，rdbSaveBackground 内）
if (retval == C_OK) {
    sendChildCowInfo(CHILD_INFO_TYPE_RDB_COW_SIZE, "RDB");
}
```

父进程通过 `INFO persistence` 中的 `rdb_current_bgsave_time_sec` 和 `aof_current_rewrite_time_sec` 监控子进程运行时间，通过 `stat_current_cow_peak` 监控 COW 内存峰值。

**COW 内存膨胀的影响**：
- 写操作越多，COW 复制的页越多，内存消耗越大
- 极端情况：BGSAVE 期间大量写操作，COW 内存可能接近 Redis 数据集大小
- 生产建议：`maxmemory` 设置为物理内存的 50%，预留 COW 空间

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证目标 | 方法 | 预期结果 |
|---------|------|---------|
| `sizeof(rio)` | C 程序 | 112 字节 |
| `sizeof(aofManifest)` | C 程序 | 约 48 字节 |
| `sizeof(rdbSaveInfo)` | C 程序 | 约 64 字节 |
| RDB 文件格式 | hexdump | 前 9 字节为 "REDIS0010" |
| AOF 文件格式 | cat | RESP 格式命令 |
| BGSAVE fork 行为 | GDB | 子进程执行 rdbSave |
| AOF fsync 策略 | GDB | EVERYSEC 模式下 BIO 线程调用 fsync |
| Multi-Part AOF 文件结构 | redis-cli + ls | manifest + BASE + INCR 文件 |

### 3.2 验证方法

#### 验证 1：数据结构大小

```c
#include <stdio.h>
#include "server.h"
#include "rio.h"

int main() {
    printf("sizeof(rio) = %lu\n", sizeof(rio));
    printf("sizeof(aofManifest) = %lu\n", sizeof(aofManifest));
    printf("sizeof(rdbSaveInfo) = %lu\n", sizeof(rdbSaveInfo));
    return 0;
}
```

#### 验证 2：RDB 文件格式

```bash
redis-server --dbfilename test.rdb --save 1 1
sleep 2
hexdump -C test.rdb | head -n 1
```

#### 验证 3：AOF 文件格式

```bash
redis-server --appendonly yes --appendfilename test.aof
redis-cli set key value
cat test.aof
```

#### 验证 4：BGSAVE fork 行为

```bash
redis-server --dbfilename test.rdb --save 1 1
sleep 2
ps aux | grep redis-server
```

#### 验证 5：AOF fsync 策略

```bash
redis-server --appendonly yes --appendfilename test.aof --appendfsync everysec
redis-cli set key value
strace -p <redis-server-pid> 2>&1 | grep fsync
```

#### 验证 6：Multi-Part AOF 文件结构

```bash
redis-server --appendonly yes --appendfilename test.aof --aof-use-rdb-preamble yes
redis-cli set key value
redis-cli bgrewriteaof
sleep 2
ls appendonlydir
```

### 3.3 验证结果

#### 验证 1：数据结构大小（C 程序验证）

```
【GDB 验证】标准条件：独立 C 程序，gcc -g -O0
┌────────────────────────────────────────────────────────────────┐
│ sizeof(rio)          = 112 bytes                               │
│ sizeof(rdbSaveInfo)  = 64 bytes                                │
│ sizeof(aofInfo)      = 24 bytes                                │
│ sizeof(aofManifest)  = 48 bytes                                │
│ sizeof(saveparam)    = 16 bytes                                │
└────────────────────────────────────────────────────────────────┘
```

**rio 内存布局（112 bytes）**：

```
rio (总大小: 112 bytes)
偏移      字段名                      大小    说明
──────────────────────────────────────────────────────────────
0x000    read/write/tell/flush/update_cksum  40   5个函数指针（多态接口）
0x028    cksum                        8      CRC64 校验和
0x030    flags                        8      错误标志
0x038    processed_bytes              8      已处理字节数
0x040    max_processing_chunk         8      单次最大处理块
0x048    io (union)                   40     后端私有状态（最大成员 conn）
──────────────────────────────────────────────────────────────
```

**aofManifest 内存布局（48 bytes）**：

```
aofManifest (总大小: 48 bytes)
偏移      字段名                      大小    说明
──────────────────────────────────────────────────────────────
0x000    base_aof_info                8      BASE 文件指针
0x008    incr_aof_list                8      INCR 链表指针
0x010    history_aof_list             8      HISTORY 链表指针
0x018    curr_base_file_seq           8      BASE 文件序号
0x020    curr_incr_file_seq           8      INCR 文件序号
0x028    dirty                        4      脏标志
0x02c    (padding)                    4      对齐填充
──────────────────────────────────────────────────────────────
```

#### 验证 2：RDB 文件格式（hexdump 验证）

```
$ hexdump -C verify_test.rdb | head -8
00000000  52 45 44 49 53 30 30 31  30 fa 09 72 65 64 69 73  |REDIS0010..redis|
00000010  2d 76 65 72 06 37 2e 30  2e 31 35 fa 0a 72 65 64  |-ver.7.0.15..red|
00000020  69 73 2d 62 69 74 73 c0  40 fa 05 63 74 69 6d 65  |is-bits.@..ctime|
00000030  c2 23 ea a6 69 fa 08 75  73 65 64 2d 6d 65 6d c2  |.#..i..used-mem.|
00000040  a8 11 0e 00 fa 08 61 6f  66 2d 62 61 73 65 c0 00  |......aof-base..|
00000050  fe 00 fb 02 00 00 05 68  65 6c 6c 6f 05 77 6f 72  |.......hello.wor|
00000060  6c 64 00 07 63 6f 75 6e  74 65 72 c0 2a ff a9 bf  |ld..counter.*...|
00000070  fc a5 e6 64 9e f2                                  |...d..|
```

**逐字节解析**：

| 偏移 | 字节 | 含义 |
|------|------|------|
| 0x00~0x08 | `52 45 44 49 53 30 30 31 30` | 魔数 "REDIS0010"（RDB_VERSION=10） |
| 0x09 | `fa` | `RDB_OPCODE_AUX`（0xFA=250） |
| 0x0a~0x14 | `09 72 65 64 69 73 2d 76 65 72 06 37 2e 30 2e 31 35` | AUX key="redis-ver"(9字节), value="7.0.15"(6字节) |
| 0x50 | `fe` | `RDB_OPCODE_SELECTDB`（0xFE=254） |
| 0x51 | `00` | DB 编号 = 0 |
| 0x52 | `fb` | `RDB_OPCODE_RESIZEDB`（0xFB=251） |
| 0x53~0x54 | `02 00` | dict_size=2, expires_size=0 |
| 0x55 | `00` | `RDB_TYPE_STRING`（0） |
| 0x56~0x5f | `05 68 65 6c 6c 6f 05 77 6f 72 6c 64` | key="hello"(5字节), value="world"(5字节) |
| 0x60 | `00` | `RDB_TYPE_STRING`（0） |
| 0x61~0x69 | `07 63 6f 75 6e 74 65 72 c0 2a` | key="counter"(7字节), value=整数编码42（`c0 2a`） |
| 0x6a | `ff` | `RDB_OPCODE_EOF`（0xFF=255） |
| 0x6b~0x75 | `a9 bf fc a5 e6 64 9e f2` | CRC64 校验和（8字节） |

**整数编码验证**：`c0 2a` = `11 000000` + `0x2a`(42)，前2位 `11` 表示特殊编码，`000000` 表示 `RDB_ENC_INT8`，后1字节 `0x2a`=42 ✅

#### 验证 3：Multi-Part AOF 文件结构（redis-cli 验证）

**初始状态（写入 3 条命令后）**：
```
aofdir/
├── verify_test.aof.manifest      (90 bytes)   清单文件
├── verify_test.aof.1.base.rdb    (89 bytes)   BASE 文件（启动时自动创建的空快照）
└── verify_test.aof.1.incr.aof    (141 bytes)  INCR 文件（3条写命令）
```

**manifest 内容**：
```
file verify_test.aof.1.base.rdb seq 1 type b
file verify_test.aof.1.incr.aof seq 1 type i
```

**INCR 文件内容（RESP 格式）**：
```
*2\r\n$6\r\nSELECT\r\n$1\r\n0\r\n    ← SELECT 0（切换 DB）
*3\r\n$3\r\nSET\r\n$4\r\nkey1\r\n$6\r\nvalue1\r\n
*3\r\n$3\r\nSET\r\n$4\r\nkey2\r\n$6\r\nvalue2\r\n
*5\r\n$5\r\nLPUSH\r\n$6\r\nmylist\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n
```

**BGREWRITEAOF 后状态**：
```
aofdir/
├── verify_test.aof.manifest      (90 bytes)   清单文件（序号更新为 2）
├── verify_test.aof.2.base.rdb    (147 bytes)  新 BASE 文件（RDB 格式，含所有数据）
└── verify_test.aof.2.incr.aof    (0 bytes)    新 INCR 文件（重写后无新命令）
```

**重写后 manifest 内容**：
```
file verify_test.aof.2.base.rdb seq 2 type b
file verify_test.aof.2.incr.aof seq 2 type i
```

**BASE 文件头验证（RDB 格式）**：
```
00000000  52 45 44 49 53 30 30 31  30 ...  |REDIS0010...|
```
✅ BASE 文件确实是 RDB 格式（`aof-use-rdb-preamble yes` 生效）

**关键观察**：
1. 旧文件（seq=1）在重写完成后被自动删除（HISTORY 文件被 BIO 线程异步删除）✅
2. 序号从 1 递增到 2，单调递增 ✅
3. BASE 文件是 RDB 格式，INCR 文件是 RESP 格式 ✅

---

## 第 4 部分：查漏补缺

### 4.1 问题清单与解答

**Q1：BGSAVE 期间父进程的 dirty 计数如何处理？**

A：`rdbSaveBackground()` 在 fork 前记录 `server.dirty_before_bgsave = server.dirty`。BGSAVE 完成后，`backgroundSaveDoneHandlerDisk()` 执行 `server.dirty -= server.dirty_before_bgsave`，而不是直接清零。这样 BGSAVE 期间父进程新增的写操作（dirty 增量）不会被错误清零。

**Q2：AOF_WAIT_REWRITE 状态是什么？**

A：当用户执行 `CONFIG SET appendonly yes` 动态开启 AOF 时，Redis 不能立即开始写 AOF（因为没有历史数据），需要先执行一次 BGREWRITEAOF 生成完整的 BASE 文件。在此期间 `aof_state = AOF_WAIT_REWRITE`，`feedAppendOnlyFile()` 中只有当 `child_type == CHILD_TYPE_AOF` 时才写 `aof_buf`（写到临时 INCR 文件）。BGREWRITEAOF 完成后切换为 `AOF_ON`。

**Q3：为什么 AOF 重写失败时 INCR 文件会积累多个？**

A：重写失败时，旧 INCR 文件不能删除（可能还有数据在写入），新的重写会打开新的 INCR 文件。`incr_aof_list` 是链表，可以保存多个 INCR 文件。加载时按 `file_seq` 顺序全部重放，保证数据完整性。

**Q4：`redis_fsync` 和 `fsync` 有什么区别？**

A：在 Linux 上，`redis_fsync` 被定义为 `fdatasync()`（`#define redis_fsync fdatasync`）。`fdatasync()` 只刷数据，不刷文件元数据（如 mtime），比 `fsync()` 快。AOF 的 `ALWAYS` 模式使用 `fdatasync()` 以减少开销。

**Q5：RDB 文件的 `aof-base` AUX 字段是什么？**

A：从 hexdump 中可以看到 `fa 08 61 6f 66 2d 62 61 73 65 c0 00`，即 AUX key="aof-base", value=0。这个字段标记该 RDB 文件是否作为 AOF BASE 文件使用（0=普通 RDB，1=AOF BASE）。加载时用于区分加载模式。

---

## 第 5 部分：数据结构关系图

```mermaid
classDiagram
    class rio {
        +read() fn_ptr
        +write() fn_ptr
        +tell() fn_ptr
        +flush() fn_ptr
        +update_cksum() fn_ptr
        +uint64_t cksum
        +uint64_t flags
        +size_t processed_bytes
        +size_t max_processing_chunk
        +union io [file|buffer|conn|fd]
        sizeof: 112 bytes
    }

    class rdbSaveInfo {
        +int repl_stream_db
        +int repl_id_is_set
        +char repl_id[41]
        +long long repl_offset
        sizeof: 64 bytes
    }

    class aofManifest {
        +aofInfo* base_aof_info
        +list* incr_aof_list
        +list* history_aof_list
        +long long curr_base_file_seq
        +long long curr_incr_file_seq
        +int dirty
        sizeof: 48 bytes
    }

    class aofInfo {
        +sds file_name
        +long long file_seq
        +aof_file_type file_type
        sizeof: 24 bytes
    }

    class saveparam {
        +time_t seconds
        +int changes
        sizeof: 16 bytes
    }

    class redisServer {
        +long long dirty
        +time_t lastsave
        +char* rdb_filename
        +int aof_state
        +int aof_fsync
        +sds aof_buf
        +int aof_fd
        +aofManifest* aof_manifest
        +saveparam* saveparams
    }

    redisServer --> aofManifest : aof_manifest
    redisServer --> saveparam : saveparams[]
    aofManifest --> aofInfo : base_aof_info
    aofManifest --> aofInfo : incr_aof_list (list)
    aofManifest --> aofInfo : history_aof_list (list)
    rdbSaveInfo ..> redisServer : 传递复制元数据
    rio ..> rdbSaveInfo : rdbSaveRio() 参数
```

---

## 第 6 部分：总结

### 6.1 数据结构层面

| 结构 | 核心特征 | 关键设计 |
|------|---------|---------|
| `rio` (112B) | 带函数指针的多态 IO 抽象 | union 节省内存，函数指针实现 C 多态，支持 4 种后端 |
| `rdbSaveInfo` (64B) | 复制元数据载体 | 嵌入 RDB AUX 字段，使 RDB 文件携带复制状态 |
| `aofInfo` (24B) | 单个 AOF 文件描述符 | 文件名+序号+类型三元组，序号单调递增保证顺序 |
| `aofManifest` (48B) | Multi-Part AOF 清单 | BASE+INCR+HISTORY 三类文件管理，dirty 标志保证 manifest 持久化 |
| `saveparam` (16B) | 自动 BGSAVE 触发条件 | seconds+changes 双条件，支持多组配置（如 `save 900 1; save 300 10`） |

### 6.2 算法层面

| 算法 | 核心设计决策 |
|------|------------|
| **BGSAVE（rdbSaveBackground）** | fork() + COW 实现非阻塞快照；临时文件 + rename() 保证原子性；fsyncFileDir() 确保目录项落盘 |
| **RDB 文件格式（rdbSaveRio）** | 魔数+版本+AUX元数据+DB数据+EOF+CRC64；长度编码节省空间（1~9字节变长）；整数特殊编码（`c0 2a` 表示 INT8 编码的 42） |
| **AOF 写入（feedAppendOnlyFile + flushAppendOnlyFile）** | 先缓冲到 aof_buf，事件循环结束前批量写盘；三种 fsync 策略（NO/EVERYSEC/ALWAYS）平衡安全性与性能；EVERYSEC 最多推迟 2 秒防止 buf 无限增长 |
| **AOF 重写（rewriteAppendOnlyFileBackground）** | fork 前先打开新 INCR 文件，防止重写期间写命令丢失；temp_am 副本修改保证失败可回滚；manifest 原子更新保证文件集合切换的一致性 |
| **COW 写时复制** | Linux fork() 天然支持；父进程写操作触发页面复制，子进程始终看到 fork 时刻快照；生产建议 maxmemory 设为物理内存 50% 预留 COW 空间 |
