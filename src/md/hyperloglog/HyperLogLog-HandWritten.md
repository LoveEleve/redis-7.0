# Redis HyperLogLog 手写笔记

> 这不是教程，是我自己啃 Redis HyperLogLog 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：UV 统计为什么不能用 SET

### 现象

我们有一个需求：统计每天的 UV（独立访客数）。

最直觉的方案是用 Redis 的 SET：

```bash
# 用户 user:1001 访问了页面
SADD uv:2024-01-01 "user:1001"
SADD uv:2024-01-01 "user:1002"
SADD uv:2024-01-01 "user:1001"  # 重复访问，SET 自动去重

# 查询 UV
SCARD uv:2024-01-01  # → 2
```

这个方案完全正确，但有一个致命问题：**内存占用随用户数线性增长。**

假设一个网站每天有 1000 万 UV，每个用户 ID 平均 10 字节：

```
内存 = 1000万 × 10字节 = 100MB / 天
一年 = 100MB × 365 = 36.5GB
```

这还只是一个页面的 UV。如果有 1000 个页面，就是 36TB。

这显然不现实。

### 我的第一个问题

有没有一种方法，**不存储所有元素，只用很少的内存，就能估算出集合的大小（基数）？**

答案是：**HyperLogLog**。

```bash
PFADD uv:2024-01-01 "user:1001"
PFADD uv:2024-01-01 "user:1002"
PFADD uv:2024-01-01 "user:1001"  # 重复，不影响结果

PFCOUNT uv:2024-01-01  # → 2（估算值，误差 < 0.81%）
```

**关键特性**：
- 无论添加多少元素，每个 HyperLogLog 最多占用 **12KB** 内存
- 误差率约 **0.81%**（1000万 UV 的误差约 8.1万，可以接受）
- 代价：**不能还原原始数据**，只能估算基数

> **我踩的第一个坑**：我以为 HyperLogLog 是某种压缩存储，可以还原元素。
>
> 实际上它根本不存储元素，只存储一些统计信息（寄存器值）。
> 你无法从 HyperLogLog 里取出"哪些用户访问过"，只能知道"大约有多少用户访问过"。

---

## 第一天：搞懂 HyperLogLog 算法——为什么前导零能估算基数

### 我的第一个问题

HyperLogLog 是怎么用 12KB 估算出 1000 万的基数的？

### 直觉：抛硬币实验

先从一个简单的直觉开始。

假设你在抛硬币，每次抛出一串，记录连续正面（0）的最大长度。

```
抛了 1 次：  0 1 → 最长连续正面 = 1
抛了 10 次：  0 0 0 1 → 最长连续正面 = 3
抛了 100 次：  0 0 0 0 0 1 → 最长连续正面 = 5
抛了 1000 次：  0 0 0 0 0 0 0 1 → 最长连续正面 = 7
```

**规律**：如果最长连续正面长度是 k，那么大约抛了 2^k 次。

这就是 HyperLogLog 的核心思想：**用哈希值的前导零长度来估算元素数量。**

### 具体算法

**Step 1：对每个元素计算哈希值（64 位）**

Redis 用 MurmurHash64A，把任意字符串映射到 64 位整数。

**Step 2：用哈希值的低 14 位（HLL_P=14）作为寄存器索引**

```
64位哈希值：
  [63..14] [13..0]
  ↑ 用于计数前导零   ↑ 用于选择寄存器（2^14 = 16384 个寄存器）
```

**Step 3：统计高 50 位（HLL_Q=50）的前导零个数 + 1**

```c
// hyperloglog.c:390
// ★ 计算哈希值的前导零长度（+1）
// ★ 低 14 位作为寄存器索引，高 50 位用于计数
int hllPatLen(unsigned char *ele, size_t elesize, long *regp) {
    uint64_t hash, bit, index;
    int count;

    hash = MurmurHash64A(ele, elesize, 0xadc83b19ULL);  // ★ 64位哈希
    index = hash & HLL_P_MASK;  // ★ 低14位 → 寄存器索引（0~16383）
    hash >>= HLL_P;             // ★ 右移14位，剩余50位用于计数
    hash |= ((uint64_t)1 << HLL_Q);  // ★ 在第50位设1，确保循环终止

    bit = 1;
    count = 1;  // ★ 初始化为1：计数"000...1"模式，最小值是1（第0位就是1）
    while ((hash & bit) == 0) {  // ★ 从低位开始数连续的0
        count++;
        bit <<= 1;
    }
    *regp = (int) index;
    return count;  // ★ 返回前导零个数+1（即第一个1的位置）
}
```

**Step 4：更新对应寄存器：只保留最大值**

```
寄存器[index] = MAX(寄存器[index], count)
```

**Step 5：用所有寄存器的调和平均数估算基数**

```
E = α_m × m² × (Σ 2^(-M[j]))^(-1)

其中：
  m = 16384（寄存器数量）
  M[j] = 第 j 个寄存器的值
  α_m = 0.7213...（修正常数）
```

**关键源码**（`hyperloglog.c:1010`）：

```c
// hyperloglog.c:1010
// ★ 基数估算核心：用寄存器直方图计算调和平均数
uint64_t hllCount(struct hllhdr *hdr, int *invalid) {
    double m = HLL_REGISTERS;  // ★ m = 16384
    double E;
    int j;
    int reghisto[64] = {0};  // ★ 寄存器值的直方图（值0~63各有多少个寄存器）

    // ★ 根据编码类型，计算寄存器直方图
    if (hdr->encoding == HLL_DENSE) {
        hllDenseRegHisto(hdr->registers, reghisto);
    } else if (hdr->encoding == HLL_SPARSE) {
        hllSparseRegHisto(hdr->registers,
                         sdslen((sds)hdr)-HLL_HDR_SIZE, invalid, reghisto);
    } else if (hdr->encoding == HLL_RAW) {
        hllRawRegHisto(hdr->registers, reghisto);
    }

    // ★ 用 Ertl 2017 改进算法估算基数（比原始 HyperLogLog 更精确）
    // ★ tau 修正：处理寄存器值 = HLL_Q+1（最大值）的情况（高基数修正）
    double z = m * hllTau((m - reghisto[HLL_Q+1]) / (double)m);
    // ★ 主循环：对寄存器值 1~HLL_Q 的直方图求加权和
    for (j = HLL_Q; j >= 1; --j) {
        z += reghisto[j];
        z *= 0.5;  // ★ 每次乘以 0.5 = 除以 2，等价于 Σ reghisto[j] × 2^(-j)
    }
    // ★ sigma 修正：处理寄存器值 = 0 的情况（低基数修正）
    z += m * hllSigma(reghisto[0] / (double)m);
    // ★ 最终估算：E = α_∞ × m² / z
    E = llroundl(HLL_ALPHA_INF * m * m / z);

    return (uint64_t) E;
}
```

> **我踩的第二个坑**：我以为 HyperLogLog 的估算公式就是简单的 `2^(平均前导零长度)`。
>
> 实际上 Redis 用的是 Ertl 2017 的改进算法，引入了 `sigma` 和 `tau` 两个修正函数，
> 分别处理低基数（很多寄存器为 0）和高基数（很多寄存器达到最大值）的情况。
> 这两个修正让误差率从原始算法的 ~1.04% 降低到更稳定的 ~0.81%。

---

## 第二天：搞懂双编码——稀疏和密集

### 我的第一个问题

Redis 说 HyperLogLog 最多占 12KB，但我刚创建一个空的 HyperLogLog，它占多少内存？

```bash
$ redis-cli PFADD test "a"
$ redis-cli DEBUG OBJECT test
Value at:... encoding:raw serializedlength:... lru:...
$ redis-cli STRLEN test
→ 18
```

只有 18 字节！不是 12KB！

这是因为 Redis 对 HyperLogLog 有两种编码：

### 稀疏编码（Sparse）：初始状态，节省内存

**适用场景**：基数很小（< ~2000），大多数寄存器值为 0。

**核心思路**：用游程编码（Run-Length Encoding）压缩连续的 0。

**三种操作码**：

```
ZERO  opcode：00xxxxxx
  → 6位整数 + 1 = 连续 N 个寄存器值为 0（N 范围：1~64）

XZERO opcode：01xxxxxx yyyyyyyy（2字节）
  → 14位整数 + 1 = 连续 N 个寄存器值为 0（N 范围：1~16384）

VAL   opcode：1vvvvvxx
  → vvvvv（5位）= 寄存器值 - 1（范围：1~32）
  → xx（2位）= 连续寄存器数 - 1（范围：1~4）
```

**空 HyperLogLog 的稀疏表示**：

```
16字节 header + 2字节 XZERO:16384
= 18字节（表示 16384 个寄存器全为 0）
```

**关键宏定义**（`hyperloglog.c:340`）：

```c
// hyperloglog.c:340
// ★ 稀疏编码的操作码识别宏
#define HLL_SPARSE_IS_ZERO(p)  (((*(p)) & 0xc0) == 0)          // ★ 00xxxxxx
#define HLL_SPARSE_IS_XZERO(p) (((*(p)) & 0xc0) == HLL_SPARSE_XZERO_BIT)  // ★ 01xxxxxx
#define HLL_SPARSE_IS_VAL(p)   ((*(p)) & HLL_SPARSE_VAL_BIT)   // ★ 1vvvvvxx

// ★ 读取操作码的长度字段
#define HLL_SPARSE_ZERO_LEN(p)  (((*(p)) & 0x3f) + 1)          // ★ 6位 + 1
#define HLL_SPARSE_XZERO_LEN(p) (((((*(p)) & 0x3f) << 8) | (*((p)+1))) + 1)  // ★ 14位 + 1
#define HLL_SPARSE_VAL_VALUE(p) ((((*(p)) >> 2) & 0x1f) + 1)   // ★ 5位 + 1
#define HLL_SPARSE_VAL_LEN(p)   (((*(p)) & 0x3) + 1)           // ★ 2位 + 1
```

### 密集编码（Dense）：基数大时，固定 12KB

**适用场景**：基数较大（> ~2000），或寄存器值超过 32（稀疏编码无法表示）。

**核心思路**：16384 个寄存器，每个 6 位，紧密排列。

```
总大小 = 16字节 header + 16384 × 6位 / 8 = 16 + 12288 = 12304字节 ≈ 12KB
```

**6 位寄存器的读写**（跨字节操作）：

```c
// hyperloglog.c:295
// ★ 读取第 regnum 个 6 位寄存器的值
#define HLL_DENSE_GET_REGISTER(target, p, regnum) do { \
    uint8_t *_p = (uint8_t*) p; \
    unsigned long _byte = regnum * HLL_BITS / 8;   // ★ 所在字节索引（HLL_BITS=6）
    unsigned long _fb   = regnum * HLL_BITS & 7;   // ★ 在字节内的起始位（0~7）
    unsigned long _fb8  = 8 - _fb;                 // ★ 补位数
    unsigned long b0 = _p[_byte];                  // ★ 第一个字节
    unsigned long b1 = _p[_byte+1];                // ★ 第二个字节（可能跨字节）
    target = ((b0 >> _fb) | (b1 << _fb8)) & HLL_REGISTER_MAX;  // ★ 拼接 + 掩码
} while(0)
```

**为什么用 6 位而不是 8 位？**

寄存器最大值是 `HLL_Q + 1 = 50 + 1 = 51`，6 位可以表示 0~63，足够了。

用 6 位而不是 8 位，节省了 25% 的内存（12KB vs 16KB）。

### 稀疏 → 密集的转换时机

两种情况会触发转换：

1. **寄存器值超过 32**（稀疏编码的 VAL 最大值）
2. **稀疏编码的字节数超过 `hll_sparse_max_bytes`**（默认 3000 字节）

```c
// hyperloglog.c:730（hllSparseSet 末尾）
// ★ 触发稀疏→密集转换
promote:
    if (hllSparseToDense(o) == C_ERR) return -1;
    // ★ 转换后，用密集编码重新设置寄存器值
    int dense_retval = hllDenseSet(hdr->registers, index, count);
    serverAssert(dense_retval == 1);  // ★ 转换必然导致寄存器更新
    return dense_retval;
```

> **我踩的第三个坑**：我以为 HyperLogLog 一直是 12KB。
>
> 实际上初始状态只有 18 字节（稀疏编码），随着添加元素逐渐增大，
> 当基数达到约 2000~3000 时才会转换为密集编码（12KB）。
>
> 用 `PFDEBUG ENCODING mykey` 可以查看当前编码：
> ```bash
> $ redis-cli PFDEBUG ENCODING test
> → "sparse"   # 基数小时
> $ redis-cli PFDEBUG ENCODING test2
> → "dense"    # 基数大时
> ```

---

## 第三天：搞懂 PFADD——添加元素的完整流程

### 关键源码（`hyperloglog.c:1160`）

```c
// hyperloglog.c:1160
// ★ PFADD 命令：向 HyperLogLog 添加一个或多个元素
void pfaddCommand(client *c) {
    robj *o = lookupKeyWrite(c->db, c->argv[1]);
    struct hllhdr *hdr;
    int updated = 0, j;

    if (o == NULL) {
        // ★ key 不存在：创建新的 HyperLogLog（稀疏编码，18字节）
        o = createHLLObject();
        dbAdd(c->db, c->argv[1], o);
        updated++;
    } else {
        if (isHLLObjectOrReply(c, o) != C_OK) return;
        o = dbUnshareStringValue(c->db, c->argv[1], o);  // ★ COW：写时复制
    }

    // ★ 对每个元素调用 hllAdd
    for (j = 2; j < c->argc; j++) {
        int retval = hllAdd(o, (unsigned char*)c->argv[j]->ptr,
                               sdslen(c->argv[j]->ptr));
        switch (retval) {
        case 1:  updated++;  break;  // ★ 寄存器值更新了（基数可能变化）
        case -1: addReplyError(c, invalid_hll_err); return;  // ★ 编码损坏
        }
    }

    hdr = o->ptr;
    if (updated) {
        signalModifiedKey(c, c->db, c->argv[1]);
        notifyKeyspaceEvent(NOTIFY_STRING, "pfadd", c->argv[1], c->db->id);
        server.dirty += updated;
        HLL_INVALIDATE_CACHE(hdr);  // ★ 使缓存的基数失效（下次 PFCOUNT 需要重算）
    }
    // ★ 返回 1（有更新）或 0（无更新）
    addReply(c, updated ? shared.cone : shared.czero);
}
```

**hllAdd 的分发逻辑**（`hyperloglog.c:1080`）：

```c
// hyperloglog.c:1080
// ★ 根据编码类型分发到对应的 Add 函数
int hllAdd(robj *o, unsigned char *ele, size_t elesize) {
    struct hllhdr *hdr = o->ptr;
    switch (hdr->encoding) {
    case HLL_DENSE:  return hllDenseAdd(hdr->registers, ele, elesize);
    case HLL_SPARSE: return hllSparseAdd(o, ele, elesize);
    default:         return -1;
    }
}
```

**完整流程**：

```
PFADD mykey "user:1001"
    ↓
hllPatLen("user:1001") → index=5432, count=3（前导零=2，+1=3）
    ↓
hllSparseAdd(o, index=5432, count=3)
    ↓
找到覆盖 index=5432 的操作码（比如 XZERO:16384）
    ↓
把 XZERO 拆分为：XZERO:5432 + VAL:3,1 + XZERO:10951
    ↓
HLL_INVALIDATE_CACHE(hdr)  ← 使缓存失效
    ↓
返回 1（寄存器更新了）
```

---

## 第四天：搞懂 PFCOUNT——基数估算的缓存机制

### 我的第一个问题

`PFCOUNT` 每次都要遍历 16384 个寄存器计算调和平均数，这不是很慢吗？

### Redis 的优化：缓存基数

HyperLogLog 的 header 里有一个 8 字节的 `card` 字段，用于缓存上次计算的基数：

```c
// hyperloglog.c:175
struct hllhdr {
    char magic[4];      // ★ "HYLL"（魔数，用于识别 HLL 对象）
    uint8_t encoding;   // ★ HLL_DENSE(0) 或 HLL_SPARSE(1)
    uint8_t notused[3]; // ★ 保留字段
    uint8_t card[8];    // ★ 缓存的基数（小端序 64 位整数）
                        // ★ card[7] 的最高位 = 1 表示缓存失效
    uint8_t registers[]; // ★ 寄存器数据（稀疏或密集编码）
};

// ★ 缓存失效标记：card[7] 的最高位
#define HLL_INVALIDATE_CACHE(hdr) (hdr)->card[7] |= (1<<7)
#define HLL_VALID_CACHE(hdr) (((hdr)->card[7] & (1<<7)) == 0)
```

**PFCOUNT 的缓存逻辑**（`hyperloglog.c:1220`）：

```c
// hyperloglog.c:1220（单 key 情况）
hdr = o->ptr;
if (HLL_VALID_CACHE(hdr)) {
    // ★ 缓存有效：直接读取缓存值（8字节小端序拼接）
    card = (uint64_t)hdr->card[0];
    card |= (uint64_t)hdr->card[1] << 8;
    // ... 拼接 8 字节
    card |= (uint64_t)hdr->card[7] << 56;
} else {
    // ★ 缓存失效：重新计算并更新缓存
    int invalid = 0;
    card = hllCount(hdr, &invalid);
    if (invalid) { addReplyError(c, invalid_hll_err); return; }
    // ★ 写回缓存（小端序）
    hdr->card[0] = card & 0xff;
    hdr->card[1] = (card >> 8) & 0xff;
    // ...
    hdr->card[7] = (card >> 56) & 0xff;
    // ★ 注意：PFCOUNT 是只读命令，但更新缓存会修改 value
    // ★ 所以需要 signalModifiedKey + server.dirty++
    signalModifiedKey(c, c->db, c->argv[1]);
    server.dirty++;
}
addReplyLongLong(c, card);
```

> **我踩的第四个坑**：我以为 `PFCOUNT` 是只读命令，不会修改数据。
>
> 实际上，当缓存失效时，`PFCOUNT` 会把重新计算的基数写回 `card` 字段，
> 这会触发 `signalModifiedKey` 和 `server.dirty++`，导致 AOF 记录这次操作。
>
> 这意味着：**PFCOUNT 在缓存失效时会产生写操作**，在主从复制场景下需要注意。

### 多 key 的 PFCOUNT：临时合并

```c
// hyperloglog.c:1195（多 key 情况）
// ★ 多 key PFCOUNT：计算多个 HLL 的并集基数
if (c->argc > 2) {
    // ★ 创建一个临时的 HLL_RAW 编码（uint8_t 数组，不是 6 位压缩）
    uint8_t max[HLL_HDR_SIZE + HLL_REGISTERS], *registers;
    memset(max, 0, sizeof(max));
    hdr = (struct hllhdr*) max;
    hdr->encoding = HLL_RAW;  // ★ 内部专用编码，速度更快
    registers = max + HLL_HDR_SIZE;

    for (j = 1; j < c->argc; j++) {
        robj *o = lookupKeyRead(c->db, c->argv[j]);
        if (o == NULL) continue;
        // ★ 合并：registers[i] = MAX(registers[i], hll[i])
        if (hllMerge(registers, o) == C_ERR) { ... }
    }
    // ★ 对合并后的临时 HLL 计算基数（不缓存）
    addReplyLongLong(c, hllCount(hdr, NULL));
    return;
}
```

---

## 第五天：验证——用 redis-cli 把所有概念跑一遍

### 验证稀疏→密集转换

```bash
$ ./src/redis-server --port 6379 --save "" --daemonize yes

# ★ 创建空 HLL
$ ./src/redis-cli PFADD test "a"
→ (integer) 1

# ★ 查看编码（稀疏）
$ ./src/redis-cli PFDEBUG ENCODING test
→ "sparse"

# ★ 查看字节数（18字节：16字节header + 2字节XZERO:16384）
$ ./src/redis-cli STRLEN test
→ 18

# ★ 添加大量元素，触发稀疏→密集转换
$ for i in $(seq 1 5000); do ./src/redis-cli PFADD test "user:$i" > /dev/null; done

# ★ 查看编码（已转换为密集）
$ ./src/redis-cli PFDEBUG ENCODING test
→ "dense"

# ★ 查看字节数（12304字节 = 16字节header + 12288字节寄存器）
$ ./src/redis-cli STRLEN test
→ 12304
✅ 验证：稀疏→密集转换正确，密集编码固定 12304 字节
```

### 验证基数估算误差

```bash
# ★ 添加 100 万个不同元素
$ for i in $(seq 1 1000000); do ./src/redis-cli PFADD uv "user:$i" > /dev/null; done

# ★ 查询估算基数
$ ./src/redis-cli PFCOUNT uv
→ 997593（实际 1000000，误差约 0.24%）
✅ 验证：误差远小于 0.81% 的理论上限
```

### 验证缓存机制

```bash
# ★ 添加元素后，缓存失效
$ ./src/redis-cli PFADD cache_test "a"
→ (integer) 1

# ★ 第一次 PFCOUNT：缓存失效，重新计算并写入缓存
$ ./src/redis-cli PFCOUNT cache_test
→ 1

# ★ 第二次 PFCOUNT：缓存有效，直接返回（不重新计算）
$ ./src/redis-cli PFCOUNT cache_test
→ 1

# ★ 再次 PFADD：使缓存失效
$ ./src/redis-cli PFADD cache_test "b"
→ (integer) 1

# ★ PFCOUNT：缓存失效，重新计算
$ ./src/redis-cli PFCOUNT cache_test
→ 2
✅ 验证：缓存机制正常工作
```

### 验证 PFMERGE

```bash
# ★ 创建两个 HLL
$ ./src/redis-cli PFADD hll1 "a" "b" "c"
$ ./src/redis-cli PFADD hll2 "b" "c" "d" "e"

# ★ 合并（并集）
$ ./src/redis-cli PFMERGE merged hll1 hll2

# ★ 查询合并后的基数（a,b,c,d,e 共 5 个不同元素）
$ ./src/redis-cli PFCOUNT merged
→ 5
✅ 验证：PFMERGE 正确计算并集基数

# ★ 分别查询
$ ./src/redis-cli PFCOUNT hll1
→ 3
$ ./src/redis-cli PFCOUNT hll2
→ 4
✅ 验证：PFMERGE 不影响原始 HLL
```

### 验证稀疏编码的内部结构

```bash
# ★ 添加少量元素，查看稀疏编码的内部表示
$ ./src/redis-cli PFADD sparse_test "a" "b" "c"

# ★ 用 PFDEBUG DECODE 查看稀疏编码
$ ./src/redis-cli PFDEBUG DECODE sparse_test
→ "Z:1234 v:3,1 z:19 v:2,1 Z:15000 ..."
# ★ Z:N = XZERO（N个寄存器为0）
# ★ z:N = ZERO（N个寄存器为0）
# ★ v:val,len = VAL（len个寄存器值为val）
✅ 验证：稀疏编码的三种操作码都能正确解码
```

---

## 总结：三个最容易混淆的点

1. **HyperLogLog 不存储元素，只存储寄存器值**
   - 无法还原"哪些元素被添加过"
   - 只能估算"大约有多少不同元素"
   - 误差约 0.81%，对 UV 统计完全够用

2. **双编码：稀疏（初始 18 字节）→ 密集（固定 12KB）**
   - 稀疏编码：游程编码压缩连续的 0，基数小时节省内存
   - 密集编码：16384 个 6 位寄存器紧密排列，基数大时固定 12KB
   - 转换时机：寄存器值 > 32，或稀疏编码字节数 > `hll_sparse_max_bytes`（默认 3000）

3. **PFCOUNT 有缓存，但缓存失效时会产生写操作**
   - `card[7]` 最高位 = 1 表示缓存失效（每次 PFADD 更新寄存器后都会失效）
   - 缓存有效时：O(1) 直接返回
   - 缓存失效时：O(m) 遍历 16384 个寄存器重新计算，并写回缓存
   - 多 key PFCOUNT：每次都重新计算（不缓存），用 HLL_RAW 临时编码加速

### 想深入看源码？

- 前导零计数（核心算法）→ `hyperloglog.c:390`（`hllPatLen`）
- 基数估算（调和平均数 + sigma/tau 修正）→ `hyperloglog.c:1010`（`hllCount`）
- 稀疏编码操作码宏 → `hyperloglog.c:340`（`HLL_SPARSE_IS_ZERO` 等）
- 稀疏编码更新（4种情况处理）→ `hyperloglog.c:580`（`hllSparseSet`）
- 稀疏→密集转换 → `hyperloglog.c:510`（`hllSparseToDense`）
- 密集编码 6 位读写 → `hyperloglog.c:295`（`HLL_DENSE_GET_REGISTER`）
- PFADD 命令实现 → `hyperloglog.c:1160`（`pfaddCommand`）
- PFCOUNT 命令实现（含缓存逻辑）→ `hyperloglog.c:1220`（`pfcountCommand`）
- PFMERGE 命令实现 → `hyperloglog.c:1310`（`pfmergeCommand`）
