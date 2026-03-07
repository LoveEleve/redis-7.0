# Redis listpack 手写笔记

> 这不是教程，是我自己啃 Redis listpack 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从0开始——为什么 Redis 需要 listpack？

### 我最开始的问题

我第一次看到 listpack 这个词的时候，完全不知道它是什么。

我去查了一下，发现它是 ziplist 的替代品。然后我又去查 ziplist，发现它是"紧凑型内存格式"。

我当时的问题是：**Redis 已经有 dict（哈希表）了，为什么还需要 ziplist/listpack？**

### 一个具体的场景

假设我用 Redis 存一个用户的基本信息：

```bash
HSET user:1001 name "Alice" age "25" city "Beijing"
```

这个 Hash 只有 3 个字段。如果用 dict（哈希表）存储：

```
dict 结构：
  dictEntry {key="name", val="Alice", next=NULL}  → 32 字节（dictEntry）+ SDS("name") + SDS("Alice")
  dictEntry {key="age",  val="25",   next=NULL}  → 32 字节 + SDS("age") + SDS("25")
  dictEntry {key="city", val="Beijing", next=NULL} → 32 字节 + SDS("city") + SDS("Beijing")
  
  加上 dict 结构本身（56 字节）、哈希表数组（至少 4 个指针 = 32 字节）
  
  总计：约 300 字节
```

但实际数据只有：`name Alice age 25 city Beijing` = 约 30 字节。

**90% 的内存都花在了指针和元数据上！**

这对于一个追求内存效率的缓存系统来说是不可接受的。

### 我推导出来的解法

既然指针开销太大，那就**不用指针**。

把所有数据紧凑地存在一块连续内存里：

```
[name][Alice][age][25][city][Beijing]
```

但这样有个问题：怎么知道每个元素在哪里结束？

最朴素的方案：在每个元素前面存它的长度：

```
[4][name][5][Alice][3][age][2][25][4][city][7][Beijing]
```

这就是 ziplist/listpack 的核心思路。

### 那 ziplist 和 listpack 有什么区别？

我去看了 ziplist 的代码，发现它有一个设计缺陷：

```
ziplist 的每个节点存的是"前一个节点的长度"（prevlen），不是自己的长度：

[prevlen=0][name][prevlen=6][Alice][prevlen=7][age]...
```

这个设计有一个致命问题：如果一个节点的大小从 253 字节增长到 254 字节，它的 `prevlen` 字段需要从 1 字节扩展到 5 字节（因为 254 超过了 1 字节能表示的最大值）。

这个扩展会导致这个节点的总大小增加 4 字节，然后下一个节点的 `prevlen` 也需要更新，然后再下一个节点...

**连锁更新（cascade update）**：最坏情况 O(N²)。

listpack 的改进：每个节点存**自己的长度**（backlen），不存前节点的长度：

```
[name][backlen=4][Alice][backlen=5][age][backlen=3]...
```

修改一个节点，只影响这个节点自己的 backlen，不影响其他节点。**零连锁更新**。

### 整体架构图

```mermaid
flowchart TB
    subgraph "Redis 数据类型的编码选择"
        H["Hash"] --> |"字段数 ≤ 512\n且值 ≤ 64B"| LP1["listpack 编码\n紧凑内存，零指针"]
        H --> |"超过阈值"| D["dict 编码\n哈希表，O(1)查找"]

        Z["ZSet"] --> |"元素数 ≤ 128\n且值 ≤ 64B"| LP2["listpack 编码"]
        Z --> |"超过阈值"| SK["skiplist + dict 编码"]

        L["List"] --> QL["quicklist 编码\n每个节点内部用 listpack"]
    end

    subgraph "listpack 内存布局"
        M["[total_bytes 4B][num_elements 2B][entry1][entry2]...[entryN][0xFF]"]
    end

    subgraph "每个 entry 的结构"
        E["[encoding][data][backlen]"]
    end
```

**三个核心问题**，后面几天我会逐一搞清楚：

1. **内存布局**：listpack 在内存里长什么样？（第一天）
2. **编码格式**：每个 entry 怎么编码？为什么整数比字符串更紧凑？（第二天）
3. **核心操作**：插入、查找、反向遍历怎么实现？（第三天、第四天）

---

## 第一天：内存布局——我以为有结构体，结果只是一个字节数组

### 我的第一个困惑

我去找 listpack 的结构体定义，搜了半天，发现根本没有结构体！

```c
// listpack.h 里没有 struct listpack
// listpack 就是 unsigned char *，一个字节数组指针
```

我当时很困惑——没有结构体，怎么知道各个字段在哪里？

然后我去看 `listpack.c` 的宏定义，才明白：

```c
// listpack.c:48
#define LP_HDR_SIZE 6  /* 32 bit total len + 16 bit number of elements */
#define LP_EOF 0xFF

// 读取 header 字段的宏（小端序）
#define lpGetTotalBytes(p)  (((uint32_t)(p)[0]<<0) | ((uint32_t)(p)[1]<<8) | \
                             ((uint32_t)(p)[2]<<16) | ((uint32_t)(p)[3]<<24))
#define lpGetNumElements(p) (((uint32_t)(p)[4]<<0) | ((uint32_t)(p)[5]<<8))
```

**顿悟**：listpack 没有结构体，是因为它的内存布局是**动态的**——元素数量不固定，每个元素大小不固定，用结构体根本没法表示。所以用宏直接操作字节偏移。

### 先推导，再看源码

既然要把多个元素紧凑存在一块内存里，我们需要什么？

```
推导过程：
  需要知道整块内存有多大 → total_bytes（方便 realloc）
  需要知道有多少个元素 → num_elements（O(1) 获取长度）
  需要知道每个元素在哪里 → 顺序遍历（从头到尾）
  需要支持反向遍历 → 每个元素末尾存自身长度（backlen）
  需要知道遍历到哪里结束 → 末尾放一个特殊标记（LP_EOF = 0xFF）
```

推导出的内存布局：

```
偏移    字段              大小    说明
─────────────────────────────────────────────────────────────────
0x00   total_bytes       4B     整个 listpack 的字节数（含 header 和 EOF）
0x04   num_elements      2B     元素数量（超过 65535 时设为 65535，需全扫描）
0x06   entry[0]          变长   第一个元素
...    entry[N-1]        变长   最后一个元素
末尾   LP_EOF            1B     0xFF，结束标记
─────────────────────────────────────────────────────────────────
```

**最小 listpack（空）= 6 + 1 = 7 字节**（header + EOF）。

### 验证：`lpNew()` 创建空 listpack

```c
// listpack.c:242
// 解决什么问题：分配最小的 listpack 内存，初始化 header 字段
unsigned char *lpNew(size_t capacity) {
    /* ★ 至少分配 LP_HDR_SIZE+1 = 7 字节（header 6B + EOF 1B）
     *   capacity 参数允许预分配更大空间（避免第一次插入就触发 realloc） */
    unsigned char *lp = lp_malloc(capacity > LP_HDR_SIZE+1 ? capacity : LP_HDR_SIZE+1);
    if (lp == NULL) return NULL;
    lpSetTotalBytes(lp, LP_HDR_SIZE+1);  /* ★ total_bytes = 7 */
    lpSetNumElements(lp, 0);             /* ★ num_elements = 0 */
    lp[LP_HDR_SIZE] = LP_EOF;            /* ★ 在偏移 6 处写入 0xFF */
    return lp;
}
```

我用 C 程序验证了一下：

```
空 listpack 内存布局（实际运行输出）：
lp[0..3] total_bytes = 7 (0x00000007)
lp[4..5] num_elements = 0
lp[6]    LP_EOF = 0xFF
LP_HDR_SIZE = 6 bytes
最小 listpack 大小 = 7 bytes  ✅
```

---

## 第二天：编码格式——我以为整数和字符串一样，结果整数更紧凑

### 我踩的坑

我在测试环境里做了一个实验：

```bash
$ redis-cli HSET myhash age 25
$ redis-cli OBJECT ENCODING myhash
"listpack"
```

然后我想看看 `age=25` 在内存里是怎么存的。我以为是字符串 `"25"`，占 2 字节。

然后我去看源码，发现 `lpEncodeGetType()` 会先尝试把字符串解析为整数：

```c
// listpack.c:329
static inline int lpEncodeGetType(unsigned char *ele, uint32_t size,
                                  unsigned char *intenc, uint64_t *enclen) {
    int64_t v;
    if (lpStringToInt64((const char*)ele, size, &v)) {
        /* ★ 能解析为整数：用整数编码，更紧凑 */
        lpEncodeIntegerGetType(v, intenc, enclen);
        return LP_ENCODING_INT;
    } else {
        /* ★ 不能解析为整数：按字符串长度选编码 */
        if (size < 64)        *enclen = 1+size;
        else if (size < 4096) *enclen = 2+size;
        else                  *enclen = 5+(uint64_t)size;
        return LP_ENCODING_STRING;
    }
}
```

`"25"` 能解析为整数 25，所以用整数编码。

### encoding 字节的高位决定类型

我去看 encoding 的定义，发现 encoding 字节的高位是类型标识：

```c
// listpack.c:55~100（简化）
// encoding 第一字节的高位决定类型：

// 0xxxxxxx → LP_ENCODING_7BIT_UINT（7位无符号整数，0~127）
//   entry 总大小 = 1B(encoding) + 1B(backlen) = 2B
//   ★ 最常见！Redis 中大量小整数（如 age=25）用此编码

// 10xxxxxx → LP_ENCODING_6BIT_STR（6位长度的字符串，≤63B）
//   entry 总大小 = 1B(encoding) + len + 1B(backlen)

// 110xxxxx → LP_ENCODING_13BIT_INT（13位有符号整数，-4096~4095）
//   entry 总大小 = 2B(encoding) + 1B(backlen) = 3B

// 1110xxxx → LP_ENCODING_12BIT_STR（12位长度的字符串，≤4095B）
//   entry 总大小 = 2B(encoding) + len + 1-2B(backlen)

// 11110001 → LP_ENCODING_16BIT_INT（int16，-32768~32767）
//   entry 总大小 = 3B(encoding) + 1B(backlen) = 4B

// 11110100 → LP_ENCODING_64BIT_INT（int64）
//   entry 总大小 = 9B(encoding) + 1B(backlen) = 10B

// 11111111 → LP_EOF（结束标记，不是 entry）
```

**顿悟**：`"25"` 用 7BIT_UINT 编码，只需 2 字节（encoding 1B + backlen 1B）。如果用字符串编码，需要 4 字节（1B header + 2B data + 1B backlen）。整数编码节省了 50% 的空间。

### 验证：含一个整数的 listpack

```
含 7BIT_UINT(42) 的 listpack（实际运行输出）：
total_bytes = 9
num_elements = 1
entry[0] encoding = 0x2A (7BIT_UINT, value=42)  ← 0x2A = 42，直接编码在 encoding 字节里！
entry[0] backlen  = 0x01 (1 bytes)
EOF = 0xFF

含 6BIT_STR("hi") 的 listpack：
total_bytes = 11
num_elements = 1
entry[0] encoding = 0x82 (6BIT_STR, len=2)  ← 0x82 = 10000010，高2位=10表示字符串，低6位=2表示长度
entry[0] data     = 'hi'
entry[0] backlen  = 0x03 (3 bytes)  ← encoding(1B) + data(2B) = 3B
EOF = 0xFF
```

### backlen 的反向存储——我卡了很久

我看 `backlen` 的时候，发现它是**反向存储**的（低位在前，高位在后），而且从末尾往前读。

我当时完全不理解为什么要反向存储。

然后我想了一个场景：

```
反向遍历时，我站在 entry 的末尾，想知道这个 entry 有多大：

如果 backlen 正向存储（高位在前）：
  我需要先知道 backlen 有几个字节，才能找到 backlen 的起始位置
  但我不知道 backlen 有几个字节——这是鸡生蛋问题！

如果 backlen 反向存储（低位在前，最高位为 1 表示还有后续字节）：
  从末尾往前读，遇到最高位为 0 的字节就停止
  不需要预先知道 backlen 有几个字节
```

**顿悟**：反向存储是为了让反向遍历能自我终止，不需要预先知道 backlen 的长度。

```c
// listpack.c:386
// 解决什么问题：从 entry 末尾反向读取 backlen
static inline uint64_t lpDecodeBacklen(unsigned char *p) {
    uint64_t val = 0;
    uint64_t shift = 0;
    do {
        val |= (uint64_t)(p[0] & 127) << shift;  /* ★ 取低 7 位 */
        if (!(p[0] & 128)) break;                 /* ★ 最高位为 0：这是最后一个字节，停止 */
        shift += 7;
        p--;                                       /* ★ 向前移动（反向读） */
        if (shift > 28) return UINT64_MAX;         /* ★ 最多 5 字节（5*7=35 > 32） */
    } while(1);
    return val;
}
```

---

## 第三天：插入——我以为很简单，结果有很多细节

### 我的第一个问题

向 listpack 插入一个元素，最简单的思路：

```
1. realloc 扩大内存
2. memmove 腾出空间
3. 写入新元素
4. 更新 header
```

然后我去看 `lpInsert()` 的实现，发现有一个我没想到的细节：

**扩容时先 realloc，缩容时后 realloc**。

我当时不理解为什么要区分。

### 顿悟：扩容和缩容的顺序不同

```
扩容（新大小 > 旧大小）：
  先 realloc → 再 memmove
  
  为什么先 realloc？
  memmove 需要把后面的数据往后移，如果内存不够，会越界写！
  所以必须先扩大内存，再移动数据。

缩容（新大小 < 旧大小）：
  先 memmove → 再 realloc
  
  为什么先 memmove？
  如果先 realloc 缩小内存，后面的数据就被截断了！
  所以必须先把数据移到正确位置，再缩小内存。
```

### 源码：`lpInsert()`（`listpack.c:780`）

```c
// listpack.c:780
// 解决什么问题：在 listpack 的指定位置插入、替换或删除元素
// 参数 where：LP_BEFORE（在 p 前插入）、LP_AFTER（在 p 后插入）、LP_REPLACE（替换 p）
// 参数 elestr/eleint 都为 NULL：删除操作
unsigned char *lpInsert(unsigned char *lp, unsigned char *elestr, unsigned char *eleint,
                        uint32_t size, unsigned char *p, int where, unsigned char **newp)
{
    unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
    unsigned char backlen[LP_MAX_BACKLEN_SIZE];
    uint64_t enclen;
    int delete = (elestr == NULL && eleint == NULL);  /* ★ 两者都为 NULL 表示删除 */

    if (delete) where = LP_REPLACE;  /* ★ 删除 = 用零长度元素替换 */

    /* ★ LP_AFTER 转为 LP_BEFORE：跳到下一个元素，然后在其前面插入
     *   统一处理逻辑，只需实现 LP_BEFORE 和 LP_REPLACE 两种情况 */
    if (where == LP_AFTER) {
        p = lpSkip(p);
        where = LP_BEFORE;
    }

    unsigned long poff = p-lp;  /* ★ 保存偏移量（realloc 后地址可能变化！） */

    int enctype;
    if (elestr) {
        /* ★ 尝试整数编码：如果字符串能解析为整数，用更紧凑的整数编码 */
        enctype = lpEncodeGetType(elestr, size, intenc, &enclen);
        if (enctype == LP_ENCODING_INT) eleint = intenc;
    } else if (eleint) {
        enctype = LP_ENCODING_INT;
        enclen = size;
    } else {
        enctype = -1;
        enclen = 0;  /* 删除操作 */
    }

    /* ★ 计算 backlen 大小（backlen 记录 encoding+data 的总长度） */
    unsigned long backlen_size = (!delete) ? lpEncodeBacklen(backlen, enclen) : 0;
    uint64_t old_listpack_bytes = lpGetTotalBytes(lp);
    uint32_t replaced_len = 0;
    if (where == LP_REPLACE) {
        replaced_len = lpCurrentEncodedSizeUnsafe(p);
        replaced_len += lpEncodeBacklen(NULL, replaced_len);
    }

    uint64_t new_listpack_bytes = old_listpack_bytes + enclen + backlen_size - replaced_len;
    if (new_listpack_bytes > UINT32_MAX) return NULL;

    unsigned char *dst = lp + poff;

    /* ★ 扩容时先 realloc（为 memmove 提供足够空间） */
    if (new_listpack_bytes > old_listpack_bytes &&
        new_listpack_bytes > lp_malloc_size(lp)) {
        if ((lp = lp_realloc(lp, new_listpack_bytes)) == NULL) return NULL;
        dst = lp + poff;  /* ★ realloc 后重新计算 dst（地址可能变化！） */
    }

    /* ★ memmove 腾出空间（或收缩空间） */
    if (where == LP_BEFORE) {
        memmove(dst+enclen+backlen_size, dst, old_listpack_bytes-poff);
    } else {  /* LP_REPLACE */
        long lendiff = (enclen+backlen_size) - replaced_len;
        memmove(dst+replaced_len+lendiff, dst+replaced_len,
                old_listpack_bytes-poff-replaced_len);
    }

    /* ★ 缩容时后 realloc（先 memmove 再缩小，避免数据丢失） */
    if (new_listpack_bytes < old_listpack_bytes) {
        if ((lp = lp_realloc(lp, new_listpack_bytes)) == NULL) return NULL;
        dst = lp + poff;
    }

    /* ★ 写入新元素 */
    if (!delete) {
        if (enctype == LP_ENCODING_INT) {
            memcpy(dst, eleint, enclen);
        } else {
            lpEncodeString(dst, elestr, size);
        }
        dst += enclen;
        memcpy(dst, backlen, backlen_size);  /* ★ 写 backlen */
    }

    /* ★ 更新 header */
    if (where != LP_REPLACE || delete) {
        uint32_t num_elements = lpGetNumElements(lp);
        if (num_elements != LP_HDR_NUMELE_UNKNOWN) {
            if (!delete)
                lpSetNumElements(lp, num_elements+1);
            else
                lpSetNumElements(lp, num_elements-1);
        }
    }
    lpSetTotalBytes(lp, new_listpack_bytes);
    return lp;  /* ★ 返回新的 lp 指针（realloc 后可能变化！调用者必须更新） */
}
```

**我注意到的关键细节**：函数返回 `lp`，调用者必须用返回值更新自己的指针。因为 `realloc` 可能改变内存地址，如果调用者还用旧指针，就是悬空指针。

---

## 第四天：遍历——正向很简单，反向有点绕

### 正向遍历：`lpNext()`

正向遍历很直观——跳过当前元素，移动到下一个：

```c
// listpack.c:474
unsigned char *lpNext(unsigned char *lp, unsigned char *p) {
    assert(p);
    p = lpSkip(p);              /* ★ 跳过当前元素（encoding + data + backlen） */
    if (p[0] == LP_EOF) return NULL;  /* ★ 到达末尾 */
    return p;
}
```

`lpSkip` 的实现：

```c
// listpack.c:466
unsigned char *lpSkip(unsigned char *p) {
    unsigned long entrylen = lpCurrentEncodedSizeUnsafe(p);  /* encoding + data 大小 */
    entrylen += lpEncodeBacklen(NULL, entrylen);              /* + backlen 大小 */
    p += entrylen;
    return p;
}
```

### 反向遍历：`lpPrev()`

反向遍历稍微绕一点：

```c
// listpack.c:485
unsigned char *lpPrev(unsigned char *lp, unsigned char *p) {
    assert(p);
    if (p-lp == LP_HDR_SIZE) return NULL;  /* ★ 已经是第一个元素（偏移=6=header大小） */

    p--;  /* ★ 向前移动一字节，指向 backlen 的最低有效字节 */
    uint64_t prevlen = lpDecodeBacklen(p);  /* ★ 反向读取 backlen */
    prevlen += lpEncodeBacklen(NULL, prevlen);  /* ★ 加上 backlen 自身的大小 */
    p -= prevlen-1;  /* ★ 跳到前一个元素的起始位置 */
    return p;
}
```

我当时卡在 `p -= prevlen-1` 这一行，不理解为什么是 `prevlen-1` 而不是 `prevlen`。

我画了一张图才搞明白：

```
内存布局（从左到右）：
  [encoding][data][backlen] [encoding][data][backlen]
  ↑ entry A 起始              ↑ entry B 起始
                                              ↑ p 当前位置（entry B 的 backlen 末尾）

p-- 之后：
  p 指向 backlen 的最低有效字节（backlen 反向存储，最低有效字节在最右边）

lpDecodeBacklen(p) 返回：
  prevlen = encoding + data 的总大小（不含 backlen 自身）

lpEncodeBacklen(NULL, prevlen) 返回：
  backlen 自身的大小（1~5 字节）

prevlen += backlen_size 之后：
  prevlen = entry B 的总大小（encoding + data + backlen）

p -= prevlen-1 之后：
  p 指向 entry B 的起始位置
  
  为什么是 prevlen-1？
  因为 p 已经向前移动了 1 字节（p-- 那一步），
  所以只需要再向前移动 prevlen-1 字节
```

### 查找：`lpFind()`——Hash 查找的核心

我去看 Hash 的查找逻辑，发现它调用的是 `lpFind()`：

```c
// listpack.c:686
// 解决什么问题：在 listpack 中查找与 s 匹配的元素
// skip 参数：每次比较后跳过几个元素
//   Hash 中 skip=1：key-value 交替存储，找到 key 后跳过 value，再比较下一个 key
unsigned char *lpFind(unsigned char *lp, unsigned char *p, unsigned char *s,
                      uint32_t slen, unsigned int skip) {
    int skipcnt = 0;
    unsigned char vencoding = 0;  /* ★ 缓存搜索串的整数编码结果（避免重复解析） */
    unsigned char *value;
    int64_t ll, vll;
    uint64_t entry_size = 123456789;

    while (p) {
        if (skipcnt == 0) {
            /* ★ 到了需要比较的位置 */
            value = lpGetWithSize(p, &ll, NULL, &entry_size);
            if (value) {
                /* ★ 当前元素是字符串：直接 memcmp */
                if (slen == ll && memcmp(value, s, slen) == 0) return p;
            } else {
                /* ★ 当前元素是整数：需要把搜索串也解析为整数再比较
                 *   vencoding 缓存：搜索串的整数解析只做一次，后续循环直接用缓存 */
                if (vencoding == 0) {
                    if (slen >= 32 || slen == 0 || !lpStringToInt64((const char*)s, slen, &vll)) {
                        vencoding = UCHAR_MAX;  /* ★ 无法解析为整数 */
                    } else {
                        vencoding = 1;          /* ★ 可以解析，vll 存整数值 */
                    }
                }
                if (vencoding != UCHAR_MAX && ll == vll) return p;
            }
            skipcnt = skip;
            p += entry_size;  /* ★ 利用 entry_size 直接跳到下一个，避免重复计算 */
        } else {
            skipcnt--;
            p = lpSkip(p);
        }
        if (p[0] == LP_EOF) break;
    }
    return NULL;
}
```

**我注意到的设计亮点**：

1. **`skip` 参数**：Hash 中 key-value 交替存储，`lpFind(lp, p, key, keylen, 1)` 表示每次比较后跳过 1 个元素（value），只比较 key 位置的元素。这个参数让 `lpFind` 可以复用于不同的数据结构。

2. **`vencoding` 缓存**：搜索串的整数解析只做一次，后续循环直接用缓存结果。如果搜索 `"25"` 在一个有 100 个元素的 listpack 里，`lpStringToInt64("25")` 只调用一次，不是 100 次。

---

## 第五天：ziplist 的连锁更新——我以为是理论问题，结果真的会发生

### 我最开始的态度

我第一次看到"连锁更新"这个词的时候，觉得这是一个理论上的极端情况，实际中不会发生。

然后我去看 `__ziplistCascadeUpdate()` 的代码，发现它有两遍扫描：

```c
// ziplist.c:751
// 第一遍：统计需要扩展的节点数和总额外字节数（只统计，不修改）
// 第二遍：从后往前，逐个更新需要扩展的节点的 prevlen
```

我当时想：为什么要两遍？一遍不行吗？

### 顿悟：两遍扫描是为了只 realloc 一次

```
如果一遍扫描（边统计边修改）：
  发现节点1需要扩展 → realloc 4 字节 → 修改节点1
  发现节点2需要扩展 → realloc 4 字节 → 修改节点2
  ...
  N 个节点 → N 次 realloc
  
  每次 realloc 都可能移动整块内存，开销极大

两遍扫描：
  第一遍：统计总共需要扩展多少字节（extra）
  一次 realloc 扩大 extra 字节
  第二遍：从后往前修改所有需要扩展的节点
  
  N 个节点 → 1 次 realloc
```

### 连锁更新的触发条件

```c
// ziplist.c:926（__ziplistInsert 内部）
/* ★ 检查下一个节点的 prevlen 是否需要扩展 */
nextdiff = (p[0] != ZIP_END) ? zipPrevLenByteDiff(p, reqlen) : 0;
// nextdiff = 4：下一个节点的 prevlen 需要从 1 字节扩展到 5 字节
// nextdiff = -4：可以从 5 字节缩小到 1 字节（但通常不缩小，避免抖动）
// nextdiff = 0：不需要变化

if (nextdiff != 0) {
    offset = p-zl;
    zl = __ziplistCascadeUpdate(zl, p+reqlen);  /* ★ 触发连锁更新！ */
    p = zl + offset;
}
```

**触发条件**：新插入节点的大小 ≥ 254 字节，且下一个节点的 `prevlen` 字段只有 1 字节。

**最坏情况**：N 个节点的大小都在 250~253 字节之间，插入一个 ≥ 254 字节的节点后，所有节点都需要扩展 `prevlen`，每次扩展 4 字节 → **O(N²)**。

**listpack 如何彻底解决**：`backlen` 存的是自身长度，修改一个节点不影响其他节点，零连锁更新。

---

## 把所有东西串起来：一次 HSET 的完整流程

```mermaid
sequenceDiagram
    participant C as 客户端
    participant T as t_hash.c
    participant LP as listpack.c

    C->>T: HSET user:1001 age 25

    Note over T: hashTypeTryConversion()
    Note over T: 字段数(1) ≤ 512 且值长度(2) ≤ 64B
    Note over T: 使用 listpack 编码

    T->>LP: lpFind(lp, lpFirst(lp), "age", 3, 1)
    Note over LP: 遍历 listpack，skip=1（跳过 value）
    Note over LP: 未找到 "age"

    T->>LP: lpAppend(lp, "age", 3)
    Note over LP: lpEncodeGetType("age", 3)
    Note over LP: "age" 不能解析为整数 → 6BIT_STR 编码
    Note over LP: enclen = 1+3 = 4B（1B header + 3B data）
    Note over LP: backlen_size = 1B（4 ≤ 127）
    Note over LP: new_size = old_size + 4 + 1 = old_size + 5
    Note over LP: realloc 扩大 5 字节
    Note over LP: memmove 腾出空间
    Note over LP: 写入 [0x83][age][0x04]
    Note over LP: 更新 total_bytes 和 num_elements

    T->>LP: lpAppend(lp, "25", 2)
    Note over LP: lpEncodeGetType("25", 2)
    Note over LP: "25" 能解析为整数 25 → 7BIT_UINT 编码
    Note over LP: enclen = 1B（25 直接编码在 encoding 字节里）
    Note over LP: backlen_size = 1B
    Note over LP: new_size = old_size + 1 + 1 = old_size + 2
    Note over LP: realloc 扩大 2 字节
    Note over LP: 写入 [0x19][0x01]  ← 0x19=25，0x01=backlen
    Note over LP: 更新 total_bytes 和 num_elements

    T-->>C: OK
```

**最终内存布局**（只有 `age=25` 这一个字段）：

```
[0x0F 0x00 0x00 0x00]  total_bytes = 15
[0x01 0x00]            num_elements = 1（key-value 算 2 个 entry，但 Hash 的 num_elements 是字段数）
[0x83][a][g][e][0x04]  entry "age"：6BIT_STR(len=3) + "age" + backlen=4
[0x19][0x01]           entry 25：7BIT_UINT(25) + backlen=1
[0xFF]                 LP_EOF
```

---

## 数据结构关系图

```mermaid
classDiagram
    class listpack {
        <<unsigned char *>>
        [0..3] total_bytes uint32
        [4..5] num_elements uint16
        [6..N-1] entries
        [N] LP_EOF=0xFF
        LP_HDR_SIZE = 6B
        最小大小 = 7B
    }

    class listpack_entry {
        <<内存中无结构体>>
        [encoding] 1-9B
        [data] 0-4GB
        [backlen] 1-5B 反向存储
        backlen = encoding+data 的总长度
    }

    class listpackEntry {
        <<解码临时结构，不存在内存中>>
        unsigned char sval
        uint32_t slen
        long long lval
        sizeof = 24B
    }

    class ziplist {
        <<unsigned char *>>
        [0..3] zlbytes uint32
        [4..7] zltail uint32 ← 多了这个！
        [8..9] zllen uint16
        [10..N-1] entries
        [N] ZIP_END=0xFF
        ZIPLIST_HEADER_SIZE = 10B
    }

    class ziplist_entry {
        <<内存中无结构体>>
        [prevlen] 1或5B ← 连锁更新根源！
        [encoding] 1-5B
        [data] 变长
    }

    class quicklistNode {
        prev quicklistNode
        next quicklistNode
        entry uchar 指向 listpack
        sz size_t
        count 16bit
        encoding 2bit RAW/LZF
        container 2bit PLAIN/PACKED
        sizeof = 40B
    }

    class quicklist {
        head quicklistNode
        tail quicklistNode
        count ulong 总元素数
        len ulong 节点数
        fill int 节点大小限制
        compress uint 压缩深度
        sizeof = 40B
    }

    listpack "1" *-- "N" listpack_entry : 包含
    listpack_entry ..> listpackEntry : 解码为临时结构
    ziplist "1" *-- "N" ziplist_entry : 包含
    ziplist ..> listpack : Redis 7.0 全面替换
    quicklist "1" *-- "N" quicklistNode : 双向链表
    quicklistNode --> listpack : entry 指向
```

---

## 我学完之后的几个感悟

**感悟1：listpack 的核心改进只有一个字段**

从 ziplist 到 listpack，最核心的改变就是把 `prevlen`（前节点长度）改成了 `backlen`（自身长度）。就这一个字段的改变，彻底消除了连锁更新问题。有时候最重要的改进就是最简单的改进。

**感悟2：整数编码优先是一个很聪明的设计**

Redis 中大量数据是整数（计数器、时间戳、ID 等）。`lpEncodeGetType` 先尝试整数编码，让这些数据的存储空间减少 50%~80%。这个优化对内存使用影响很大。

**感悟3：`skip` 参数让 `lpFind` 可以复用**

`lpFind` 的 `skip` 参数是一个很优雅的设计——同一个函数，`skip=0` 用于 ZSet（每个元素独立），`skip=1` 用于 Hash（key-value 交替），不需要写两个函数。

**感悟4：我最开始忽略的 `backlen` 反向存储，其实是整个设计的关键**

反向遍历能工作，完全依赖于 `backlen` 的反向存储。如果 `backlen` 正向存储，反向遍历就无法自我终止，整个设计就崩了。

---

## 还没搞懂的地方

- [ ] `lpShrinkToFit()`：什么时候会缩容？缩容的触发条件是什么？
- [ ] `quicklist` 的 LZF 压缩：中间节点是怎么压缩和解压的？
- [ ] Stream 中 listpack 的使用：消息是怎么批量存储在 listpack 里的？
- [ ] `num_elements` 超过 65535 时的全扫描：实际中会发生吗？

→ 这些在 [`listpack-Complete.md`](./listpack-Complete.md) 里有完整分析
