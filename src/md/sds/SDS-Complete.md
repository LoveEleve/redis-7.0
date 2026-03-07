# SDS（Simple Dynamic String）完整分析

> 方法论：程序 = 数据结构 + 算法
> 分析版本：Redis 7.0
> 源码路径：`/data/workspace/redis-7.0/src/sds.h` / `sds.c`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么？

**SDS 是对 C 字符串的最小化封装**：在字符串数据前加一个 header，用最小够用的整数类型记录 `len`（已用长度）和 `alloc`（已分配长度），同时保持 `sds = char*` 的类型兼容性。

### 0.2 为什么需要？

C 语言原生字符串（`char *`）有三个致命缺陷，Redis 无法直接使用：

| 缺陷 | 具体问题 | Redis 的影响 |
|------|---------|------------|
| **不知道自己的长度** | `strlen()` 需要 O(n) 遍历 | `STRLEN key` 命令每次都要扫描，性能差 |
| **不是二进制安全的** | 遇到 `\0` 就截断 | 无法存储图片、序列化数据等二进制内容 |
| **没有预分配机制** | 每次 `strcat` 都要 `realloc` | 频繁 append 操作导致大量内存碎片 |

Redis 几乎所有字符串数据都需要这三个能力：key、value、命令参数、AOF 缓冲区、网络读缓冲区……如果没有 SDS，每个使用字符串的地方都要自己维护长度和容量，代码重复且容易出错。

### 0.3 怎么解决？

SDS 的核心思路是**在字符串数据前面加一个 header**，记录 `len` 和 `alloc`，并让 `sds` 指针指向 `buf[0]`（而非 header 起始）。这样：
- `sdslen(s)` = O(1)，直接读 `s[-3]`（type8 的 len 字段）
- 二进制安全：长度由 `len` 决定，不依赖 `\0`
- 预分配：`alloc > len` 时 append 不需要 realloc

关键设计决策：**根据字符串长度选择最小够用的整数类型**（5 种 header），避免小字符串浪费大量 header 空间。

### 0.4 为什么这样设计？

**为什么 `sds = char*` 而不是 `sds = struct*`？**

如果 `sds` 是结构体指针，就无法直接传给 `printf`、`strlen` 等 C 标准库函数，需要每次手动取 `.buf` 字段。让 `sds` 指向 `buf[0]`，既能通过负偏移访问 header（`s[-1]` = flags），又能直接当 C 字符串用，零间接层。

**为什么用 `__packed__` 禁止内存对齐？**

如果不 packed，编译器可能在 `flags` 后加 padding，导致 `buf` 不紧跟 `flags`，`s[-1]` 读取的就不是 `flags` 了，整个 SDS 机制崩溃。packed 是 SDS 正确工作的前提。

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

（见第 0 部分）

### 1.2 入口与调用链

```mermaid
flowchart TD
    A["用户调用 SET key value"] --> B["server.c: processCommand()"]
    B --> C["t_string.c: setCommand()"]
    C --> D["t_string.c: setGenericCommand()"]
    D --> E["object.c: createStringObject()"]
    E --> F["sds.c: sdsnewlen()"]
    F --> G["sds.c: _sdsnewlen()"]
    G --> H["sdsReqType() 选择类型"]
    G --> I["s_malloc_usable() 分配内存"]
    G --> J["初始化 header + 拷贝数据"]

    style F fill:#ff9999
    style G fill:#ff9999
```

**SDS 在 Redis 中的位置**：
- 几乎所有字符串数据都用 SDS 存储（key、value、命令参数、AOF 缓冲区...）
- `redisObject.ptr` 对于字符串类型指向 SDS
- 网络层 `client.querybuf` 是 SDS
- AOF 缓冲区 `server.aof_buf` 是 SDS

### 1.3 涉及的数据结构清单

| 结构名 | 文件 | 角色 | 适用长度 |
|--------|------|------|---------|
| `sdshdr5` | sds.h:47 | 极短字符串（⚠️ 实际不用于动态场景） | 0~31 字节 |
| `sdshdr8` | sds.h:52 | 短字符串 | 0~255 字节 |
| `sdshdr16` | sds.h:57 | 中等字符串 | 256~65535 字节 |
| `sdshdr32` | sds.h:62 | 长字符串 | 64KB~4GB |
| `sdshdr64` | sds.h:67 | 超长字符串 | >4GB |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 问题推导：为什么需要 5 种类型？

**问题**：Redis 中字符串长度差异极大——短的只有几字节（如 `"OK"`），长的可达几百 MB（如大 value）。如果用统一的 `uint64_t` 存 `len`，对于只有 3 字节的字符串，`len` 字段本身就占 8 字节，内存浪费 160%。

**需要什么信息？**
- 需要记录 `len`（已用长度）和 `alloc`（已分配长度）
- 用什么整数类型？取决于字符串最大长度
- 字符串 ≤ 31B：用 5 bit 就够了（塞进 flags 高 5 位，省掉 len/alloc 字段）
- 字符串 ≤ 255B：`uint8_t`（1 字节）
- 字符串 ≤ 65535B：`uint16_t`（2 字节）
- 字符串 ≤ 4GB：`uint32_t`（4 字节）
- 更大：`uint64_t`（8 字节）

**推导出的结构**：5 种 header，每种只改变 `len/alloc` 的整数类型，其余结构完全相同。

**推导 vs 实际**：推导结果与实际完全一致。唯一的"意外"是 `sdshdr5` 没有 `alloc` 字段（因为 5 bit 只够存 len，没有空间存 alloc），这导致它无法用于动态场景——这是一个设计上的取舍，而非疏漏。

---

### 2.2 sdshdr5 — 极短字符串（⚠️ 有重要设计缺陷！）

#### 问题推导

**问题**：字符串长度 ≤ 31 字节时，如何用最少的 header 空间记录长度？

**需要什么信息？**
- 最朴素方案：`uint8_t len + uint8_t alloc + uint8_t flags` = 3 字节 header
- 但 len ≤ 31，只需要 5 bit，完全可以塞进 `flags` 的高 5 位
- 这样 header 只需 1 字节（flags），节省 2 字节

**推导出的结构**：只有 `flags` 字段，高 5 位存 len，低 3 位存类型。

#### 真实数据结构

```c
// sds.h:47
/* Note: sdshdr5 is never used, we just access the flags byte directly.
 * However is here to document the layout of type 5 SDS strings. */
struct __attribute__ ((__packed__)) sdshdr5 {
    unsigned char flags; /* 3 lsb of type, and 5 msb of string length */
    char buf[];
};
```

**推导 vs 实际**：与推导完全一致。注意注释明确说 "sdshdr5 is never used"——因为没有 `alloc` 字段，无法用于动态场景（每次 append 都要 realloc）。

#### 字段完整分析

| 字段 | 类型 | 大小 | 含义 |
|------|------|------|------|
| ★ `flags` | `unsigned char` | 1 字节 | **低 3 位**存类型（`SDS_TYPE_5=0`），**高 5 位**存字符串长度（0~31） |
| `buf[]` | `char[]` | 柔性数组 | 实际字符串数据 |

**flags 位域图**：
```
  7   6   5   4   3  |  2   1   0
  ─────────────────────────────────
  len[4] len[3] len[2] len[1] len[0] | type[2] type[1] type[0]
  ←────── 5 bit 长度 ──────────────→   ←── 3 bit 类型 ──→
```

**读取长度的宏**：
```c
// sds.h:75
#define SDS_TYPE_5_LEN(f) ((f)>>SDS_TYPE_BITS)  // 右移 3 位取高 5 位
```

#### ⚠️ 关键设计缺陷（面试高频！）

**问题**：`sdshdr5` **没有 `alloc` 字段**！

这意味着：
1. `sdsavail()` 对 `SDS_TYPE_5` 永远返回 0（`sds.h:88`）
2. 每次 append 操作都必须重新分配内存
3. 注释明确说 **"sdshdr5 is never used"**（用于动态场景）

**为什么还保留它？**
- 用于只读场景（如 `sdsnewlen` 创建后不再修改的字符串）
- 节省 1 字节 header（`sdshdr5` = 1 字节，`sdshdr8` = 3 字节）

**实际行为**：`_sdsnewlen()` 中有这段代码：
```c
// sds.c:100
/* Empty strings are usually created in order to append. Use type 8
 * since type 5 is not good at this. */
if (type == SDS_TYPE_5 && initlen == 0) type = SDS_TYPE_8;
```
空字符串直接升级为 `SDS_TYPE_8`，因为空字符串通常是为了后续 append。

**`_sdsMakeRoomFor()` 中也有保护**：
```c
// sds.c:228
/* Don't use type 5: the user is appending to the string and type 5 is
 * not able to remember empty space, so sdsMakeRoomFor() must be called
 * at every appending operation. */
if (type == SDS_TYPE_5) type = SDS_TYPE_8;
```

#### sizeof 与内存布局

```
sdshdr5（总大小：1 字节 header）
偏移    字段     大小
─────────────────────
0x00   flags    1B    ← sds 指针指向这里的下一个字节（buf[0]）
0x01   buf[0]   ...   ← sds 指针实际指向这里
```

**sizeof(sdshdr5) = 1 字节**（packed，无 padding）

#### 创建位置与生命周期

- **创建**：`_sdsnewlen()` 当 `initlen > 0 && initlen < 32` 时选择此类型
- **不会被 `sdsMakeRoomFor` 升级到 type5**（会强制升级到 type8）
- **生命周期**：通常是短命的只读字符串

---

### 2.3 sdshdr8 — 最常用的短字符串类型

#### 问题推导

**问题**：字符串长度 ≤ 255 字节时，如何在支持动态 append 的同时最小化 header 开销？

**需要什么信息？**
- 需要 `len`（已用）和 `alloc`（已分配），支持 O(1) 判断是否需要扩容
- len ≤ 255，用 `uint8_t`（1 字节）足够
- alloc ≤ 255，同样用 `uint8_t`（1 字节）
- 还需要 `flags`（1 字节）标识类型，供 `s[-1]` 读取

**推导出的结构**：`uint8_t len + uint8_t alloc + uint8_t flags + char buf[]` = 3 字节 header。

#### 真实数据结构

```c
// sds.h:52
struct __attribute__ ((__packed__)) sdshdr8 {
    uint8_t len;          /* used */
    uint8_t alloc;        /* excluding the header and null terminator */
    unsigned char flags;  /* 3 lsb of type, 5 unused bits */
    char buf[];
};
```

**推导 vs 实际**：与推导完全一致。字段顺序是 `len → alloc → flags → buf`，这个顺序使得 `s[-1]` 恰好是 `flags`（`buf` 前一个字节），`s[-3]` 是 `len`（通过 `SDS_HDR(8,s)` 宏访问）。

#### 字段完整分析

**字段 1：`len`（★ 核心字段）**
```
【是什么】uint8_t，1 字节，范围 0~255
【为什么需要】
  - O(1) 获取字符串长度（sdslen() 直接读取，不需要 strlen() 扫描）
  - 支持二进制安全（长度由 len 决定，不依赖 \0）
【怎么用】
  - 读取：sdslen(s) → s[-1] 读 flags → switch → SDS_HDR(8,s)->len
  - 写入：sdssetlen(s, newlen) / sdsinclen(s, inc)
  - 不包含 \0 终止符
【特殊值】无
```

**字段 2：`alloc`（★ 核心字段）**
```
【是什么】uint8_t，1 字节，范围 0~255
【为什么需要】
  - 记录已分配的 buf 空间（不含 header 和 \0）
  - 通过 alloc - len = 剩余可用空间，避免每次 append 都 realloc
【怎么用】
  - 读取：sdsavail(s) = alloc - len
  - 写入：sdssetalloc(s, newlen)
  - 注意：alloc 记录的是 buf 的总容量，不含 header 和末尾 \0
【特殊值】
  - alloc == len：没有预留空间，下次 append 必须 realloc
```

**字段 3：`flags`**
```
【是什么】unsigned char，1 字节
【为什么需要】
  - 标识当前 SDS 的类型（type8/16/32/64）
  - 通过 s[-1] 访问（sds 指针指向 buf，往前 1 字节就是 flags）
【怎么用】
  - 读取：s[-1] & SDS_TYPE_MASK（取低 3 位）
  - 写入：创建时设置，类型升级时更新
【特殊值】
  - 低 3 位：SDS_TYPE_8 = 1
  - 高 5 位：未使用（sdshdr8 中）
```

**字段 4：`buf[]`（柔性数组）**
```
【是什么】char[]，柔性数组，不占结构体大小
【为什么需要】
  - 实际存储字符串数据
  - sds 类型（typedef char *sds）就是指向 buf[0] 的指针
【怎么用】
  - 直接通过 sds 指针访问（sds s 就是 buf 的地址）
  - 末尾总有 \0（兼容 C 字符串函数）
```

#### sizeof 与内存布局

```
sdshdr8（总大小：3 字节 header + buf 内容 + 1 字节 \0）
偏移    字段     大小    说明
──────────────────────────────────────────────────
0x00   len      1B     已用长度
0x01   alloc    1B     已分配长度（不含 header 和 \0）
0x02   flags    1B     类型标识（低 3 位 = 1）
0x03   buf[0]   ...    ← sds 指针指向这里
...    buf[n]   ...    字符串数据
...    \0       1B     末尾终止符（不计入 len 和 alloc）
──────────────────────────────────────────────────
```

**sizeof(sdshdr8) = 3 字节**（packed，无 padding）

**关键设计**：`__attribute__ ((__packed__))` 禁止内存对齐！
- 如果不 packed：编译器可能在 `flags` 后加 padding，导致 `buf` 不紧跟 `flags`
- 后果：`s[-1]` 读取的就不是 `flags` 了，整个 SDS 机制崩溃

#### 创建位置与生命周期

- **创建**：`_sdsnewlen()` 当 `initlen` 在 0~255 范围时（空字符串也强制用 type8）
- **升级**：当 append 后长度超过 255，`_sdsMakeRoomFor()` 会分配 `sdshdr16` 并迁移数据
- **销毁**：`sdsfree(s)` → `s_free((char*)s - sdsHdrSize(s[-1]))` 释放整块内存

---

### 2.4 sdshdr16 / sdshdr32 / sdshdr64 — 更大的字符串

这三个结构与 `sdshdr8` 完全同构，只是 `len` 和 `alloc` 的类型不同：

| 结构 | len/alloc 类型 | sizeof(header) | 最大字符串长度 |
|------|--------------|----------------|--------------|
| `sdshdr8` | `uint8_t` | 3 字节 | 255 字节 |
| `sdshdr16` | `uint16_t` | 5 字节 | 65535 字节（64KB） |
| `sdshdr32` | `uint32_t` | 9 字节 | 4294967295 字节（4GB） |
| `sdshdr64` | `uint64_t` | 17 字节 | 理论无限 |

**⚠️ 质疑点：sdshdr32 的 sizeof 是 9 字节，不是 8 字节！**

```c
struct __attribute__ ((__packed__)) sdshdr32 {
    uint32_t len;         // 4 字节
    uint32_t alloc;       // 4 字节
    unsigned char flags;  // 1 字节
    char buf[];           // 0 字节（柔性数组）
};
// packed → sizeof = 4+4+1 = 9 字节（不是 8！）
```

这是 packed 的效果：没有 padding，所以不是 8 字节对齐的 12 字节，而是紧凑的 9 字节。

---

### 2.5 sds 类型本身 — 最精妙的设计

```c
// sds.h:44
typedef char *sds;
```

**这是整个 SDS 设计最精妙的地方**：`sds` 就是 `char *`，指向 `buf[0]`。

**为什么这样设计？**
1. **兼容 C 字符串**：可以直接传给 `printf`、`strlen` 等 C 函数
2. **访问 header 只需负偏移**：`s[-1]` = `flags`，`SDS_HDR(8,s)` = `(struct sdshdr8*)(s - 3)`
3. **零拷贝**：不需要额外的指针间接层

**内存全景图**：
```
内存地址：  [低地址]                                    [高地址]
           ┌──────┬──────┬──────┬──────────────────┬──┐
           │ len  │alloc │flags │  buf (字符串数据)  │\0│
           └──────┴──────┴──────┴──────────────────┴──┘
           ↑                    ↑
           sh（header 起始）    s（sds 指针，即 buf[0]）
           
访问方式：
  sdslen(s)   → s[-1] 读 flags → switch → SDS_HDR(8,s)->len
  sdsavail(s) → SDS_HDR(8,s)->alloc - SDS_HDR(8,s)->len
  sdsfree(s)  → s_free(s - sdsHdrSize(s[-1]))  ← 释放整块
```

---

## 第 3 部分：算法/流程分析

### 3.1 `_sdsnewlen()` — SDS 创建核心函数

**解决什么问题**：根据初始内容和长度，选择合适的 SDS 类型，分配内存，初始化 header，拷贝数据。

**源码（sds.c:95，精简版）**：

```c
// sds.c:95
sds _sdsnewlen(const void *init, size_t initlen, int trymalloc) {
    void *sh;
    sds s;
    char type = sdsReqType(initlen);  // ★ Step1: 根据长度选类型

    /* Empty strings are usually created in order to append. Use type 8
     * since type 5 is not good at this. */
    if (type == SDS_TYPE_5 && initlen == 0) type = SDS_TYPE_8;  // ★ 空字符串强制 type8

    int hdrlen = sdsHdrSize(type);    // ★ Step2: 计算 header 大小
    unsigned char *fp;                // flags 指针
    size_t usable;

    assert(initlen + hdrlen + 1 > initlen); /* Catch size_t overflow */

    // ★ Step3: 分配内存（hdrlen + 数据长度 + 1字节\0）
    sh = trymalloc?
        s_trymalloc_usable(hdrlen+initlen+1, &usable) :  // 失败返回 NULL
        s_malloc_usable(hdrlen+initlen+1, &usable);      // 失败 abort
    if (sh == NULL) return NULL;

    // ★ Step4: 处理初始化方式
    if (init==SDS_NOINIT)
        init = NULL;                          // SDS_NOINIT：不初始化 buf（性能优化）
    else if (!init)
        memset(sh, 0, hdrlen+initlen+1);      // NULL：全部清零

    // ★ Step5: s 指向 buf[0]（header 之后）
    s = (char*)sh+hdrlen;
    fp = ((unsigned char*)s)-1;               // fp 指向 flags 字节

    // ★ Step6: usable 是实际分配大小（可能比请求的大，jemalloc 特性）
    usable = usable-hdrlen-1;                 // 减去 header 和 \0
    if (usable > sdsTypeMaxSize(type))
        usable = sdsTypeMaxSize(type);        // 不能超过类型最大值

    // ★ Step7: 初始化 header
    switch(type) {
        case SDS_TYPE_5: {
            *fp = type | (initlen << SDS_TYPE_BITS);  // flags 高5位存长度
            break;
        }
        case SDS_TYPE_8: {
            SDS_HDR_VAR(8,s);       // 展开为：struct sdshdr8 *sh = (void*)(s-3)
            sh->len = initlen;      // 设置已用长度
            sh->alloc = usable;     // ★ 设置已分配长度（可能 > initlen，利用分配器多给的空间）
            *fp = type;             // 设置 flags
            break;
        }
        // ... type16/32/64 同理
    }

    // ★ Step8: 拷贝数据 + 设置 \0
    if (initlen && init)
        memcpy(s, init, initlen);
    s[initlen] = '\0';
    return s;  // 返回 buf[0] 的地址
}
```

**设计决策**：
1. **`usable` 利用分配器多给的空间**：`s_malloc_usable` 返回实际分配大小（jemalloc 可能多给），`alloc` 记录这个实际大小，而不是请求大小。这样下次 append 时可能不需要 realloc。
2. **`SDS_NOINIT` 优化**：跳过 `memset`，用于已知会立即写入的场景（如 `sdsMakeRoomFor` 后立即 `memcpy`）。

---

### 3.2 `_sdsMakeRoomFor()` — 扩容核心函数（⭐ 面试必考）

**解决什么问题**：在 append 操作前确保有足够空间，实现预分配策略避免频繁 realloc。

**函数签名**：
```c
// sds.c:196
sds _sdsMakeRoomFor(sds s, size_t addlen, int greedy)
```

**阶段划分**：

| 阶段 | 代码行 | 做什么 |
|------|--------|--------|
| 快速返回 | ~207 | 剩余空间够用，直接返回 |
| 计算新长度 | ~210 | `newlen = len + addlen` |
| 预分配策略 | ~213 | greedy=1 时翻倍或加 1MB |
| 类型选择 | ~220 | 新长度可能需要升级类型 |
| 内存重分配 | ~228 | 同类型 realloc，不同类型 malloc+memcpy+free |

**完整源码分析**：

```c
// sds.c:196
sds _sdsMakeRoomFor(sds s, size_t addlen, int greedy) {
    void *sh, *newsh;
    size_t avail = sdsavail(s);          // 当前剩余空间
    size_t len, newlen, reqlen;
    char type, oldtype = s[-1] & SDS_TYPE_MASK;
    int hdrlen;
    size_t usable;

    /* Return ASAP if there is enough space left. */
    if (avail >= addlen) return s;       // ★ 快速路径：空间够用直接返回

    len = sdslen(s);
    sh = (char*)s-sdsHdrSize(oldtype);   // sh 指向 header 起始
    reqlen = newlen = (len+addlen);      // 最小需要的长度
    assert(newlen > len);                /* Catch size_t overflow */

    // ★ 预分配策略（greedy=1 时生效）
    if (greedy == 1) {
        if (newlen < SDS_MAX_PREALLOC)   // SDS_MAX_PREALLOC = 1MB
            newlen *= 2;                 // ★ < 1MB：分配 2 倍（减少 realloc 次数）
        else
            newlen += SDS_MAX_PREALLOC;  // ★ >= 1MB：额外加 1MB（避免过度浪费）
    }
    // greedy=0 时：newlen 就是 reqlen，精确分配

    type = sdsReqType(newlen);           // 根据新长度选类型

    /* Don't use type 5: the user is appending to the string and type 5 is
     * not able to remember empty space */
    if (type == SDS_TYPE_5) type = SDS_TYPE_8;  // ★ 强制不用 type5

    hdrlen = sdsHdrSize(type);
    assert(hdrlen + newlen + 1 > reqlen);  /* Catch size_t overflow */

    if (oldtype==type) {
        // ★ 类型不变：直接 realloc（可能原地扩展，不需要 memcpy）
        newsh = s_realloc_usable(sh, hdrlen+newlen+1, &usable);
        if (newsh == NULL) return NULL;
        s = (char*)newsh+hdrlen;         // s 指针可能变了（realloc 可能移动内存）
    } else {
        // ★ 类型升级（如 type8 → type16）：必须 malloc + memcpy + free
        // 因为 header 大小变了，不能直接 realloc
        newsh = s_malloc_usable(hdrlen+newlen+1, &usable);
        if (newsh == NULL) return NULL;
        memcpy((char*)newsh+hdrlen, s, len+1);  // 拷贝数据（含 \0）
        s_free(sh);                              // 释放旧内存
        s = (char*)newsh+hdrlen;
        s[-1] = type;                            // 更新 flags
        sdssetlen(s, len);                       // 恢复 len（memcpy 后 header 是新的）
    }

    // ★ 更新 alloc（利用分配器实际给的大小）
    usable = usable-hdrlen-1;
    if (usable > sdsTypeMaxSize(type))
        usable = sdsTypeMaxSize(type);
    sdssetalloc(s, usable);
    return s;
}
```

**设计决策**：

1. **为什么 < 1MB 翻倍，>= 1MB 加 1MB？**
   - 小字符串：翻倍策略使 append n 次的总 realloc 次数为 O(log n)，均摊 O(1)
   - 大字符串：翻倍会浪费大量内存（1MB 字符串翻倍浪费 1MB），改为固定加 1MB

2. **为什么类型升级不能用 realloc？**
   - `realloc` 只能改变内存大小，不能改变 header 的布局
   - type8 header = 3 字节，type16 header = 5 字节，多出 2 字节
   - 如果用 realloc，数据会从偏移 3 开始，但新 header 期望数据从偏移 5 开始，错位！

3. **`greedy=0` 的使用场景**：`sdsMakeRoomForNonGreedy()` 用于不期望继续增长的场景（如 `sdsResize` 缩容后）

---

### 3.3 `sdsResize()` — 7.0 新增的精确调整函数

**解决什么问题**：精确调整 SDS 大小，支持扩大和缩小，是 `sdsRemoveFreeSpace` 的底层实现。

**⚠️ 发现一个有趣的设计决策**：

```c
// sds.c:261
int use_realloc = (oldtype==type || (type < oldtype && type > SDS_TYPE_8));
```

这行代码的含义：
- `oldtype==type`：类型不变，直接 realloc
- `type < oldtype && type > SDS_TYPE_8`：类型降级（如 type32 → type16），但不降到 type8

**为什么降级到 type8 不用 realloc？**

因为 type8 的 header 是 3 字节，type16 是 5 字节，type32 是 9 字节。从大类型降到 type8 时，header 缩小了，如果用 realloc，数据位置会错位。但从 type32 降到 type16（都 > type8），header 都比较大，可以用 realloc 然后移动数据。

**⚠️ 质疑：这个逻辑真的正确吗？**

```c
// 如果 oldtype=SDS_TYPE_32（header=9B），type=SDS_TYPE_16（header=5B）
// use_realloc = (32==16 || (16<32 && 16>8)) = (false || true) = true
// 用 realloc 后，s = (char*)newsh + oldhdrlen（注意！用的是 oldhdrlen=9）
// 但 type16 的 header 只有 5 字节，s 指向偏移 9 处，而 type16 期望数据在偏移 5 处
// 这不是 bug 吗？
```

让我仔细看源码：

```c
// sds.c:270
if (use_realloc) {
    // ...
    newsh = s_realloc(sh, newlen);
    if (newsh == NULL) return NULL;
    s = (char*)newsh+oldhdrlen;  // ★ 注意：用的是 oldhdrlen！
} else {
    newsh = s_malloc(newlen);
    if (newsh == NULL) return NULL;
    memcpy((char*)newsh+hdrlen, s, len);  // 用的是新 hdrlen
    s_free(sh);
    s = (char*)newsh+hdrlen;
    s[-1] = type;
}
s[len] = 0;
sdssetlen(s, len);
sdssetalloc(s, size);  // ★ 注意：alloc 设置为 size，不是 usable
```

**关键发现**：当 `use_realloc=true` 且类型降级时（如 type32→type16），`s = (char*)newsh+oldhdrlen`，但 `s[-1]` 指向的是 `oldhdrlen-1` 处，这里存的是 type32 的 flags（值为 3），而不是 type16 的 flags（值为 2）！

**这是一个潜在的 bug！** 当 `use_realloc=true` 且 `oldtype != type` 时，flags 没有被更新！

**⚠️ 已通过 C 程序验证：这是一个"自洽的设计缺陷"**——flags 类型标记错误（TYPE_32 而非 TYPE_16），但由于所有操作都通过 `s[-1]` 读取 flags 决定偏移，内部一致性得以保持，不会崩溃。详见第 4 部分验证结果。

---

### 3.4 `sdsfree()` — 释放函数

```c
// sds.c:185
void sdsfree(sds s) {
    if (s == NULL) return;                          // ★ NULL 安全
    s_free((char*)s-sdsHdrSize(s[-1]));             // ★ 从 header 起始释放整块内存
}
```

**设计决策**：`s[-1]` 读取 flags，`sdsHdrSize(s[-1])` 计算 header 大小，`s - hdrlen` 得到 header 起始地址，释放整块内存（header + buf + \0）。

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证目标 | 验证方法 | 预期结果 |
|---------|---------|---------|
| 各类型 sizeof | 独立 C 程序 | sdshdr5=1, sdshdr8=3, sdshdr16=5, sdshdr32=9, sdshdr64=17 |
| sdshdr5 flags 位域 | 独立 C 程序 | flags=0x28 时 type=0(TYPE_5), len=5 |
| 预分配策略 | 独立 C 程序 | < 1MB 翻倍，>= 1MB 加 1MB |
| sdsResize 类型降级 | 独立 C 程序 | flags 未更新（自洽缺陷确认） |

### 4.2 验证方法

使用独立 C 程序验证（`tmp-file/verify_sds.c` / `verify_sds2.c` / `verify_sds3.c` / `verify_sds_free.c`）

编译命令：
```bash
gcc -g -O0 -I src/ verify_sds.c src/sds.c src/zmalloc.c -o verify_sds
```

### 4.3 验证结果

#### 结果 1：各类型 sizeof（✅ 与理论一致）

```
【GDB 验证】标准条件：独立 C 程序，gcc -O0
┌────────────────────────────────────────────────────────┐
│ sizeof(sdshdr5)  = 1 bytes  ✅                         │
│ sizeof(sdshdr8)  = 3 bytes  ✅                         │
│ sizeof(sdshdr16) = 5 bytes  ✅                         │
│ sizeof(sdshdr32) = 9 bytes  ✅（注意：不是 8！packed）  │
│ sizeof(sdshdr64) = 17 bytes ✅（不是 16！packed）       │
└────────────────────────────────────────────────────────┘
```

#### 结果 2：`sdsnew("hello")` 使用 TYPE_5（✅ 符合预期）

```
sdsnew("hello"):
  flags 原始值 = 40 (0x28)
  type (低3位) = 0  → TYPE_5
  TYPE_5: 高5位存的长度 = 5  ← 0x28 >> 3 = 5 ✅
  sdslen() = 5  ✅
  sdsavail() = 0  ✅（TYPE_5 无 alloc 字段）
```

**解读**：`flags = 0x28 = 0b00101000`，低 3 位 = 0（TYPE_5），高 5 位 = 5（字符串长度）。

#### 结果 3：预分配策略验证（✅ 符合预期）

```
初始: len=1 alloc=1
追加 512KB 后: len=524289 alloc=1052646
  预期 alloc = 524289 * 2 = 1048578（< 1MB 翻倍）
  实际 alloc = 1052646（略大，因为 jemalloc 多给了一些）✅

再追加 1B 后: len=524290 alloc=1052646
  空间够用，直接返回，alloc 不变 ✅
```

#### 结果 4：`sdsResize` 类型降级 flags 未更新（⚠️ 设计缺陷确认）

```
创建 70000B 字符串:
  flags = 3 (TYPE_32), len=70000, alloc=70014

sdsResize(s, 1000, 1) 后:
  flags = 3 (仍为 TYPE_32！应为 TYPE_16=2)  ⚠️
  sdslen() = 1000  ✅（因为 sdssetlen 也按 TYPE_32 写入）
  sdsalloc() = 1000  ✅

内存布局分析：
  realloc 后：s = newsh + oldhdrlen(9)
  s[-1] 指向 newsh[8]，仍是 TYPE_32 的 flags 位置
  sdssetlen/sdssetalloc 按 TYPE_32 写入 → 读写一致
  sdsfree 按 TYPE_32 计算偏移 → 释放地址正确
```

**最终结论：这是一个"自洽的设计缺陷"，而非崩溃性 bug**：

| 维度 | 结果 | 说明 |
|------|------|------|
| 功能正确性 | ✅ | len/alloc 读写一致，不会崩溃 |
| 内存安全性 | ✅ | sdsfree 释放地址正确 |
| 类型语义 | ❌ | flags 类型标记错误（TYPE_32 而非 TYPE_16） |
| 内存效率 | ❌ | 多分配了 `oldhdrlen - newhdrlen` 字节（type32→type16 多 4 字节） |
| 可维护性 | ❌ | 外部代码依赖 flags 类型时会得到错误结果 |

**触发条件**：`sdsResize(s, newsize, ...)` 且 `newsize` 导致类型从 type32/64 降级到 type16，即 `type < oldtype && type > SDS_TYPE_8`。

**在 Redis 中的实际影响**：`sdsRemoveFreeSpace()` 调用 `sdsResize()`，当大字符串缩容到 type16 范围时会触发此问题。

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. **`sdshdr5` 真的从不用于动态场景吗？** → 注释说 "never used"，但 `sdsReqType` 会返回 TYPE_5，只是 `_sdsnewlen` 和 `_sdsMakeRoomFor` 会强制升级到 TYPE_8
2. **`sdsResize` 的 type 降级 bug 是真实存在的吗？** → ✅ 已验证：确认存在，是"自洽的设计缺陷"（flags 类型标记错误但不崩溃，多分配 4 字节内存）
3. **`alloc` 记录的是 buf 容量还是总分配大小？** → 源码注释明确：`excluding the header and null terminator`，即只记录 buf 的容量
4. **`SDS_NOINIT` 的使用场景？** → 用于 `sdsMakeRoomFor` 后立即写入的场景，避免无意义的 `memset`

### 5.2 解答

**Q1**：`sdshdr5` 的使用场景
- 创建长度 1~31 的非空字符串时会使用 type5
- 但一旦需要 append，会立即升级到 type8
- 实际上 Redis 内部很多地方创建字符串后会立即 append，所以 type5 很少见

**Q2**：`sdsResize` 潜在 bug 分析（✅ 已通过 C 程序验证）
- 条件：`type < oldtype && type > SDS_TYPE_8`，即从 type32/64 降级到 type16
- 此时 `use_realloc=true`，但 `s[-1]`（flags）没有被更新
- **验证结论**：这是一个"自洽的设计缺陷"——`sdslen()` 返回正确值（因为 `sdssetlen` 也按旧类型写入），`sdsfree()` 释放地址正确（因为偏移一致），但 flags 类型标记错误，`sdsAllocSize()` 多算 4 字节（type32→type16 时）

**Q3**：`alloc` 的精确含义
```c
// sds.h:53
uint8_t alloc; /* excluding the header and null terminator */
```
`alloc` = buf 的总容量（不含 header 和末尾 \0）
`len` = buf 中已使用的字节数
`alloc - len` = 剩余可用空间

---

## 数据结构关系图

```mermaid
classDiagram
    class sds {
        <<typedef char*>>
        +指向 buf[0]
        +通过负偏移访问 header
        +s[-1] = flags
    }

    class sdshdr5 {
        +unsigned char flags
        +char buf[]
        +sizeof = 1B
        +len 存在 flags 高5位
        +无 alloc 字段
    }

    class sdshdr8 {
        +uint8_t len
        +uint8_t alloc
        +unsigned char flags
        +char buf[]
        +sizeof = 3B
        +最大 255B
    }

    class sdshdr16 {
        +uint16_t len
        +uint16_t alloc
        +unsigned char flags
        +char buf[]
        +sizeof = 5B
        +最大 64KB
    }

    class sdshdr32 {
        +uint32_t len
        +uint32_t alloc
        +unsigned char flags
        +char buf[]
        +sizeof = 9B
        +最大 4GB
    }

    class sdshdr64 {
        +uint64_t len
        +uint64_t alloc
        +unsigned char flags
        +char buf[]
        +sizeof = 17B
        +理论无限
    }

    sds --> sdshdr5 : s[-1]&7==0（极短只读）
    sds --> sdshdr8 : s[-1]&7==1（最常用）
    sds --> sdshdr16 : s[-1]&7==2
    sds --> sdshdr32 : s[-1]&7==3
    sds --> sdshdr64 : s[-1]&7==4
```

```mermaid
flowchart LR
    A["sdsnewlen(init, len)"] --> B["sdsReqType(len)"]
    B --> C{len 范围}
    C -->|"< 32"| D["TYPE_5"]
    C -->|"< 256"| E["TYPE_8"]
    C -->|"< 65536"| F["TYPE_16"]
    C -->|"< 4GB"| G["TYPE_32"]
    C -->|">= 4GB"| H["TYPE_64"]
    D -->|"len==0 强制升级"| E
    E --> I["_sdsnewlen()"]
    F --> I
    G --> I
    H --> I
    I --> J["malloc(hdrlen+len+1)"]
    J --> K["初始化 header"]
    K --> L["memcpy 数据"]
    L --> M["返回 buf[0] 地址"]
```

---

## 总结

### 数据结构层面

| 设计点 | 实现方式 | 解决的问题 |
|--------|---------|-----------|
| **5 种类型** | 根据长度选最小整数类型 | 节省 header 内存开销 |
| **`__packed__`** | 禁止内存对齐 | 确保 `s[-1]` 正确访问 flags |
| **`sds = char*`** | typedef 指向 buf | 兼容 C 字符串，零间接层 |
| **`sdshdr5` 无 alloc** | flags 高 5 位存 len | 极短字符串节省 2 字节 |
| **`alloc` 字段** | 记录 buf 总容量 | O(1) 判断是否需要扩容 |

### 算法层面

| 算法 | 关键策略 | 时间复杂度 |
|------|---------|-----------|
| **创建** | 选类型 → malloc → 初始化 | O(n)（n=初始长度） |
| **扩容（greedy）** | < 1MB 翻倍，>= 1MB 加 1MB | 均摊 O(1) |
| **扩容（non-greedy）** | 精确分配 | O(1) |
| **类型升级** | malloc + memcpy + free | O(n) |
| **获取长度** | 直接读 `len` 字段 | O(1) |
| **释放** | 从 header 起始 free | O(1) |

### ✅ 已验证的设计缺陷

**`sdsResize()` 中类型降级时 flags 未更新（自洽缺陷）**：
- 触发条件：`type < oldtype && type > SDS_TYPE_8`（如 type32 → type16）
- 现象：`use_realloc=true` 时，执行 realloc 后 `s[-1]` 仍是旧类型的 flags（TYPE_32=3，而非 TYPE_16=2）
- 根因：`s = (char*)newsh + oldhdrlen`，`s[-1]` 指向旧 flags 位置，且代码中缺少 `s[-1] = type` 这一行
- 为何不崩溃：`sdssetlen/sdssetalloc/sdsfree` 都通过 `s[-1]` 读 flags 决定偏移，内部自洽
- 实际影响：内存多分配 `oldhdrlen - newhdrlen` 字节（type32→type16 多 4 字节），类型语义错误
- **验证数据**：`sdsResize(70000B_str, 1000, 1)` 后 `flags=3`（TYPE_32），`sdslen()=1000`（正确），`sdsAllocSize()=1010`（比 TYPE_16 多 4 字节）

---

*分析进度：第一轮✅ 第二轮✅ 第三轮✅ 第四轮（C程序验证）✅ 第五轮✅ — 全部完成*
