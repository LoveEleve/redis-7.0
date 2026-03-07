# listpack 与 ziplist 完整分析

> 方法论：程序 = 数据结构 + 算法
> 分析版本：Redis 7.0
> 源码路径：`/data/workspace/redis-7.0/src/listpack.h` / `listpack.c` / `ziplist.h` / `ziplist.c`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么？

**listpack 是一种紧凑编码的内存格式**：将多个元素存在一块连续内存中，用编码字节替代指针，支持正向和反向遍历，是 ziplist 的改进版本（彻底消除了连锁更新问题）。

### 0.2 为什么需要？

Redis 中大量数据结构（Hash、ZSet、List、Stream）在元素较少时，如果用 dict（哈希表）或 skiplist（跳表），每个节点都需要独立的内存分配，指针开销极大。

以 Hash 存 10 个字段为例：
- 用 dict：10 个 `dictEntry`（10 个指针）+ 10 个 SDS key + 10 个 SDS value ≈ 320 字节指针开销
- 用 listpack：紧凑连续内存，几乎零指针开销

### 0.3 怎么解决？

listpack 的核心思路：每个元素存储 `编码字节 + 数据 + backlen`，其中 `backlen` 记录本元素的总字节数，支持 O(1) 反向跳转。正向遍历通过解析编码字节得到元素长度。

### 0.4 为什么这样设计？

**为什么 listpack 用 backlen（自身长度）而不是 ziplist 的 prevlen（前一节点长度）？**

ziplist 的 `prevlen` 字段在前一节点大小跨越 254 字节边界时会从 1 字节扩展到 5 字节，这会导致后续所有节点的 `prevlen` 字段也需要更新，最坏 O(N²)。listpack 的 `backlen` 只记录自身长度，修改一个节点不会影响其他节点，彻底消除连锁更新。

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

**核心问题**：Redis 中大量数据结构（Hash、ZSet、List、Stream）在元素较少时，如果用 dict（哈希表）或 skiplist（跳表），每个节点都需要独立的内存分配，指针开销极大。

以 Hash 为例：
- 用 dict 存 10 个字段：10 个 `dictEntry`（每个 32 字节）+ 10 个 SDS key + 10 个 SDS value = 至少 320 字节指针开销
- 用 listpack 存 10 个字段：紧凑连续内存，几乎零指针开销

**listpack 的解法**：把所有元素紧凑地存在一块连续内存中，用编码字节替代指针，用 `backlen` 字段支持反向遍历。

**ziplist 的历史问题**：ziplist 是 listpack 的前身，设计上有一个致命缺陷——每个节点存储**前一个节点的长度**（`prevlen`），当前一个节点大小跨越 254 字节边界时，`prevlen` 字段从 1 字节扩展到 5 字节，这会触发**连锁更新**（cascade update），最坏 O(N²)。

**listpack 的根本改进**：每个节点只存**自身的编码长度**（`backlen`），不存前节点长度，彻底消除连锁更新。

### 1.2 入口与调用链

```mermaid
flowchart TD
    A["HSET key f1 v1"] --> B["t_hash.c: hsetCommand()"]
    B --> C["hashTypeTryConversion()"]
    C --> D{元素数 ≤ 512 且值 ≤ 64B?}
    D -->|是| E["listpack 编码"]
    D -->|否| F["dict 编码"]
    E --> G["t_hash.c: hashTypeSet()"]
    G --> H["listpack.c: lpFind()"]
    H --> I["listpack.c: lpInsert()"]
    I --> J["lp_realloc() 重新分配内存"]

    K["RPUSH key v1"] --> L["t_list.c: pushGenericCommand()"]
    L --> M["createQuicklistObject()"]
    M --> N["quicklist.c: quicklistPushTail()"]
    N --> O{节点是否已满?}
    O -->|否| P["listpack.c: lpAppend() 追加到节点"]
    O -->|是| Q["创建新 quicklistNode，内含新 listpack"]

    style I fill:#ff9999
    style P fill:#ff9999
```

**listpack 在 Redis 中的使用位置**：

| 数据类型 | 使用方式 | 触发条件 |
|---------|---------|---------|
| Hash | 直接作为 Hash 的底层编码 | 字段数 ≤ 512 且每个值 ≤ 64B |
| ZSet | 直接作为 ZSet 的底层编码 | 元素数 ≤ 128 且每个元素 ≤ 64B |
| List | 作为 quicklist 每个节点的内部存储 | 始终（quicklist 节点内部用 listpack）|
| Stream | 作为 rax 树节点的 value | 消息批量存储 |

> ⚠️ **重要澄清（Redis 7.0 实测）**：
> - List 对象的编码**始终是 quicklist**，没有 listpack 编码
> - quicklist 的每个节点内部用 listpack 存储数据
> - 大纲第五章写的"List 元素数 ≤ 128 时用 listpack 编码"是**错误的**（Redis 7.2 才引入 List 的 listpack 编码）

### 1.3 涉及的数据结构清单

| 结构名 | 文件 | 角色 |
|--------|------|------|
| listpack（`unsigned char *`）| listpack.c | 紧凑型字节数组，整体是一块连续内存 |
| `listpackEntry` | listpack.h | 解码后的临时结构（不存储在内存中）|
| ziplist（`unsigned char *`）| ziplist.c | listpack 的前身，有连锁更新问题 |
| `zlentry` | ziplist.c | ziplist 解码后的临时结构 |
| `quicklistNode` | quicklist.h | quicklist 的节点，内含 listpack |
| `quicklist` | quicklist.h | 双向链表，每个节点是一个 listpack |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 问题推导：listpack 的内存布局

**问题**：要把多个元素紧凑存储在一块内存中，需要什么信息？

**推导过程**：
```
需要知道整块内存有多大 → 需要 total_bytes 字段（方便 realloc）
需要知道有多少个元素 → 需要 num_elements 字段（O(1) 获取长度）
需要知道每个元素在哪里 → 顺序遍历（从头到尾）
需要支持反向遍历 → 每个元素末尾存自身长度（backlen），从后往前跳
需要知道遍历到哪里结束 → 末尾放一个特殊标记（LP_EOF = 0xFF）
```

**推导出的结构**：
```
[total_bytes 4B][num_elements 2B][entry1][entry2]...[entryN][0xFF]
```

#### 真实内存布局

```c
// listpack.c:48
#define LP_HDR_SIZE 6       /* 32 bit total len + 16 bit number of elements. */
#define LP_EOF 0xFF

// listpack 整体内存布局（无结构体，直接是 unsigned char * 指向的字节数组）
// 偏移    字段              大小    说明
// ─────────────────────────────────────────────────────────────────
// 0x00   total_bytes       4B     整个 listpack 的字节数（含 header 和 EOF）
//                                 通过 lpGetTotalBytes(lp) 读取（小端序）
// 0x04   num_elements      2B     元素数量（超过 UINT16_MAX 时设为 UINT16_MAX，需全扫描）
//                                 通过 lpGetNumElements(lp) 读取
// 0x06   entry[0]          变长   第一个元素
// ...    entry[N-1]        变长   最后一个元素
// 末尾   LP_EOF            1B     0xFF，结束标记
// ─────────────────────────────────────────────────────────────────
```

**读取宏（listpack.c:107）**：
```c
#define lpGetTotalBytes(p)  (((uint32_t)(p)[0]<<0) | ((uint32_t)(p)[1]<<8) | \
                             ((uint32_t)(p)[2]<<16) | ((uint32_t)(p)[3]<<24))
#define lpGetNumElements(p) (((uint32_t)(p)[4]<<0) | ((uint32_t)(p)[5]<<8))
```

**sizeof**：
- listpack header = **6 字节**（LP_HDR_SIZE）
- 最小 listpack（空）= 6 + 1 = **7 字节**（header + EOF）

**创建位置**：`lpNew(capacity)` → `listpack.c:242`

**生命周期**：
- 创建：`lpNew(0)` 分配 7 字节（header + EOF）
- 增长：`lpInsert()` 内部调用 `lp_realloc()` 扩容
- 销毁：`lpFree(lp)` 直接 `lp_free(lp)`

---

### 2.2 listpack entry 编码格式（⭐ 核心设计）

**问题**：每个 entry 需要存什么？

**推导过程**：
```
需要存实际数据（字符串或整数）
需要支持反向遍历 → 末尾存自身长度（backlen）
需要区分字符串和整数 → encoding 字节的高位标识类型
需要节省内存 → 整数直接编码在 encoding 字节中（不需要额外 data 字节）
```

**entry 内存布局**：
```
[encoding-type][element-data][backlen]
```

其中 `backlen` = `encoding-type` + `element-data` 的总字节数（不含 backlen 自身）。

#### encoding 类型值域图（listpack.c:55~100）

```
encoding 第一字节的高位决定类型：

  0xxxxxxx  → LP_ENCODING_7BIT_UINT（7位无符号整数，0~127）
              entry 总大小 = 1B(encoding) + 1B(backlen) = 2B
              ★ 最常见！Redis 中大量小整数用此编码

  10xxxxxx  → LP_ENCODING_6BIT_STR（6位长度的字符串，≤63B）
              entry 总大小 = 1B(encoding) + len + 1B(backlen)

  110xxxxx  → LP_ENCODING_13BIT_INT（13位有符号整数，-4096~4095）
              entry 总大小 = 2B(encoding) + 1B(backlen) = 3B

  1110xxxx  → LP_ENCODING_12BIT_STR（12位长度的字符串，≤4095B）
              entry 总大小 = 2B(encoding) + len + 1-2B(backlen)

  11110000  → LP_ENCODING_32BIT_STR（32位长度的字符串，≤4GB）
              entry 总大小 = 5B(encoding) + len + 1-5B(backlen)

  11110001  → LP_ENCODING_16BIT_INT（int16，-32768~32767）
              entry 总大小 = 3B(encoding) + 1B(backlen) = 4B

  11110010  → LP_ENCODING_24BIT_INT（int24，-8388608~8388607）
              entry 总大小 = 4B(encoding) + 1B(backlen) = 5B

  11110011  → LP_ENCODING_32BIT_INT（int32）
              entry 总大小 = 5B(encoding) + 1B(backlen) = 6B

  11110100  → LP_ENCODING_64BIT_INT（int64）
              entry 总大小 = 9B(encoding) + 1B(backlen) = 10B

  11111111  → LP_EOF（结束标记，不是 entry）
```

#### backlen 的变长编码（listpack.c:386）

`backlen` 本身也是变长的（1~5 字节），用 7 位编码，最高位为 1 表示还有后续字节：

```c
// listpack.c:386
// backlen 存储格式（从高地址到低地址，反向存储！）
// 这样从末尾往前读时，先读到最低有效字节
static inline uint64_t lpDecodeBacklen(unsigned char *p) {
    uint64_t val = 0;
    uint64_t shift = 0;
    do {
        val |= (uint64_t)(p[0] & 127) << shift;  // ★ 取低 7 位
        if (!(p[0] & 128)) break;                 // ★ 最高位为 0 表示结束
        shift += 7;
        p--;                                       // ★ 向前移动（反向读）
        if (shift > 28) return UINT64_MAX;         // ★ 最多 5 字节（5*7=35 > 32）
    } while(1);
    return val;
}
```

**backlen 大小规则**：
- entry 总长 ≤ 127：1 字节 backlen
- entry 总长 ≤ 16383：2 字节 backlen
- entry 总长 ≤ 2097151：3 字节 backlen
- entry 总长 ≤ 268435455：4 字节 backlen
- 更大：5 字节 backlen

---

### 2.3 listpackEntry — 解码后的临时结构

```c
// listpack.h:47
typedef struct {
    unsigned char *sval;  // 字符串值的指针（指向 listpack 内部）；整数时为 NULL
    uint32_t slen;        // 字符串长度；整数时无意义
    long long lval;       // 整数值；字符串时无意义
} listpackEntry;
// sizeof(listpackEntry) = 24 bytes（8+4+4padding+8）
// ⚠️ 这个结构不存储在 listpack 内存中，只是解码时的临时变量
```

---

### 2.4 ziplist 内存布局（历史对比）

```c
// ziplist.c:17（注释中的布局说明）
// <zlbytes> <zltail> <zllen> <entry> <entry> ... <entry> <zlend>
//
// 偏移    字段              大小    说明
// ─────────────────────────────────────────────────────────────────
// 0x00   zlbytes           4B     整个 ziplist 的字节数
// 0x04   zltail            4B     ★ 最后一个 entry 的偏移量（支持 O(1) 访问尾部）
// 0x08   zllen             2B     entry 数量（超过 UINT16_MAX 时设为 UINT16_MAX）
// 0x0A   entry[0]          变长   第一个 entry
// ...    entry[N-1]        变长   最后一个 entry
// 末尾   ZIP_END           1B     0xFF，结束标记
// ─────────────────────────────────────────────────────────────────
// ZIPLIST_HEADER_SIZE = 4+4+2 = 10 字节（已验证）
```

**宏定义（ziplist.c:230）**：
```c
#define ZIPLIST_BYTES(zl)       (*((uint32_t*)(zl)))
#define ZIPLIST_TAIL_OFFSET(zl) (*((uint32_t*)((zl)+sizeof(uint32_t))))
#define ZIPLIST_LENGTH(zl)      (*((uint16_t*)((zl)+sizeof(uint32_t)*2)))
#define ZIPLIST_HEADER_SIZE     (sizeof(uint32_t)*2+sizeof(uint16_t))  // = 10
```

#### ziplist entry 布局（⚠️ 连锁更新的根源）

```
<prevlen> <encoding> <entry-data>

prevlen（前节点长度）：
  - 前节点 < 254 字节：1 字节存储
  - 前节点 >= 254 字节：5 字节存储（0xFE + 4字节长度）
  ★ 这就是连锁更新的根源！
```

#### zlentry — ziplist 解码后的临时结构（ziplist.c:280）

```c
typedef struct zlentry {
    unsigned int prevrawlensize; // ★ prevlen 字段占用的字节数（1 或 5）
    unsigned int prevrawlen;     // ★ 前节点的原始长度
    unsigned int lensize;        // encoding 字段占用的字节数（1、2 或 5）
    unsigned int len;            // 实际数据长度（字符串=字节数，整数=1/2/3/4/8/0）
    unsigned int headersize;     // prevrawlensize + lensize
    unsigned char encoding;      // 编码类型（ZIP_STR_* 或 ZIP_INT_*）
    unsigned char *p;            // 指向 entry 起始位置
} zlentry;
// sizeof(zlentry) = 32 bytes（已验证）
// ⚠️ 同样不存储在 ziplist 内存中，只是解码时的临时变量
```

---

### 2.5 quicklistNode 与 quicklist（List 的底层实现）

#### 问题推导

**问题**：listpack 是紧凑内存，每次插入/删除都需要 `realloc` 整块内存。如果 List 有 10000 个元素，每次 LPUSH 都要 realloc 一个大内存块，性能很差。

**推导过程**：
```
需要支持高效的头尾插入/删除 → 双向链表
但纯链表每个节点独立分配，内存碎片多 → 每个节点存多个元素
每个节点存多个元素 → 用 listpack 存储（紧凑）
节点太大时 realloc 开销大 → 限制每个节点的大小（fill 参数）
冷数据节点可以压缩 → LZF 压缩（compress 参数）
```

**推导出的结构**：双向链表 + 每个节点是一个 listpack = quicklist

#### quicklistNode（quicklist.h:47）

```c
typedef struct quicklistNode {
    struct quicklistNode *prev;   // 前驱节点
    struct quicklistNode *next;   // 后继节点
    unsigned char *entry;         // ★ 指向 listpack（或 LZF 压缩数据）
    size_t sz;                    // ★ entry 的字节数（listpack 的总大小）
    unsigned int count : 16;      // ★ 节点中的元素数量（最大 65536）
    unsigned int encoding : 2;    // RAW=1（未压缩）或 LZF=2（LZF 压缩）
    unsigned int container : 2;   // PLAIN=1（单个大元素）或 PACKED=2（listpack）
    unsigned int recompress : 1;  // 是否需要重新压缩（临时解压后标记）
    unsigned int attempted_compress : 1; // 尝试压缩但太小（测试用）
    unsigned int dont_compress : 1;      // 禁止压缩（正在使用中）
    unsigned int extra : 9;       // 保留位
} quicklistNode;
// sizeof(quicklistNode) = 40 bytes（真实验证：8+8+8+8+4位域+4对齐 = 40）
// ⚠️ 注意：位域区域在 offset=32，占 4 字节，但编译器对齐到 8 字节边界，总大小 = 40
```

**container 字段的两种模式**：
- `PLAIN=1`：单个超大元素（> `list-max-listpack-size` 的绝对值），直接存 `char *`
- `PACKED=2`：普通模式，`entry` 指向一个 listpack，存多个元素

#### quicklist（quicklist.h:107）

```c
typedef struct quicklist {
    quicklistNode *head;          // 头节点
    quicklistNode *tail;          // 尾节点
    unsigned long count;          // ★ 所有节点中的元素总数
    unsigned long len;            // ★ 节点数量
    signed int fill : QL_FILL_BITS;       // ★ 每个节点的大小限制（fill 参数）
    unsigned int compress : QL_COMP_BITS; // ★ 两端不压缩的节点数（0=不压缩）
    unsigned int bookmark_count: QL_BM_BITS;
    quicklistBookmark bookmarks[];        // 书签（大列表迭代优化）
} quicklist;
// sizeof(quicklist) = 40 bytes（真实验证：8+8+8+8+4位域 = 40，bookmarks[] 柔性数组不计入）
```

**fill 参数含义**（`list-max-listpack-size` 配置）：
```
fill > 0：每个节点最多 fill 个元素
fill = -1：每个节点最大 4KB
fill = -2：每个节点最大 8KB（默认）
fill = -3：每个节点最大 16KB
fill = -4：每个节点最大 32KB
fill = -5：每个节点最大 64KB
```

---

## 第 3 部分：算法/流程分析

### 3.1 `lpNew()` — 创建空 listpack

**解决什么问题**：分配最小的 listpack 内存（header + EOF），初始化 header 字段。

```c
// listpack.c:242
unsigned char *lpNew(size_t capacity) {
    // ★ 分配内存：至少 LP_HDR_SIZE+1 = 7 字节（header 6B + EOF 1B）
    // capacity 参数允许预分配更大空间（避免后续 realloc）
    unsigned char *lp = lp_malloc(capacity > LP_HDR_SIZE+1 ? capacity : LP_HDR_SIZE+1);
    if (lp == NULL) return NULL;
    lpSetTotalBytes(lp, LP_HDR_SIZE+1);  // ★ total_bytes = 7
    lpSetNumElements(lp, 0);             // ★ num_elements = 0
    lp[LP_HDR_SIZE] = LP_EOF;            // ★ 在偏移 6 处写入 0xFF
    return lp;
}
```

**设计决策**：`capacity` 参数允许预分配，避免第一次 `lpInsert` 就触发 `realloc`。

---

### 3.2 `lpEncodeGetType()` — 编码类型选择（辅助函数）

**解决什么问题**：判断一个字节串能否编码为整数，并计算编码后的总长度 `enclen`。

```c
// listpack.c:329
static inline int lpEncodeGetType(unsigned char *ele, uint32_t size,
                                  unsigned char *intenc, uint64_t *enclen) {
    int64_t v;
    if (lpStringToInt64((const char*)ele, size, &v)) {
        // ★ 能解析为整数：调用 lpEncodeIntegerGetType 选择最紧凑的整数编码
        // 例如 v=42 → 7BIT_UINT，enclen=1；v=10000 → 16BIT_INT，enclen=3
        lpEncodeIntegerGetType(v, intenc, enclen);
        return LP_ENCODING_INT;
    } else {
        // ★ 不能解析为整数：按字符串长度选编码
        if (size < 64)        *enclen = 1+size;          // 6BIT_STR：1B header + data
        else if (size < 4096) *enclen = 2+size;          // 12BIT_STR：2B header + data
        else                  *enclen = 5+(uint64_t)size; // 32BIT_STR：5B header + data
        return LP_ENCODING_STRING;
    }
}
```

**设计决策**：整数编码优先——字符串 `"42"` 用 7BIT_UINT 只需 2 字节（encoding 1B + backlen 1B），而字符串编码需要 4 字节（1B header + 2B data + 1B backlen）。

---

### 3.3 `lpInsert()` — 插入/替换/删除的统一入口（⭐ 核心函数）

**解决什么问题**：在 listpack 的指定位置插入、替换或删除元素，处理内存重分配和 header 更新。

**函数签名**：
```c
// listpack.c:780
unsigned char *lpInsert(unsigned char *lp, unsigned char *elestr, unsigned char *eleint,
                        uint32_t size, unsigned char *p, int where, unsigned char **newp)
// newp：输出参数，操作完成后 *newp 指向新插入元素的位置（供调用者继续 lpNext/lpPrev）
//       删除操作时 *newp 指向被删除元素右侧的下一个元素，若删除的是最后一个则为 NULL
```

**阶段划分**：

| 阶段 | 代码行 | 做什么 |
|------|--------|--------|
| 统一化操作 | ~793 | LP_AFTER 转为 LP_BEFORE；删除转为 LP_REPLACE |
| 编码元素 | ~810 | 尝试整数编码，计算 enclen |
| 计算 backlen | ~832 | 计算 backlen_size |
| 计算新大小 | ~840 | new_listpack_bytes |
| 扩容 realloc | ~848 | 新大小 > 旧大小时先 realloc |
| memmove 腾空间 | ~856 | 移动后续数据为新元素腾位置 |
| 缩容 realloc | ~864 | 新大小 < 旧大小时后 realloc |
| 写入数据 | ~870 | 写 encoding + data + backlen |
| 更新 header | ~882 | 更新 num_elements 和 total_bytes |

**完整源码分析**：

```c
// listpack.c:780
unsigned char *lpInsert(unsigned char *lp, unsigned char *elestr, unsigned char *eleint,
                        uint32_t size, unsigned char *p, int where, unsigned char **newp)
{
    unsigned char intenc[LP_MAX_INT_ENCODING_LEN];  // 整数编码缓冲区（最大 9 字节）
    unsigned char backlen[LP_MAX_BACKLEN_SIZE];      // backlen 缓冲区（最大 5 字节）
    uint64_t enclen;
    int delete = (elestr == NULL && eleint == NULL);  // ★ 两者都为 NULL 表示删除

    if (delete) where = LP_REPLACE;  // ★ 删除 = 用零长度元素替换

    // ★ LP_AFTER 转为 LP_BEFORE：跳到下一个元素，然后在其前面插入
    if (where == LP_AFTER) {
        p = lpSkip(p);
        where = LP_BEFORE;
    }

    unsigned long poff = p-lp;  // ★ 保存偏移量（realloc 后地址可能变化）

    int enctype;
    if (elestr) {
        // ★ 尝试整数编码：如果字符串能解析为整数，用更紧凑的整数编码
        enctype = lpEncodeGetType(elestr, size, intenc, &enclen);
        if (enctype == LP_ENCODING_INT) eleint = intenc;
    } else if (eleint) {
        enctype = LP_ENCODING_INT;
        enclen = size;  // eleint 时 size 就是编码长度
    } else {
        enctype = -1;
        enclen = 0;  // 删除操作
    }

    // ★ 计算 backlen 大小（backlen 记录 encoding+data 的总长度）
    unsigned long backlen_size = (!delete) ? lpEncodeBacklen(backlen, enclen) : 0;
    uint64_t old_listpack_bytes = lpGetTotalBytes(lp);
    uint32_t replaced_len = 0;
    if (where == LP_REPLACE) {
        // ★ 替换时需要知道被替换元素的大小
        replaced_len = lpCurrentEncodedSizeUnsafe(p);
        replaced_len += lpEncodeBacklen(NULL, replaced_len);
    }

    uint64_t new_listpack_bytes = old_listpack_bytes + enclen + backlen_size - replaced_len;
    if (new_listpack_bytes > UINT32_MAX) return NULL;  // ★ 超过 4GB 限制

    unsigned char *dst = lp + poff;

    // ★ 扩容时先 realloc（为 memmove 提供足够空间）
    if (new_listpack_bytes > old_listpack_bytes &&
        new_listpack_bytes > lp_malloc_size(lp)) {
        if ((lp = lp_realloc(lp, new_listpack_bytes)) == NULL) return NULL;
        dst = lp + poff;  // ★ realloc 后重新计算 dst（地址可能变化）
    }

    // ★ memmove 腾出空间（或收缩空间）
    if (where == LP_BEFORE) {
        memmove(dst+enclen+backlen_size, dst, old_listpack_bytes-poff);
    } else {  // LP_REPLACE
        long lendiff = (enclen+backlen_size) - replaced_len;
        memmove(dst+replaced_len+lendiff, dst+replaced_len,
                old_listpack_bytes-poff-replaced_len);
    }

    // ★ 缩容时后 realloc（先 memmove 再缩小，避免数据丢失）
    if (new_listpack_bytes < old_listpack_bytes) {
        if ((lp = lp_realloc(lp, new_listpack_bytes)) == NULL) return NULL;
        dst = lp + poff;
    }

    // ★ 写入新元素
    if (!delete) {
        if (enctype == LP_ENCODING_INT) {
            memcpy(dst, eleint, enclen);       // 写整数编码
        } else {
            lpEncodeString(dst, elestr, size); // 写字符串编码（含 encoding header）
        }
        dst += enclen;
        memcpy(dst, backlen, backlen_size);    // ★ 写 backlen（自身长度）
    }

    // ★ 更新 header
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
    return lp;  // ★ 返回新的 lp 指针（realloc 后可能变化！调用者必须更新）
}
```

**设计决策**：

1. **为什么扩容先 realloc，缩容后 realloc？**
   - 扩容先 realloc：确保 memmove 有足够空间，否则 memmove 会越界写
   - 缩容后 realloc：先 memmove 把数据移到正确位置，再缩小内存，避免数据丢失

2. **为什么 LP_AFTER 转为 LP_BEFORE？**
   - 统一处理逻辑，只需实现 LP_BEFORE 和 LP_REPLACE 两种情况
   - LP_AFTER = 跳到下一个元素 + LP_BEFORE

3. **为什么整数编码优先？**
   - 整数编码更紧凑（如 7BIT_UINT 只需 2 字节，而字符串 "127" 需要 4 字节）
   - `lpEncodeGetType` 先尝试整数编码，失败才用字符串编码

---

### 3.4 `lpNext()` / `lpPrev()` — 正向/反向遍历

**解决什么问题**：在 listpack 中移动到下一个或上一个元素。

```c
// listpack.c:474
unsigned char *lpNext(unsigned char *lp, unsigned char *p) {
    assert(p);
    p = lpSkip(p);              // ★ 跳过当前元素（encoding + data + backlen）
    if (p[0] == LP_EOF) return NULL;  // ★ 到达末尾
    return p;
}

// listpack.c:485
unsigned char *lpPrev(unsigned char *lp, unsigned char *p) {
    assert(p);
    if (p-lp == LP_HDR_SIZE) return NULL;  // ★ 已经是第一个元素
    p--;  // ★ 向前移动一字节，指向 backlen 的最低有效字节
    uint64_t prevlen = lpDecodeBacklen(p);  // ★ 解码 backlen（反向读取）
    prevlen += lpEncodeBacklen(NULL, prevlen);  // ★ 加上 backlen 自身的大小
    p -= prevlen-1;  // ★ 跳到前一个元素的起始位置
    return p;
}
```

**lpSkip 的实现**：
```c
// listpack.c:466（lpSkip 是 lpNext 的核心）
unsigned char *lpSkip(unsigned char *p) {
    unsigned long entrylen = lpCurrentEncodedSizeUnsafe(p);  // encoding + data 大小
    entrylen += lpEncodeBacklen(NULL, entrylen);              // + backlen 大小
    p += entrylen;
    return p;
}
```

**设计决策**：
- **正向遍历**：通过 `lpSkip` 跳过当前元素（读 encoding 字节判断大小）
- **反向遍历**：通过 `backlen` 知道当前元素的总大小，向前跳

---

### 3.5 `lpFind()` — 在 listpack 中查找元素（⭐ Hash 查找核心）

**解决什么问题**：在 listpack 中从位置 `p` 开始查找与 `s` 匹配的元素，`skip` 参数控制每次比较后跳过几个元素（Hash 中 skip=1，因为 key-value 交替存储，找到 key 后跳过 value）。

```c
// listpack.c:686
unsigned char *lpFind(unsigned char *lp, unsigned char *p, unsigned char *s,
                      uint32_t slen, unsigned int skip) {
    int skipcnt = 0;
    unsigned char vencoding = 0;  // ★ 缓存搜索串的整数编码结果（避免重复解析）
    unsigned char *value;
    int64_t ll, vll;
    uint64_t entry_size = 123456789;  // 初始化为非零值（避免编译器警告）
    uint32_t lp_bytes = lpBytes(lp);

    assert(p);
    while (p) {
        if (skipcnt == 0) {
            // ★ 到了需要比较的位置：读取当前元素
            value = lpGetWithSize(p, &ll, NULL, &entry_size);
            if (value) {
                // ★ 当前元素是字符串：直接 memcmp
                assert(p >= lp + LP_HDR_SIZE && p + entry_size < lp + lp_bytes);
                if (slen == ll && memcmp(value, s, slen) == 0) {
                    return p;  // ★ 找到！返回元素指针
                }
            } else {
                // ★ 当前元素是整数：需要把搜索串也解析为整数再比较
                if (vencoding == 0) {
                    // ★ 第一次：尝试把搜索串解析为整数，结果缓存在 vencoding/vll
                    if (slen >= 32 || slen == 0 || !lpStringToInt64((const char*)s, slen, &vll)) {
                        vencoding = UCHAR_MAX;  // ★ 无法解析为整数，后续直接跳过整数元素
                    } else {
                        vencoding = 1;          // ★ 可以解析，vll 存整数值
                    }
                }
                // ★ 整数比较：ll 是当前元素的整数值，vll 是搜索串的整数值
                if (vencoding != UCHAR_MAX && ll == vll) {
                    return p;  // ★ 找到！
                }
            }
            skipcnt = skip;  // ★ 重置跳过计数
            p += entry_size; // ★ 移动到下一个元素（利用 entry_size 避免重复计算）
        } else {
            // ★ 跳过阶段：不比较，直接移动
            skipcnt--;
            p = lpSkip(p);   // ★ 跳过当前元素
        }

        // ★ 安全检查：接近末尾时用慢速验证
        if (p + 8 >= lp + lp_bytes)
            lpAssertValidEntry(lp, lp_bytes, p);
        else
            assert(p >= lp + LP_HDR_SIZE && p < lp + lp_bytes);
        if (p[0] == LP_EOF) break;  // ★ 到达末尾，未找到
    }
    return NULL;
}
```

**设计决策**：
1. **`skip` 参数的妙用**：Hash 中 key-value 交替存储，`lpFind(lp, p, key, keylen, 1)` 表示每次比较后跳过 1 个元素（value），只比较 key 位置的元素
2. **`vencoding` 缓存**：搜索串的整数解析只做一次，后续循环直接用缓存结果，避免重复 `lpStringToInt64`
3. **`entry_size` 复用**：`lpGetWithSize` 同时返回元素内容和大小，`p += entry_size` 直接跳到下一个，比 `lpSkip(p)` 少一次大小计算

---

### 3.6 `__ziplistInsert()` — ziplist 插入（对比 listpack）

**解决什么问题**：在 ziplist 指定位置插入元素，并处理可能的连锁更新。

```c
// ziplist.c:926
unsigned char *__ziplistInsert(unsigned char *zl, unsigned char *p, unsigned char *s, unsigned int slen) {
    size_t curlen = intrev32ifbe(ZIPLIST_BYTES(zl)), reqlen, newlen;
    unsigned int prevlensize, prevlen = 0;
    int nextdiff = 0;
    unsigned char encoding = 0;
    long long value = 123456789;
    zlentry tail;

    // ★ Step1: 获取前节点长度（用于设置新节点的 prevlen）
    if (p[0] != ZIP_END) {
        ZIP_DECODE_PREVLEN(p, prevlensize, prevlen);
    } else {
        unsigned char *ptail = ZIPLIST_ENTRY_TAIL(zl);
        if (ptail[0] != ZIP_END) {
            prevlen = zipRawEntryLengthSafe(zl, curlen, ptail);
        }
    }

    // ★ Step2: 尝试整数编码
    if (zipTryEncoding(s, slen, &value, &encoding)) {
        reqlen = zipIntSize(encoding);
    } else {
        reqlen = slen;
    }
    reqlen += zipStorePrevEntryLength(NULL, prevlen);  // + prevlen 字段大小
    reqlen += zipStoreEntryEncoding(NULL, encoding, slen);  // + encoding 字段大小

    // ★ Step3: 检查下一个节点的 prevlen 是否需要扩展（连锁更新的起点！）
    int forcelarge = 0;
    nextdiff = (p[0] != ZIP_END) ? zipPrevLenByteDiff(p, reqlen) : 0;
    // nextdiff = 4 表示下一个节点的 prevlen 需要从 1 字节扩展到 5 字节
    // nextdiff = -4 表示可以从 5 字节缩小到 1 字节（但通常不缩小，避免抖动）
    if (nextdiff == -4 && reqlen < 4) {
        nextdiff = 0;
        forcelarge = 1;  // ★ 强制保留 5 字节 prevlen（避免缩小后再扩大的抖动）
    }

    // ★ Step4: realloc + memmove
    offset = p-zl;
    newlen = curlen + reqlen + nextdiff;
    zl = ziplistResize(zl, newlen);
    p = zl + offset;

    if (p[0] != ZIP_END) {
        memmove(p+reqlen, p-nextdiff, curlen-offset-1+nextdiff);
        zipStorePrevEntryLength(p+reqlen, reqlen);  // ★ 更新下一节点的 prevlen
        ZIPLIST_TAIL_OFFSET(zl) = intrev32ifbe(intrev32ifbe(ZIPLIST_TAIL_OFFSET(zl))+reqlen);
    } else {
        ZIPLIST_TAIL_OFFSET(zl) = intrev32ifbe(p-zl);
    }

    // ★ Step5: 触发连锁更新（如果 nextdiff != 0）
    if (nextdiff != 0) {
        offset = p-zl;
        zl = __ziplistCascadeUpdate(zl, p+reqlen);  // ★ 连锁更新！最坏 O(N²)
        p = zl + offset;
    }

    // ★ Step6: 写入新节点
    p += zipStorePrevEntryLength(p, prevlen);
    p += zipStoreEntryEncoding(p, encoding, slen);
    if (ZIP_IS_STR(encoding)) {
        memcpy(p, s, slen);
    } else {
        zipSaveInteger(p, value, encoding);
    }
    ZIPLIST_INCR_LENGTH(zl, 1);
    return zl;
}
```

---

### 3.7 `__ziplistCascadeUpdate()` — 连锁更新（⭐ 面试必考）

**解决什么问题**：当插入节点导致下一个节点的 `prevlen` 字段需要扩展时，这个扩展可能又导致再下一个节点的 `prevlen` 需要扩展，形成连锁反应。

**触发条件**：
- 新插入节点的大小 ≥ 254 字节（`ZIP_BIG_PREVLEN`）
- 下一个节点的 `prevlen` 字段只有 1 字节（只能存 < 254 的长度）
- 需要扩展为 5 字节，导致该节点总大小增加 4 字节
- 如果该节点扩展后也 ≥ 254 字节，再下一个节点也需要扩展...

**完整源码（ziplist.c:751）**：

```c
// ziplist.c:751
unsigned char *__ziplistCascadeUpdate(unsigned char *zl, unsigned char *p) {
    zlentry cur;
    size_t prevlen, prevlensize, prevoffset;
    size_t firstentrylen;  // 用于处理头部插入的情况
    size_t rawlen, curlen = intrev32ifbe(ZIPLIST_BYTES(zl));
    size_t extra = 0, cnt = 0, offset;
    size_t delta = 4;  // ★ 每次扩展 prevlen 需要额外的字节数（5-1=4）
    unsigned char *tail = zl + intrev32ifbe(ZIPLIST_TAIL_OFFSET(zl));

    if (p[0] == ZIP_END) return zl;  // ★ 空 ziplist，直接返回

    zipEntry(p, &cur);
    firstentrylen = prevlen = cur.headersize + cur.len;  // ★ 第一个受影响节点的大小
    prevlensize = zipStorePrevEntryLength(NULL, prevlen); // ★ 存储 prevlen 需要几字节
    prevoffset = p - zl;
    p += prevlen;

    // ★ 第一遍扫描：统计需要扩展的节点数和总额外字节数
    while (p[0] != ZIP_END) {
        assert(zipEntrySafe(zl, curlen, p, &cur, 0));

        if (cur.prevrawlen == prevlen) break;  // ★ prevlen 没变，后续节点不受影响，提前终止

        if (cur.prevrawlensize >= prevlensize) {
            // ★ 当前节点的 prevlen 字段已经够大（5字节），不需要扩展
            // 但需要更新 prevlen 的值（大小不变，只更新内容）
            if (cur.prevrawlensize == prevlensize) {
                zipStorePrevEntryLength(p, prevlen);
            } else {
                // ★ 当前节点有 5 字节 prevlen，但新 prevlen < 254，理论上可以缩小
                // 但 Redis 选择不缩小（避免后续再扩大的抖动），直接用 5 字节存小值
                zipStorePrevEntryLengthLarge(p, prevlen);
            }
            break;
        }

        // ★ 需要扩展：当前节点的 prevlen 从 1 字节扩展到 5 字节
        assert(cur.prevrawlen == 0 || cur.prevrawlen + delta == prevlen);
        rawlen = cur.headersize + cur.len;
        prevlen = rawlen + delta;  // ★ 扩展后，当前节点大小增加 delta=4 字节
        prevlensize = zipStorePrevEntryLength(NULL, prevlen);
        prevoffset = p - zl;
        p += rawlen;
        extra += delta;  // ★ 累计需要额外分配的字节数
        cnt++;           // ★ 需要更新的节点数
    }

    if (extra == 0) return zl;  // ★ 没有节点需要扩展，直接返回

    // ★ 更新 tail offset
    if (tail == zl + prevoffset) {
        if (extra - delta != 0)
            ZIPLIST_TAIL_OFFSET(zl) = intrev32ifbe(intrev32ifbe(ZIPLIST_TAIL_OFFSET(zl))+extra-delta);
    } else {
        ZIPLIST_TAIL_OFFSET(zl) = intrev32ifbe(intrev32ifbe(ZIPLIST_TAIL_OFFSET(zl))+extra);
    }

    // ★ realloc 扩大内存，memmove 为新数据腾出空间
    offset = p - zl;
    zl = ziplistResize(zl, curlen + extra);
    p = zl + offset;
    memmove(p + extra, p, curlen - offset - 1);
    p += extra;

    // ★ 第二遍：从后往前，逐个更新需要扩展的节点的 prevlen
    while (cnt) {
        zipEntry(zl + prevoffset, &cur);
        rawlen = cur.headersize + cur.len;
        memmove(p - (rawlen - cur.prevrawlensize),
                zl + prevoffset + cur.prevrawlensize,
                rawlen - cur.prevrawlensize);
        p -= (rawlen + delta);
        if (cur.prevrawlen == 0) {
            zipStorePrevEntryLength(p, firstentrylen);  // ★ 头节点：用第一个节点的长度
        } else {
            zipStorePrevEntryLength(p, cur.prevrawlen+delta);  // ★ 其他节点：原值+4
        }
        prevoffset -= cur.prevrawlen;
        cnt--;
    }
    return zl;
}
```

**两遍扫描的设计**：
- **第一遍**：只统计，不修改（计算 `extra` 和 `cnt`），这样只需要一次 `realloc`
- **第二遍**：从后往前修改（避免覆盖未处理的数据）

**最坏情况**：N 个节点的大小都在 250~253 字节之间，插入一个 ≥ 254 字节的节点后，所有节点都需要扩展 `prevlen`，每次扩展 4 字节，触发 N 次 realloc + memmove = **O(N²)**。

**listpack 如何彻底解决**：
- listpack 的 `backlen` 存的是**自身长度**，不存前节点长度
- 插入/删除一个节点，只影响该节点自身的 `backlen`，不影响其他节点
- **零连锁更新**

---

### 3.8 `quicklistPushTail()` — List 追加元素

**解决什么问题**：向 quicklist 尾部追加元素，决定是追加到现有尾节点还是创建新节点。

```c
// quicklist.c:573
int quicklistPushTail(quicklist *quicklist, void *value, size_t sz) {
    quicklistNode *orig_tail = quicklist->tail;

    // ★ 超大元素（>= packed_threshold，默认 1GB）单独存一个 PLAIN 节点
    // isLargeElement 是宏：#define isLargeElement(size) ((size) >= packed_threshold)
    // packed_threshold 默认 1<<30 = 1GB，可通过 quicklistisSetPackedThreshold() 修改
    if (unlikely(isLargeElement(sz))) {
        __quicklistInsertPlainNode(quicklist, quicklist->tail, value, sz, 1);
        return 1;
    }

    // ★ 检查尾节点是否还能容纳新元素
    if (likely(_quicklistNodeAllowInsert(quicklist->tail, quicklist->fill, sz))) {
        // ★ 尾节点有空间：直接 lpAppend 到尾节点的 listpack
        quicklist->tail->entry = lpAppend(quicklist->tail->entry, value, sz);
        quicklistNodeUpdateSz(quicklist->tail);
    } else {
        // ★ 尾节点已满：创建新节点，新节点的 listpack 只含这一个元素
        quicklistNode *node = quicklistCreateNode();
        node->entry = lpAppend(lpNew(0), value, sz);  // ★ 新 listpack
        quicklistNodeUpdateSz(node);
        _quicklistInsertNodeAfter(quicklist, quicklist->tail, node);
    }
    quicklist->count++;
    quicklist->tail->count++;
    return (orig_tail != quicklist->tail);  // 返回是否创建了新节点
}
```

**设计决策**：
- `fill = -2`（默认）：每个节点最大 8KB，`_quicklistNodeAllowInsert` 内部调用 `_quicklistNodeSizeMeetsOptimizationRequirement(new_sz, fill)`，`optimization_level[] = {4096, 8192, 16384, 32768, 65536}`，fill=-2 对应 8192
- 超大元素（`isLargeElement`，即 `>= packed_threshold`，默认 1GB）：单独存一个 PLAIN 节点，不用 listpack 包装

---

## 第 4 部分：运行时验证

### 4.1 验证方法

使用独立 C 程序验证内存布局，使用 redis-cli 验证编码转换条件。

### 4.2 验证结果

#### 结果 1：内存布局验证（✅ 真实 C 程序运行输出）

```
【C 程序验证 — verify_lp_real.c 实际运行输出】

=== 空 listpack 内存布局 ===
lp[0..3] total_bytes = 7 (0x00000007)
lp[4..5] num_elements = 0
lp[6]    LP_EOF = 0xFF
LP_HDR_SIZE = 6 bytes
最小 listpack 大小 = 7 bytes

=== 含一个 7BIT_UINT(42) 的 listpack ===
total_bytes = 9
num_elements = 1
entry[0] encoding = 0x2A (7BIT_UINT, value=42)
entry[0] backlen  = 0x01 (1 bytes)
EOF = 0xFF

=== 含一个 6BIT_STR("hi") 的 listpack ===
total_bytes = 11
num_elements = 1
entry[0] encoding = 0x82 (6BIT_STR, len=2)
entry[0] data     = 'hi'
entry[0] backlen  = 0x03 (3 bytes)
EOF = 0xFF

【C 程序验证 — verify_ql_sizeof.c 实际运行输出】
sizeof(quicklistNode) = 40 bytes  ← ⚠️ 不是 32！
sizeof(quicklist)     = 40 bytes  ✅
sizeof(quicklistBookmark) = 16 bytes

quicklistNode 字段偏移:
  prev   offset=0
  next   offset=8
  entry  offset=16
  sz     offset=24
  位域区域 offset=32 (count+encoding+container+...)

quicklist 字段偏移:
  head   offset=0
  tail   offset=8
  count  offset=16
  len    offset=24
  位域区域 offset=32 (fill+compress+bookmark_count)

【C 程序验证 — sizeof 汇总】
sizeof(zlentry)       = 32 bytes（解码临时结构）✅
sizeof(listpackEntry) = 24 bytes（解码临时结构）✅
```

#### 结果 2：编码转换条件验证（✅ 与源码一致）

```
【redis-cli 验证】Redis 7.0，默认配置
┌────────────────────────────────────────────────────────────┐
│ Hash 1 字段：listpack ✅                                    │
│ Hash 514 字段：hashtable ✅（超过 512 阈值）                │
│ Hash value 65B：hashtable ✅（超过 64B 阈值）               │
│                                                            │
│ ZSet 1 元素：listpack ✅                                    │
│ ZSet 130 元素：skiplist ✅（超过 128 阈值）                 │
│                                                            │
│ List 1 元素：quicklist ✅（不是 listpack！）                │
│ List 130 元素：quicklist ✅（始终是 quicklist）             │
└────────────────────────────────────────────────────────────┘
```

#### 结果 3：重要发现 — List 在 Redis 7.0 中没有 listpack 编码

```
【源码验证】t_list.c 中搜索 OBJ_ENCODING_LISTPACK：结果为空！
【redis-cli 验证】RPUSH mylist hello → OBJECT ENCODING mylist → quicklist

结论：Redis 7.0 的 List 对象始终使用 quicklist 编码
      quicklist 的每个节点内部用 listpack 存储数据
      Redis 7.2 才引入 List 的 listpack 编码（小列表直接用 listpack）
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. **listpack 的 num_elements 超过 UINT16_MAX 怎么办？**
2. **backlen 为什么反向存储？**
3. **ziplist 的连锁更新在实际中有多严重？**
4. **quicklist 的 LZF 压缩是怎么工作的？**
5. **listpack 和 ziplist 的 API 为什么几乎一样？**

### 5.2 解答

**Q1：num_elements 超过 UINT16_MAX**

```c
// listpack.c:517
#define LP_HDR_NUMELE_UNKNOWN UINT16_MAX  // = 65535（listpack.c:49）

unsigned long lpLength(unsigned char *lp) {
    uint32_t numele = lpGetNumElements(lp);
    if (numele != LP_HDR_NUMELE_UNKNOWN) return numele;  // ★ 快速路径

    // ★ 慢速路径：全扫描计数
    uint32_t count = 0;
    unsigned char *p = lpFirst(lp);
    while(p) { count++; p = lpNext(lp, p); }

    // ★ 如果计数结果重新落入范围，更新 header（修复 num_elements）
    if (count < LP_HDR_NUMELE_UNKNOWN) lpSetNumElements(lp, count);
    return count;
}
```

**Q2：backlen 为什么反向存储？**

`backlen` 存储在 entry 的末尾，反向遍历时从末尾往前读。如果正向存储（高位在前），从末尾读时需要先知道 backlen 有几个字节才能找到起始位置——这是鸡生蛋问题。

反向存储（低位在前，最高位为 1 表示还有后续字节）：从末尾往前读，遇到最高位为 0 的字节就停止，不需要预先知道长度。

**Q3：连锁更新的实际严重程度**

理论上 O(N²)，但实际中触发条件苛刻：
- 需要大量节点的大小恰好在 250~253 字节之间
- 实际数据很少满足这个条件
- Redis 7.0 已经用 listpack 替换了 ziplist，彻底消除了这个问题

**Q4：quicklist 的 LZF 压缩**

```c
// quicklist.c:211
// 当 compress > 0 时，两端各保留 compress 个节点不压缩
// 中间节点用 LZF 算法压缩（quicklistLZF 结构）
// 访问压缩节点时先解压，访问完后重新压缩（recompress 标记）
```

**Q5：listpack 和 ziplist API 相似的原因**

listpack 是 ziplist 的直接替代品，为了降低迁移成本，API 设计保持一致（`lpNew/lpFree/lpInsert/lpDelete/lpFind` 对应 `ziplistNew/ziplistPush/ziplistInsert/ziplistDelete/ziplistFind`）。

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
        [backlen] 1-5B
        backlen = encoding+data 的总长度
    }

    class listpackEntry {
        <<解码临时结构>>
        unsigned char *sval
        uint32_t slen
        long long lval
        sizeof = 24B
    }

    class ziplist {
        <<unsigned char *>>
        [0..3] zlbytes uint32
        [4..7] zltail uint32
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

    class zlentry {
        <<解码临时结构>>
        prevrawlensize uint
        prevrawlen uint
        lensize uint
        len uint
        headersize uint
        encoding uchar
        p uchar*
        sizeof = 32B
    }

    class quicklistNode {
        prev *quicklistNode
        next *quicklistNode
        entry *uchar ← 指向 listpack
        sz size_t
        count 16bit
        encoding 2bit RAW/LZF
        container 2bit PLAIN/PACKED
        sizeof = 32B
    }

    class quicklist {
        head *quicklistNode
        tail *quicklistNode
        count ulong 总元素数
        len ulong 节点数
        fill int 节点大小限制
        compress uint 压缩深度
        sizeof = 40B
    }

    listpack "1" *-- "N" listpack_entry : 包含
    listpack_entry ..> listpackEntry : 解码为
    ziplist "1" *-- "N" ziplist_entry : 包含
    ziplist_entry ..> zlentry : 解码为
    quicklist "1" *-- "N" quicklistNode : 双向链表
    quicklistNode --> listpack : entry 指向
    ziplist ..> listpack : 7.0 全面替换
```

```mermaid
flowchart LR
    subgraph "listpack entry 编码（从高位到低位）"
        A["0xxxxxxx\n7BIT_UINT\n0~127\n2B total"]
        B["10xxxxxx\n6BIT_STR\n≤63B\n1+len+1B"]
        C["110xxxxx\n13BIT_INT\n-4096~4095\n3B total"]
        D["1110xxxx\n12BIT_STR\n≤4095B\n2+len+1-2B"]
        E["11110000\n32BIT_STR\n≤4GB\n5+len+1-5B"]
        F["11110001\n16BIT_INT\n4B total"]
        G["11110010\n24BIT_INT\n5B total"]
        H["11110011\n32BIT_INT\n6B total"]
        I["11110100\n64BIT_INT\n10B total"]
        J["11111111\nLP_EOF\n结束标记"]
    end
```

---

## 总结

### 7.1 数据结构层面

| 对比项 | ziplist | listpack |
|--------|---------|----------|
| header 大小 | 10 字节（含 zltail）| 6 字节 |
| entry 前缀 | prevlen（1 或 5B）| 无前缀 |
| entry 后缀 | 无 | backlen（1~5B，自身长度）|
| 反向遍历 | 通过 prevlen | 通过 backlen |
| 连锁更新 | 存在（最坏 O(N²)）| 彻底消除 |
| 7.0 状态 | 逐步废弃 | 全面替换 |
| 最小大小 | 11 字节（10B header + 1B EOF）| 7 字节（6B header + 1B EOF）|

### 7.2 算法层面

| 操作 | listpack | ziplist |
|------|---------|---------|
| 创建 | O(1) | O(1) |
| 头/尾插入 | O(N)（memmove）| O(N)（memmove + 可能连锁更新）|
| 中间插入 | O(N)（memmove）| O(N²)（最坏，连锁更新）|
| 正向遍历 | O(1)/步 | O(1)/步 |
| 反向遍历 | O(1)/步（通过 backlen）| O(1)/步（通过 prevlen）|
| 随机访问 | O(N)（顺序扫描）| O(N)（顺序扫描）|
| 获取长度 | O(1)（num_elements < UINT16_MAX）| O(1)（zllen < UINT16_MAX）|

### 7.3 ✅ 已验证的关键结论

1. **List 在 Redis 7.0 中没有 listpack 编码**（始终是 quicklist）
2. **listpack header = 6 字节**，ziplist header = 10 字节
3. **Hash 的 listpack 阈值是 512 字段**（不是 128，面试常见陷阱）
4. **backlen 反向存储**：从末尾往前读，遇到最高位为 0 的字节停止
5. **连锁更新触发条件**：节点大小跨越 254 字节边界，实际中罕见但理论上 O(N²)

### 7.4 ✅ 大纲错误修正

| 错误内容 | 正确内容 | 来源 |
|---------|---------|------|
| List 元素数 ≤ 128 时用 listpack 编码 | Redis 7.0 的 List 始终用 quicklist 编码 | t_list.c 源码 + redis-cli 验证 |

---

*分析进度：第一轮✅ 第二轮✅ 第三轮✅ 第四轮（C程序+redis-cli验证）✅ 第五轮✅ — 全部完成*
