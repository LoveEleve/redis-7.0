# Redis 数据类型底层实现手写笔记

> 这不是教程，是我自己啃 Redis 数据类型源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——为什么同一个命令，有时候快有时候慢？

### 我最开始的问题

我在用 Redis 的时候，发现了一个奇怪的现象：

```bash
# 场景一：Hash 只有几个字段
HSET user:1 name "Alice" age 25
HGETALL user:1  # 很快

# 场景二：Hash 有几百个字段
# （批量写入 600 个字段后）
HGETALL user:big  # 明显慢了一些
```

我当时以为是数据量大了自然慢，没多想。

直到有一天，我用 `OBJECT ENCODING` 命令看了一下：

```bash
OBJECT ENCODING user:1      # → listpack
OBJECT ENCODING user:big    # → hashtable
```

**两个 Hash，底层用的是完全不同的数据结构！**

这让我意识到：Redis 的数据类型不是"一种类型对应一种结构"，而是**同一种类型，根据数据规模，自动在两种底层结构之间切换**。

> **我踩的第一个坑**：以为 Redis 的 Hash 就是哈希表，结果发现小 Hash 用的是 listpack（紧凑数组），根本不是哈希表。

### 为什么要这样设计？

我想了一下，这个设计其实很自然：

```
小数据量（比如 10 个字段）：
  用哈希表：每个字段需要一个 dictEntry（24 字节）+ 指针
  → 10 个字段 = 240 字节的 dictEntry + 大量指针开销
  → 内存浪费严重

  用 listpack（紧凑数组）：
  → 10 个字段 = 几十字节（每个字段只存数据本身）
  → 内存极省，而且 CPU 缓存友好

大数据量（比如 1000 个字段）：
  用 listpack：查找需要线性扫描，O(N)
  → 1000 个字段，每次 HGET 都要扫描 1000 次
  → 性能不可接受

  用哈希表：O(1) 查找
  → 无论多少字段，HGET 都是 O(1)
  → 性能稳定
```

**结论**：小数据用紧凑结构省内存，大数据用高效结构保性能。这就是 Redis 的**双编码策略**。

### 五种类型的编码全景

我把五种类型的编码整理了一下：

```
String：
  INT    → 整数（直接存在指针里，零额外内存）
  EMBSTR → 短字符串（≤44 字节，robj+SDS 连续内存）
  RAW    → 长字符串（>44 字节，独立 SDS）

List：
  quicklist → 唯一编码（没有小编码！）

Hash：
  listpack  → 小编码（字段数 ≤ 512 且每个字段/值 ≤ 64 字节）
  hashtable → 大编码

Set：
  intset    → 整数编码（全是整数且数量 ≤ 512）
  hashtable → 通用编码

ZSet：
  listpack  → 小编码（元素数 ≤ 128 且每个 member ≤ 64 字节）
  skiplist  → 大编码（跳表 + dict 双索引）
```

> **我踩的第二个坑**：以为 List 也有 listpack 小编码（像 Hash 和 ZSet 那样）。
> 结果我去看源码，发现 Redis 7.0 的 List **只有 quicklist 一种编码**，根本没有 listpack 小编码。
> （这个特性是 Redis 7.2 才加的，7.0 没有。）

---

## 第一天：搞懂 robj——Redis 怎么统一管理这么多种编码？

### 我以为每种类型有自己的结构体

我最开始以为，Redis 内部大概是这样的：

```c
// 我以为的设计
struct RedisString { ... };
struct RedisList { ... };
struct RedisHash { ... };
```

结果我去看源码，发现 Redis 用了一个统一的 `robj`（Redis Object）来封装所有类型：

### `robj` 的真实设计（`server.h:854`）

```c
// server.h:854
// 解决什么问题：统一封装所有 Redis 数据类型，支持 LRU/LFU 淘汰和引用计数共享
typedef struct redisObject {
    unsigned type:4;        // ★ 对象类型（4位）：STRING/LIST/SET/ZSET/HASH
    unsigned encoding:4;    // ★ 编码方式（4位）：决定 ptr 指向什么
    unsigned lru:LRU_BITS;  // ★ LRU时钟（24位）或 LFU频率+时间
    int refcount;           // 引用计数（共享对象机制）
    void *ptr;              // ★ 指向实际数据（或直接存整数值）
} robj;
// sizeof(robj) = 4(type+encoding+lru) + 4(refcount) + 8(ptr) = 16 bytes
```

**我没想到的设计**：`type`、`encoding`、`lru` 三个字段用**位域**压缩到一个 32 位整数里：

```
32 位 = type(4位) + encoding(4位) + lru(24位)
→ 三个字段共用 4 字节
→ 加上 refcount(4字节) + ptr(8字节) = 16 字节
→ 每个 Redis 对象只需要 16 字节的头部开销
```

**为什么要这样压缩？**

```
Redis 可能有几百万个 key
如果 type/encoding/lru 各用一个 int（4字节）：
  → 每个对象多 8 字节
  → 100 万个对象 = 多 8MB
  → 不划算

用位域压缩到 32 位：
  → 零额外开销
  → 100 万个对象 = 0 额外内存
```

### `ptr` 字段的特殊用法

我以为 `ptr` 永远是一个指针，指向实际数据。

结果我发现：**INT 编码时，`ptr` 直接存整数值，根本不是指针！**

```c
// object.c 中 INT 编码的赋值：
o->encoding = OBJ_ENCODING_INT;
o->ptr = (void*) value;  // ★ 把整数强转成指针存进去！
```

**为什么这样做？**

```
如果 INT 编码也用指针：
  → 需要 malloc 一块内存存整数
  → 每个整数 key 多一次内存分配
  → 几百万个整数 key = 几百万次额外 malloc

直接存在 ptr 里：
  → 零额外内存分配
  → 读取时：value = (long)o->ptr 直接取出
  → 64 位平台上 sizeof(void*) = sizeof(long) = 8 字节，完全安全
```

### 共享整数对象（0~9999）

我还发现了一个更有意思的设计：**0~9999 的整数是全局共享的**。

```c
// server.c 启动时预分配：
for (j = 0; j < OBJ_SHARED_INTEGERS; j++) {  // OBJ_SHARED_INTEGERS = 10000
    shared.integers[j] = makeObjectShared(createStringObjectFromLongLong(j));
    // ★ refcount = INT_MAX（永不释放）
}
```

```bash
# 验证：
SET a 100
SET b 100
# a 和 b 的 ptr 指向同一个共享对象！
OBJECT REFCOUNT a  # → 2147483647（INT_MAX，共享对象）
```

**为什么是 0~9999？**

```
业务中最常用的整数：计数器、ID、状态码等
大多数都在 0~9999 范围内
预分配 10000 个共享对象：
  → 这些整数 key 的 value 不需要额外分配内存
  → 直接返回共享对象，refcount++
  → 节省大量内存
```

---

## 第二天：搞懂 String——44 字节这个数字是怎么来的？

### 我以为 EMBSTR 的边界是随意定的

我第一次看到 EMBSTR 的 44 字节限制时，以为这是一个随意选的数字。

结果我去看源码，发现这个数字是**精确计算出来的**：

```
jemalloc 的内存分配单位：8, 16, 32, 64, 128... 字节
→ 分配 ≤ 64 字节时，jemalloc 给你 64 字节的 arena

EMBSTR 的内存布局（一块连续内存）：
  robj:    16 字节（type+encoding+lru+refcount+ptr）
  sdshdr8: 3 字节（len+alloc+flags）
  data:    N 字节（字符串内容）
  \0:      1 字节（C 字符串结尾）

总计：16 + 3 + N + 1 = 20 + N 字节

要让总大小 ≤ 64 字节（放入 jemalloc 64B arena）：
  20 + N ≤ 64
  N ≤ 44

所以 EMBSTR 的边界是 44 字节！
```

**为什么要放入 64B arena？**

```
如果 EMBSTR 超过 64 字节：
  → jemalloc 分配 128 字节的 arena
  → 实际只用了 65 字节，浪费 63 字节
  → 内存碎片

恰好 64 字节：
  → 零浪费
  → 而且 robj 和 SDS 在同一个 cache line（64 字节）
  → CPU 缓存命中率高
```

### 三种 String 编码的选择逻辑（`object.c:603`）

```c
// object.c:603
// 解决什么问题：SET 命令写入后，尝试用更紧凑的编码存储，节省内存
robj *tryObjectEncoding(robj *o) {
    long value;
    sds s = o->ptr;
    size_t len = sdslen(s);

    // ★ 尝试 INT 编码：长度≤20 且能转为 long
    if (len <= 20 && string2l(s, len, &value)) {
        if (value >= 0 && value < OBJ_SHARED_INTEGERS) {
            // ★ 0~9999：返回共享整数对象（全局预分配，refcount=INT_MAX）
            decrRefCount(o);
            incrRefCount(shared.integers[value]);
            return shared.integers[value];
        } else {
            // ★ 其他整数：ptr 直接存整数值（指针即值）
            o->encoding = OBJ_ENCODING_INT;
            sdsfree(o->ptr);
            o->ptr = (void*) value;
            return o;
        }
    }

    // ★ 尝试 EMBSTR 编码：长度≤44 字节
    if (len <= OBJ_ENCODING_EMBSTR_SIZE_LIMIT) {  // = 44
        robj *emb = createEmbeddedStringObject(s, sdslen(s));
        // ★ robj + sdshdr8 连续内存，一次 malloc，CPU 缓存友好
        decrRefCount(o);
        return emb;
    }

    // ★ 无法优化：保持 RAW 编码，但压缩 SDS 的空闲空间
    trimStringObjectIfNeeded(o);
    return o;
}
```

**三种编码对比**：

| 编码 | 条件 | 内存布局 | 特点 |
|------|------|---------|------|
| `INT` | 整数且在 long 范围内 | `ptr = (void*)value` | 零额外内存，最省 |
| `EMBSTR` | 长度 ≤ 44 字节 | `robj + sdshdr8` 连续 | 一次分配，缓存友好，**不可修改** |
| `RAW` | 长度 > 44 字节 | `robj` + 独立 `SDS` | 可修改，两次内存分配 |

> **我踩的坑**：EMBSTR 是"不可修改"的。对 EMBSTR 执行 APPEND 时，Redis 会先把它转成 RAW，再追加。
> 这就是为什么 `APPEND key x` 之后，`OBJECT ENCODING key` 会从 `embstr` 变成 `raw`。

---

## 第三天：搞懂 Hash——为什么默认阈值是 512 不是 128？

### 我以为 Hash 的阈值是 128

我在网上看了很多 Redis 文章，都说 Hash 的 listpack 阈值是 128 个字段。

结果我去验证了一下：

```bash
CONFIG GET hash-max-listpack-entries
# → 512（不是 128！）
```

**我踩的坑**：128 是 **ZSet** 的阈值（`zset-max-listpack-entries=128`），不是 Hash 的。

Hash 的默认阈值是 **512**，ZSet 的默认阈值是 **128**。

这两个数字经常被混淆，面试的时候很容易答错。

### Hash 的两个转换条件

Hash 从 listpack 转换为 hashtable，有两个触发条件（满足任一即转换）：

```
条件一：字段数 > hash-max-listpack-entries（默认 512）
条件二：任意字段名或字段值的长度 > hash-max-listpack-value（默认 64 字节）
```

### 源码：`hashTypeSet()`（`t_hash.c:190`）

```c
// t_hash.c:190
// 解决什么问题：HSET 命令写入字段，根据当前编码选择路径，超出阈值时触发转换
int hashTypeSet(robj *o, sds field, sds value, int flags) {
    int update = 0;

    // ★ 先检查单个字段/值是否超出大小限制（提前转换，避免写入后再转）
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        if (sdslen(field) > server.hash_max_listpack_value ||
            sdslen(value) > server.hash_max_listpack_value)
            hashTypeConvert(o, OBJ_ENCODING_HT);  // ★ 提前转换
    }

    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        // ★ listpack 路径：查找 field，存在则更新，不存在则追加
        unsigned char *zl = o->ptr;
        unsigned char *fptr = lpFirst(zl);
        if (fptr != NULL) {
            // ★ skip=1：每隔1个元素比较（listpack 中 field 和 value 交替存储）
            fptr = lpFind(zl, fptr, (unsigned char*)field, sdslen(field), 1);
            if (fptr != NULL) {
                // ★ 找到了：更新 value（field 的下一个元素）
                unsigned char *vptr = lpNext(zl, fptr);
                zl = lpReplace(zl, &vptr, (unsigned char*)value, sdslen(value));
                update = 1;
            }
        }
        if (!update) {
            // ★ 没找到：追加 field + value 两个元素到 listpack 末尾
            zl = lpAppend(zl, (unsigned char*)field, sdslen(field));
            zl = lpAppend(zl, (unsigned char*)value, sdslen(value));
        }
        o->ptr = zl;

        // ★ 检查元素数量是否超出阈值（每次写入后都检查）
        if (hashTypeLength(o) > server.hash_max_listpack_entries)
            hashTypeConvert(o, OBJ_ENCODING_HT);

    } else if (o->encoding == OBJ_ENCODING_HT) {
        // ★ hashtable 路径：直接 dictFind + dictAdd/更新
        dictEntry *de = dictFind(o->ptr, field);
        if (de) {
            sdsfree(dictGetVal(de));
            dictGetVal(de) = sdsdup(value);
            update = 1;
        } else {
            dictAdd(o->ptr, sdsdup(field), sdsdup(value));
        }
    }
    return update;
}
```

### 我没想到的：Hash 不支持降级

我以为 Hash 在字段数减少后，会自动从 hashtable 降回 listpack。

结果我去看源码：

```c
// t_hash.c
void hashTypeConvert(robj *o, int enc) {
    if (o->encoding == OBJ_ENCODING_LISTPACK) {
        hashTypeConvertListpack(o, enc);  // ★ 支持：listpack → HT
    } else if (o->encoding == OBJ_ENCODING_HT) {
        serverPanic("Not implemented");   // ★ 不支持：HT → listpack！
    }
}
```

**为什么不支持降级？**

```
降级需要：
  1. 遍历所有字段，检查是否都满足 listpack 限制（O(N)）
  2. 重新构建 listpack（O(N)）
  3. 释放 hashtable

实际场景中：
  Hash 字段数量很少会从大变小（业务特性）
  实现复杂度高，收益小
  → 干脆不实现

如果真的需要节省内存：
  → 手动 HGETALL + DEL + HSET 重建
  → 或者用 OBJECT ENCODING 检查后决定是否重建
```

---

## 第四天：搞懂 ZSet——为什么要用跳表而不是红黑树？

### 我以为 ZSet 就是一个有序集合

我最开始以为 ZSet 的底层就是一个按 score 排序的数据结构，比如红黑树或者堆。

结果我发现 ZSet 的大编码是**两个数据结构同时维护**：

```c
// server.h:1267
typedef struct zset {
    dict *dict;      // ★ member → score 映射（O(1) 查找）
    zskiplist *zsl;  // ★ 按 score 排序的跳表（O(logN) 范围查询）
} zset;
```

**为什么要两个数据结构？**

```
ZSet 需要同时支持两种操作：
  ZSCORE key member    → 按 member 查找 score（O(1)）
  ZRANGEBYSCORE key min max → 按 score 范围查询（O(logN)）

单一数据结构无法同时满足：
  只用跳表：ZSCORE 需要遍历，O(N)
  只用 dict：ZRANGEBYSCORE 需要全量排序，O(N logN)

两个数据结构同时维护：
  dict：member → score，O(1) 查找
  跳表：按 score 排序，O(logN) 范围查询
  → 两种操作都是最优复杂度
```

**内存怎么不浪费？**

```
member 的 SDS 字符串在 dict 和 skiplist 之间共享：
  → 跳表节点持有 ele（SDS 字符串）
  → dict 只存指针，不复制字符串
  → 删除时：先从 dict 删（不释放 ele），再从跳表删（释放 ele）
  → 零额外内存开销
```

### 为什么用跳表不用红黑树？

这是面试高频问题，我当时也想了很久：

```
红黑树的问题：
  1. 实现复杂（旋转、变色，代码量大，容易出 bug）
  2. 范围查询不友好（需要中序遍历，代码复杂）
  3. 内存局部性差（节点分散在内存各处）

跳表的优点：
  1. 实现简单（Redis 作者 antirez 说"跳表比红黑树更容易实现"）
  2. 范围查询天然支持（第 0 层就是有序链表，直接遍历）
  3. 支持 O(logN) 计算 rank（通过 span 字段累加）
  4. 内存局部性相对好（第 0 层是连续链表）

时间复杂度：
  跳表和红黑树都是 O(logN)，没有本质区别
  → Redis 选跳表，主要是实现简单 + 范围查询友好
```

### 跳表的 span 字段——我没想到的设计

我以为跳表只能 O(logN) 查找，不能 O(logN) 计算 rank（排名）。

结果我发现跳表节点有一个 `span` 字段：

```c
// server.h:1251
typedef struct zskiplistNode {
    sds ele;                    // member 字符串
    double score;               // 分值
    struct zskiplistNode *backward; // 反向指针（第0层，用于 ZREVRANGE）
    struct zskiplistLevel {
        struct zskiplistNode *forward; // 前向指针
        unsigned long span;    // ★ 跨度：到下一节点跳过了多少节点
    } level[];
} zskiplistNode;
```

**span 的妙用**：

```
查找 rank 时，沿途累加 span 即可：
  从 header 出发，每次向前跳时，rank += span
  到达目标节点时，rank 就是该节点的排名

例如：
  header → [span=3] → node_A → [span=2] → node_B
  node_B 的 rank = 3 + 2 = 5（从 header 数起第 5 个节点）

→ ZRANK 命令是 O(logN)，不是 O(N)！
```

### ZSet 编码转换触发条件

```
listpack → skiplist（升级）：
  条件一：元素数 > zset-max-listpack-entries（默认 128）
  条件二：任意 member 长度 > zset-max-listpack-value（默认 64 字节）

skiplist → listpack（降级）：
  条件：元素数 ≤ 128 且 member 长度 ≤ 64 字节
  → ZSet 支持降级！（Hash 不支持，ZSet 支持）
```

> **我踩的坑**：ZSet 和 Hash 的行为不一样。
> Hash 只能升级（listpack→HT），不能降级。
> ZSet 可以双向转换（listpack⇔skiplist）。
> 这是因为 ZSet 的降级场景更常见（比如 ZREM 删除元素后）。

---

## 第五天：把所有东西串起来——一次 ZADD 的完整旅程

### 我想搞清楚的问题

我想知道：从客户端执行 `ZADD leaderboard 100 "Alice"`，到数据真正存进去，Redis 内部到底发生了什么？

### 完整时间线

```
客户端执行 ZADD leaderboard 100 "Alice"：
  → processCommand()
  → zaddCommand()
  ↓
zaddCommand() 内部：
  Step 1：lookupKeyWrite() 查找 key
    → key 不存在 → createZsetListpackObject()
      → 创建 robj（type=ZSET, encoding=LISTPACK）
      → ptr 指向一个空 listpack（7 字节）
    → key 存在 → 获取已有的 robj
  ↓
  Step 2：zsetTypeAddRaw()
    → 当前编码是 LISTPACK：
      → zzlFind() 在 listpack 中查找 "Alice"
      → 不存在 → zzlInsert() 追加到 listpack
        → listpack 中存储：["Alice", "100"]（member + score 交替）
      → 检查是否需要转换：
        → 元素数 > 128？→ 否，保持 LISTPACK
        → member 长度 > 64？→ 否，保持 LISTPACK
    ↓
    → 当前编码是 SKIPLIST：
      → dictFind() 在 dict 中查找 "Alice"
      → 不存在 → zslInsert() 插入跳表 + dictAdd() 插入 dict
        → 跳表：按 score=100 找到插入位置，维护 span
        → dict：member="Alice" → &node->score（共享内存）
  ↓
  Step 3：dbAdd() 写入数据库
    → 写入 server.db[0].dict
    → 更新 LRU 时钟（o->lru = LRU_CLOCK()）
  ↓
  Step 4：notifyKeyspaceEvent() 触发 keyspace 通知
  Step 5：signalModifiedKey() 通知 WATCH 监听
  Step 6：addReply() 返回客户端结果
```

### 验证：用 redis-cli 观察编码转换

```bash
# 启动 Redis
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# === String 编码验证 ===
$ ./src/redis-cli SET int_key 12345
$ ./src/redis-cli OBJECT ENCODING int_key
# → int（整数编码）

$ ./src/redis-cli SET embstr_key "hello"
$ ./src/redis-cli OBJECT ENCODING embstr_key
# → embstr（短字符串，≤44字节）

$ ./src/redis-cli SET raw_key $(python3 -c "print('x'*45)")
$ ./src/redis-cli OBJECT ENCODING raw_key
# → raw（长字符串，>44字节）

# === Hash 编码验证 ===
$ ./src/redis-cli HSET small_hash f1 v1 f2 v2
$ ./src/redis-cli OBJECT ENCODING small_hash
# → listpack（字段数少）

# 写入 513 个字段
$ for i in $(seq 1 513); do
    ./src/redis-cli HSET big_hash "field$i" "value$i" > /dev/null
  done
$ ./src/redis-cli OBJECT ENCODING big_hash
# → hashtable（超过 512 个字段，触发转换）

# 验证阈值是 512 不是 128
$ ./src/redis-cli CONFIG GET hash-max-listpack-entries
# → 512（不是 128！）

# === ZSet 编码验证 ===
$ ./src/redis-cli ZADD small_zset 1 "a" 2 "b"
$ ./src/redis-cli OBJECT ENCODING small_zset
# → listpack（元素数少）

# 写入 129 个元素
$ for i in $(seq 1 129); do
    ./src/redis-cli ZADD big_zset $i "member$i" > /dev/null
  done
$ ./src/redis-cli OBJECT ENCODING big_zset
# → skiplist（超过 128 个元素，触发转换）

# 验证 ZSet 支持降级
$ for i in $(seq 3 129); do
    ./src/redis-cli ZREM big_zset "member$i" > /dev/null
  done
$ ./src/redis-cli OBJECT ENCODING big_zset
# → listpack（元素数降回 2，自动降级！）

# === Set 编码验证 ===
$ ./src/redis-cli SADD int_set 1 2 3 4 5
$ ./src/redis-cli OBJECT ENCODING int_set
# → intset（全是整数）

$ ./src/redis-cli SADD int_set "hello"
$ ./src/redis-cli OBJECT ENCODING int_set
# → hashtable（加入非整数，立刻转换）
```

---

## 总结：五种类型的编码转换速查表

| 类型 | 小编码 | 大编码 | 元素数阈值 | 大小阈值 | 支持降级？ |
|------|--------|--------|-----------|---------|----------|
| String | INT / EMBSTR | RAW | — | 44 字节 | 否（只升不降）|
| List | **无小编码** | quicklist | — | fill=-2（8KB/节点）| — |
| Hash | listpack | hashtable | **512** | 64 字节 | **否** |
| Set | intset | hashtable | 512（整数）| 非整数立即转 | 否 |
| ZSet | listpack | skiplist+dict | **128** | 64 字节 | **是** |

### 三个最容易混淆的点

1. **Hash 阈值是 512，ZSet 阈值是 128**（不是都是 128）
2. **Redis 7.0 的 List 没有 listpack 小编码**（只有 quicklist，7.2 才加的）
3. **ZSet 支持降级，Hash 不支持**（`hashTypeConvert` 中 HT→listpack 是 `serverPanic`）

### 想深入看源码？

- 完整数据结构字段分析（6 项标准）→ [`types-Complete.md`](./types-Complete.md) 第 2 部分
- `tryObjectEncoding()` 完整流程 → `types-Complete.md` 第 3.1 节
- 跳表插入 `zslInsert()` 的 span 计算推导 → `types-Complete.md` 第 3.4 节
- GDB 验证数据（sizeof + 编码转换边界）→ `types-Complete.md` 第 4 部分
