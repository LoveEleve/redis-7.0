# Redis lazyFree 手写笔记

> 这不是教程，是我自己啃 Redis lazyFree 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：我第一次遇到 DEL 卡住的问题

### 现象

我们有一个 Redis 实例，里面有一个 Hash，大概有 100 万个字段。

某天凌晨，运维执行了一个清理脚本，里面有一行：

```bash
redis-cli DEL big_hash
```

然后所有监控告警同时响了——P99 延迟从 1ms 飙到 800ms，持续了大概 2 秒。

### 我最开始的理解是错的

我以为 `DEL` 就是从哈希表里删一个 key，O(1) 的操作，怎么可能卡 2 秒？

后来我才搞清楚：`DEL` 不只是从哈希表里删 key，还要**释放 key 对应的 value 的内存**。

一个有 100 万个字段的 Hash，它的内存结构大概是这样的：

```
redisDb.dict（主哈希表）
  └── dictEntry（big_hash 的 entry）
        ├── key: SDS "big_hash"
        └── val: robj（type=HASH, encoding=hashtable）
              └── dict（Hash 内部的哈希表）
                    ├── dictEntry（field1 → value1）
                    ├── dictEntry（field2 → value2）
                    ├── ...
                    └── dictEntry（field1000000 → value1000000）
```

`DEL big_hash` 需要：
1. 从 `redisDb.dict` 里找到 `big_hash` 的 entry
2. 释放 val（robj）
3. 释放 robj 里的 dict
4. **遍历 dict 里的 100 万个 dictEntry，逐个 `free()`**

第 4 步是 O(N) 的，N = 100 万，每个 `free()` 约 50ns，总共约 50ms。

加上内存碎片、CPU 缓存 miss 等因素，实际可能更慢，卡 2 秒完全可能。

### 为什么这是个大问题

Redis 是单线程命令处理。`DEL` 在主线程里执行，执行期间所有其他客户端请求都被阻塞。

```
时间线：
t=0ms   DEL big_hash 开始执行
t=0ms   主线程开始遍历 100 万个 dictEntry，逐个 free()
t=800ms 主线程终于 free() 完了
t=800ms 其他客户端的请求才能被处理

这 800ms 里，所有 GET/SET/HGET 都在等待
```

### Redis 4.0 的解法：UNLINK

Redis 4.0 引入了 `UNLINK` 命令，它的核心思路是：

**把"断开引用"和"释放内存"两个操作分离——主线程只做断开引用（O(1)），实际内存释放交给后台线程异步完成。**

```
UNLINK big_hash（主线程，O(1)）：
  1. 从 redisDb.dict 里摘除 big_hash 的 entry（O(1)）
  2. 把 val（robj）投递到后台线程的任务队列
  3. 返回 1（立即返回，不等待内存释放）

后台线程（异步，O(N)）：
  4. 从任务队列取出 robj
  5. 遍历 100 万个 dictEntry，逐个 free()
  6. 完成
```

主线程的操作从 O(N) 变成了 O(1)，不再阻塞其他请求。

---

## 第一天：搞懂"值不值得异步"——lazyfreeGetFreeEffort

### 我的第一个问题

不是所有 key 都需要异步删除。

一个只有 3 个字段的 Hash，`DEL` 它只需要 3 次 `free()`，几百纳秒就完了，完全不需要异步（异步还有线程切换开销，反而更慢）。

Redis 怎么判断一个 key 值不值得异步删除？

### lazyfreeGetFreeEffort：评估释放代价

Redis 用 `lazyfreeGetFreeEffort()`（`lazyfree.c:104`）来评估释放一个对象需要多少"工作量"：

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
        // ... 消费者组 + PEL 的节点数
        return effort;
    } else {
        return 1; // ★ String / listpack 编码的集合类型：单次分配，直接同步
    }
}
```

**关键规律**：

| 类型 | 编码 | effort | 原因 |
|------|------|--------|------|
| String | embstr/raw | 1 | 1~2 次 `free()` |
| Hash | **listpack** | 1 | 连续内存，1 次 `free()` |
| Hash | **hashtable** | 元素数 | 每个 dictEntry 独立分配 |
| Set | listpack/intset | 1 | 连续内存，1 次 `free()` |
| Set | hashtable | 元素数 | 每个 dictEntry 独立分配 |
| ZSet | listpack | 1 | 连续内存，1 次 `free()` |
| ZSet | skiplist | 元素数 | 每个跳表节点独立分配 |
| List | listpack | 1 | 连续内存，1 次 `free()` |
| List | quicklist | 节点数 | 每个 quicklist 节点独立分配 |

> **我踩的第一个坑**：我以为 Hash 有 100 个字段就一定会异步删除。
>
> 实际上，Hash 有两种编码：
> - **listpack 编码**（字段数 ≤ 128 且每个字段 ≤ 64 字节）：整个 Hash 是一块连续内存，`free()` 一次搞定，effort = 1，**同步删除**
> - **hashtable 编码**（字段数 > 128 或某个字段 > 64 字节）：每个字段是独立的 dictEntry，effort = 字段数，**可能异步删除**
>
> 所以一个有 100 个字段的 Hash，如果每个字段都很短，它可能还是 listpack 编码，effort = 1，同步删除。

### LAZYFREE_THRESHOLD = 64：阈值的含义

`freeObjAsync()`（`lazyfree.c:159`）用 `LAZYFREE_THRESHOLD = 64` 作为阈值：

```c
// lazyfree.c:159
#define LAZYFREE_THRESHOLD 64

void freeObjAsync(robj *key, robj *obj, int dbid) {
    size_t free_effort = lazyfreeGetFreeEffort(key, obj, dbid);
    // ★ 两个条件都满足才异步：
    //   1. 释放代价 > 64（元素数量超过阈值）
    //   2. refcount == 1（没有其他引用者）
    if (free_effort > LAZYFREE_THRESHOLD && obj->refcount == 1) {
        atomicIncr(lazyfree_objects, 1);              // ★ 积压计数 +1
        bioCreateLazyFreeJob(lazyfreeFreeObject, 1, obj); // ★ 投递到 BIO 队列
    } else {
        decrRefCount(obj);                            // ★ 小对象或共享对象：同步释放
    }
}
```

**为什么阈值是 64？**

线程切换（`pthread_cond_signal` + 上下文切换）的开销约等于释放 64 个小对象的开销。

- 每个 `dictEntry` 约 32 字节，`free()` 约 50ns
- 64 个 dictEntry 的释放时间约 3200ns = 3.2μs
- 线程切换开销约 3~5μs

所以：
- effort ≤ 64：同步释放更快（省去线程切换开销）
- effort > 64：异步释放更快（把 O(N) 从主线程移出）

**为什么还要检查 refcount == 1？**

`refcount > 1` 说明有多个地方引用这个对象（比如 `shared.integers[]` 里的整数对象，被多个 key 共享）。

如果异步释放，主线程可能在 BIO 线程释放之前再次访问这个对象，导致 use-after-free。

只有 `refcount == 1` 时，才能保证没有其他引用者，可以安全地交给 BIO 线程。

---

## 第二天：搞懂两阶段删除——dictUnlink 和 dictFreeUnlinkedEntry

### 我的第一个问题

`UNLINK` 的核心是"先断开引用，再异步释放"。

但"断开引用"具体是怎么做的？直接 `dictDelete` 不行吗？

### dictDelete vs dictUnlink

`dictDelete`（`dict.c`）的行为：
1. 从哈希表找到 entry
2. 从链表摘除 entry
3. **立即释放 entry 的 key 和 val**
4. 释放 entry 本身

问题是：第 3 步会立即释放 val，没有机会把 val 交给 BIO 线程。

`dictUnlink`（`dict.c`）的行为：
1. 从哈希表找到 entry
2. 从链表摘除 entry
3. **不释放 key 和 val，返回 entry 指针**

这样调用者就可以拿到 entry，自己决定怎么处理 val。

### dbGenericDelete：两阶段删除的完整流程

```c
// db.c:319
static int dbGenericDelete(redisDb *db, robj *key, int async) {
    // ★ Step 1: 先删除过期时间（expires dict 和 main dict 共享同一个 key SDS）
    if (dictSize(db->expires) > 0) dictDelete(db->expires, key->ptr);

    // ★ Step 2: dictUnlink——从哈希表摘除 entry，但不释放 val
    //   返回 dictEntry*，此时 val 仍然有效，只是从哈希表链表中断开
    dictEntry *de = dictUnlink(db->dict, key->ptr);
    if (de) {
        robj *val = dictGetVal(de);

        // ★ Step 3: 通知模块（key 已从数据库断开链接）
        moduleNotifyKeyUnlink(key, val, db->id);

        // ★ Step 4: 根据 async 参数决定 val 的释放方式
        if (async) {
            freeObjAsync(key, val, db->id); // ★ 异步路径：评估后决定同步/异步
            dictSetVal(db->dict, de, NULL); // ★ 关键！将 entry 的 val 置 NULL
        }

        // ★ Step 5: 集群模式下，从 slot→key 映射中删除
        if (server.cluster_enabled) slotToKeyDelEntry(de, db);

        // ★ Step 6: 释放 entry 本身（key SDS + entry 结构），val 已被处理
        dictFreeUnlinkedEntry(db->dict, de);
        return 1;
    } else {
        return 0;
    }
}
```

**为什么 Step 4 要把 val 置 NULL？**

这是我当时最困惑的地方。

`dictFreeUnlinkedEntry`（Step 6）会调用 dict 的 `valDestructor` 来释放 val。

如果 async=1，val 已经被 `freeObjAsync` 处理了（要么投递给 BIO 线程，要么同步释放）。

如果不把 val 置 NULL，`dictFreeUnlinkedEntry` 会再次调用 `decrRefCount(val)`，导致 **double free**（对已释放的内存再次释放，程序崩溃）。

把 val 置 NULL 后，`dictFreeUnlinkedEntry` 看到 val 是 NULL，就跳过 `valDestructor`，不会重复释放。

> **我踩的第二个坑**：我以为 `dictUnlink` 之后，entry 就和 dict 完全没关系了，可以随意操作。
>
> 实际上，`dictUnlink` 只是把 entry 从哈希表的链表里摘除，entry 本身还没有被释放。
> 必须调用 `dictFreeUnlinkedEntry` 来释放 entry 本身（key SDS + entry 结构）。
>
> 这两步必须都做，缺一不可：
> - 只做 `dictUnlink`：entry 内存泄漏
> - 只做 `dictFreeUnlinkedEntry`：entry 还在哈希表链表里，后续查找会出错

---

## 第三天：搞懂 BIO 线程架构——为什么是 worker 2？

### 我的第一个问题

"后台线程"是什么？Redis 不是单线程的吗？

### BIO：Background I/O

Redis 的"单线程"指的是**命令处理是单线程的**。

但 Redis 有一些耗时的 I/O 操作，不适合在主线程里做：
- 关闭文件描述符（`close(fd)` 可能很慢）
- AOF fsync（`fsync()` 可能很慢）
- **释放大对象内存（`free()` 可能很慢）**

Redis 用 **BIO（Background I/O）** 线程来处理这些操作。

BIO 有 3 个 worker 线程（`BIO_WORKER_NUM = 3`）：

```
worker 0：BIO_CLOSE_FILE  → 关闭文件描述符
worker 1：BIO_AOF_FSYNC   → AOF fsync
worker 2：BIO_LAZY_FREE   → ★ Lazy Free 专用
```

三个 worker 完全独立，各有自己的任务队列、互斥锁和条件变量：

```c
// bio.c:69-73
static pthread_t bio_threads[BIO_WORKER_NUM];           // 3 个线程
static pthread_mutex_t bio_mutex[BIO_WORKER_NUM];       // 每个 worker 一把锁
static pthread_cond_t bio_newjob_cond[BIO_WORKER_NUM];  // 每个 worker 一个条件变量
static list *bio_jobs[BIO_WORKER_NUM];                  // 每个 worker 一个任务队列
```

**为什么 Lazy Free 要用独立的 worker？**

如果 Lazy Free 和 AOF fsync 共用一个 worker，当 AOF fsync 很慢时（比如磁盘 I/O 繁忙），Lazy Free 任务会积压在队列里，内存迟迟不能释放。

独立的 worker 保证 Lazy Free 不受 AOF fsync 影响。

### 任务投递：bioCreateLazyFreeJob

```c
// bio.c:191
void bioCreateLazyFreeJob(lazy_free_fn free_fn, int arg_count, ...) {
    va_list valist;
    // ★ 动态分配 bio_job：基础大小 + arg_count 个指针
    //   free_args[] 是柔性数组，按需扩展
    bio_job *job = zmalloc(sizeof(*job) + sizeof(void *) * (arg_count));
    job->free_args.free_fn = free_fn;  // ★ 设置释放函数指针

    // ★ 通过可变参数列表填充 free_args[]
    va_start(valist, arg_count);
    for (int i = 0; i < arg_count; i++) {
        job->free_args.free_args[i] = va_arg(valist, void *);
    }
    va_end(valist);

    bioSubmitJob(BIO_LAZY_FREE, job); // ★ 提交到 worker 2 的队列
}
```

**bio_job 是一个 union**（`bio.c:90`）：

```c
typedef union bio_job {
    struct { int type; } header;                    // 任务类型标签

    struct {
        int type; int fd; long long offset;
        unsigned need_fsync:1; unsigned need_reclaim_cache:1;
    } fd_args;                                      // CLOSE_FILE / AOF_FSYNC 使用

    struct {
        int type;
        lazy_free_fn *free_fn;                      // ★ 释放函数指针
        void *free_args[];                          // ★ 可变参数（柔性数组）
    } free_args;                                    // LAZY_FREE 使用

    struct {
        int type; comp_fn *fn; uint64_t arg; void *ptr;
    } comp_rq;                                      // 完成回调
} bio_job;
```

union 的好处：三种任务类型共用一块内存，`sizeof(bio_job) = 32`（最大成员的大小）。

### 任务消费：BIO 线程的主循环

```c
// bio.c:257（核心片段）
void *bioProcessBackgroundJobs(void *arg) {
    unsigned long worker = (unsigned long) arg; // worker 编号（0/1/2）

    pthread_mutex_lock(&bio_mutex[worker]);
    while(1) {
        // ★ 队列为空时，释放锁并等待条件变量（避免忙等）
        if (listLength(bio_jobs[worker]) == 0) {
            pthread_cond_wait(&bio_newjob_cond[worker], &bio_mutex[worker]);
            continue;
        }
        // ★ 取队列头部任务，释放锁（允许主线程继续投递新任务）
        ln = listFirst(bio_jobs[worker]);
        job = ln->value;
        pthread_mutex_unlock(&bio_mutex[worker]);

        if (job->header.type == BIO_LAZY_FREE) {
            // ★ 调用 free_fn(free_args)
            //   例如：lazyfreeFreeObject(args) → decrRefCount(obj)
            job->free_args.free_fn(job->free_args.free_args);
        }
        zfree(job); // ★ 释放 bio_job 本身

        // ★ 重新加锁，从队列删除已处理的任务
        pthread_mutex_lock(&bio_mutex[worker]);
        listDelNode(bio_jobs[worker], ln);
    }
}
```

**关键设计**：取任务后立即释放锁，处理完后重新加锁再删除。

这样主线程可以在 BIO 线程处理任务的同时继续投递新任务，不会互相阻塞。

### 实际释放：lazyfreeFreeObject

```c
// lazyfree.c:11
void lazyfreeFreeObject(void *args[]) {
    robj *o = (robj *) args[0];
    decrRefCount(o);               // ★ 真正释放内存（refcount 减到 0 时触发 freeObject）
    atomicDecr(lazyfree_objects, 1);  // ★ 积压计数 -1
    atomicIncr(lazyfreed_objects, 1); // ★ 已释放计数 +1
}
```

极简实现，只做三件事：释放内存、更新两个计数器。

所有复杂的判断逻辑都在主线程的 `freeObjAsync()` 中完成，BIO 线程只负责执行。

---

## 第四天：搞懂 5 个配置项——哪些场景会触发大对象删除？

### 我的第一个问题

`UNLINK` 是用户主动调用的，但还有很多场景会隐式触发大对象删除：

- key 过期了（TTL 到期）
- 内存满了，Redis 淘汰了一个 key
- 用户执行 `SET key newval`，旧 val 被覆盖
- 用户执行 `FLUSHDB`，清空整个数据库

这些场景默认是同步删除的，可能同样导致主线程阻塞。

### 5 个配置项

Redis 7.0 提供了 5 个配置项，覆盖所有可能触发大对象删除的场景：

```c
// server.h:2198-2202
int lazyfree_lazy_eviction;    // 淘汰时是否异步释放（maxmemory 触发）
int lazyfree_lazy_expire;      // 过期时是否异步释放（TTL 到期）
int lazyfree_lazy_server_del;  // 服务端 DEL 是否走异步路径（SET 覆盖旧值等）
int lazyfree_lazy_user_del;    // 用户 DEL 命令是否走异步路径
int lazyfree_lazy_user_flush;  // FLUSHDB/FLUSHALL 是否异步
```

**默认值全部是 `no`**。

为什么默认关闭？因为异步删除有一个副作用：**内存不会立即释放**。

如果 `lazyfree_lazy_eviction=yes`，被淘汰的对象的内存不会立即释放，而是由 BIO 线程异步释放。这意味着：
- 淘汰后，`used_memory` 不会立即下降
- 如果 BIO 线程积压，可能出现"已淘汰但内存未释放"的短暂状态
- 极端情况下，可能触发 OOM（内存已满但 BIO 还未释放）

所以默认关闭，需要用户根据自己的场景权衡。

### lazyfree_lazy_server_del vs lazyfree_lazy_user_del

这两个配置项经常让人困惑：

| 配置项 | 触发场景 | 示例 |
|--------|---------|------|
| `lazyfree_lazy_server_del` | Redis **内部**触发的删除（用户不知道） | `SET key newval`（旧 val 被覆盖）、`RENAME src dst`（dst 旧值被覆盖）|
| `lazyfree_lazy_user_del` | 用户**显式**执行 `DEL` 命令 | `DEL key` |

为什么要分开控制？

因为 `lazyfree_lazy_server_del` 触发的删除是**隐式的**，用户执行 `SET key newval` 时，可能不知道旧 val 是一个有 100 万个字段的 Hash，不知道这个操作会触发大对象释放。

分开控制，让用户可以针对不同场景做不同的权衡。

### FLUSHDB ASYNC：最优雅的 Lazy Free 应用

`FLUSHDB ASYNC` 的实现（`lazyfree.c:176`）是 Lazy Free 最优雅的应用：

```c
// lazyfree.c:176
void emptyDbAsync(redisDb *db) {
    dict *oldht1 = db->dict, *oldht2 = db->expires;
    // ★ 主线程：创建新的空 dict，替换旧 dict（O(1)！）
    db->dict = dictCreate(&dbDictType);
    db->expires = dictCreate(&dbExpiresDictType);
    // ★ 主线程：将旧 dict 的 key 数量加入积压计数
    atomicIncr(lazyfree_objects, dictSize(oldht1));
    // ★ 主线程：投递任务，BIO 线程负责释放旧 dict
    bioCreateLazyFreeJob(lazyfreeFreeDatabase, 2, oldht1, oldht2);
}
```

无论数据库有多少 key，主线程的操作都是 O(1)：
1. 创建两个新的空 dict（O(1)）
2. 把旧 dict 的指针替换掉（O(1)）
3. 把旧 dict 投递给 BIO 线程（O(1)）

BIO 线程负责遍历旧 dict，逐个释放所有 key 和 val。

> **我踩的第三个坑**：我以为 `FLUSHDB ASYNC` 需要配置 `lazyfree-lazy-user-flush=yes` 才能生效。
>
> 实际上，`FLUSHDB ASYNC` 是**命令级别**的控制，不需要配置项。
>
> 配置项 `lazyfree-lazy-user-flush=yes` 的作用是：让**普通的 `FLUSHDB`（不带 ASYNC 参数）也走异步路径**。
>
> 两者的区别：
> - `FLUSHDB ASYNC`：用户明确指定异步，不需要配置项
> - `FLUSHDB`（不带参数）：默认同步，配置 `lazyfree-lazy-user-flush=yes` 后变为异步

---

## 第五天：验证——用 redis-cli 把所有概念跑一遍

### 验证默认配置

```bash
# 启动 Redis
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# === 验证 5 个配置项的默认值 ===
$ ./src/redis-cli CONFIG GET lazyfree-lazy-eviction
→ 1) "lazyfree-lazy-eviction"
  2) "no"
✅ 验证：默认关闭

$ ./src/redis-cli CONFIG GET lazyfree-lazy-expire
→ 1) "lazyfree-lazy-expire"
  2) "no"
✅ 验证：默认关闭

$ ./src/redis-cli CONFIG GET lazyfree-lazy-server-del
→ 1) "lazyfree-lazy-server-del"
  2) "no"
✅ 验证：默认关闭

$ ./src/redis-cli CONFIG GET lazyfree-lazy-user-del
→ 1) "lazyfree-lazy-user-del"
  2) "no"
✅ 验证：默认关闭

$ ./src/redis-cli CONFIG GET lazyfree-lazy-user-flush
→ 1) "lazyfree-lazy-user-flush"
  2) "no"
✅ 验证：默认关闭
```

### 验证 LAZYFREE_THRESHOLD = 64 的阈值效果

```bash
# === 验证 listpack 编码（effort=1，同步释放）===
# 创建一个 64 字段的 Hash（listpack 编码，每字段 < 64 字节）
$ for i in $(seq 1 64); do ./src/redis-cli HSET small_hash "field$i" "val$i" > /dev/null; done

$ ./src/redis-cli OBJECT ENCODING small_hash
→ "listpack"
✅ 验证：64 字段 + 短值 → listpack 编码

$ ./src/redis-cli UNLINK small_hash
→ (integer) 1
# listpack 编码，effort=1 < 64，同步释放（不投递 BIO 队列）

$ ./src/redis-cli INFO memory | grep lazyfree
→ lazyfree_pending_objects:0   ← 无积压（同步释放，不经过 BIO 队列）
→ lazyfreed_objects:0          ← 已释放计数为 0（同步释放不计入此统计）
✅ 验证：listpack 编码的 Hash 走同步释放路径

# === 验证 hashtable 编码（effort=元素数，可能异步释放）===
# 创建一个 200 字段的 Hash（超过 128 字段阈值，触发 hashtable 编码）
$ for i in $(seq 1 200); do ./src/redis-cli HSET big_hash "field$i" "val$i" > /dev/null; done

$ ./src/redis-cli OBJECT ENCODING big_hash
→ "hashtable"
✅ 验证：200 字段 → hashtable 编码

$ ./src/redis-cli HLEN big_hash
→ (integer) 200
✅ 验证：200 个字段，effort=200 > 64，会走异步释放路径

$ ./src/redis-cli UNLINK big_hash
→ (integer) 1

$ ./src/redis-cli INFO memory | grep lazyfree
→ lazyfree_pending_objects:0   ← BIO 线程处理极快，已完成
→ lazyfreed_objects:1          ← 已释放 1 个对象
✅ 验证：hashtable 编码的大 Hash 走异步释放路径，lazyfreed_objects 增加
```

### 验证 lazyfree-lazy-user-del 配置项

```bash
# === 验证 lazyfree-lazy-user-del=yes 让 DEL 也走异步路径 ===
$ ./src/redis-cli CONFIG SET lazyfree-lazy-user-del yes
→ OK

# 创建另一个大 Hash
$ for i in $(seq 1 200); do ./src/redis-cli HSET big_hash2 "field$i" "val$i" > /dev/null; done
$ ./src/redis-cli OBJECT ENCODING big_hash2
→ "hashtable"

# 用 DEL（不是 UNLINK）删除
$ ./src/redis-cli DEL big_hash2
→ (integer) 1

$ ./src/redis-cli INFO memory | grep lazyfree
→ lazyfree_pending_objects:0
→ lazyfreed_objects:2          ← 累计已释放 2 个对象
✅ 验证：lazyfree-lazy-user-del=yes 后，DEL 也走异步路径

# 恢复默认值
$ ./src/redis-cli CONFIG SET lazyfree-lazy-user-del no
→ OK
```

### 验证 FLUSHDB ASYNC

```bash
# === 验证 FLUSHDB ASYNC 的 O(1) 主线程操作 ===
# 写入 10000 个 key
$ for i in $(seq 1 10000); do ./src/redis-cli SET "key:$i" "value:$i" > /dev/null; done
$ ./src/redis-cli DBSIZE
→ (integer) 10000
✅ 验证：10000 个 key

# 执行 FLUSHDB ASYNC（主线程 O(1) 替换 dict 指针）
$ ./src/redis-cli FLUSHDB ASYNC
→ OK

$ ./src/redis-cli DBSIZE
→ (integer) 0
✅ 验证：FLUSHDB ASYNC 后数据库立即为空（主线程已替换 dict 指针）

# 等待 BIO 线程完成释放
$ sleep 1
$ ./src/redis-cli INFO memory | grep lazyfree
→ lazyfree_pending_objects:0   ← BIO 线程已完成释放
→ lazyfreed_objects:10002      ← 累计已释放 10002 个对象（10000 key + 之前的 2 个）
✅ 验证：BIO 线程异步释放了 10000 个 key 的内存
```

### 验证 INFO memory 的 lazyfree 字段

```bash
# === 验证 INFO memory 的 lazyfree 监控字段 ===
$ ./src/redis-cli INFO memory | grep -E "lazyfree|lazyfreed"
→ lazyfree_pending_objects:0   ← 当前积压的待释放对象数（0=无积压）
→ lazyfreed_objects:10002      ← 历史累计已释放对象数

# lazyfree_pending_objects 的含义：
#   = 0        → 无积压，BIO 线程空闲或已处理完
#   > 0        → 有积压，BIO 线程正在处理
#   >> 1000    → 积压严重，主线程删除速度 > BIO 释放速度，需关注
✅ 验证：可以通过 INFO memory 监控 Lazy Free 的积压情况
```

---

## 总结：三个最容易混淆的点

1. **listpack 编码的大 key 不走异步路径**
   - listpack 是连续内存，`free()` 一次搞定，effort = 1 < 64，同步释放
   - 只有 hashtable/skiplist 编码才有大量独立分配，effort = 元素数，可能异步释放
   - 所以"有 100 个字段的 Hash"不一定会异步删除，取决于编码

2. **`dictSetVal(de, NULL)` 是防止 double free 的关键**
   - 异步路径下，val 已交给 BIO 线程（或同步释放）
   - 必须把 dictEntry 的 val 置 NULL，否则 `dictFreeUnlinkedEntry` 会再次释放 val
   - 这是 `dictUnlink` + `dictFreeUnlinkedEntry` 两阶段删除的核心细节

3. **`FLUSHDB ASYNC` 不需要配置项，`lazyfree-lazy-user-flush=yes` 是让普通 `FLUSHDB` 也异步**
   - `FLUSHDB ASYNC`：命令级别控制，直接走 `emptyDbAsync()`
   - `FLUSHDB`（不带参数）：默认同步，配置 `lazyfree-lazy-user-flush=yes` 后变为异步
   - 两者都最终调用 `emptyDbAsync()`，主线程操作都是 O(1)

### 想深入看源码？

- LazyFree 完整分析（bio_job union 结构 + 两阶段删除 + BIO worker 架构 + 5 个配置项 + emptyDbAsync）→ [`LazyFree-Complete.md`](./LazyFree-Complete.md)
- BIO 线程架构（CLOSE_FILE / AOF_FSYNC / LAZY_FREE 三个 worker）→ `bio.c`
- 内存碎片整理（activeDefrag）→ `defrag/Defrag-HandWritten.md`
- 内存淘汰（maxmemory 满了删哪个 key）→ `evict/Evict-HandWritten.md`
