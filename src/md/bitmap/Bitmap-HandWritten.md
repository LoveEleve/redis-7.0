# Redis Bitmap 手写笔记

> 这不是教程，是我自己啃 Redis Bitmap 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：签到系统为什么不用 SET

### 现象

我们有一个需求：记录用户每天是否签到，并统计某月的签到天数。

最直觉的方案是用 Redis 的 SET 或 Hash：

```bash
# 用户 user:1001 在 2024-01-15 签到
SADD checkin:user:1001:2024-01 "15"

# 查询某月签到天数
SCARD checkin:user:1001:2024-01  # → 1
```

这个方案完全正确，但有一个问题：**每个签到记录都要存一个字符串 "15"，内存开销不小。**

假设有 1000 万用户，每人每月平均签到 20 天：

```
内存 = 1000万 × 20 × (字符串"15"的开销 ≈ 50字节) = 10GB / 月
```

有没有更省内存的方案？

### 我的第一个问题

一个月最多 31 天，每天只有"签到"或"未签到"两种状态，本质上就是 31 个 bit。

能不能用 31 个 bit 来表示一个月的签到情况？

答案是：**Bitmap（位图）**。

```bash
# 用户 user:1001 在 2024-01 的第 15 天签到（offset 从 0 开始，第 15 天 = offset 14）
SETBIT checkin:user:1001:2024-01 14 1

# 查询第 15 天是否签到
GETBIT checkin:user:1001:2024-01 14  # → 1

# 统计某月签到天数
BITCOUNT checkin:user:1001:2024-01  # → 1
```

**内存对比**：

```
SET 方案：1000万 × 20 × 50字节 = 10GB / 月
Bitmap 方案：1000万 × 4字节（31位 → 4字节）= 40MB / 月
节省：250倍！
```

> **我踩的第一个坑**：我以为 Bitmap 是一种独立的数据类型。
>
> 实际上 Redis 的 Bitmap **就是普通的 String**，只是用 SETBIT/GETBIT 等命令
> 把它当成位数组来操作。`TYPE checkin:user:1001:2024-01` 返回的是 `string`，
> 不是 `bitmap`。

---

## 第一天：搞懂 SETBIT/GETBIT——位寻址的本质

### 我的第一个问题

`SETBIT key 100 1` 是怎么找到第 100 个 bit 的？

### 位寻址公式

Redis 把 String 当成一个大的位数组，**第 0 位是第一个字节的最高位（MSB）**：

```
字节索引：  0        1        2        ...
位索引：   0 1 2 3 4 5 6 7 | 8 9 10 11 12 13 14 15 | 16 ...
           ↑ MSB                                      ↑ MSB
```

**给定 bit offset，找到对应字节和位的公式**：

```c
byte = offset >> 3;        // ★ 字节索引 = offset / 8
bit  = 7 - (offset & 0x7); // ★ 在字节内的位位置（从高位到低位）
```

**为什么是 `7 - (offset & 0x7)`？**

因为 Redis 把第 0 位定义为字节的最高位（bit 7），第 7 位定义为最低位（bit 0）。

```
offset=0 → byte=0, bit=7 (最高位)
offset=1 → byte=0, bit=6
offset=7 → byte=0, bit=0 (最低位)
offset=8 → byte=1, bit=7 (下一字节的最高位)
```

**SETBIT 完整源码**（`bitops.c:533`）：

```c
// bitops.c:533
// ★ SETBIT key offset bitvalue：设置指定 bit 位的值，返回旧值
void setbitCommand(client *c) {
    robj *o;
    uint64_t bitoffset;
    ssize_t byte, bit;
    int byteval, bitval;
    long on;

    // ★ 解析 offset 参数（必须是非负整数，且不超过 512MB 限制）
    if (getBitOffsetFromArgument(c,c->argv[2],&bitoffset,0,0) != C_OK)
        return;

    // ★ 解析 bitvalue（只能是 0 或 1）
    if (getLongFromObjectOrReply(c,c->argv[3],&on,err) != C_OK)
        return;
    if (on & ~1) {  // ★ 不是 0 或 1，报错
        addReplyError(c,err);
        return;
    }

    // ★ 查找或创建 String 对象，并自动扩展到能容纳 bitoffset 的长度
    int dirty;
    if ((o = lookupStringForBitCommand(c,bitoffset,&dirty)) == NULL) return;

    // ★ 计算字节索引和位位置
    byte = bitoffset >> 3;           // ★ 字节索引
    byteval = ((uint8_t*)o->ptr)[byte];  // ★ 读取该字节的当前值
    bit = 7 - (bitoffset & 0x7);    // ★ 位位置（高位优先）
    bitval = byteval & (1 << bit);  // ★ 读取当前 bit 值

    // ★ 只有值真正改变时才写入（避免不必要的 dirty 标记）
    if (dirty || (!!bitval != on)) {
        byteval &= ~(1 << bit);         // ★ 清除该位
        byteval |= ((on & 0x1) << bit); // ★ 设置新值
        ((uint8_t*)o->ptr)[byte] = byteval;
        signalModifiedKey(c,c->db,c->argv[1]);
        server.dirty++;
    }

    // ★ 返回旧值（0 或 1）
    addReply(c, bitval ? shared.cone : shared.czero);
}
```

**自动扩展的关键**（`bitops.c:460`）：

```c
// bitops.c:460
// ★ 查找或创建 String，并自动扩展到能容纳 maxbit 的长度
robj *lookupStringForBitCommand(client *c, uint64_t maxbit, int *dirty) {
    size_t byte = maxbit >> 3;  // ★ 需要的最小字节数 - 1
    robj *o = lookupKeyWrite(c->db,c->argv[1]);

    if (o == NULL) {
        // ★ key 不存在：创建新 String，长度 = byte+1，全部初始化为 0
        o = createObject(OBJ_STRING,sdsnewlen(NULL, byte+1));
        dbAdd(c->db,c->argv[1],o);
        if (dirty) *dirty = 1;
    } else {
        o = dbUnshareStringValue(c->db,c->argv[1],o);  // ★ COW：写时复制
        size_t oldlen = sdslen(o->ptr);
        // ★ 用 sdsgrowzero 扩展：新增部分自动填充 0
        o->ptr = sdsgrowzero(o->ptr,byte+1);
        if (dirty && oldlen != sdslen(o->ptr)) *dirty = 1;
    }
    return o;
}
```

> **我踩的第二个坑**：`SETBIT key 1000000000 1` 会发生什么？
>
> offset=1000000000 → byte = 1000000000 >> 3 = 125000000（约 119MB）
>
> Redis 会直接把 String 扩展到 125MB！这会导致内存暴增。
>
> Redis 的限制是 offset 不能超过 `server.proto_max_bulk_len`（默认 512MB × 8 = 40亿 bit）。
> 但在这个限制内，一个 `SETBIT` 就能让 String 扩展到几百 MB。
>
> **实际使用时，offset 要控制在合理范围内。**

---

## 第二天：搞懂 BITCOUNT——popcount 算法的三层优化

### 我的第一个问题

`BITCOUNT key` 要统计整个 String 里有多少个 1，最朴素的方法是逐位检查：

```c
// 朴素方法：O(n × 8)
for (i = 0; i < len; i++)
    for (bit = 0; bit < 8; bit++)
        if (p[i] & (1 << bit)) count++;
```

对于 512MB 的 String，这需要检查 40 亿次，太慢了。

Redis 用了什么优化？

### 三层优化

**第一层：查表法（处理非对齐的头部字节）**

```c
// bitops.c:44
// ★ 预计算查找表：bitsinbyte[i] = i 的二进制表示中 1 的个数
static const unsigned char bitsinbyte[256] = {
    0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4,  // 0x00~0x0F
    1,2,2,3,2,3,3,4,2,3,3,4,3,4,4,5,  // 0x10~0x1F
    // ... 共 256 个预计算值
};

// ★ 处理头部非 4 字节对齐的字节（0~3 个）
while((unsigned long)p & 3 && count) {
    bits += bitsinbyte[*p++];  // ★ O(1) 查表，比逐位检查快 8 倍
    count--;
}
```

**第二层：SWAR 算法（处理对齐的主体部分，每次 28 字节）**

SWAR = SIMD Within A Register，用整数运算模拟并行位操作。

```c
// bitops.c:55
// ★ 每次处理 7 个 uint32_t（28 字节），用 SWAR 算法并行计算 popcount
p4 = (uint32_t*)p;
while(count>=28) {
    uint32_t aux1, aux2, aux3, aux4, aux5, aux6, aux7;

    aux1 = *p4++;  // ★ 一次读取 4 字节
    // ... 读取 7 个 uint32_t

    // ★ SWAR popcount 核心：对每个 uint32_t 并行计算 popcount
    // ★ 步骤1：相邻 2 位分组，统计每组中 1 的个数（0~2）
    aux1 = aux1 - ((aux1 >> 1) & 0x55555555);
    // ★ 步骤2：相邻 4 位分组，统计每组中 1 的个数（0~4）
    aux1 = (aux1 & 0x33333333) + ((aux1 >> 2) & 0x33333333);
    // ... 对 aux2~aux7 做同样操作

    // ★ 步骤3：合并 7 个 uint32_t 的结果
    // ★ 先把每个 uint32_t 的 8 位分组结果合并（0~8）
    // ★ 再用 0x01010101 乘法把 4 个字节的结果累加到最高字节
    bits += ((((aux1 + (aux1 >> 4)) & 0x0F0F0F0F) +
                ((aux2 + (aux2 >> 4)) & 0x0F0F0F0F) +
                // ...
                ((aux7 + (aux7 >> 4)) & 0x0F0F0F0F))* 0x01010101) >> 24;
    count -= 28;
}
```

**SWAR 算法的核心思想**（以 8 位为例）：

```
原始值：  1 0 1 1 0 1 0 1  （= 0xB5）

步骤1：相邻2位分组，统计每组的1个数
  0x55 = 01010101
  aux = aux - ((aux >> 1) & 0x55)
  = 10110101 - (01011010 & 01010101)
  = 10110101 - 01010000
  = 01100101
  → 每2位 = [01][10][01][01] = [1][2][1][1]（各组的1个数）

步骤2：相邻4位分组，统计每组的1个数
  0x33 = 00110011
  aux = (aux & 0x33) + ((aux >> 2) & 0x33)
  = (01100101 & 00110011) + ((00011001) & 00110011)
  = 00100001 + 00010001
  = 00110010
  → 每4位 = [0011][0010] = [3][2]（各组的1个数）

步骤3：合并到8位
  (aux + (aux >> 4)) & 0x0F
  = (00110010 + 00000011) & 00001111
  = 00110101 & 00001111
  = 00000101 = 5
  ✅ 正确！0xB5 = 10110101 确实有 5 个 1
```

**第三层：查表法（处理尾部剩余字节）**

```c
// bitops.c:95
// ★ 处理尾部不足 28 字节的剩余部分，回退到查表法
p = (unsigned char*)p4;
while(count--) bits += bitsinbyte[*p++];
```

> **我踩的第三个坑**：我以为 `BITCOUNT key 0 -1` 和 `BITCOUNT key` 是一样的。
>
> 实际上 Redis 7.0 给 BITCOUNT 加了 `BIT|BYTE` 参数：
> - `BITCOUNT key 0 -1 BYTE`（默认）：start/end 是**字节**索引
> - `BITCOUNT key 0 -1 BIT`：start/end 是**位**索引
>
> 所以 `BITCOUNT key 0 7 BYTE` 统计前 8 个字节的 1 的个数，
> 而 `BITCOUNT key 0 7 BIT` 只统计前 8 个**位**（第一个字节）的 1 的个数。

---

## 第三天：搞懂 BITPOS——字对齐快速跳过

### 我的第一个问题

`BITPOS key 1` 要找第一个值为 1 的 bit，最朴素的方法是逐位检查。

但如果前面有大量连续的 0，逐位检查太慢了。Redis 怎么优化的？

### 字对齐快速跳过

**核心思路**：如果一个字节（或一个 `unsigned long`）全是 0，就直接跳过整个字节/字，不用逐位检查。

```c
// bitops.c:110
// ★ redisBitpos：找第一个值为 bit（0 或 1）的位的位置
long long redisBitpos(void *s, unsigned long count, int bit) {
    unsigned long *l;
    unsigned char *c;
    unsigned long skipval, word = 0, one;
    long long pos = 0;

    // ★ skipval：如果整个字节/字等于 skipval，就跳过
    // ★ 找 1：skipval = 0（全 0 的字节可以跳过）
    // ★ 找 0：skipval = UCHAR_MAX（全 1 的字节可以跳过）
    skipval = bit ? 0 : UCHAR_MAX;
    c = (unsigned char*) s;

    // ★ 第一阶段：逐字节处理，直到地址对齐到 sizeof(unsigned long)
    while((unsigned long)c & (sizeof(*l)-1) && count) {
        if (*c != skipval) { found = 1; break; }  // ★ 找到了，停止
        c++;
        count--;
        pos += 8;  // ★ 跳过 8 位
    }

    // ★ 第二阶段：逐字（8字节）处理，快速跳过连续的全0/全1字
    l = (unsigned long*) c;
    skipval = bit ? 0 : ULONG_MAX;  // ★ 64位版本的 skipval
    while (count >= sizeof(*l)) {
        if (*l != skipval) break;  // ★ 找到了，停止
        l++;
        count -= sizeof(*l);
        pos += sizeof(*l)*8;  // ★ 一次跳过 64 位
    }

    // ★ 第三阶段：处理最后一个不完整的字（可能不足 8 字节）
    // ★ 把剩余字节加载到 word，高位对齐，不足部分补 0
    c = (unsigned char*)l;
    for (j = 0; j < sizeof(*l); j++) {
        word <<= 8;
        if (count) { word |= *c; c++; count--; }
    }

    // ★ 特殊情况：找 1 但整个 word 都是 0 → 没有 1，返回 -1
    if (bit == 1 && word == 0) return -1;

    // ★ 第四阶段：在 word 中逐位扫描，找到目标位
    one = ULONG_MAX; one >>= 1; one = ~one;  // ★ one = 只有最高位为 1 的掩码
    while(one) {
        if (((one & word) != 0) == bit) return pos;
        pos++;
        one >>= 1;
    }
    // ...
}
```

**性能对比**：

```
字符串长度：1MB（全是 0，找第一个 1）

朴素方法（逐位）：8M 次检查
查表法（逐字节）：1M 次检查
字对齐跳过（逐字）：128K 次检查（64位系统，每次跳 8 字节）
```

> **我踩的第四个坑**：`BITPOS key 0` 在 key 不存在时返回什么？
>
> ```bash
> $ redis-cli BITPOS nonexist 0
> → 0   # 返回 0，因为不存在的 key 被视为全 0 的无限位数组，第 0 位就是 0
>
> $ redis-cli BITPOS nonexist 1
> → -1  # 返回 -1，因为全 0 的位数组里没有 1
> ```
>
> 这个行为很容易踩坑：找 0 时，不存在的 key 返回 0（不是 -1）。

---

## 第四天：搞懂 BITFIELD——任意宽度整数的读写

### 我的第一个问题

`SETBIT/GETBIT` 只能操作单个 bit，如果我想在位图里存一个 8 位的计数器（0~255），怎么办？

### BITFIELD：把位图当成任意宽度整数的数组

```bash
# 在 offset=0 处存一个 8 位无符号整数，值为 100
BITFIELD mykey SET u8 0 100

# 读取 offset=0 处的 8 位无符号整数
BITFIELD mykey GET u8 0  # → 100

# 在 offset=8 处存一个 16 位有符号整数，值为 -1000
BITFIELD mykey SET i16 8 -1000

# 原子递增：offset=0 处的 8 位无符号整数 +10
BITFIELD mykey INCRBY u8 0 10  # → 110

# 溢出处理：如果 +200 会溢出，怎么办？
BITFIELD mykey OVERFLOW SAT INCRBY u8 0 200  # → 255（饱和，不超过最大值）
BITFIELD mykey OVERFLOW WRAP INCRBY u8 0 200  # → 54（回绕，255+200-256=199... 实际是模运算）
BITFIELD mykey OVERFLOW FAIL INCRBY u8 0 200  # → nil（失败，不执行）
```

### 位读写的核心实现

**读取任意宽度整数**（`bitops.c:220`）：

```c
// bitops.c:220
// ★ 从位图 p 的 offset 位置读取 bits 宽度的无符号整数
uint64_t getUnsignedBitfield(unsigned char *p, uint64_t offset, uint64_t bits) {
    uint64_t byte, bit, byteval, bitval, j, value = 0;

    for (j = ; j < bits; j++) {
        byte = offset >> 3;          // ★ 当前位所在的字节索引
        bit = 7 - (offset & 0x7);   // ★ 在字节内的位位置（高位优先）
        byteval = p[byte];           // ★ 读取该字节
        bitval = (byteval >> bit) & 1;  // ★ 提取该位的值
        value = (value<<1) | bitval; // ★ 从高位到低位拼接结果
        offset++;
    }
    return value;
}
```

**写入任意宽度整数**（`bitops.c:200`）：

```c
// bitops.c:200
// ★ 向位图 p 的 offset 位置写入 bits 宽度的无符号整数 value
void setUnsignedBitfield(unsigned char *p, uint64_t offset, uint64_t bits, uint64_t value) {
    uint64_t byte, bit, byteval, bitval, j;

    for (j = 0; j < bits; j++) {
        // ★ 从 value 的最高位开始，逐位写入
        bitval = (value & ((uint64_t)1<<(bits-1-j))) != 0;
        byte = offset >> 3;
        bit = 7 - (offset & 0x7);
        byteval = p[byte];
        byteval &= ~(1 << bit);      // ★ 清除该位
        byteval |= bitval << bit;    // ★ 写入新值
        p[byte] = byteval & 0xff;
        offset++;
    }
}
```

**有符号整数的符号扩展**（`bitops.c:240`）：

```c
// bitops.c:240
// ★ 读取有符号整数：在无符号读取的基础上做符号扩展
int64_t getSignedBitfield(unsigned char *p, uint64_t offset, uint64_t bits) {
    int64_t value;
    union {uint64_t u; int64_t i;} conv;

    conv.u = getUnsignedBitfield(p,offset,bits);
    value = conv.i;

    // ★ 如果最高位（符号位）是 1，需要把高位全部填充为 1（符号扩展）
    // ★ 例如：5位有符号整数 10001 = -15，但读出来是 uint64_t 的 17
    // ★ 需要把高 59 位全部填充为 1，变成 int64_t 的 -15
    if (bits < 64 && (value & ((uint64_t)1 << (bits-1))))
        value |= ((uint64_t)-1) << bits;  // ★ 符号扩展
    return value;
}
```

### 溢出处理的三种模式

**WRAP（回绕，默认）**：超出范围时取模，像 C 语言的整数溢出。

```
u8 最大值 255，INCRBY 1 → 0（回绕到 0）
i8 最大值 127，INCRBY 1 → -128（回绕到最小值）
```

**SAT（饱和）**：超出范围时钳制到边界值。

```
u8 最大值 255，INCRBY 1 → 255（保持最大值）
i8 最小值 -128，INCRBY -1 → -128（保持最小值）
```

**FAIL（失败）**：溢出时不执行操作，返回 nil。

```c
// bitops.c:1130（bitfieldGeneric 中的溢出处理）
// ★ FAIL 模式：溢出时不写入，返回 nil
if (!(overflow && thisop->owtype == BFOVERFLOW_FAIL)) {
    addReplyLongLong(c,retval);
    setSignedBitfield(o->ptr,thisop->offset,thisop->bits,newval);
    if (dirty || (oldval != newval)) changes++;
} else {
    addReplyNull(c);  // ★ 返回 nil，不执行写入
}
```

> **我踩的第五个坑**：`BITFIELD` 的 `OVERFLOW` 设置是**会话级别**的，不是全局的。
>
> ```bash
> BITFIELD mykey OVERFLOW SAT INCRBY u8 0 200 INCRBY u8 8 200
> ```
>
> 这里 `OVERFLOW SAT` 只影响后面的子命令，直到下一个 `OVERFLOW` 指令或命令结束。
> 每次 `BITFIELD` 命令开始时，溢出模式重置为 `WRAP`（默认）。

---

## 第五天：验证——用 redis-cli 把所有概念跑一遍

### 验证位寻址（高位优先）

```bash
# ★ 设置第 0 位（第一个字节的最高位）
$ ./src/redis-cli SETBIT bits 0 1
→ (integer) 0  # 旧值是 0

# ★ 查看原始字节值（第一个字节应该是 0x80 = 10000000）
$ ./src/redis-cli GETRANGE bits 0 0 | xxd
→ 80  # ✅ 0x80 = 10000000，第 0 位（最高位）= 1

# ★ 设置第 7 位（第一个字节的最低位）
$ ./src/redis-cli SETBIT bits 7 1

# ★ 查看原始字节值（应该是 0x81 = 10000001）
$ ./src/redis-cli GETRANGE bits 0 0 | xxd
→ 81  # ✅ 0x81 = 10000001，第 0 位和第 7 位都是 1
✅ 验证：位寻址是高位优先（MSB first）
```

### 验证自动扩展

```bash
# ★ 对不存在的 key 设置第 100 位
$ ./src/redis-cli SETBIT autoext 100 1
→ (integer) 0

# ★ 查看 String 长度（100 >> 3 = 12，需要 13 字节）
$ ./src/redis-cli STRLEN autoext
→ 13  # ✅ 自动扩展到 13 字节，前 12 字节全是 0

# ★ 验证前 12 字节确实是 0
$ ./src/redis-cli BITCOUNT autoext 0 11 BYTE
→ 0  # ✅ 前 12 字节全是 0

# ★ 验证第 100 位是 1
$ ./src/redis-cli GETBIT autoext 100
→ 1  # ✅
✅ 验证：SETBIT 自动扩展 String，新增部分填充 0
```

### 验证 BITCOUNT 的范围参数

```bash
# ★ 创建一个已知内容的位图
$ ./src/redis-cli SET testbits "\xff\x00\xff"  # 3字节：11111111 00000000 11111111

# ★ 统计全部（应该是 16 个 1）
$ ./src/redis-cli BITCOUNT testbits
→ 16  # ✅

# ★ 统计第 0~0 字节（应该是 8 个 1）
$ ./src/redis-cli BITCOUNT testbits 0 0 BYTE
→ 8  # ✅

# ★ 统计第 0~7 位（第一个字节，应该是 8 个 1）
$ ./src/redis-cli BITCOUNT testbits 0 7 BIT
→ 8  # ✅

# ★ 统计第 0~15 位（前两个字节，应该是 8 个 1）
$ ./src/redis-cli BITCOUNT testbits 0 15 BIT
→ 8  # ✅（第一字节 8 个 1，第二字节 0 个 1）
✅ 验证：BYTE 和 BIT 模式的范围参数含义不同
```

### 验证 BITPOS

```bash
# ★ 创建位图：第一个字节全 0，第二个字节第 0 位（最高位）是 1
$ ./src/redis-cli SET postest "\x00\x80"

# ★ 找第一个 1（应该在第 8 位）
$ ./src/redis-cli BITPOS postest 1
→ 8  # ✅ 第二个字节的最高位 = 位索引 8

# ★ 找第一个 0（应该在第 0 位）
$ ./src/redis-cli BITPOS postest 0
→ 0  # ✅

# ★ key 不存在时找 0
$ ./src/redis-cli BITPOS nonexist 0
→ 0  # ✅ 不存在的 key 视为全 0，第 0 位就是 0

# ★ key 不存在时找 1
$ ./src/redis-cli BITPOS nonexist 1
→ -1  # ✅ 全 0 的位数组里没有 1
✅ 验证：BITPOS 的边界情况
```

### 验证 BITFIELD 溢出处理

```bash
# ★ 设置 u8 整数为 250
$ ./src/redis-cli BITFIELD bf SET u8 0 250
→ 0  # 旧值

# ★ WRAP 模式：250 + 10 = 260，超出 u8 范围（0~255），回绕 → 4
$ ./src/redis-cli BITFIELD bf OVERFLOW WRAP INCRBY u8 0 10
→ 4  # ✅ (250 + 10) % 256 = 4

# ★ 重置为 250
$ ./src/redis-cli BITFIELD bf SET u8 0 250

# ★ SAT 模式：250 + 10 = 260，超出范围，饱和 → 255
$ ./src/redis-cli BITFIELD bf OVERFLOW SAT INCRBY u8 0 10
→ 255  # ✅ 饱和到最大值

# ★ 重置为 250
$ ./src/redis-cli BITFIELD bf SET u8 0 250

# ★ FAIL 模式：250 + 10 = 260，超出范围，失败 → nil
$ ./src/redis-cli BITFIELD bf OVERFLOW FAIL INCRBY u8 0 10
→ (nil)  # ✅ 失败，不执行

# ★ 验证 FAIL 模式下值没有改变
$ ./src/redis-cli BITFIELD bf GET u8 0
→ 250  # ✅ 值没有改变
✅ 验证：三种溢出处理模式都正确
```

### 验证 BITOP

```bash
# ★ 创建两个位图
$ ./src/redis-cli SET key1 "\xf0"  # 11110000
$ ./src/redis-cli SET key2 "\x0f"  # 00001111

# ★ AND：11110000 & 00001111 = 00000000
$ ./src/redis-cli BITOP AND dest key1 key2
$ ./src/redis-cli GETRANGE dest 0 0 | xxd
→ 00  # ✅

# ★ OR：11110000 | 00001111 = 11111111
$ ./src/redis-cli BITOP OR dest key1 key2
$ ./src/redis-cli GETRANGE dest 0 0 | xxd
→ ff  # ✅

# ★ XOR：11110000 ^ 00001111 = 11111111
$ ./src/redis-cli BITOP XOR dest key1 key2
$ ./src/redis-cli GETRANGE dest 0 0 | xxd
→ ff  # ✅

# ★ NOT：~11110000 = 00001111
$ ./src/redis-cli BITOP NOT dest key1
$ ./src/redis-cli GETRANGE dest 0 0 | xxd
→ 0f  # ✅
✅ 验证：BITOP 的四种操作都正确
```

---

## 总结：四个最容易混淆的点

1. **Bitmap 就是 String，不是独立类型**
   - `TYPE mybitmap` 返回 `string`
   - 最大 512MB，即 40 亿个 bit
   - `SETBIT key 大offset 1` 会导致 String 自动扩展，可能暴增内存

2. **位寻址是高位优先（MSB first）**
   - 第 0 位 = 第一个字节的最高位（bit 7）
   - 第 7 位 = 第一个字节的最低位（bit 0）
   - 这和直觉相反，但和网络字节序一致

3. **BITCOUNT/BITPOS 的 BIT|BYTE 参数（Redis 7.0 新增）**
   - 默认是 BYTE 模式：start/end 是字节索引
   - BIT 模式：start/end 是位索引
   - 两种模式的范围含义完全不同，容易混淆

4. **BITFIELD 的溢出模式是命令级别的，不是全局的**
   - 每次 BITFIELD 命令开始时，溢出模式重置为 WRAP
   - OVERFLOW 指令只影响同一命令中后续的子命令
   - FAIL 模式下溢出返回 nil，值不变

### 想深入看源码？

- 位寻址公式（byte/bit 计算）→ `bitops.c:533`（`setbitCommand`）
- 自动扩展 String → `bitops.c:460`（`lookupStringForBitCommand`）
- popcount 查表法 → `bitops.c:44`（`bitsinbyte` 数组）
- popcount SWAR 算法 → `bitops.c:55`（`redisPopcount` 主循环）
- BITPOS 字对齐快速跳过 → `bitops.c:110`（`redisBitpos`）
- BITFIELD 任意宽度读写 → `bitops.c:200`（`setUnsignedBitfield`）、`bitops.c:220`（`getUnsignedBitfield`）
- BITFIELD 有符号符号扩展 → `bitops.c:240`（`getSignedBitfield`）
- BITFIELD 溢出处理 → `bitops.c:270`（`checkUnsignedBitfieldOverflow`）
- BITOP 批量位运算（含 SIMD 风格优化）→ `bitops.c:620`（`bitopCommand`）
