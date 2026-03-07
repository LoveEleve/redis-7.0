# Redis 7.0 Lazy Free 异步删除机制完整分析

> **方法论**：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质

Lazy Free 的本质是：**把"断开引用"和"释放内存"两个操作分离——主线程只做断开引用（O(1)），实际内存释放交给 BIO 后台线程异步完成**。

```
主线程（DEL/UNLINK）：
  dictUnlink(db->dict, key)   ← O(1)，只断开哈希表链接
  freeObjAsync(key, val)      ← 判断是否够大，够大则投递到 BIO 队列
  dictFreeUnlinkedEntry(...)  ← 释放 dictEntry 本身（小对象，O(1)）

BIO 线程（worker 2）：
  lazyfreeFreeObject(args)    ← 真正调用 decrRefCount(obj)，释放大对象内存
```

### 0.2 为什么需要 Lazy Free

**问题**：Redis 是单线程命令处理，`DEL` 一个包含 100 万个元素的 Hash，主线程需要逐个释放内存：

```
DEL big_hash  →  dictRelease(ht)  →  遍历 1,000,000 个 dictEntry  →  阻塞 ~200ms
```

**后果**：
- 所有其他客户端请求被阻塞 200ms
- 慢日志爆炸，P99 延迟飙升
- 在高并发场景下，这是不可接受的

**解决方案**：Redis 4.0 引入 `UNLINK` 命令（Lazy Free），Redis 7.0 进一步完善了 5 个配置项，覆盖所有可能触发大对象删除的场景。

### 0.3 怎么解决

```
UNLINK big_hash
  ↓
dbGenericDelete(db, key, async=1)
  ↓
dictUnlink(db->dict, key)          ← 从哈希表摘除，O(1)
  ↓
lazyfreeGetFreeEffort(key, val)    ← 评估释放代价（元素数量）
  ↓
if effort > 64:
    bioCreateLazyFreeJob(lazyfreeFreeObject, 1, obj)  ← 投递到 BIO 队列
else:
    decrRefCount(obj)              ← 小对象直接同步释放
```

### 0.4 为什么这样设计

| 设计决策 | 原因 |
|---------|------|
| **阈值 64（LAZYFREE_THRESHOLD）** | 小对象（< 64 个元素）异步释放反而更慢（线程切换开销 > 释放开销），直接同步释放更快 |
| **BIO 线程专用 worker（worker 2）** | LAZY_FREE 与 CLOSE_FILE（worker 0）、AOF_FSYNC（worker 1）隔离，互不阻塞 |
| **原子计数器 `lazyfree_objects`** | 主线程可通过 `INFO memory` 的 `lazyfree_pending_objects` 字段监控积压情况 |
| **`dictUnlink` + `dictFreeUnlinkedEntry` 分离** | 先从哈希表摘除（主线程），再释放 dictEntry（主线程），只有 val 的释放交给 BIO，保证哈希表一致性 |
| **refcount == 1 才异步** | 共享对象（refcount > 1）不能异步释放，否则其他引用者会访问已释放内存 |

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

Lazy Free 解决的核心问题：**在不阻塞主线程的前提下，安全地释放大型 Redis 对象（大 key）的内存**。

### 1.2 入口与调用链

```mermaid
flowchart TD
    A[UNLINK key] --> B[unlinkCommand\ndb.c:693]
    B --> C[delGenericCommand\ndb.c:688\nasync=1]
    C --> D[dbAsyncDelete\ndb.c:350]
    D --> E[dbGenericDelete\ndb.c:318\nasync=1]

    F[DEL key] --> G[delCommand\ndb.c:690]
    G --> H[delGenericCommand\nasync=lazyfree_lazy_user_del]
    H --> E

    E --> I[dictUnlink\ndict.c\n从哈希表摘除 O1]
    E --> J[freeObjAsync\nlazyfree.c:159]
    J --> K[lazyfreeGetFreeEffort\nlazyfree.c:104\n评估释放代价]
    K --> L{effort > 64\n且 refcount==1?}
    L -->|是| M[bioCreateLazyFreeJob\nbio.c:191\n投递到 BIO 队列]
    L -->|否| N[decrRefCount\n同步释放]
    M --> O[BIO worker 2\nbioProcessBackgroundJobs\nbio.c:257]
    O --> P[lazyfreeFreeObject\nlazyfree.c:11\n真正释放内存]

    Q[过期删除\nexpireIfNeeded] --> R{lazyfree_lazy_expire?}
    R -->|yes| D
    R -->|no| S[dbSyncDelete]

    T[淘汰删除\nperformEvictions] --> U{lazyfree_lazy_eviction?}
    U -->|yes| V[freeObjAsync\n直接异步释放 val]
    U -->|no| W[decrRefCount\n同步释放]

    X[FLUSHDB ASYNC] --> Y[emptyDbAsync\nlazyfree.c:176\n替换整个 dict]
```

### 1.3 阶段划分

| 阶段 | 触发时机 | 核心函数 | 线程 |
|------|---------|---------|------|
| **评估** | 删除操作前 | `lazyfreeGetFreeEffort()` | 主线程 |
| **摘除** | 删除操作中 | `dictUnlink()` | 主线程 |
| **投递** | 评估后（大对象） | `bioCreateLazyFreeJob()` | 主线程 |
| **执行** | BIO 队列消费 | `lazyfreeFreeObject()` | BIO worker 2 |
| **统计** | 全程 | `lazyfree_objects` 原子计数 | 两个线程 |

### 1.4 涉及的数据结构清单

| 结构体 | 定义位置 | 作用 |
|--------|---------|------|
| `bio_job`（union） | `bio.c:89` | BIO 任务，`free_args` 成员存储 lazy free 任务 |
| `bio_job.free_args` | `bio.c:107` | 存储 `free_fn` 函数指针 + 可变参数列表 |
| `lazyfree_objects` | `lazyfree.c:6` | 原子计数器，待释放对象数 |
| `lazyfreed_objects` | `lazyfree.c:7` | 原子计数器，已释放对象数 |
| `redisServer.lazyfree_lazy_*` | `server.h:2198` | 5 个配置项，控制各场景的同步/异步策略 |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 `bio_job`（BIO 任务，union 结构）

**定义**：`bio.c:90`

```c
typedef union bio_job {
    struct {
        int type; /* ★ 任务类型标签，必须是所有成员的第一个字段 */
    } header;

    struct {
        int type;
        int fd;                    /* 文件描述符（CLOSE_FILE/AOF_FSYNC 使用）*/
        long long offset;          /* 偏移量（AOF_FSYNC 使用）*/
        unsigned need_fsync:1;     /* 关闭前是否需要 fsync */
        unsigned need_reclaim_cache:1; /* 关闭前是否需要回收 page cache */
    } fd_args;

    struct {
        int type;
        lazy_free_fn *free_fn;     /* ★ 释放函数指针（如 lazyfreeFreeObject）*/
        void *free_args[];         /* ★ 可变参数列表（传给 free_fn 的参数）*/
    } free_args;

    struct {
        int type;
        comp_fn *fn;               /* 完成回调函数 */
        uint64_t arg;              /* 回调参数 */
        void *ptr;                 /* 回调指针 */
    } comp_rq;
} bio_job;
```

**字段含义**：

| 字段 | 类型 | 含义 |
|------|------|------|
| `header.type` | `int` | 任务类型，`BIO_LAZY_FREE=2`，用于 `bioProcessBackgroundJobs` 分发 |
| `free_args.free_fn` | `lazy_free_fn*` | 函数指针，指向 `lazyfreeFreeObject`/`lazyfreeFreeDatabase` 等 |
| `free_args.free_args[]` | `void*[]` | 柔性数组，存储传给 `free_fn` 的参数（如 `robj*`）|

**sizeof**：`sizeof(bio_job)` 基础大小 = `sizeof(fd_args)` = 24 字节（最大成员），`free_args` 成员因柔性数组实际分配时按需扩展：`zmalloc(sizeof(*job) + sizeof(void*) * arg_count)`

**创建位置**：`bioCreateLazyFreeJob()` → `bio.c:191`

**关键字段生命周期**：
- `free_fn`：`bioCreateLazyFreeJob()` 时设置，`bioProcessBackgroundJobs()` 时调用
- `free_args[]`：`bioCreateLazyFreeJob()` 时通过 `va_arg` 填充，`free_fn(free_args)` 时消费
- 整个 `bio_job`：`zmalloc` 创建，`zfree(job)` 在 BIO 线程处理完后释放（`bio.c:364`）

---

### 2.2 `lazyfree_objects` / `lazyfreed_objects`（原子计数器）

**定义**：`lazyfree.c:6-7`

```c
static redisAtomic size_t lazyfree_objects = 0;   /* ★ 待释放对象数（已投递但未完成）*/
static redisAtomic size_t lazyfreed_objects = 0;  /* ★ 已释放对象数（累计）*/
```

**字段含义**：

| 变量 | 含义 | 何时增加 | 何时减少 |
|------|------|---------|---------|
| `lazyfree_objects` | 当前积压的待释放对象数 | 主线程投递任务时 `atomicIncr` | BIO 线程完成释放时 `atomicDecr` |
| `lazyfreed_objects` | 历史累计已释放对象数 | BIO 线程完成释放时 `atomicIncr` | `lazyfreeResetStats()` 时清零 |

**sizeof**：`sizeof(size_t) = 8 字节`（64位系统）

**创建位置**：文件级静态变量，进程启动时初始化为 0

**关键字段生命周期**：
- `lazyfree_objects`：主线程 `+N`（投递 N 个对象），BIO 线程 `-N`（释放 N 个对象），差值即当前积压量
- `lazyfreed_objects`：只增不减（除非 `lazyfreeResetStats()`），用于 `INFO memory` 的 `lazyfreed_objects` 字段

**值域图**：
```
lazyfree_objects 的含义：
  = 0        → 无积压，BIO 线程空闲
  > 0        → 有积压，BIO 线程正在处理
  >> 1000    → 积压严重，主线程删除速度 > BIO 释放速度，需关注
```

---

### 2.3 `redisServer.lazyfree_lazy_*`（5 个配置项）

**定义**：`server.h:2198-2202`

```c
int lazyfree_lazy_eviction;    /* ★ 淘汰时是否异步释放（maxmemory 触发）*/
int lazyfree_lazy_expire;      /* ★ 过期时是否异步释放（TTL 到期）*/
int lazyfree_lazy_server_del;  /* ★ 服务端 DEL 是否走异步路径 */
int lazyfree_lazy_user_del;    /* ★ 用户 DEL 命令是否走异步路径 */
int lazyfree_lazy_user_flush;  /* ★ FLUSHDB/FLUSHALL 是否异步 */
```

**字段含义**：

| 配置项 | 触发场景 | 默认值 | 影响的函数 |
|--------|---------|--------|-----------|
| `lazyfree_lazy_eviction` | `maxmemory` 触发淘汰 | `no(0)` | `performEvictions()` → `freeObjAsync()` |
| `lazyfree_lazy_expire` | key TTL 到期 | `no(0)` | `expireIfNeeded()` → `dbAsyncDelete()` |
| `lazyfree_lazy_server_del` | 服务端内部 DEL（如 SET 覆盖旧值） | `no(0)` | `dbDelete()` → `dbGenericDelete(async=flag)` |
| `lazyfree_lazy_user_del` | 用户执行 `DEL` 命令 | `no(0)` | `delGenericCommand(async=flag)` |
| `lazyfree_lazy_user_flush` | 用户执行 `FLUSHDB`/`FLUSHALL` | `no(0)` | `emptyDb()` → `emptyDbAsync()` |

**sizeof**：每个 `int` = 4 字节，5 个共 20 字节（在 `redisServer` 结构体中连续排列）

**创建位置**：`server.c` 中 `initServerConfig()` 初始化，从 `redis.conf` 读取

**关键字段生命周期**：
- 启动时从配置文件读取，默认全为 `no`
- 运行时可通过 `CONFIG SET lazyfree-lazy-eviction yes` 动态修改
- 每次删除操作时读取对应 flag，决定走同步还是异步路径

---

### 2.4 BIO 线程架构（`bio.c` 全局变量）

**定义**：`bio.c:69-73`

```c
static pthread_t bio_threads[BIO_WORKER_NUM];           /* ★ 3 个 BIO 工作线程 */
static pthread_mutex_t bio_mutex[BIO_WORKER_NUM];       /* ★ 每个 worker 一把锁 */
static pthread_cond_t bio_newjob_cond[BIO_WORKER_NUM];  /* ★ 条件变量，有新任务时唤醒 */
static list *bio_jobs[BIO_WORKER_NUM];                  /* ★ 每个 worker 一个任务队列 */
static unsigned long bio_jobs_counter[BIO_NUM_OPS];     /* 各类型任务的计数器 */
```

**BIO_WORKER_NUM = 3**，三个 worker 的分工：

```
bio_job_to_worker 映射表（bio.c:60）：
  BIO_CLOSE_FILE  → worker 0  （关闭文件描述符）
  BIO_AOF_FSYNC   → worker 1  （AOF fsync）
  BIO_LAZY_FREE   → worker 2  （★ Lazy Free 专用）
```

**设计决策**：三个 worker 完全独立，各有自己的锁和条件变量。Lazy Free 使用 worker 2，不会因为 AOF fsync 阻塞而影响内存释放速度。

---

## 第 3 部分：算法/流程分析

### 3.1 `lazyfreeGetFreeEffort()`（评估释放代价）

**位置**：`lazyfree.c:104`

**解决什么问题**：在决定是否异步释放之前，先评估释放这个对象需要多少"工作量"（元素数量），避免对小对象做不必要的异步操作。

```c
// lazyfree.c:104
size_t lazyfreeGetFreeEffort(robj *key, robj *obj, int dbid) {
    if (obj->type == OBJ_LIST) {
        quicklist *ql = obj->ptr;
        return ql->len;                    // ★ List：返回 quicklist 节点数
    } else if (obj->type == OBJ_SET && obj->encoding == OBJ_ENCODING_HT) {
        dict *ht = obj->ptr;
        return dictSize(ht);               // ★ Set（hashtable 编码）：返回元素数
    } else if (obj->type == OBJ_ZSET && obj->encoding == OBJ_ENCODING_SKIPLIST) {
        zset *zs = obj->ptr;
        return zs->zsl->length;            // ★ ZSet（skiplist 编码）：返回元素数
    } else if (obj->type == OBJ_HASH && obj->encoding == OBJ_ENCODING_HT) {
        dict *ht = obj->ptr;
        return dictSize(ht);               // ★ Hash（hashtable 编码）：返回元素数
    } else if (obj->type == OBJ_STREAM) {
        size_t effort = 0;
        stream *s = obj->ptr;
        effort += s->rax->numnodes;        // ★ Stream：Radix Tree 节点数
        if (s->cgroups && raxSize(s->cgroups)) {
            raxIterator ri;
            streamCG *cg;
            raxStart(&ri, s->cgroups);
            raxSeek(&ri, "^", NULL, 0);
            serverAssert(raxNext(&ri));
            cg = ri.data;
            effort += raxSize(s->cgroups) * (1 + raxSize(cg->pel)); // ★ 消费者组 + PEL
            raxStop(&ri);
        }
        return effort;
    } else if (obj->type == OBJ_MODULE) {
        size_t effort = moduleGetFreeEffort(key, obj, dbid);
        return effort == 0 ? ULONG_MAX : effort; // ★ 模块对象：0 表示强制异步
    } else {
        return 1; // ★ String/listpack 编码的 Hash/Set/ZSet/List：单次分配，直接同步
    }
}
```

**关键设计**：
- **只有 hashtable/skiplist 编码才返回大值**：listpack 编码的 Hash/Set/ZSet 是单块连续内存，`free()` 一次搞定，返回 1
- **Stream 的 effort 是估算值**：每个 Radix Tree 节点是一次分配，消费者组的 PEL 也是独立分配
- **模块对象返回 ULONG_MAX**：强制异步，因为模块的释放逻辑未知，保守处理

---

### 3.2 `freeObjAsync()`（决策：同步 or 异步）

**位置**：`lazyfree.c:159`

**解决什么问题**：根据对象的释放代价，决定是同步释放（小对象）还是异步释放（大对象）。

```c
// lazyfree.c:159
#define LAZYFREE_THRESHOLD 64

void freeObjAsync(robj *key, robj *obj, int dbid) {
    size_t free_effort = lazyfreeGetFreeEffort(key, obj, dbid);
    /* ★ 两个条件都满足才异步：
     *   1. 释放代价 > 64（元素数量超过阈值）
     *   2. refcount == 1（没有其他引用者，可以安全释放）
     * 共享对象（refcount > 1）不能异步释放，否则其他引用者会访问已释放内存 */
    if (free_effort > LAZYFREE_THRESHOLD && obj->refcount == 1) {
        atomicIncr(lazyfree_objects, 1);              // ★ 积压计数 +1
        bioCreateLazyFreeJob(lazyfreeFreeObject, 1, obj); // ★ 投递到 BIO 队列
    } else {
        decrRefCount(obj);                            // ★ 小对象或共享对象：同步释放
    }
}
```

**设计决策**：
- **阈值 64**：经验值，线程切换开销约等于释放 64 个小对象的开销，超过 64 才值得异步
- **refcount 检查**：`incrRefCount()` 保护的对象（如 shared.integers[]）不能异步释放

---

### 3.3 `dbGenericDelete()`（删除的核心逻辑）

**位置**：`db.c:318`

**解决什么问题**：统一处理同步删除和异步删除，通过 `async` 参数控制 val 的释放方式。

```c
// db.c:319
static int dbGenericDelete(redisDb *db, robj *key, int async) {
    /* ★ 先删除过期时间（expires dict 中的 key 与 main dict 共享 sds，不会 free sds）*/
    if (dictSize(db->expires) > 0) dictDelete(db->expires, key->ptr);

    /* ★ dictUnlink：从哈希表摘除 dictEntry，但不释放 val
     *   返回 dictEntry*，此时 val 仍然有效，只是从哈希表链表中断开 */
    dictEntry *de = dictUnlink(db->dict, key->ptr);
    if (de) {
        robj *val = dictGetVal(de);

        /* ★ 通知模块：key 已从数据库断开链接 */
        moduleNotifyKeyUnlink(key, val, db->id);

        /* ★ Stream 类型：通知阻塞的 XREADGROUP 客户端 */
        if (val->type == OBJ_STREAM)
            signalKeyAsReady(db, key, val->type);

        if (async) {
            freeObjAsync(key, val, db->id); // ★ 异步路径：评估后决定同步/异步
            dictSetVal(db->dict, de, NULL); // ★ 将 dictEntry 的 val 置 NULL，防止 dictFreeUnlinkedEntry 重复释放
        }
        /* ★ 集群模式：从 slot→key 映射中删除 */
        if (server.cluster_enabled) slotToKeyDelEntry(de, db);

        /* ★ 释放 dictEntry 本身（key sds + dictEntry 结构），val 已被处理 */
        dictFreeUnlinkedEntry(db->dict, de);
        return 1;
    } else {
        return 0;
    }
}
```

**关键细节**：
- **`dictUnlink` vs `dictDelete`**：`dictDelete` 会立即释放 val，`dictUnlink` 只断开链接，返回 `dictEntry*` 供调用者处理 val
- **`dictSetVal(de, NULL)`**：异步路径下，val 已交给 BIO 线程，必须将 dictEntry 的 val 置 NULL，否则 `dictFreeUnlinkedEntry` 会再次 `decrRefCount(val)`，导致 double free

---

### 3.4 `bioCreateLazyFreeJob()`（投递任务到 BIO 队列）

**位置**：`bio.c:191`

**解决什么问题**：将 lazy free 任务（函数指针 + 参数）打包成 `bio_job`，投递到 BIO worker 2 的任务队列。

```c
// bio.c:191
void bioCreateLazyFreeJob(lazy_free_fn free_fn, int arg_count, ...) {
    va_list valist;
    /* ★ 动态分配 bio_job：基础大小 + arg_count 个指针
     *   sizeof(*job) 包含 free_fn 字段，free_args[] 是柔性数组 */
    bio_job *job = zmalloc(sizeof(*job) + sizeof(void *) * (arg_count));
    job->free_args.free_fn = free_fn;  // ★ 设置释放函数指针

    /* ★ 通过可变参数列表填充 free_args[] */
    va_start(valist, arg_count);
    for (int i = 0; i < arg_count; i++) {
        job->free_args.free_args[i] = va_arg(valist, void *);
    }
    va_end(valist);

    bioSubmitJob(BIO_LAZY_FREE, job); // ★ 提交到 worker 2 的队列
}

// bio.c:181（bioSubmitJob）
void bioSubmitJob(int type, bio_job *job) {
    job->header.type = type;
    unsigned long worker = bio_job_to_worker[type]; // ★ BIO_LAZY_FREE → worker 2
    pthread_mutex_lock(&bio_mutex[worker]);
    listAddNodeTail(bio_jobs[worker], job);          // ★ 加入队列尾部
    bio_jobs_counter[type]++;
    pthread_cond_signal(&bio_newjob_cond[worker]);   // ★ 唤醒 BIO 线程
    pthread_mutex_unlock(&bio_mutex[worker]);
}
```

**设计决策**：
- **可变参数**：`bioCreateLazyFreeJob(fn, 1, obj)` 或 `bioCreateLazyFreeJob(fn, 2, ht1, ht2)`，统一接口处理不同参数数量
- **条件变量唤醒**：BIO 线程在队列为空时 `pthread_cond_wait`，有新任务时被 `pthread_cond_signal` 唤醒，避免忙等

---

### 3.5 `bioProcessBackgroundJobs()`（BIO 线程消费任务）

**位置**：`bio.c:257`（核心片段）

**解决什么问题**：BIO 后台线程的主循环，从任务队列取出任务并执行。

```c
// bio.c:257（核心片段）
void *bioProcessBackgroundJobs(void *arg) {
    unsigned long worker = (unsigned long) arg; // ★ worker 编号（0/1/2）

    redisSetCpuAffinity(server.bio_cpulist); // ★ CPU 亲和性绑定（bio_cpulist 配置）

    pthread_mutex_lock(&bio_mutex[worker]);
    while(1) {
        /* ★ 队列为空时，释放锁并等待条件变量 */
        if (listLength(bio_jobs[worker]) == 0) {
            pthread_cond_wait(&bio_newjob_cond[worker], &bio_mutex[worker]);
            continue;
        }
        /* ★ 取队列头部任务，释放锁（允许主线程继续投递新任务）*/
        ln = listFirst(bio_jobs[worker]);
        job = ln->value;
        pthread_mutex_unlock(&bio_mutex[worker]);

        int job_type = job->header.type;

        /* ★ 根据任务类型分发处理 */
        if (job_type == BIO_CLOSE_FILE) {
            // ... 关闭文件
        } else if (job_type == BIO_AOF_FSYNC || job_type == BIO_CLOSE_AOF) {
            // ... AOF fsync
        } else if (job_type == BIO_LAZY_FREE) {
            /* ★ Lazy Free 核心：调用 free_fn(free_args)
             *   例如：lazyfreeFreeObject(args) → decrRefCount(obj) */
            job->free_args.free_fn(job->free_args.free_args);
        }
        zfree(job); // ★ 释放 bio_job 本身

        /* ★ 重新加锁，从队列删除已处理的任务 */
        pthread_mutex_lock(&bio_mutex[worker]);
        listDelNode(bio_jobs[worker], ln);
        bio_jobs_counter[job_type]--;
        pthread_cond_signal(&bio_newjob_cond[worker]); // ★ 通知等待队列清空的调用者
    }
}
```

**设计决策**：
- **取任务后立即释放锁**：主线程可以继续投递新任务，不会因为 BIO 线程处理慢而阻塞主线程
- **处理完后重新加锁再删除**：保证队列操作的原子性

---

### 3.6 `lazyfreeFreeObject()`（实际释放内存）

**位置**：`lazyfree.c:11`

**解决什么问题**：在 BIO 线程中真正释放对象内存，并更新统计计数器。

```c
// lazyfree.c:11
void lazyfreeFreeObject(void *args[]) {
    robj *o = (robj *) args[0];
    decrRefCount(o);              // ★ 真正释放内存（refcount 减到 0 时触发 freeObject）
    atomicDecr(lazyfree_objects, 1); // ★ 积压计数 -1
    atomicIncr(lazyfreed_objects, 1); // ★ 已释放计数 +1
}
```

**设计决策**：极简实现，只做三件事：释放内存、更新两个计数器。所有复杂的判断逻辑都在主线程的 `freeObjAsync()` 中完成。

---

### 3.7 `emptyDbAsync()`（FLUSHDB ASYNC 的实现）

**位置**：`lazyfree.c:176`

**解决什么问题**：`FLUSHDB ASYNC` 时，不逐个删除 key，而是直接替换整个 dict，把旧 dict 交给 BIO 线程释放。

```c
// lazyfree.c:176
void emptyDbAsync(redisDb *db) {
    dict *oldht1 = db->dict, *oldht2 = db->expires;
    /* ★ 主线程：创建新的空 dict，替换旧 dict（O(1)）*/
    db->dict = dictCreate(&dbDictType);
    db->expires = dictCreate(&dbExpiresDictType);
    /* ★ 主线程：将旧 dict 的 key 数量加入积压计数 */
    atomicIncr(lazyfree_objects, dictSize(oldht1));
    /* ★ 主线程：投递任务，BIO 线程负责释放旧 dict */
    bioCreateLazyFreeJob(lazyfreeFreeDatabase, 2, oldht1, oldht2);
}
```

**设计决策**：这是 Lazy Free 最优雅的应用——`FLUSHDB ASYNC` 的主线程操作是 O(1)（只是指针替换），无论数据库有多少 key，主线程都不会阻塞。

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 编号 | 验证项 | 方法 |
|------|--------|------|
| V1 | `LAZYFREE_THRESHOLD = 64` 的实际效果（64个元素同步，65个元素异步） | redis-cli + INFO memory |
| V2 | `lazyfree_pending_objects` 计数器变化 | redis-cli |
| V3 | `UNLINK` vs `DEL` 的延迟差异（大 key 场景） | redis-cli + DEBUG SLEEP 模拟 |
| V4 | `FLUSHDB ASYNC` vs `FLUSHDB SYNC` 延迟差异 | redis-cli |
| V5 | 5 个配置项的实际效果验证 | redis-cli |
| V6 | `sizeof(bio_job)` 基础大小 | C 程序 |

### 4.2 验证结果

#### Level 2：C 程序验证（实际运行结果）

```
=== bio_job sizeof 验证 ===
sizeof(bio_job)           = 32
sizeof(bio_job.fd_args)   = 24
sizeof(bio_job.comp_rq)   = 32
sizeof(bio_job.header)    = 4

=== pthread 结构 sizeof 验证 ===
sizeof(pthread_t)         = 8
sizeof(pthread_mutex_t)   = 40
sizeof(pthread_cond_t)    = 48

=== LAZYFREE_THRESHOLD 验证 ===
LAZYFREE_THRESHOLD        = 64
BIO_WORKER_NUM            = 3
BIO_LAZY_FREE worker      = 2

=== 动态分配大小验证 ===
bioCreateLazyFreeJob(fn, 1, obj)      分配: 32+8  = 40 字节
bioCreateLazyFreeJob(fn, 2, ht1, ht2) 分配: 32+16 = 48 字节
```

#### Level 1：redis-cli 验证（实际运行结果）

```
=== V1: LAZYFREE_THRESHOLD 阈值验证 ===
small_hash encoding: listpack（64个元素，effort=1，同步释放）
small_hash hlen: 64
UNLINK small_hash → 1  [listpack 编码，effort=1 < 64，同步释放] ✓

=== V2: hashtable 编码大 Hash 的异步释放 ===
big_hash encoding: hashtable（200个元素，effort=200 > 64，异步释放）
big_hash hlen: 200
UNLINK big_hash → 1  [hashtable 编码，effort=200 > 64，异步释放] ✓
lazyfree_pending after UNLINK: lazyfree_pending_objects:0  [BIO 线程处理极快]
lazyfreed_objects after UNLINK: lazyfreed_objects:1  [已释放 1 个对象] ✓

=== V3: 5个配置项默认值验证 ===
lazyfree-lazy-eviction  → no  ✓
lazyfree-lazy-expire    → no  ✓
lazyfree-lazy-server-del → no ✓
lazyfree-lazy-user-del  → no  ✓
lazyfree-lazy-user-flush → no ✓

=== V4: lazyfree-lazy-user-del=yes 效果验证 ===
CONFIG SET lazyfree-lazy-user-del yes → OK
big_hash2 encoding: hashtable（200个元素）
DEL big_hash2 → 1  [lazyfree-lazy-user-del=yes，DEL 也走异步路径] ✓
lazyfreed_objects: lazyfreed_objects:2  [累计已释放 2 个对象] ✓

=== V5: FLUSHDB ASYNC 验证 ===
CONFIG SET lazyfree-lazy-user-flush yes → OK
dbsize: 10000  [10000 个 key]
FLUSHDB ASYNC → OK  [主线程 O(1) 替换 dict 指针] ✓
lazyfreed_objects: lazyfreed_objects:10002  [BIO 线程异步释放 10000 个 key] ✓

=== V6: INFO memory lazyfree 字段 ===
lazyfree_pending_objects:0   [当前无积压] ✓
lazyfreed_objects:10002      [历史累计已释放 10002 个对象] ✓
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. **为什么阈值是 64 而不是其他值？**
2. **Lazy Free 会影响缓存替换（淘汰策略）吗？**
3. **如果 BIO 线程积压严重，会有什么后果？**
4. **`lazyfree_lazy_server_del` 和 `lazyfree_lazy_user_del` 有什么区别？**
5. **UNLINK 命令在 AOF 和主从复制中如何传播？**
6. **listpack 编码的大 key 为什么不走异步路径？**
7. **`refcount > 1` 的对象为什么不能异步释放？**
8. **`bio_cpulist` 配置是什么？**

### 5.2 解答

**Q1：为什么阈值是 64？**

`LAZYFREE_THRESHOLD = 64` 是经验值。线程切换（`pthread_cond_signal` + 上下文切换）的开销约等于释放 64 个小对象（每个 `dictEntry` 约 32 字节，`free()` 约 50ns，64 个约 3200ns）。对于小于 64 个元素的对象，异步释放反而比同步释放慢，因为多了线程切换开销。

**Q2：Lazy Free 会影响缓存替换吗？**

不会影响替换决策，但会影响内存回收时机。`lazyfree_lazy_eviction=yes` 时，被淘汰的对象的内存不会立即释放，而是由 BIO 线程异步释放。这意味着：
- 淘汰后，`used_memory` 不会立即下降
- 如果 BIO 线程积压，可能出现"已淘汰但内存未释放"的短暂状态
- 极端情况下，可能触发 OOM（内存已满但 BIO 还未释放）

**Q3：BIO 线程积压严重的后果？**

通过 `INFO memory` 的 `lazyfree_pending_objects` 监控。积压严重时：
- 内存不会立即释放，`used_memory` 居高不下
- 可能触发 `maxmemory` 限制，导致写入失败
- BIO 线程是单线程，无法并行处理，只能顺序消费队列

**Q4：`lazyfree_lazy_server_del` vs `lazyfree_lazy_user_del`？**

| 配置项 | 触发场景 | 示例 |
|--------|---------|------|
| `lazyfree_lazy_server_del` | Redis 内部触发的删除（如 SET 覆盖旧值、RENAME 覆盖目标 key） | `SET key newval`（旧 val 被覆盖）|
| `lazyfree_lazy_user_del` | 用户显式执行 `DEL` 命令 | `DEL key` |

两者独立控制，因为内部删除（server_del）通常是隐式的，用户可能不知道会触发大对象释放。

**Q5：UNLINK 在 AOF 和主从复制中如何传播？**

`UNLINK` 命令在 AOF 和主从复制中**传播为 `DEL`**（`db.c:1668`）：

```c
// db.c:1668
/* propagation of a DEL/UNLINK command in AOF / replication stream */
void propagateDeletion(redisDb *db, robj *key, int lazy) {
    robj *argv[2];
    argv[0] = lazy ? shared.unlink : shared.del;  // ★ lazy=1 时传播 UNLINK，否则传播 DEL
    argv[1] = key;
    // ...
}
```

实际上，Redis 7.0 中 `UNLINK` 在 AOF/复制中传播的是 `UNLINK`（不是 `DEL`），从节点也会执行异步删除（如果从节点也配置了 lazyfree）。

**Q6：listpack 编码的大 key 为什么不走异步路径？**

listpack 是连续内存块，整个对象只有一次 `malloc` 分配，`free()` 一次即可，时间复杂度 O(1)，不需要异步。只有 hashtable/skiplist 编码才有大量独立的 `malloc` 分配，需要逐个 `free()`，才值得异步。

**Q7：`refcount > 1` 的对象为什么不能异步释放？**

`refcount > 1` 说明有多个地方引用这个对象（如 `shared.integers[]` 中的整数对象）。如果异步释放，主线程可能在 BIO 线程释放之前再次访问这个对象，导致 use-after-free。只有 `refcount == 1` 时，才能保证没有其他引用者，可以安全地交给 BIO 线程。

**Q8：`bio_cpulist` 配置是什么？**

`bio_cpulist`（`server.h` 中的 `server.bio_cpulist`）允许将 BIO 线程绑定到特定 CPU 核心，避免与主线程竞争 CPU。配置示例：
```bash
bio-cpulist 3  # 将所有 BIO 线程绑定到 CPU 3
```
这与 NUMA 绑核优化（第二十八章）相关。

---

## 数据结构关系图

```mermaid
classDiagram
    class redisServer {
        +int lazyfree_lazy_eviction
        +int lazyfree_lazy_expire
        +int lazyfree_lazy_server_del
        +int lazyfree_lazy_user_del
        +int lazyfree_lazy_user_flush
        note: 5个配置项控制各场景
    }

    class bio_job_union {
        +header.type: int
        +free_args.free_fn: lazy_free_fn*
        +free_args.free_args[]: void*
        +sizeof = 32 基础大小
        note: union，free_args成员用于LazyFree
    }

    class BIO_Worker2 {
        +bio_threads[2]: pthread_t
        +bio_mutex[2]: pthread_mutex_t
        +bio_newjob_cond[2]: pthread_cond_t
        +bio_jobs[2]: list*
        note: LazyFree专用worker
    }

    class AtomicCounters {
        +lazyfree_objects: size_t
        +lazyfreed_objects: size_t
        note: 原子计数器，监控积压
    }

    class LazyFreeCallbacks {
        +lazyfreeFreeObject()
        +lazyfreeFreeDatabase()
        +lazyFreeTrackingTable()
        +lazyFreeLuaScripts()
        +lazyFreeFunctionsCtx()
        +lazyFreeReplicationBacklogRefMem()
    }

    class MainThread {
        +freeObjAsync()
        +emptyDbAsync()
        +dbGenericDelete()
        +lazyfreeGetFreeEffort()
    }

    redisServer --> MainThread : 配置项控制路径选择
    MainThread --> bio_job_union : bioCreateLazyFreeJob创建
    MainThread --> AtomicCounters : atomicIncr投递时
    bio_job_union --> BIO_Worker2 : bioSubmitJob投递
    BIO_Worker2 --> LazyFreeCallbacks : 调用free_fn
    LazyFreeCallbacks --> AtomicCounters : atomicDecr完成时
```

---

## 总结

### 7.1 数据结构层面

1. **`bio_job` union 设计**：三种任务类型（CLOSE_FILE/AOF_FSYNC/LAZY_FREE）共用一个 union，节省内存，通过 `header.type` 区分
2. **柔性数组 `free_args[]`**：`bioCreateLazyFreeJob` 动态分配，支持任意数量的参数，统一接口
3. **原子计数器双计数**：`lazyfree_objects`（积压量）和 `lazyfreed_objects`（累计量）分离，前者用于监控，后者用于统计
4. **5 个配置项独立控制**：覆盖所有可能触发大对象删除的场景，粒度细，可按需开启
5. **BIO worker 隔离**：LAZY_FREE 专用 worker 2，不受 CLOSE_FILE 和 AOF_FSYNC 影响

### 7.2 算法层面

1. **两阶段删除**：`dictUnlink`（主线程，O(1)）+ `decrRefCount`（BIO 线程，O(N)），将 O(N) 操作从主线程移出
2. **阈值决策**：`LAZYFREE_THRESHOLD = 64`，小对象同步（避免线程切换开销），大对象异步（避免主线程阻塞）
3. **refcount 保护**：只有 `refcount == 1` 才异步，防止 use-after-free
4. **`emptyDbAsync` 的 O(1) FLUSH**：替换整个 dict 指针，主线程操作 O(1)，无论数据库多大
5. **条件变量唤醒**：BIO 线程空闲时 `pthread_cond_wait`，有任务时被唤醒，避免忙等浪费 CPU
