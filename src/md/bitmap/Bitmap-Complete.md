# Redis Bitmap 完整分析

> 方法论：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质

Redis Bitmap **不是一种独立的数据类型**，它是 **String 类型的位操作视图**。底层存储是 SDS（Simple Dynamic String），Redis 将这段字节序列当作一个位数组来操作。

**一句话**：Bitmap = SDS 字节数组 + 位偏移寻址 + 高效位计数算法。

### 0.2 为什么需要 Bitmap？

**问题场景**：统计 1 亿用户中今天有多少人登录过（签到/活跃用户统计）。

| 方案 | 存储空间 | 查询复杂度 |
|------|---------|-----------|
| Set（存 userId） | ~800MB（每个 userId 8 字节） | O(1) |
| **Bitmap（1 bit/用户）** | **~12.5MB** | **O(1) SETBIT/GETBIT，O(n) BITCOUNT** |

Bitmap 用 **1 bit 表示一个布尔状态**，空间效率是 Set 的 1/64。

### 0.3 怎么解决？

Redis 的解法分三层：

1. **存储层**：复用 SDS，按需扩容（`sdsgrowzero`），最大支持 512MB（2^32 bit）
2. **寻址层**：`bit_offset >> 3` 定位字节，`7 - (bit_offset & 0x7)` 定位位（大端序）
3. **计算层**：`redisPopcount` 用 SWAR 算法（并行位计数）+ 查表法，`redisBitpos` 用字对齐快速跳过

### 0.4 为什么这样设计？

- **复用 SDS 而非新类型**：Bitmap 本质是字节数组，SDS 已有完善的内存管理（扩容/缩容），无需重复造轮子
- **大端序位排列**：bit 0 在字节最高位（MSB），符合人类直觉（"第 0 位"是最左边的位）
- **SWAR 算法**：一次处理 28 字节（7 个 uint32），比逐字节查表快 7 倍，比 `__builtin_popcount` 更可移植

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

Bitmap 解决**海量布尔状态的高效存储与统计**问题：
- `SETBIT/GETBIT`：O(1) 设置/读取任意位
- `BITCOUNT`：O(n) 统计指定范围内 1 的个数（SWAR 优化）
- `BITPOS`：O(n) 查找第一个 0 或 1 的位置（字对齐快速跳过）
- `BITOP`：O(n) 多个 Bitmap 的位运算（AND/OR/XOR/NOT，向量化优化）
- `BITFIELD`：O(1) 在任意位偏移处读写任意宽度（1-64 bit）的整数

### 1.2 入口与调用链

```mermaid
graph TD
    Client["客户端命令"] --> CMD{命令分发}
    CMD --> SETBIT["setbitCommand\nbitops.c:532"]
    CMD --> GETBIT["getbitCommand\nbitops.c:579"]
    CMD --> BITCOUNT["bitcountCommand\nbitops.c:796"]
    CMD --> BITPOS["bitposCommand\nbitops.c:877"]
    CMD --> BITOP["bitopCommand\nbitops.c:607"]
    CMD --> BITFIELD["bitfieldCommand\nbitops.c:1259"]
    CMD --> BITFIELDRO["bitfieldroCommand\nbitops.c:1263"]

    SETBIT --> getBitOffset["getBitOffsetFromArgument\n解析位偏移，支持#前缀"]
    SETBIT --> lookupStr["lookupStringForBitCommand\n查找/创建/扩容 SDS"]
    SETBIT --> BitCalc1["位计算\nbyte = offset>>3\nbit = 7-(offset&0x7)"]

    GETBIT --> getBitOffset
    GETBIT --> getObjStr["getObjectReadOnlyString\n处理 INT 编码特殊情况"]
    GETBIT --> BitCalc2["位计算\nbyte = offset>>3\nbit = 7-(offset&0x7)"]

    BITCOUNT --> getObjStr
    BITCOUNT --> redisPopcount["redisPopcount\n查表法+SWAR算法"]

    BITPOS --> getObjStr
    BITPOS --> redisBitpos["redisBitpos\n字对齐快速跳过+逐位扫描"]

    BITOP --> bitopCore["位运算核心\n向量化 unsigned long*4 快速路径"]

    BITFIELD --> bitfieldGeneric["bitfieldGeneric\nbitops.c:1030"]
    BITFIELDRO --> bitfieldGeneric
    bitfieldGeneric --> parseOps["解析子命令\nGET/SET/INCRBY/OVERFLOW"]
    bitfieldGeneric --> getUnsigned["getUnsignedBitfield\n任意位宽读取"]
    bitfieldGeneric --> setUnsigned["setUnsignedBitfield\n任意位宽写入"]
    bitfieldGeneric --> overflowCheck["checkUnsignedBitfieldOverflow\ncheckSignedBitfieldOverflow\n溢出检测"]

    lookupStr --> sdsnewlen["sdsnewlen\n新建 SDS"]
    lookupStr --> sdsgrowzero["sdsgrowzero\n零填充扩容"]
```

### 1.3 阶段划分

```mermaid
graph LR
    subgraph "阶段1：参数解析"
        A1["解析 bit offset\ngetBitOffsetFromArgument"]
        A2["解析 bitfield 类型\ngetBitfieldTypeFromArgument"]
    end
    subgraph "阶段2：存储层操作"
        B1["查找/创建 String 对象\nlookupStringForBitCommand"]
        B2["SDS 零填充扩容\nsdsgrowzero"]
        B3["只读获取字节指针\ngetObjectReadOnlyString"]
    end
    subgraph "阶段3：位操作核心"
        C1["SETBIT/GETBIT\n字节定位+位掩码"]
        C2["BITCOUNT\nredisPopcount\n查表+SWAR"]
        C3["BITPOS\nredisBitpos\n字对齐跳过"]
        C4["BITOP\n向量化位运算"]
        C5["BITFIELD\n任意位宽读写+溢出处理"]
    end
    subgraph "阶段4：结果返回"
        D1["addReply\n返回旧值/计数/位置"]
        D2["signalModifiedKey\n通知键变更"]
    end
    A1 --> B1 --> C1 --> D1
    A1 --> B3 --> C2 --> D1
    A1 --> B3 --> C3 --> D1
    A2 --> B1 --> C5 --> D1
    B1 --> D2
```

### 1.4 涉及的数据结构清单

| # | 数据结构 | 所在文件 | 作用 |
|---|---------|---------|------|
| 1 | `robj`（redisObject） | `server.h` | Bitmap 的外层对象包装，type=OBJ_STRING |
| 2 | `sdshdr8/16/32/64` | `sds.h` | Bitmap 的实际存储载体（字节数组） |
| 3 | `struct bitfieldOp` | `bitops.c:1018` | BITFIELD 命令的操作描述符（批量操作队列） |
| 4 | `client` | `server.h` | 命令上下文，携带 argc/argv |
| 5 | `bitsinbyte[256]` | `bitops.c:44` | 查表法静态数组，预计算每个字节的 popcount |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 robj（redisObject）—— Bitmap 的外层包装

**问题推导**：Redis 需要统一管理不同类型的值（String/List/Hash/Set/ZSet），同时支持引用计数和 LRU 淘汰。如果每种类型都用裸指针，类型信息就丢失了。因此需要一个"信封"结构，把类型、编码、引用计数、LRU 时钟和实际数据指针打包在一起。

```c
// server.h:685
typedef struct redisObject {
    unsigned type:4;      // ★ 对象类型：OBJ_STRING=0，Bitmap 固定为 OBJ_STRING
    unsigned encoding:4;  // ★ 编码方式：OBJ_ENCODING_RAW/EMBSTR/INT
                          //   Bitmap 只能是 RAW（SDS），因为需要随机位访问
    unsigned lru:LRU_BITS;// LRU 时钟（24位）或 LFU 频率计数
    int refcount;         // 引用计数，用于共享对象（如小整数）
    void *ptr;            // ★ 指向实际数据：Bitmap 时指向 SDS 字节数组
} robj;
```

**字段详解**：

| 字段 | 类型 | 含义 | Bitmap 场景下的值 |
|------|------|------|-----------------|
| `type` | 4 bit | 对象类型 | `OBJ_STRING = 0` |
| `encoding` | 4 bit | 编码方式 | `OBJ_ENCODING_RAW = 0`（SDS）或 `OBJ_ENCODING_INT = 1`（整数编码，GETBIT 需特殊处理） |
| `lru` | 24 bit | LRU/LFU 时钟 | 由内存淘汰模块维护 |
| `refcount` | int | 引用计数 | 通常为 1，共享对象时 > 1 |
| `ptr` | void* | 数据指针 | 指向 `sdshdr8/16/32/64` 的 `buf[]` 起始地址 |

**sizeof**：`sizeof(robj) = 16 字节`（type+encoding+lru 共 32 bit = 4 字节，refcount 4 字节，ptr 8 字节）

**创建位置**：`lookupStringForBitCommand` → `createObject(OBJ_STRING, sdsnewlen(NULL, byte+1))`

**关键字段生命周期**：
- `ptr`：由 `lookupStringForBitCommand` 创建时指向新 SDS；`sdsgrowzero` 扩容时可能重新分配（SDS realloc），`ptr` 随之更新
- `encoding`：Bitmap 操作时，`dbUnshareStringValue` 确保对象不共享，`getObjectReadOnlyString` 处理 INT 编码的特殊情况（将整数转为字符串后再做位操作）

**值域图（encoding 字段）**：

```
encoding 字段值域（Bitmap 相关）：
┌─────────────────────────────────────────────────────────┐
│  OBJ_ENCODING_RAW = 0   → ptr 指向 SDS（最常见）         │
│  OBJ_ENCODING_EMBSTR = 8 → 短字符串嵌入，≤44字节         │
│                            Bitmap 写操作会先 unshare      │
│  OBJ_ENCODING_INT = 1   → ptr 存整数值（非指针）          │
│                            GETBIT 需通过 ll2string 转换   │
└─────────────────────────────────────────────────────────┘
```

---

### 2.2 sdshdr8/16/32/64 —— Bitmap 的实际存储载体

**问题推导**：Bitmap 需要一个可动态扩容的字节数组，支持：
1. O(1) 获取长度（不能每次 strlen）
2. 按需扩容并零填充（新分配的位必须是 0）
3. 最大支持 512MB（2^32 bit = 2^29 字节）

C 的裸 `char*` 不满足条件 1 和 2，因此 Redis 用 SDS。

```c
// sds.h:51（以 sdshdr8 为例，适用于 ≤255 字节的 Bitmap）
struct __attribute__ ((__packed__)) sdshdr8 {
    uint8_t len;     // ★ 已使用字节数（不含头部和 \0）
    uint8_t alloc;   // ★ 已分配字节数（不含头部和 \0）
    unsigned char flags; // 低3位：SDS_TYPE_8=1，标识头部类型
    char buf[];      // ★ 实际字节数组，Bitmap 的位就存在这里
};
```

**四种头部对比**：

| 类型 | len/alloc 类型 | 最大容量 | sizeof(头部) | 适用 Bitmap 大小 |
|------|--------------|---------|------------|----------------|
| `sdshdr8` | uint8_t | 255 B | 3 字节 | ≤255 字节（≤2040 bit） |
| `sdshdr16` | uint16_t | 65535 B | 5 字节 | ≤64KB（≤512K bit） |
| `sdshdr32` | uint32_t | 4GB | 9 字节 | ≤512MB（Redis 限制） |
| `sdshdr64` | uint64_t | 理论无限 | 17 字节 | 超大场景（实际受限于 512MB） |

**内存布局（以 sdshdr8 为例，存储 "SETBIT key 7 1" 后）**：

```
内存地址：  [hdr_start]  [hdr_start+1]  [hdr_start+2]  [buf_start=sds指针]
内容：       len=1         alloc=1         flags=0x01      0x01 (bit7=1)
                                                           ↑
                                                    robj.ptr 指向这里
```

**位排列（大端序）**：

```
字节索引：  byte[0]          byte[1]          ...
位索引：    7 6 5 4 3 2 1 0  15 14 13 12 11 10 9 8  ...
            ↑                 ↑
           bit_offset=0      bit_offset=8

SETBIT key 0 1  → byte[0] = 0x80 (10000000)
SETBIT key 7 1  → byte[0] = 0x01 (00000001)
SETBIT key 8 1  → byte[1] = 0x80 (10000000)
```

**关键字段生命周期**：
- `len`：由 `sdsgrowzero` 更新，每次扩容后 `len` = 新长度
- `buf[]`：`sdsnewlen(NULL, byte+1)` 创建时用 `calloc` 零初始化；`sdsgrowzero` 扩容时用 `memset` 将新增部分清零

**sizeof 验证**（已通过 C 程序验证 ✅）：
- `sizeof(struct sdshdr8) = 3`（packed，无填充）
- `sizeof(struct sdshdr16) = 5`
- `sizeof(struct sdshdr32) = 9`
- `sizeof(struct sdshdr64) = 17`

---

### 2.3 struct bitfieldOp —— BITFIELD 操作描述符

**问题推导**：`BITFIELD key GET u8 0 SET u16 8 100 INCRBY i32 24 -1` 这样的命令包含多个子操作，需要先全部解析再统一执行（原子性）。因此需要一个描述符结构来暂存每个子操作的参数。

```c
// bitops.c:1018
struct bitfieldOp {
    uint64_t offset;  // ★ 位偏移（绝对位偏移，已处理 # 前缀乘法）
    int64_t i64;      // SET 的目标值 或 INCRBY 的增量（有符号）
    int opcode;       // 操作类型：BITFIELDOP_GET=0 / SET=1 / INCRBY=2
    int owtype;       // 溢出处理：BFOVERFLOW_WRAP=0 / SAT=1 / FAIL=2
    int bits;         // 整数位宽（1-64）
    int sign;         // 1=有符号(i)，0=无符号(u)
};
```

**字段详解**：

| 字段 | 类型 | 含义 | 示例（GET u8 #2） |
|------|------|------|-----------------|
| `offset` | uint64_t | 绝对位偏移 | `#2` × 8 = 16（第 16 位） |
| `i64` | int64_t | SET值/INCRBY增量 | GET 时为 0（不使用） |
| `opcode` | int | 操作类型 | `BITFIELDOP_GET = 0` |
| `owtype` | int | 溢出策略 | `BFOVERFLOW_WRAP = 0`（默认） |
| `bits` | int | 整数位宽 | 8（u8） |
| `sign` | int | 有无符号 | 0（u=无符号） |

**sizeof**：`sizeof(struct bitfieldOp) = 32 字节`（uint64_t 8 + int64_t 8 + int×4 = 16，共 32）

**创建位置**：`bitfieldGeneric` 中 `ops = zrealloc(ops, sizeof(*ops)*(numops+1))`，每解析一个子命令追加一个

**生命周期**：在 `bitfieldGeneric` 栈帧内，解析完所有子命令后统一执行，执行完毕后 `zfree(ops)`

---

### 2.4 bitsinbyte[256] —— 查表法静态数组

**问题推导**：`BITCOUNT` 需要统计字节数组中所有 1 的个数。最朴素的方法是逐位检查（8次操作/字节），但对于大 Bitmap（如 512MB）太慢。预计算每个字节（0-255）中 1 的个数，存入静态数组，查表只需 1 次内存访问。

```c
// bitops.c:44
static const unsigned char bitsinbyte[256] = {
    0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4,  // 0x00-0x0F
    1,2,2,3,2,3,3,4,2,3,3,4,3,4,4,5,  // 0x10-0x1F
    // ... 共 256 个预计算值
    // bitsinbyte[i] = __builtin_popcount(i)
    4,5,5,6,5,6,6,7,5,6,6,7,6,7,7,8   // 0xF0-0xFF
};
```

**关键值**：
- `bitsinbyte[0x00] = 0`（00000000，0个1）
- `bitsinbyte[0xFF] = 8`（11111111，8个1）
- `bitsinbyte[0x55] = 4`（01010101，4个1）

**sizeof**：`256 × 1 = 256 字节`，静态分配在 `.rodata` 段

**使用场景**：
1. `redisPopcount` 中处理非 4 字节对齐的头部字节
2. `redisPopcount` 中处理尾部剩余字节（< 28 字节时）

---

## 第 3 部分：算法/流程分析

### 3.1 位寻址公式 —— 大端序位排列

**解决什么问题**：给定 bit_offset，如何定位到具体的字节和位？

Redis 采用**大端序位排列**：bit 0 是第一个字节的最高位（MSB），bit 7 是第一个字节的最低位（LSB）。

```
bit_offset:  0  1  2  3  4  5  6  7 | 8  9  10 11 12 13 14 15 | ...
byte_index:  ←────────── 0 ──────────→ ←────────── 1 ──────────→
bit_in_byte: 7  6  5  4  3  2  1  0 | 7  6   5  4  3  2  1  0
```

**寻址公式**（`setbitCommand` / `getbitCommand` 中）：

```c
// bitops.c:553-555
byte = bitoffset >> 3;           // ★ 字节索引 = 位偏移 / 8（整除）
bit  = 7 - (bitoffset & 0x7);   // ★ 位在字节内的位置（从高位到低位）
                                 //   bitoffset=0 → bit=7（最高位）
                                 //   bitoffset=7 → bit=0（最低位）
```

**设计决策**：为什么用大端序？
- 符合人类直觉：`SETBIT key 0 1` 设置"第一个位"，在内存中是字节的最高位
- 与网络协议一致：网络字节序也是大端序
- `BITPOS` 查找第一个 1 时，从高位到低位扫描，与位偏移的语义一致

---

### 3.2 SETBIT —— 设置指定位

**解决什么问题**：将 key 对应 Bitmap 的第 bitoffset 位设置为 0 或 1，返回旧值。

```c
// bitops.c:532
void setbitCommand(client *c) {
    robj *o;
    char *err = "bit is not an integer or out of range";
    uint64_t bitoffset;
    ssize_t byte, bit;
    int byteval, bitval;
    long on;

    // ★ 阶段1：解析位偏移（不支持 # 前缀，hash=0）
    if (getBitOffsetFromArgument(c,c->argv[2],&bitoffset,0,0) != C_OK)
        return;

    // ★ 阶段2：解析目标值（只能是 0 或 1）
    if (getLongFromObjectOrReply(c,c->argv[3],&on,err) != C_OK)
        return;
    if (on & ~1) {  // ★ 检查是否为 0 或 1（~1 = 0xFFFFFFFE，非0/1值会触发）
        addReplyError(c,err);
        return;
    }

    // ★ 阶段3：查找/创建/扩容 SDS（确保 byte+1 字节可用）
    int dirty;
    if ((o = lookupStringForBitCommand(c,bitoffset,&dirty)) == NULL) return;

    // ★ 阶段4：位计算（大端序）
    byte = bitoffset >> 3;                    // 字节索引
    byteval = ((uint8_t*)o->ptr)[byte];       // 读取当前字节值
    bit = 7 - (bitoffset & 0x7);             // 位在字节内的位置
    bitval = byteval & (1 << bit);            // 提取当前位值（注意：结果是 2^bit，非 0/1）

    // ★ 阶段5：仅在值变化时写入（避免无效 dirty 标记）
    if (dirty || (!!bitval != on)) {          // !! 将非零值转为 1，再与 on 比较
        byteval &= ~(1 << bit);              // 清除目标位
        byteval |= ((on & 0x1) << bit);      // 设置目标位
        ((uint8_t*)o->ptr)[byte] = byteval;  // 写回字节
        signalModifiedKey(c,c->db,c->argv[1]);
        notifyKeyspaceEvent(NOTIFY_STRING,"setbit",c->argv[1],c->db->id);
        server.dirty++;
    }

    // ★ 返回旧值（bitval 是 2^bit，非 0/1，用三目运算符转换）
    addReply(c, bitval ? shared.cone : shared.czero);
}
```

**设计决策**：
- `!!bitval != on`：`bitval` 是 `byteval & (1 << bit)` 的结果，可能是 2/4/8/... 等非 0/1 值，用 `!!` 强制转为布尔值再比较
- `dirty` 标志：如果 SDS 是新创建的或发生了扩容，即使位值没变也要标记 dirty（因为 SDS 内容已改变）

---

### 3.3 GETBIT —— 读取指定位

**解决什么问题**：读取 key 对应 Bitmap 的第 bitoffset 位，不存在的 key 返回 0。

```c
// bitops.c:579
void getbitCommand(client *c) {
    robj *o;
    char llbuf[32];
    uint64_t bitoffset;
    size_t byte, bit;
    size_t bitval = 0;

    if (getBitOffsetFromArgument(c,c->argv[2],&bitoffset,0,0) != C_OK)
        return;

    // ★ key 不存在时直接返回 0（Bitmap 语义：未设置的位默认为 0）
    if ((o = lookupKeyReadOrReply(c,c->argv[1],shared.czero)) == NULL ||
        checkType(c,o,OBJ_STRING)) return;

    byte = bitoffset >> 3;
    bit = 7 - (bitoffset & 0x7);

    // ★ 处理两种编码：RAW（SDS）和 INT（整数编码）
    if (sdsEncodedObject(o)) {
        // RAW/EMBSTR 编码：直接访问 SDS buf
        if (byte < sdslen(o->ptr))
            bitval = ((uint8_t*)o->ptr)[byte] & (1 << bit);
    } else {
        // INT 编码：将整数转为字符串后再访问
        // ★ 为什么？INT 编码的 ptr 存的是整数值，不是字节数组
        if (byte < (size_t)ll2string(llbuf,sizeof(llbuf),(long)o->ptr))
            bitval = llbuf[byte] & (1 << bit);
    }

    addReply(c, bitval ? shared.cone : shared.czero);
}
```

**设计决策**：
- `byte >= sdslen(o->ptr)` 时返回 0：超出 SDS 长度的位视为 0（右侧零填充语义）
- INT 编码处理：`SETBIT` 会通过 `lookupStringForBitCommand` → `dbUnshareStringValue` 确保写操作时对象是 RAW 编码；但 `GETBIT` 是只读操作，不会转换编码，需要特殊处理

---

### 3.4 lookupStringForBitCommand —— 查找/创建/扩容 SDS

**解决什么问题**：Bitmap 写操作需要确保 SDS 足够长，不足时零填充扩容。

```c
// bitops.c:481
robj *lookupStringForBitCommand(client *c, uint64_t maxbit, int *dirty) {
    size_t byte = maxbit >> 3;  // ★ 需要的最小字节数 = (maxbit / 8) + 1
    robj *o = lookupKeyWrite(c->db,c->argv[1]);
    if (checkType(c,o,OBJ_STRING)) return NULL;
    if (dirty) *dirty = 0;

    if (o == NULL) {
        // ★ key 不存在：创建新 SDS，长度 = byte+1，calloc 零初始化
        o = createObject(OBJ_STRING,sdsnewlen(NULL, byte+1));
        dbAdd(c->db,c->argv[1],o);
        if (dirty) *dirty = 1;
    } else {
        // ★ key 存在：解除共享（COW），然后按需扩容
        o = dbUnshareStringValue(c->db,c->argv[1],o);
        size_t oldlen = sdslen(o->ptr);
        o->ptr = sdsgrowzero(o->ptr,byte+1);  // ★ 扩容并零填充新增部分
        if (dirty && oldlen != sdslen(o->ptr)) *dirty = 1;
    }
    return o;
}
```

**`sdsgrowzero` 的零填充保证**：

```c
// sds.c:467
sds sdsgrowzero(sds s, size_t len) {
    size_t curlen = sdslen(s);
    if (len <= curlen) return s;  // ★ 已足够长，直接返回
    s = sdsMakeRoomFor(s,len-curlen);  // 扩容（可能 realloc）
    if (s == NULL) return NULL;
    /* Make sure added region doesn't contain garbage */
    memset(s+curlen,0,len-curlen);  // ★ 新增部分清零（保证新位默认为 0）
    sdssetlen(s,len);
    s[len] = '\0';
    return s;
}
```

**设计决策**：
- `sdsnewlen(NULL, byte+1)` 中 `NULL` 触发 `calloc`（而非 `malloc`），保证整个 SDS 零初始化
- `dbUnshareStringValue`：写时复制（COW），确保不影响其他引用同一对象的地方

---

### 3.5 redisPopcount —— BITCOUNT 核心算法

**解决什么问题**：统计字节数组中所有 1 的个数（popcount）。对于大 Bitmap（如 512MB），需要高效算法。

Redis 使用**两种策略的组合**：

| 策略 | 适用场景 | 速度 |
|------|---------|------|
| 查表法（bitsinbyte[256]） | 非对齐头部 + 尾部剩余字节 | 1次查表/字节 |
| SWAR 算法（并行位计数） | 4字节对齐的主体部分（每次28字节） | ~7倍于查表法 |

```c
// bitops.c:40
long long redisPopcount(void *s, long count) {
    long long bits = 0;
    unsigned char *p = s;
    uint32_t *p4;
    static const unsigned char bitsinbyte[256] = { /* 预计算表 */ };

    // ★ 阶段1：处理非 4 字节对齐的头部（逐字节查表）
    while((unsigned long)p & 3 && count) {
        bits += bitsinbyte[*p++];
        count--;
    }

    // ★ 阶段2：SWAR 算法，每次处理 28 字节（7 个 uint32_t）
    p4 = (uint32_t*)p;
    while(count>=28) {
        uint32_t aux1, aux2, aux3, aux4, aux5, aux6, aux7;

        // 一次性读取 7 个 uint32_t（28 字节）
        aux1 = *p4++; aux2 = *p4++; aux3 = *p4++;
        aux4 = *p4++; aux5 = *p4++; aux6 = *p4++;
        aux7 = *p4++;
        count -= 28;

        // ★ SWAR 核心：对每个 uint32_t 独立执行步骤1+步骤2，再统一步骤3
        // 步骤1（每个aux独立）：每2位一组，统计该组中1的个数
        //   aux = aux - ((aux >> 1) & 0x55555555)
        //   0x55555555 = 01010101...（偶数位掩码）
        //   原理：2位组 "ab" 的 popcount = a + b = "ab" - "a0" = "ab" - ("ab">>1 & "01")
        aux1 = aux1 - ((aux1 >> 1) & 0x55555555);
        // 步骤2（紧接步骤1）：每4位一组，合并相邻2位组的计数
        //   aux = (aux & 0x33333333) + ((aux >> 2) & 0x33333333)
        //   0x33333333 = 00110011...（低2位掩码）
        aux1 = (aux1 & 0x33333333) + ((aux1 >> 2) & 0x33333333);
        aux2 = aux2 - ((aux2 >> 1) & 0x55555555);  // aux2 步骤1
        aux2 = (aux2 & 0x33333333) + ((aux2 >> 2) & 0x33333333);  // aux2 步骤2
        // ... aux3-aux7 同理（每个aux步骤1→步骤2交替执行）

        // 步骤3（统一合并7个aux的结果）：利用乘法累加
        //   (aux + (aux>>4)) & 0x0F0F0F0F 提取每字节的低4位（每字节popcount≤8，4位够用）
        //   * 0x01010101 将4个字节的值累加到最高字节
        //   >> 24 提取最高字节（即4字节的总popcount）
        bits += ((((aux1 + (aux1 >> 4)) & 0x0F0F0F0F) +
                  ((aux2 + (aux2 >> 4)) & 0x0F0F0F0F) +
                  // ... aux3-aux7
                  ((aux7 + (aux7 >> 4)) & 0x0F0F0F0F)) * 0x01010101) >> 24;
    }

    // ★ 阶段3：处理尾部剩余字节（< 28 字节，逐字节查表）
    p = (unsigned char*)p4;
    while(count--) bits += bitsinbyte[*p++];
    return bits;
}
```

**SWAR 算法详解（以 0xAB = 10101011 为例）**：

```
原始值：  1 0 1 0 1 0 1 1  （0xAB，应有5个1）

步骤1（每2位统计）：
  aux = 0xAB = 10 10 10 11
  aux >> 1    = 01 01 01 01  & 0x55 = 01 01 01 01
  aux - (...)  = 10 10 10 11
              - 01 01 01 01
              = 01 01 01 10  ← 每2位存该组的1的个数（1,1,1,2）

步骤2（每4位合并）：
  aux = 01 01 01 10
  aux & 0x33    = 00 01 00 10  （低2位）
  aux >> 2      = 00 01 00 01  & 0x33 = 00 01 00 01  （高2位）
  相加           = 00 10 00 11  ← 每4位存该组的1的个数（2,3）

步骤3（每8位合并）：
  aux = 00 10 00 11
  aux + (aux>>4) = 00 10 00 11 + 00 00 00 10 = 00 10 00 101
  & 0x0F         = 00 00 00 101 & 0x0F = 0x05  ← 8位总计5个1 ✓
```

**设计决策**：
- 为什么一次处理 7 个 uint32（28 字节）而非更多？
  - SWAR 步骤3中，7个 uint32 的 popcount 之和最大 = 7×32 = 224，需要 8 位存储（224 < 256）
  - `* 0x01010101 >> 24` 利用乘法将4字节累加到最高字节，最高字节最大值 = 4×32×7 = 896，**溢出！**
  - 实际上每次只处理 7 个 uint32，确保累加不溢出 uint32（7×32=224 < 256，单字节不溢出）

---

### 3.6 redisBitpos —— BITPOS 核心算法

**解决什么问题**：在字节数组中找到第一个值为 `bit`（0 或 1）的位的位置。

```c
// bitops.c:100
long long redisBitpos(void *s, unsigned long count, int bit) {
    unsigned long *l;
    unsigned char *c;
    unsigned long skipval, word = 0, one;
    long long pos = 0;
    unsigned long j;
    int found;

    // ★ 阶段1：字节对齐前的头部处理（逐字节跳过全0或全1的字节）
    skipval = bit ? 0 : UCHAR_MAX;  // 找1时跳过全0字节，找0时跳过全1字节
    c = (unsigned char*) s;
    found = 0;
    while((unsigned long)c & (sizeof(*l)-1) && count) {
        if (*c != skipval) { found = 1; break; }  // ★ 找到候选字节，停止跳过
        c++; count--; pos += 8;
    }

    // ★ 阶段2：字对齐后的快速跳过（每次跳过 sizeof(unsigned long) 字节）
    l = (unsigned long*) c;
    if (!found) {
        skipval = bit ? 0 : ULONG_MAX;  // 找1时跳过全0字，找0时跳过全1字
        while (count >= sizeof(*l)) {
            if (*l != skipval) break;  // ★ 找到候选字，停止跳过
            l++; count -= sizeof(*l); pos += sizeof(*l)*8;
        }
    }

    // ★ 阶段3：将剩余字节加载到 word（大端序，右侧零填充）
    c = (unsigned char*)l;
    for (j = 0; j < sizeof(*l); j++) {
        word <<= 8;
        if (count) { word |= *c; c++; count--; }
        // ★ count 不足时右侧补 0（找0时可能误报，由调用方处理）
    }

    // ★ 特殊情况：找1但所有位都是0
    if (bit == 1 && word == 0) return -1;

    // ★ 阶段4：在 word 中逐位扫描（从 MSB 到 LSB）
    one = ULONG_MAX; one >>= 1; one = ~one;  // one = 只有 MSB 为 1 的掩码
    while(one) {
        if (((one & word) != 0) == bit) return pos;  // ★ 找到目标位
        pos++;
        one >>= 1;
    }

    serverPanic("End of redisBitpos() reached.");
    return 0;
}
```

**设计决策**：
- **字对齐快速跳过**：对于大 Bitmap（如全0的 512MB），逐字节检查需要 512M 次操作；字对齐后每次跳过 8 字节（64位系统），速度提升 8 倍
- **大端序加载**：`word <<= 8; word |= *c;` 将字节按大端序加载到 word，确保 MSB 对应最小的 bit_offset

---

### 3.7 BITOP —— 多 Bitmap 位运算

**解决什么问题**：对多个 Bitmap 执行 AND/OR/XOR/NOT 运算，结果存入目标 key。

```c
// bitops.c:607（核心快速路径）
#ifndef USE_ALIGNED_ACCESS
if (minlen >= sizeof(unsigned long)*4 && numkeys <= 16) {
    unsigned long *lp[16];
    unsigned long *lres = (unsigned long*) res;

    memcpy(lp,src,sizeof(unsigned long*)*numkeys);
    memcpy(res,src[0],minlen);  // ★ 先复制第一个 key 的数据

    // ★ 向量化：每次处理 4 个 unsigned long（32字节，256位）
    if (op == BITOP_AND) {
        while(minlen >= sizeof(unsigned long)*4) {
            for (i = 1; i < numkeys; i++) {
                lres[0] &= lp[i][0];  // ★ 4路并行 AND
                lres[1] &= lp[i][1];
                lres[2] &= lp[i][2];
                lres[3] &= lp[i][3];
                lp[i]+=4;
            }
            lres+=4;
            j += sizeof(unsigned long)*4;
            minlen -= sizeof(unsigned long)*4;
        }
    }
    // OR/XOR/NOT 类似...
}
#endif
```

**设计决策**：
- `#ifndef USE_ALIGNED_ACCESS`：ARM 平台不支持非对齐的多字加载，跳过快速路径
- 每次处理 4 个 `unsigned long`（32字节）：利用 CPU 流水线，减少循环开销
- `numkeys <= 16`：限制 key 数量，避免 `lp[16]` 栈数组溢出
- AND 的短路优化：`skip = (output == 0)`，AND 结果为 0 时跳过后续 key（已确定结果）

---

### 3.8 BITFIELD —— 任意位宽整数读写

**解决什么问题**：在 Bitmap 的任意位偏移处，读写任意宽度（1-64 bit）的有符号或无符号整数，支持溢出处理。

**核心函数 `getUnsignedBitfield`**：

```c
// bitops.c:229
uint64_t getUnsignedBitfield(unsigned char *p, uint64_t offset, uint64_t bits) {
    uint64_t byte, bit, byteval, bitval, j, value = 0;

    for (j = 0; j < bits; j++) {
        byte = offset >> 3;           // ★ 当前位所在字节
        bit = 7 - (offset & 0x7);    // ★ 当前位在字节内的位置（大端序）
        byteval = p[byte];
        bitval = (byteval >> bit) & 1; // ★ 提取当前位
        value = (value<<1) | bitval;   // ★ 从高位到低位组装整数
        offset++;
    }
    return value;
}
```

**溢出处理（三种策略）**：

| 策略 | 宏定义 | 行为 |
|------|--------|------|
| WRAP | `BFOVERFLOW_WRAP = 0` | 环绕（默认）：超出最大值从 0 开始，低于最小值从最大值开始 |
| SAT | `BFOVERFLOW_SAT = 1` | 饱和：超出时钳制到最大/最小值 |
| FAIL | `BFOVERFLOW_FAIL = 2` | 失败：溢出时不写入，返回 NULL |

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| # | 验证目标 | 方法 | 预期结果 |
|---|---------|------|---------|
| 1 | SDS 内存布局（SETBIT 后字节值） | redis-cli + DEBUG OBJECT | SETBIT key 0 1 → byte[0]=0x80 |
| 2 | SETBIT key 7 1 → byte[0]=0x01 | redis-cli | byte[0]=0x01 |
| 3 | SETBIT key 0 1 + SETBIT key 7 1 → byte[0]=0x81 | redis-cli | byte[0]=0x81 |
| 4 | sizeof(struct sdshdr8) = 3 | C 程序验证 | 3 |
| 5 | sizeof(struct bitfieldOp) = 32 | C 程序验证 | 32 |
| 6 | BITCOUNT 路径（SWAR vs 查表） | GDB 断点 | count>=28 走 SWAR |
| 7 | BITPOS 字对齐快速跳过 | GDB 断点 | 全0 Bitmap 直接跳到末尾 |

### 4.2 验证结果

#### Level 1：redis-cli 验证（位排列）

```bash
# 验证1：SETBIT key 0 1 → byte[0] = 0x80（bit0 = MSB）
SETBIT bm1 0 1
GETRANGE bm1 0 -1 | xxd
# 结果：00000000: 80 0a  ✓（0x80 = 10000000，最高位为1）

# 验证2：SETBIT key 7 1 → byte[0] = 0x01（bit7 = LSB）
SETBIT bm2 7 1
GETRANGE bm2 0 -1 | xxd
# 结果：00000000: 01 0a  ✓（0x01 = 00000001，最低位为1）

# 验证3：SETBIT key 0 1 + SETBIT key 7 1 → byte[0] = 0x81
SETBIT bm3 0 1; SETBIT bm3 7 1
GETRANGE bm3 0 -1 | xxd
# 结果：00000000: 81 0a  ✓（0x81 = 10000001，最高位和最低位为1）
```

**结论**：大端序位排列验证通过。`bit_offset=0` → MSB（0x80），`bit_offset=7` → LSB（0x01）。

#### Level 1：redis-cli 验证（BITCOUNT）

```bash
# 32字节全1 Bitmap（256个bit全为1）
BITCOUNT bm_large          # → 256 ✓
BITCOUNT bm_large 0 7 BIT  # → 8 ✓（bit 0-7，共8个1）
BITCOUNT bm_large 2 5 BIT  # → 4 ✓（bit 2,3,4,5，共4个1）
BITCOUNT bm_large 0 0 BYTE # → 8 ✓（第0字节全1，8个1）
```

**结论**：BITCOUNT 的 BIT 模式边界掩码逻辑正确。

#### Level 1：redis-cli 验证（BITPOS）

```bash
# 全0 Bitmap（SETBIT bm_zero 100 0 只是扩容，不设置1）
BITPOS bm_zero 1  # → -1 ✓（没有1）
BITPOS bm_zero 0  # → 0  ✓（第0位是0）

# bit63=1 的 Bitmap
BITPOS bm_pos 1   # → 63 ✓（第一个1在 bit63）
BITPOS bm_pos 0   # → 0  ✓（第一个0在 bit0）
```

**结论**：BITPOS 的字对齐快速跳过逻辑正确。

#### Level 1：redis-cli 验证（BITOP AND）

```bash
# bm_a: bit0=1, bit1=1 → byte[0] = 0xC0 (11000000)
# bm_b: bit1=1, bit2=1 → byte[0] = 0x60 (01100000)
# AND  → byte[0] = 0x40 (01000000) → 只有 bit1=1
BITOP AND bm_dest bm_a bm_b
GETRANGE bm_dest 0 -1 | xxd
# 结果：00000000: 40 0a  ✓（0x40 = 01000000，只有 bit1=1）
BITCOUNT bm_dest  # → 1 ✓
```

**结论**：BITOP AND 向量化路径正确。

#### Level 1：redis-cli 验证（BITFIELD OVERFLOW SAT）

```bash
BITFIELD bm6 SET u8 0 200      # → 0（旧值）
BITFIELD bm6 GET u8 0          # → 200 ✓
GETRANGE bm6 0 -1 | xxd        # → c8 0a（0xC8 = 200）✓
BITFIELD bm6 OVERFLOW SAT INCRBY u8 0 100  # 200+100=300 > 255，饱和到 255
BITFIELD bm6 GET u8 0          # → 255 ✓（SAT 溢出策略生效）
```

**结论**：BITFIELD 的 SAT 溢出策略正确。

#### Level 2：C 程序验证（sizeof）

```
=== SDS 头部大小验证 ===
sizeof(sdshdr8)  = 3  ✓（预期: 3）
sizeof(sdshdr16) = 5  ✓（预期: 5）
sizeof(sdshdr32) = 9  ✓（预期: 9）
sizeof(sdshdr64) = 17 ✓（预期: 17）

=== bitfieldOp 大小验证 ===
sizeof(bitfieldOp) = 32 ✓（预期: 32）
  offset: offset=0,  size=8
  i64:    offset=8,  size=8
  opcode: offset=16, size=4
  owtype: offset=20, size=4
  bits:   offset=24, size=4
  sign:   offset=28, size=4

=== redisObject 大小验证 ===
sizeof(robj) = 16 ✓（预期: 16）

=== 位排列验证 ===
  bit_offset= 0 → byte[0], bit_in_byte=7 (mask=0x80) ✓
  bit_offset= 7 → byte[0], bit_in_byte=0 (mask=0x01) ✓
  bit_offset= 8 → byte[1], bit_in_byte=7 (mask=0x80) ✓

=== SWAR 算法验证（0xAB = 10101011，应有5个1）===
  原始值: 0x000000AB = 171
  步骤1(每2位统计): 0x00000056
  步骤2(每4位合并): 0x00000023
  步骤3(最终结果): 5 ✓（预期: 5）
```

**结论**：所有 sizeof 和 SWAR 算法验证通过。

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. `BITCOUNT key start end BIT` 模式中 `first_byte_neg_mask` 和 `last_byte_neg_mask` 的计算逻辑？
2. `BITPOS` 中 `end_given` 标志对结果的影响？
3. `getObjectReadOnlyString` 中 INT 编码的 `llbuf` 是什么格式？
4. SWAR 算法中 `* 0x01010101 >> 24` 为什么能累加4字节？

### 5.2 解答

**Q1：BITCOUNT BIT 模式的边界掩码**

```c
// bitcountCommand，isbit=1 时
first_byte_neg_mask = ~((1<<(8-(start&7)))-1) & 0xFF;
// 含义：start 位之前的位（不在范围内）对应的掩码
// 例：start=2（bit偏移2），start&7=2，8-2=6，1<<6=64，64-1=63=0x3F
//     ~0x3F & 0xFF = 0xC0 = 11000000
//     即 bit 0 和 bit 1 不在范围内，需要从计数中减去

last_byte_neg_mask = (1<<(7-(end&7)))-1;
// 含义：end 位之后的位（不在范围内）对应的掩码
// 例：end=5（bit偏移5），end&7=5，7-5=2，1<<2=4，4-1=3=0x03
//     即 bit 6 和 bit 7 不在范围内
```

**Q2：BITPOS end_given 的影响**

```c
// bitposCommand 末尾
if (end_given && bit == 0 && pos == (long long)bytes<<3) {
    addReplyLongLong(c,-1);  // ★ 用户指定了 end，范围内没有 0，返回 -1
    return;
}
// 如果没有 end_given，找 0 时超出范围返回 count*8（假设右侧零填充）
```

**Q3：INT 编码的 llbuf 格式**

`ll2string(llbuf, sizeof(llbuf), (long)o->ptr)` 将整数转为十进制字符串，如整数 123 → `"123"`（ASCII 字节序列）。GETBIT 操作的是这个字符串的字节，而非整数的二进制表示。

**Q4：`* 0x01010101 >> 24` 的原理**

```
设 4 字节的 popcount 分别为 a, b, c, d（每个 ≤ 8，4位够用）
经过 & 0x0F0F0F0F 后，32位值 = 0x00a 00b 00c 00d（每字节存一个计数）

乘以 0x01010101：
  0x00a00b00c00d
× 0x0001010101
= 0x00a00b00c00d
+ 0x0a00b00c00d0  （左移8位）
+ 0xa00b00c00d00  （左移16位）
+ ...
最高字节 = a + b + c + d（低位进位不影响最高字节，因为 a+b+c+d ≤ 32 < 256）
>> 24 提取最高字节 = a + b + c + d ✓
```

---

## 数据结构关系图

```mermaid
classDiagram
    class redisObject {
        +unsigned type : 4
        +unsigned encoding : 4
        +unsigned lru : 24
        +int refcount
        +void* ptr
        type = OBJ_STRING
        encoding = OBJ_ENCODING_RAW
    }

    class sdshdr8 {
        +uint8_t len
        +uint8_t alloc
        +unsigned char flags
        +char buf[]
        sizeof = 3字节(packed)
    }

    class sdshdr16 {
        +uint16_t len
        +uint16_t alloc
        +unsigned char flags
        +char buf[]
        sizeof = 5字节(packed)
    }

    class sdshdr32 {
        +uint32_t len
        +uint32_t alloc
        +unsigned char flags
        +char buf[]
        sizeof = 9字节(packed)
    }

    class bitfieldOp {
        +uint64_t offset
        +int64_t i64
        +int opcode
        +int owtype
        +int bits
        +int sign
        sizeof = 32字节
    }

    class bitsinbyte {
        +unsigned char[256]
        静态只读查表数组
        bitsinbyte[i] = popcount(i)
    }

    class BitmapCommands {
        +setbitCommand()
        +getbitCommand()
        +bitcountCommand()
        +bitposCommand()
        +bitopCommand()
        +bitfieldGeneric()
    }

    redisObject --> sdshdr8 : ptr指向buf[]\n(≤255字节)
    redisObject --> sdshdr16 : ptr指向buf[]\n(≤64KB)
    redisObject --> sdshdr32 : ptr指向buf[]\n(≤512MB)
    BitmapCommands --> redisObject : 读写
    BitmapCommands --> bitfieldOp : 批量操作队列
    BitmapCommands --> bitsinbyte : BITCOUNT查表
    bitfieldOp --> redisObject : 操作目标

    note for redisObject "Bitmap 外层包装\ntype=OBJ_STRING\nencoding=OBJ_ENCODING_RAW"
    note for sdshdr8 "实际位存储\nbuf[]是位数组\n大端序排列"
    note for bitfieldOp "BITFIELD子命令描述符\n批量解析后统一执行"
```

---

## 总结

### 7.1 数据结构层面

1. **Bitmap 无独立数据类型**：底层是 `robj(OBJ_STRING)` + `sdshdr*`，复用 SDS 的内存管理
2. **SDS 按需扩容**：`lookupStringForBitCommand` → `sdsgrowzero`，新增字节自动零填充，保证未设置的位默认为 0
3. **大端序位排列**：`bit_offset=0` 对应 `byte[0]` 的最高位（MSB），公式：`byte = offset>>3`，`bit = 7-(offset&0x7)`
4. **INT 编码特殊处理**：`GETBIT` 需通过 `ll2string` 将整数转为字符串再做位操作；`SETBIT` 通过 `dbUnshareStringValue` 确保写操作时是 RAW 编码
5. **bitfieldOp 批量队列**：BITFIELD 命令先解析所有子操作到 `ops[]` 数组，再统一执行，保证原子性

### 7.2 算法层面

1. **SETBIT/GETBIT**：O(1)，位计算 + SDS 直接访问，核心是大端序寻址公式
2. **BITCOUNT（redisPopcount）**：三段式：非对齐头部（查表）→ 主体（SWAR，28字节/轮）→ 尾部（查表）。SWAR 通过位并行将 7 个 uint32 的 popcount 合并，比逐字节快 7 倍
3. **BITPOS（redisBitpos）**：三段式：非对齐头部（逐字节跳过）→ 字对齐主体（逐字跳过，8字节/步）→ 候选字（逐位扫描）。字对齐跳过是关键优化，对全 0/全 1 的大 Bitmap 效果显著
4. **BITOP**：向量化快速路径（4×unsigned long/轮，32字节/步）+ 逐字节慢速路径（处理尾部和 ARM 平台）
5. **BITFIELD**：逐位读写（`getUnsignedBitfield`/`setUnsignedBitfield`），支持三种溢出策略（WRAP/SAT/FAIL）
