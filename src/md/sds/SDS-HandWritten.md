# Redis SDS 手写笔记

> 这不是教程，是我自己啃 Redis SDS 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：从 0 开始——为什么 Redis 不直接用 `char *`？

### 我最开始的问题

我第一次看 Redis 源码的时候，发现它没有用 C 的 `char *` 存字符串，而是用了一个叫 `sds` 的东西。

我当时的第一反应是：

> **为什么不直接用 `char *`？C 语言的字符串不是挺好用的吗？**

这个问题听起来很基础，但我觉得这才是真正的起点。

### `char *` 的三堵墙

我在写 C 程序的时候，`char *` 踩过三个坑：

**第一堵墙：不知道自己的长度**

```c
char *s = "hello";
strlen(s);  // O(N)！需要从头扫描到 '\0'
```

Redis 的 `STRLEN key` 命令如果每次都要 O(N) 扫描，性能不可接受。

我当时想：那就每次用的时候自己记住长度呗。但问题是，Redis 里字符串到处传递，每个地方都要额外带一个 `len` 参数，代码会乱成一锅粥。

**第二堵墙：不是二进制安全的**

```c
char *s = "hel\0lo";  // 实际内容是 6 字节
strlen(s);  // 返回 3！遇到 '\0' 就截断了
```

Redis 需要存储图片、序列化数据等二进制内容，里面可能有 `\0`。用 `char *` 根本存不了。

**第三堵墙：没有预分配机制**

```c
char *s = malloc(6);  // "hello\0"
strcat(s, " world");  // 需要 realloc！每次 append 都要重新分配内存
```

Redis 的 AOF 缓冲区、网络读缓冲区需要频繁 append，每次 realloc 都有开销。如果在循环里 append N 次，就是 N 次 realloc，O(N²) 的内存操作。

### 我推导出来的解法

既然 `char *` 有这三个问题，那就给字符串加一个 header，记录长度和容量：

```c
struct SimpleString {
    int len;    // 已用长度 → 解决 O(N) strlen 问题
    int alloc;  // 已分配长度 → 解决预分配问题
    char buf[]; // 实际数据（可以存 '\0'）→ 解决二进制安全问题
};
```

这能解决三个问题，但我马上发现了新问题：**内存浪费**。

Redis 有大量短字符串（比如 "OK"、"1"、"true"）。如果每个字符串都用 `int len + int alloc`（8 字节 header），对于 2 字节的 "OK"，header 比数据还大 4 倍。

这让我意识到：**header 的大小本身也需要优化**。

---

## 第一天：搞懂 5 种 header——为什么要这么设计？

### 我以为一种 header 就够了

我最开始以为，Redis 就是用了一个带 `len` 和 `alloc` 的 header，没什么特别的。

直到我打开 `sds.h`，看到了 5 种 header：

```c
struct sdshdr5  { ... }
struct sdshdr8  { ... }
struct sdshdr16 { ... }
struct sdshdr32 { ... }
struct sdshdr64 { ... }
```

我当时的反应是：**为什么要搞 5 种？一种不够吗？**

### 答案：按字符串长度选最小够用的 header

核心思路是：`len` 和 `alloc` 字段的类型决定了 header 的大小，而字符串越短，需要的 `len`/`alloc` 范围越小，可以用更小的整数类型。

```
字符串长度 0~255 字节   → uint8_t  → sdshdr8  → header 共 3 字节
字符串长度 0~65535 字节 → uint16_t → sdshdr16 → header 共 5 字节
字符串长度 0~4GB        → uint32_t → sdshdr32 → header 共 9 字节
字符串长度 0~18EB       → uint64_t → sdshdr64 → header 共 17 字节
```

对于 "OK" 这样的 2 字节字符串，用 `sdshdr8`（3 字节 header）比用 `sdshdr32`（9 字节 header）节省了 6 字节。听起来不多，但 Redis 里可能有几百万个这样的短字符串，加起来就是几十 MB。

### `sdshdr5` 是个特例

`sdshdr5` 更极端——它把 `len` 和 `flags` 合并在 1 字节里：

```
flags 字节：高 5 位 = len，低 3 位 = 类型
```

所以 `sdshdr5` 根本没有 `alloc` 字段，不支持预分配。一旦需要 append，直接升级为 `sdshdr8`。

我当时觉得这个设计有点奇怪——为什么要搞这么复杂？后来我明白了：Redis 里有大量只读的短字符串（比如命令名 "GET"、"SET"），它们永远不需要 append，用 `sdshdr5` 能把 header 压缩到 1 字节。

### 源码：5 种 header 的完整定义（`sds.h:43`）

```c
// sds.h:43
// __attribute__ ((__packed__))：禁止内存对齐
// 为什么必须 packed？如果不 packed，编译器可能在 flags 后加 padding，
// 导致 buf 不紧跟 flags，s[-1] 读取的就不是 flags 了，整个 SDS 机制崩溃

struct __attribute__ ((__packed__)) sdshdr5 {
    unsigned char flags; /* ★ 低 3 位 = 类型（SDS_TYPE_5=0），高 5 位 = 长度
                          *   特殊：len 和 flags 合并在 1 字节，没有 alloc 字段
                          *   原因：sdshdr5 不支持预分配，append 时直接升级为 sdshdr8 */
    char buf[];
};

struct __attribute__ ((__packed__)) sdshdr8 {
    uint8_t len;         /* ★ 已用长度（0~255），1 字节 */
    uint8_t alloc;       /* ★ 已分配长度（不含 header 和 '\0'），1 字节 */
    unsigned char flags; /* ★ 低 3 位 = 类型（SDS_TYPE_8=1），高 5 位未使用 */
    char buf[];          /* ★ 实际数据，sds 指针指向这里 */
};

struct __attribute__ ((__packed__)) sdshdr16 {
    uint16_t len;        /* ★ 2 字节，最大 65535 */
    uint16_t alloc;
    unsigned char flags; /* ★ SDS_TYPE_16=2 */
    char buf[];
};

struct __attribute__ ((__packed__)) sdshdr32 {
    uint32_t len;        /* ★ 4 字节，最大 4GB */
    uint32_t alloc;
    unsigned char flags; /* ★ SDS_TYPE_32=3 */
    char buf[];
};

struct __attribute__ ((__packed__)) sdshdr64 {
    uint64_t len;        /* ★ 8 字节，最大 18EB */
    uint64_t alloc;
    unsigned char flags; /* ★ SDS_TYPE_64=4 */
    char buf[];
};
```

### 最关键的设计：`sds` 指针指向 `buf[0]`

这是我看了好久才真正理解的地方。

`sds` 类型其实就是 `char *`，但它不指向 header 的起始，而是指向 `buf[0]`：

```
内存布局（sdshdr8 为例）：

  [len:1字节][alloc:1字节][flags:1字节][buf:N字节]['\0']
                                        ↑
                                    sds 指针指这里

  sds s = &buf[0];
  s[-1] = flags（通过负偏移访问 header）
  s[-2] = alloc
  s[-3] = len
```

**为什么要这样设计？**

我当时想：直接指向 header 起始不是更自然吗？

后来我明白了：指向 `buf[0]` 有两个好处：
1. `sds` 可以直接当 `char *` 传给 `printf`、`strcmp` 等 C 标准库函数，完全兼容
2. 通过负偏移 `s[-1]` 可以访问 `flags`，从而知道 header 类型，进而访问 `len` 和 `alloc`

这个设计让 SDS 既能兼容 C 字符串 API，又能通过 header 获取长度信息。

### 验证：sizeof 确实是这些值

```
sizeof(struct sdshdr5)  = 1  ✅
sizeof(struct sdshdr8)  = 3  ✅
sizeof(struct sdshdr16) = 5  ✅
sizeof(struct sdshdr32) = 9  ✅
sizeof(struct sdshdr64) = 17 ✅
```

---

## 第二天：搞懂扩容——`sdsMakeRoomFor()` 到底做了什么？

### 我踩的坑：以为 append 很简单

我第一次看 `sdscat()` 的时候，以为 append 就是：
1. 检查空间够不够
2. 不够就 realloc
3. memcpy 数据进去

结果我去看 `sdsMakeRoomFor()` 的源码，发现里面有一堆我没想到的细节。

### 预分配策略：为什么要分配 2 倍？

最朴素的方案：每次 append 只分配刚好够用的内存。

问题：如果用户在循环里 append，每次都要 realloc，N 次 append = N 次 realloc = O(N²) 内存操作。

**Redis 的解法：预分配（空间换时间）**

```
新长度 < 1MB：分配 2 倍（newlen * 2）
新长度 ≥ 1MB：额外加 1MB（newlen + 1MB）
```

为什么 1MB 是分界线？

- 小于 1MB 时，翻倍的浪费可以接受（最多浪费 1MB）
- 大于等于 1MB 时，翻倍会浪费太多（比如 10MB 的字符串翻倍就浪费 10MB）

这样 N 次 append 只需要 O(log N) 次 realloc（每次翻倍），均摊 O(1)。

### 源码：`sdsMakeRoomFor()`（`sds.c:201`）

```c
// sds.c:201
// 解决什么问题：确保 SDS 有足够的空闲空间容纳 addlen 字节，必要时扩容
sds sdsMakeRoomFor(sds s, size_t addlen) {
    void *sh, *newsh;
    size_t avail = sdsavail(s);  // ★ 剩余空间 = alloc - len
    size_t len, newlen, reqlen;
    char type, oldtype = s[-1] & SDS_TYPE_MASK;
    int hdrlen;
    size_t usable;

    /* ★ 剩余空间足够：直接返回，零开销 */
    if (avail >= addlen) return s;

    len = sdslen(s);
    sh = (char*)s - sdsHdrSize(oldtype);  // ★ 从 sds 指针回退到 header 起始
    reqlen = newlen = (len + addlen);
    assert(newlen > len);  /* 防止 size_t 溢出 */

    /* ★ 预分配策略：
     *   < SDS_MAX_PREALLOC（1MB）：分配 2 倍，减少 realloc 次数
     *   ≥ 1MB：额外加 1MB，避免过度浪费（2倍会浪费太多） */
    if (newlen < SDS_MAX_PREALLOC)   // ★ SDS_MAX_PREALLOC = 1024*1024 = 1MB
        newlen *= 2;
    else
        newlen += SDS_MAX_PREALLOC;

    /* ★ 根据新长度选择最小够用的 header 类型 */
    type = sdsReqType(newlen);

    /* ★ sdshdr5 不支持预分配（没有 alloc 字段），强制升级为 sdshdr8 */
    if (type == SDS_TYPE_5) type = SDS_TYPE_8;

    hdrlen = sdsHdrSize(type);

    if (oldtype == type) {
        /* ★ header 类型不变：直接 realloc，可能原地扩展（无需 memcpy）
         *   s_realloc_usable 返回实际分配的字节数（可能比请求的多） */
        newsh = s_realloc_usable(sh, hdrlen + newlen + 1, &usable);
        if (newsh == NULL) return NULL;
        s = (char*)newsh + hdrlen;
    } else {
        /* ★ header 类型改变（如 sdshdr8 → sdshdr16）：必须重新分配
         *   原因：header 大小变了，不能原地扩展 */
        newsh = s_malloc_usable(hdrlen + newlen + 1, &usable);
        if (newsh == NULL) return NULL;
        memcpy((char*)newsh + hdrlen, s, len + 1);  // ★ 复制数据（包括 '\0'）
        s_free(sh);  // ★ 释放旧内存
        s = (char*)newsh + hdrlen;
        s[-1] = type;  // ★ 更新 flags 中的类型
        sdssetlen(s, len);
    }

    /* ★ 更新 alloc = 实际可用空间（可能比 newlen 大，因为 allocator 对齐） */
    usable = usable - hdrlen - 1;
    if (usable > sdsTypeMaxSize(type)) usable = sdsTypeMaxSize(type);
    sdssetalloc(s, usable);
    return s;
}
```

### 我当时没想到的细节

**细节一：header 类型可能会升级**

如果字符串从 200 字节 append 到 300 字节，`sdshdr8`（最大 255 字节）就装不下了，必须升级为 `sdshdr16`。

这时候不能原地 realloc，因为 header 大小变了（从 3 字节变成 5 字节），必须重新分配内存并 memcpy 数据。

**细节二：实际分配的内存可能比请求的多**

`s_realloc_usable` 会返回实际分配的字节数（`usable`），因为内存分配器（jemalloc）有对齐要求，实际分配的可能比请求的多几字节。

Redis 会把这些"多出来的"字节也记录到 `alloc` 里，充分利用。

---

## 第三天：搞懂三种编码——为什么不是所有字符串都用 SDS？

### 我以为所有字符串都是 SDS

我以为 Redis 里所有字符串都是 SDS，直到我用 `OBJECT ENCODING` 命令看了一下：

```bash
$ redis-cli SET k1 12345
$ redis-cli OBJECT ENCODING k1
"int"   ← 这不是 SDS！
```

我当时很困惑：整数为什么不用 SDS？

### 三种编码的本质

Redis 的 `redisObject` 有一个 `encoding` 字段，字符串类型有三种编码：

| 编码 | 条件 | 内存布局 | 为什么这样设计 |
|------|------|---------|--------------|
| `int` | 值是整数且在 LONG_MIN~LONG_MAX 范围内 | 直接存在 `robj.ptr` 里（不分配 SDS） | 整数可以直接塞进指针，省掉一次 malloc |
| `embstr` | 字符串长度 ≤ 44 字节 | `robj` 和 `sdshdr8` 连续分配，一次 malloc | 一次 malloc，CPU 缓存友好 |
| `raw` | 字符串长度 > 44 字节 | `robj` 和 `sdshdr` 分开分配，两次 malloc | 字符串可能变长，分开分配方便 realloc |

### 为什么 embstr 阈值是 44 字节？

这个数字我当时完全不知道从哪来的，后来推导出来了：

Redis 的内存分配器（jemalloc）以 64 字节为单位分配。

```
robj 大小 = 16 字节
sdshdr8 header = 3 字节（len + alloc + flags）
'\0' 结尾 = 1 字节
可用于数据 = 64 - 16 - 3 - 1 = 44 字节
```

44 字节以内，`robj + sdshdr8 + 数据` 恰好放进一个 64 字节的 jemalloc chunk，零浪费。超过 44 字节就放不下了，只能用 `raw`。

### 验证：三种编码确实存在

```bash
$ redis-cli SET k1 12345
$ redis-cli OBJECT ENCODING k1
"int"   ✅ 整数直接存在 ptr 里

$ redis-cli SET k2 "hello"
$ redis-cli OBJECT ENCODING k2
"embstr"   ✅ 短字符串，robj+sdshdr8 连续分配

$ redis-cli SET k3 "this is a string longer than 44 bytes, definitely"
$ redis-cli OBJECT ENCODING k3
"raw"   ✅ 长字符串，分开分配
```

---

## 第四天：把所有东西串起来——一次 APPEND 的完整旅程

### 我想搞清楚的问题

我想知道：当我执行 `APPEND mykey " world"` 的时候，Redis 内部到底发生了什么？

### 完整流程

```
客户端发送 APPEND mykey " world"
        ↓
Step 1: processCommand → appendCommand（t_string.c）
        ↓
Step 2: lookupKeyWrite → dictFind → 找到 mykey 对应的 robj
        ↓
Step 3: 检查 robj 的编码：
        → 如果是 int 或 embstr：先转换为 raw
          （int/embstr 是只读的，不能直接 append）
        → 如果是 raw：直接操作
        ↓
Step 4: sdsMakeRoomFor(s, addlen)
        → avail = alloc - len
        → 如果 avail >= addlen：直接返回（零开销，预分配发挥作用）
        → 否则：
          newlen = len + addlen
          如果 newlen < 1MB：newlen *= 2（预分配 2 倍）
          否则：newlen += 1MB
          选择合适的 header 类型
          realloc 或 malloc+memcpy
        ↓
Step 5: memcpy(s + len, append_str, append_len)
        sdssetlen(s, len + append_len)
        ↓
Step 6: 返回新长度给客户端
```

### 我当时没想到的：embstr 是只读的

`embstr` 编码的字符串是只读的——因为 `robj` 和 `sdshdr8` 是连续分配的，如果要 append，需要重新分配内存，这时候 `robj` 的地址也会变，整个对象都要重建。

所以 Redis 的做法是：一旦对 `embstr` 字符串做任何修改（append、setrange 等），先把它转换为 `raw`，再操作。

---

## 总结：三个最重要的设计决策

| 决策 | 原因 | 源码位置 |
|------|------|---------|
| `sds` 指向 `buf[0]` 而非 header | 兼容 C 字符串 API，同时通过负偏移访问 header | `sds.h:43` |
| 5 种 header，按长度选最小的 | 小字符串节省 header 开销（sdshdr8 只有 3 字节 header） | `sds.h:43` |
| 预分配：< 1MB 翻倍，≥ 1MB 加 1MB | 均摊 realloc 开销，避免频繁 append 的 O(N²) 问题 | `sds.c:201` |

### 两个最容易忽略的细节

1. **`__packed__` 是必须的**：没有它，`s[-1]` 读取的就不是 `flags`，整个 SDS 机制崩溃
2. **`sdshdr5` 没有 `alloc` 字段**：不支持预分配，append 时直接升级为 `sdshdr8`

### 想深入看源码？

- 完整数据结构字段分析（6项标准）→ [`SDS-Complete.md`](./SDS-Complete.md) 第2部分
- `sdsTrim()`、`sdsrange()` 等操作 → `SDS-Complete.md` 第3节
- GDB 验证数据（sizeof/offset/内存布局）→ `SDS-Complete.md` 第4部分
