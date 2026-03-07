# Redis t_set.c 完整分析

> 方法论：程序 = 数据结构 + 算法
>
> 源码路径：`src/t_set.c`（1245行）、`src/intset.h`（intset 定义）、`src/server.h`（setTypeIterator 定义）

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么

`t_set.c` 是 Redis **Set（集合）所有命令的实现层**，负责将用户命令（`SADD`/`SREM`/`SMEMBERS`/`SPOP`/`SRANDMEMBER`/`SINTER`/`SUNION`/`SDIFF`/`SINTERCARD` 等）翻译为对底层 `intset` 或 `hashtable` 编码的操作。

**Redis 7.0 的 Set 只有两种编码**：
- `OBJ_ENCODING_INTSET`：所有元素都是整数时使用，内存紧凑，有序存储，二分查找
- `OBJ_ENCODING_HT`：包含非整数元素或元素数量超过阈值时使用，O(1) 查找

> **注意**：`setTypeIterator` 中有 `lpi`（listpack iterator）字段，但 `t_set.c` 中所有函数都没有处理 `OBJ_ENCODING_LISTPACK` 分支，该字段是为后续版本预留的。

### 0.2 为什么需要

Set 需要同时满足以下需求：

| 需求 | 解决方案 |
|------|---------|
| O(1) 成员查找（`SISMEMBER`） | hashtable O(1) 查找；intset 二分查找 O(log n) |
| 内存紧凑（纯整数集合） | intset：连续数组，无指针开销，自动升级编码 |
| 集合运算（`SINTER`/`SUNION`/`SDIFF`） | 排序后迭代最小集合，多种算法自动选择 |
| 随机弹出（`SPOP`） | 两种策略：count 小时随机弹出，count 大时保留剩余 |
| 随机采样（`SRANDMEMBER`） | 四种策略：负数/全集/大集合/小集合分别处理 |
| 新命令（`SINTERCARD`） | 只返回基数，不返回元素，支持 LIMIT 提前终止 |

### 0.3 怎么解决

**编码选择策略**：

```
setTypeCreate(value)
    ↓
value 是整数？
    ├── 是 → createIntsetObject()（OBJ_ENCODING_INTSET）
    └── 否 → createSetObject()（OBJ_ENCODING_HT）

setTypeAdd(subject, value)
    ↓
当前编码是 INTSET？
    ├── value 是整数 → intsetAdd，成功后检查长度
    │       ├── 长度 > set_max_intset_entries(512) → setTypeConvert(HT)
    │       └── 长度 ≤ 512 → 保持 INTSET
    └── value 不是整数 → setTypeConvert(HT)，再 dictAdd
```

**集合运算算法选择**：

```
SINTER：按集合大小排序，迭代最小集合，逐元素检查其他集合
SUNION：遍历所有集合，逐元素 setTypeAdd（自动去重）
SDIFF：
    ├── sameset（源集合包含自身）→ 结果为空
    ├── algo1（N*M）：迭代第一个集合，检查是否在其他集合中
    └── algo2（N）：先加入第一个集合，再逐个删除其他集合的元素
    算法选择：algo_one_work/2 <= algo_two_work → algo1，否则 algo2
```

### 0.4 为什么这样设计

**为什么 intset 只存整数**：
- intset 是有序整数数组，支持二分查找，内存极其紧凑（无指针、无哈希桶）
- 一旦出现非整数元素，就必须转为 hashtable（无法在 intset 中存储字符串）
- 转换是单向的（intset → hashtable），不会反向转换

**为什么 `set_max_intset_entries` 默认值是 512**：
- intset 的查找是 O(log n)，hashtable 是 O(1)
- 512 个元素时，intset 的二分查找约需 9 次比较，性能可接受
- 512 个 int64 元素 = 512 × 8 = 4096 字节（4KB），适合 CPU 缓存

**为什么 `setDictType` 设置 `no_value=1` 和 `keys_are_odd=1`**：
- Set 的 hashtable 只存 key（元素），不存 value（value 为 NULL）
- `no_value=1`：dict 内部优化，不分配 value 空间，节省内存
- `keys_are_odd=1`：SDS 字符串指针总是奇数（因为 SDS header 对齐），dict 可以用最低位做标记位优化

**为什么 SPOP 有两种策略（`SPOP_MOVE_STRATEGY_MUL=5`）**：
- 策略2（随机弹出）：`remaining * 5 > count`，即剩余元素 > 弹出数量的5倍时使用
  - 适合 count 较小的情况，直接随机弹出 count 个元素
- 策略3（保留剩余）：`remaining * 5 <= count`，即弹出数量接近集合大小时使用
  - 适合 count 接近 size 的情况，随机保留 remaining 个元素，其余全部弹出
  - 原因：当 count 很大时，策略2需要大量随机采样（可能重复），效率低

**为什么 SRANDMEMBER 有四种策略（`SRANDMEMBER_SUB_STRATEGY_MUL=3`）**：
- 策略1（负数 count）：允许重复，直接随机采样 count 次，O(count)
- 策略2（count >= size）：返回全集，O(size)
- 策略3（count * 3 > size）：count 接近 size，先全量加入临时 dict，再随机删除到 count 个
- 策略4（count * 3 <= size）：count 远小于 size，随机采样直到凑够 count 个不重复元素

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 数据结构清单

| 结构/常量 | 所在文件 | 作用 |
|---------|---------|------|
| `setTypeIterator` | `server.h:2601` | Set 迭代器（封装 intset/hashtable 迭代器） |
| `intset` | `intset.h:35` | 有序整数数组（小整数集合的紧凑编码） |
| `setDictType` | `server.c:506` | Set 的 hashtable 类型（no_value=1，keys_are_odd=1） |
| `sdsReplyDictType` | `server.c:577` | SRANDMEMBER 临时 dict 类型 |
| `set_max_intset_entries` | `server.h:2132` | intset 最大元素数（默认512） |
| `SET_OP_UNION/DIFF/INTER` | `server.h:606-608` | 集合运算类型常量 |
| `SPOP_MOVE_STRATEGY_MUL` | `t_set.c:455` | SPOP 策略切换阈值（=5） |
| `SRANDMEMBER_SUB_STRATEGY_MUL` | `t_set.c:655` | SRANDMEMBER 策略切换阈值（=3） |

---

### 1.2 `setTypeIterator` — Set 迭代器

**源码位置**：`server.h:2601`

```c
// server.h:2601
typedef struct {
    robj *subject;           // ★ 被迭代的 Set 对象（robj*）
    int encoding;            // ★ 编码类型（OBJ_ENCODING_INTSET 或 OBJ_ENCODING_HT）
    int ii;                  // ★ intset 迭代器（当前位置索引，从0开始）
    dictIterator *di;        // ★ hashtable 迭代器（OBJ_ENCODING_HT 时使用）
    unsigned char *lpi;      // ★ listpack 迭代器（预留，Redis 7.0 中未使用）
} setTypeIterator;
```

**sizeof**：`sizeof(setTypeIterator)` = 8（subject*）+ 4（encoding）+ 4（ii）+ 8（di*）+ 8（lpi*）= **32字节**

**创建位置**：`setTypeInitIterator`（`t_set.c:122`），`zmalloc(sizeof(setTypeIterator))`

**关键字段生命周期**：
- `subject`：创建时传入，迭代期间不变，`setTypeReleaseIterator` 时不释放
- `encoding`：创建时从 `subject->encoding` 复制，迭代期间不变
- `ii`：intset 编码时初始化为 0，每次 `setTypeNext` 调用后 `ii++`
- `di`：hashtable 编码时 `dictGetIterator(subject->ptr)` 创建，`setTypeReleaseIterator` 时 `dictReleaseIterator` 释放
- `lpi`：始终为 NULL（Redis 7.0 中未使用）

**值域图（encoding 字段）**：

```
encoding = OBJ_ENCODING_INTSET：
  ii = 0（初始），每次 setTypeNext 后 ii++
  di = NULL（未使用）
  setTypeNext 返回：*llele = intset[ii]，*sdsele = NULL（防御性赋值）
  setTypeNext 返回值：OBJ_ENCODING_INTSET（或 -1 表示结束）

encoding = OBJ_ENCODING_HT：
  ii = 0（未使用）
  di = dictGetIterator(subject->ptr)
  setTypeNext 返回：*sdsele = dictGetKey(de)，*llele = -123456789（防御性赋值）
  setTypeNext 返回值：OBJ_ENCODING_HT（或 -1 表示结束）
```

**防御性赋值设计**：
- `setTypeNext` 中，无论哪种编码，都会给另一个指针赋"陷阱值"
- intset 时：`*sdsele = NULL`；hashtable 时：`*llele = -123456789`
- 目的：如果调用者错误地使用了不该用的指针，会立即崩溃（而非静默错误）

---

### 1.3 `intset` — 有序整数数组

**源码位置**：`intset.h:35`

```c
// intset.h:35
typedef struct intset {
    uint32_t encoding;   // ★ 整数编码类型（INT16/INT32/INT64）
    uint32_t length;     // ★ 元素数量
    int8_t contents[];   // ★ 柔性数组：实际存储整数的连续内存
} intset;
```

**sizeof**：`sizeof(intset)` = 4（encoding）+ 4（length）= **8字节**（不含 contents）

**实际内存大小**：`8 + length * element_size`，其中 element_size 由 encoding 决定

**创建位置**：`createIntsetObject`（`object.c`），`intsetNew()` 创建空 intset

**关键字段生命周期**：
- `encoding`：初始为 `INTSET_ENC_INT16`（2字节），插入更大整数时自动升级
  - `INTSET_ENC_INT16` = 2（`sizeof(int16_t)`）：存储 -32768 ~ 32767
  - `INTSET_ENC_INT32` = 4（`sizeof(int32_t)`）：存储 -2^31 ~ 2^31-1
  - `INTSET_ENC_INT64` = 8（`sizeof(int64_t)`）：存储 -2^63 ~ 2^63-1
- `length`：每次 `intsetAdd`/`intsetRemove` 后更新
- `contents`：有序存储，插入时二分查找定位，移动后续元素腾出空间

**值域图（encoding 字段）**：

```
INTSET_ENC_INT16 = 2：
  contents 中每个元素占 2 字节
  范围：-32768 ~ 32767
  512 个元素 = 8 + 512*2 = 1032 字节

INTSET_ENC_INT32 = 4：
  contents 中每个元素占 4 字节
  范围：-2147483648 ~ 2147483647
  512 个元素 = 8 + 512*4 = 2056 字节

INTSET_ENC_INT64 = 8：
  contents 中每个元素占 8 字节
  范围：-9223372036854775808 ~ 9223372036854775807
  512 个元素 = 8 + 512*8 = 4104 字节（≈4KB）

升级规则（单向，不降级）：
  插入 value 时，如果 value 超出当前 encoding 范围：
  → intsetUpgradeAndAdd：重新分配内存，将所有元素升级到新编码，再插入
  → 升级后 encoding 不会降级（即使删除了大整数）
```

**为什么 intset 有序**：
- 有序存储支持二分查找，`intsetFind` 是 O(log n)
- 插入时需要移动后续元素（O(n)），但 intset 适用于小集合（≤512），O(n) 可接受
- 有序性还使得 `SINTER` 中 intset vs intset 的交集运算可以用双指针优化

---

### 1.4 `setDictType` — Set 的 hashtable 类型

**源码位置**：`server.c:506`

```c
// server.c:506
dictType setDictType = {
    dictSdsHash,               // ★ hash 函数：SDS 字符串哈希
    NULL,                      // key dup：不复制 key（由调用者管理）
    NULL,                      // val dup：不复制 val（val 为 NULL）
    dictSdsKeyCompare,         // key compare：SDS 字符串比较
    dictSdsDestructor,         // key destructor：sdsfree 释放 key
    NULL,                      // val destructor：val 为 NULL，无需释放
    NULL,                      // allow to expand：默认允许扩容
    .no_value = 1,             // ★ 不存储 value（Set 只有 key，无 value）
    .keys_are_odd = 1          // ★ SDS 指针总是奇数，可用最低位做优化
};
```

**`no_value=1` 的内存优化**：
- 普通 dict：每个 `dictEntry` 包含 key、value、next 三个字段
- `no_value=1`：dict 内部不分配 value 空间，每个 entry 节省 8 字节
- 对于 512 个元素的 Set，节省约 512 × 8 = 4096 字节（4KB）

**`keys_are_odd=1` 的指针优化**：
- SDS 字符串的内存地址总是奇数（因为 SDS header 至少 3 字节，导致 ptr 偏移后为奇数）
- dict 可以用 key 指针的最低位做标记位（如区分 key 是否被删除），无需额外字段

---

### 1.5 `sdsReplyDictType` — SRANDMEMBER 临时 dict 类型

**源码位置**：`server.c:577`

```c
// server.c:577
dictType sdsReplyDictType = {
    dictSdsHash,                // hash 函数：SDS 字符串哈希
    NULL,                       // key dup：不复制 key
    NULL,                       // val dup：不复制 val
    dictSdsKeyCompare,          // key compare：SDS 字符串比较
    NULL,                       // key destructor：NULL（由调用者手动 sdsfree）
    NULL,                       // val destructor：NULL
    NULL                        // allow to expand：默认允许扩容
};
```

**与 `setDictType` 的区别**：
- `setDictType` 有 `dictSdsDestructor`（自动 sdsfree key），`sdsReplyDictType` 没有
- 原因：`sdsReplyDictType` 用于 SRANDMEMBER 的临时 dict，key 是临时创建的 SDS，需要在 `addReplyBulkSds` 后手动释放（`addReplyBulkSds` 会接管 SDS 的所有权）
- 如果用 `setDictType`，`dictRelease` 时会自动 sdsfree，但 `addReplyBulkSds` 已经接管了，会导致 double free

---

## 第 2 部分：算法/流程分析

### 2.1 整体架构图

```mermaid
graph TB
    subgraph "写命令族"
        A[saddCommand] --> B[setTypeCreate\n首元素决定编码]
        B --> C[setTypeAdd\n整数→intset,非整数→HT]
        C --> D{intset超限?}
        D -->|是| E[setTypeConvert\nintset→HT]
        D -->|否| F[保持intset]
        G[sremCommand] --> H[setTypeRemove\n删除后检查htNeedsResize]
        I[smoveCommand] --> J[srcset删除+dstset添加\n原子操作]
    end

    subgraph "读命令族"
        K[sismemberCommand] --> L[setTypeIsMember\nHT:dictFind,intset:intsetFind]
        M[smismemberCommand] --> N[批量SISMEMBER\n逐个调用setTypeIsMember]
        O[scardCommand] --> P[setTypeSize\nHT:dictSize,intset:intsetLen]
    end

    subgraph "随机命令族"
        Q[spopCommand] --> R{argc==3?}
        R -->|是| S[spopWithCountCommand\n两种策略]
        R -->|否| T[单个随机弹出\nsetTypeRandomElement+rewrite为SREM]
        S --> U{remaining*5>count?}
        U -->|是| V[策略2:随机弹出count个]
        U -->|否| W[策略3:保留remaining个,弹出其余]
        X[srandmemberCommand] --> Y{argc==3?}
        Y -->|是| Z[srandmemberWithCountCommand\n四种策略]
        Y -->|否| AA[单个随机返回\n不删除]
    end

    subgraph "集合运算族"
        BB[sinterCommand\nsinterCardCommand\nsinterstoreCommand] --> CC[sinterGenericCommand\n排序+迭代最小集合]
        DD[sunionCommand\nsunionstoreCommand] --> EE[sunionDiffGenericCommand\nSET_OP_UNION]
        FF[sdiffCommand\nsdiffstoreCommand] --> GG[sunionDiffGenericCommand\nSET_OP_DIFF]
        GG --> HH{sameset?}
        HH -->|是| II[结果为空]
        HH -->|否| JJ{algo1 vs algo2?}
        JJ -->|algo1| KK[迭代第一个集合\n检查其他集合]
        JJ -->|algo2| LL[加入第一个集合\n逐个删除其他集合]
    end
```

---

### 2.2 `setTypeCreate` + `setTypeAdd` — 编码选择与转换

**源码位置**：`t_set.c:42`（setTypeCreate）、`t_set.c:52`（setTypeAdd）

**解决什么问题**：根据第一个元素决定初始编码，后续插入时动态检查是否需要转换编码。

```c
// t_set.c:42
robj *setTypeCreate(sds value) {
    // ★ 第一个元素决定初始编码
    // ★ 如果是整数 → intset（内存紧凑，有序，二分查找）
    // ★ 如果不是整数 → hashtable（O(1) 查找）
    if (isSdsRepresentableAsLongLong(value,NULL) == C_OK)
        return createIntsetObject();
    return createSetObject();
}

// t_set.c:52
int setTypeAdd(robj *subject, sds value) {
    long long llval;
    if (subject->encoding == OBJ_ENCODING_HT) {
        dict *ht = subject->ptr;
        dictEntry *de = dictAddRaw(ht,value,NULL);
        if (de) {
            // ★ dictAddRaw 返回新 entry 的指针（key 尚未设置）
            // ★ 必须手动 sdsdup(value) 设置 key，因为 setDictType.key_dup=NULL
            dictSetKey(ht,de,sdsdup(value));
            dictSetVal(ht,de,NULL);  // ★ Set 无 value，设为 NULL
            return 1;
        }
    } else if (subject->encoding == OBJ_ENCODING_INTSET) {
        if (isSdsRepresentableAsLongLong(value,&llval) == C_OK) {
            uint8_t success = 0;
            subject->ptr = intsetAdd(subject->ptr,llval,&success);
            // ★ intsetAdd 可能触发 intset 升级（INT16→INT32→INT64）
            // ★ 升级时 intsetAdd 内部 zrealloc，返回新指针，必须更新 subject->ptr
            if (success) {
                size_t max_entries = server.set_max_intset_entries;
                if (max_entries >= 1<<30) max_entries = 1<<30;  // ★ 上限 1G（intset 内部限制）
                if (intsetLen(subject->ptr) > max_entries)
                    setTypeConvert(subject,OBJ_ENCODING_HT);  // ★ 超限 → 转为 hashtable
                return 1;
            }
        } else {
            // ★ 非整数元素插入 intset → 必须转为 hashtable
            setTypeConvert(subject,OBJ_ENCODING_HT);
            // ★ 转换后 subject->ptr 已是 dict，直接 dictAdd
            serverAssert(dictAdd(subject->ptr,sdsdup(value),NULL) == DICT_OK);
            return 1;
        }
    } else {
        serverPanic("Unknown set encoding");
    }
    return 0;  // ★ 元素已存在，返回 0
}
```

**设计决策**：
- **`dictAddRaw` + 手动 `dictSetKey`**：`dictAddRaw` 只分配 entry，不设置 key，允许调用者决定 key 的来源（避免不必要的 sdsdup）。这里必须 `sdsdup(value)` 是因为 `value` 是 `c->argv[j]->ptr`，生命周期由命令参数管理，不能直接存入 dict
- **`subject->ptr = intsetAdd(...)`**：intsetAdd 可能触发 zrealloc（升级编码时），返回新指针，必须更新 `subject->ptr`，否则 `subject->ptr` 指向已释放的内存
- **`max_entries >= 1<<30` 上限**：intset 内部用 `uint32_t length` 存储元素数量，最大 2^32-1，但实际限制为 1G（1<<30）以避免内存溢出

---

### 2.3 `setTypeConvert` — intset 转 hashtable

**源码位置**：`t_set.c:237`

**解决什么问题**：将 intset 编码的 Set 转换为 hashtable 编码，触发条件：元素数量超过 `set_max_intset_entries` 或插入非整数元素。

```c
// t_set.c:237
void setTypeConvert(robj *setobj, int enc) {
    setTypeIterator *si;
    // ★ 断言：只支持从 intset 转换（不支持 HT→intset 反向转换）
    serverAssertWithInfo(NULL,setobj,setobj->type == OBJ_SET &&
                             setobj->encoding == OBJ_ENCODING_INTSET);

    if (enc == OBJ_ENCODING_HT) {
        int64_t intele;
        dict *d = dictCreate(&setDictType);
        sds element;

        // ★ 预分配 dict 大小，避免渐进式 rehash
        // ★ 原因：转换时已知元素数量，一次性分配到位比多次 rehash 更高效
        dictExpand(d,intsetLen(setobj->ptr));

        // ★ 迭代 intset，将每个整数转为 SDS 字符串，插入 dict
        si = setTypeInitIterator(setobj);
        while (setTypeNext(si,&element,&intele) != -1) {
            element = sdsfromlonglong(intele);  // ★ 整数 → SDS 字符串
            serverAssert(dictAdd(d,element,NULL) == DICT_OK);
        }
        setTypeReleaseIterator(si);

        // ★ 更新 robj 的编码和指针
        setobj->encoding = OBJ_ENCODING_HT;
        zfree(setobj->ptr);  // ★ 释放旧的 intset 内存
        setobj->ptr = d;     // ★ 指向新的 dict
    } else {
        serverPanic("Unsupported set conversion");
    }
}
```

**设计决策**：
- **`dictExpand` 预分配**：转换时已知元素数量，一次性分配到位，避免 dict 在插入过程中触发多次 rehash，提升转换效率
- **转换是单向的**：只支持 intset → HT，不支持 HT → intset。原因：HT 中可能有非整数元素，无法反向转换；即使全是整数，反向转换的收益也不值得实现复杂度

---

### 2.4 `spopWithCountCommand` — SPOP COUNT 两种策略

**源码位置**：`t_set.c:457`

**解决什么问题**：从集合中随机弹出 count 个元素，根据 count 与集合大小的比例选择最优策略。

**阶段划分**：

| 阶段 | 条件 | 策略 |
|------|------|------|
| CASE 1 | `count >= size` | 返回整个集合，删除键 |
| CASE 2 | `remaining * 5 > count` | 随机弹出 count 个（count 较小） |
| CASE 3 | `remaining * 5 <= count` | 保留 remaining 个，弹出其余（count 接近 size） |

```c
// t_set.c:457（核心策略选择逻辑）
void spopWithCountCommand(client *c) {
    // ... 参数解析和 CASE 1 处理（省略）...

    unsigned long remaining = size - count;  // ★ 弹出后剩余元素数

    /* CASE 2: count 较小，remaining * 5 > count
     * 直接随机弹出 count 个元素 */
    if (remaining * SPOP_MOVE_STRATEGY_MUL > count) {
        while(count--) {
            encoding = setTypeRandomElement(set,&sdsele,&llele);
            if (encoding == OBJ_ENCODING_INTSET) {
                addReplyBulkLongLong(c,llele);
                objele = createStringObjectFromLongLong(llele);
                set->ptr = intsetRemove(set->ptr,llele,NULL);
                // ★ intsetRemove 返回新指针（可能 zrealloc），必须更新 set->ptr
            } else {
                addReplyBulkCBuffer(c,sdsele,sdslen(sdsele));
                objele = createStringObject(sdsele,sdslen(sdsele));
                setTypeRemove(set,sdsele);
            }
            // ★ 传播为 SREM 命令（而非 SPOP COUNT）
            // ★ 原因：slave 不支持随机性，必须传播确定性的 SREM
            propargv[2] = objele;
            alsoPropagate(c->db->id,propargv,3,PROPAGATE_AOF|PROPAGATE_REPL);
            decrRefCount(objele);
        }
    } else {
    /* CASE 3: count 接近 size，remaining * 5 <= count
     * 随机保留 remaining 个元素，弹出其余 */
        robj *newset = NULL;

        // ★ 随机选出 remaining 个元素，构建新集合
        while(remaining--) {
            encoding = setTypeRandomElement(set,&sdsele,&llele);
            if (encoding == OBJ_ENCODING_INTSET) {
                sdsele = sdsfromlonglong(llele);
            } else {
                sdsele = sdsdup(sdsele);  // ★ 必须 sdsdup，因为后续 setTypeRemove 会修改原 set
            }
            if (!newset) newset = setTypeCreate(sdsele);  // ★ 懒创建新集合
            setTypeAdd(newset,sdsele);
            setTypeRemove(set,sdsele);  // ★ 从原集合删除，避免重复选取
            sdsfree(sdsele);
        }

        // ★ 原集合剩余的元素就是要弹出的元素，迭代输出
        setTypeIterator *si;
        si = setTypeInitIterator(set);
        while((encoding = setTypeNext(si,&sdsele,&llele)) != -1) {
            if (encoding == OBJ_ENCODING_INTSET) {
                addReplyBulkLongLong(c,llele);
                objele = createStringObjectFromLongLong(llele);
            } else {
                addReplyBulkCBuffer(c,sdsele,sdslen(sdsele));
                objele = createStringObject(sdsele,sdslen(sdsele));
            }
            propargv[2] = objele;
            alsoPropagate(c->db->id,propargv,3,PROPAGATE_AOF|PROPAGATE_REPL);
            decrRefCount(objele);
        }
        setTypeReleaseIterator(si);

        // ★ 用新集合替换原集合（新集合只有 remaining 个元素）
        dbOverwrite(c->db,c->argv[1],newset);
    }

    // ★ 阻止命令本身传播（已通过 alsoPropagate 传播了 SREM）
    preventCommandPropagation(c);
    signalModifiedKey(c,c->db,c->argv[1]);
}
```

**设计决策**：
- **`alsoPropagate` + `preventCommandPropagation`**：SPOP 是随机命令，不能直接传播给 slave（slave 的随机结果可能不同）。必须将每次弹出转换为确定性的 `SREM` 命令传播，保证主从一致性
- **CASE 3 的"反向思维"**：当 count 接近 size 时，直接随机弹出 count 个元素需要大量随机采样（可能重复），效率低。反向思路：随机保留 remaining 个元素（remaining 很小），其余全部弹出，效率更高
- **`newset` 懒创建**：`if (!newset) newset = setTypeCreate(sdsele)` 在第一次循环时才创建，避免 remaining=0 时创建空集合

---

### 2.5 `srandmemberWithCountCommand` — SRANDMEMBER COUNT 四种策略

**源码位置**：`t_set.c:657`

**解决什么问题**：从集合中随机返回 count 个元素（不删除），根据 count 的正负和大小选择最优策略。

**阶段划分**：

| 策略 | 条件 | 方法 | 时间复杂度 |
|------|------|------|-----------|
| CASE 1 | `count < 0`（允许重复） | 直接随机采样 \|count\| 次 | O(\|count\|) |
| CASE 2 | `count >= size` | 返回全集（迭代器遍历） | O(size) |
| CASE 3 | `count * 3 > size` | 全量加入临时 dict，随机删除到 count 个 | O(size) |
| CASE 4 | `count * 3 <= size` | 随机采样直到凑够 count 个不重复元素 | O(count) 期望 |

```c
// t_set.c:657（核心策略选择逻辑）
void srandmemberWithCountCommand(client *c) {
    // ... 参数解析（省略）...

    /* CASE 1: count < 0，允许重复，直接随机采样 */
    if (!uniq || count == 1) {
        addReplyArrayLen(c,count);
        while(count--) {
            encoding = setTypeRandomElement(set,&ele,&llele);
            if (encoding == OBJ_ENCODING_INTSET) {
                addReplyBulkLongLong(c,llele);
            } else {
                addReplyBulkCBuffer(c,ele,sdslen(ele));
            }
            // ★ CLIENT_CLOSE_ASAP：客户端即将关闭，提前退出避免无效工作
            if (c->flags & CLIENT_CLOSE_ASAP) break;
        }
        return;
    }

    /* CASE 2: count >= size，返回全集 */
    if (count >= size) {
        setTypeIterator *si;
        addReplyArrayLen(c,size);
        si = setTypeInitIterator(set);
        while ((encoding = setTypeNext(si,&ele,&llele)) != -1) {
            // ... 输出元素（省略）...
        }
        setTypeReleaseIterator(si);
        return;
    }

    /* CASE 3 & 4 需要临时 dict 去重 */
    d = dictCreate(&sdsReplyDictType);  // ★ 使用 sdsReplyDictType（无 key destructor）

    /* CASE 3: count * 3 > size，count 接近 size
     * 全量加入临时 dict，随机删除到 count 个 */
    if (count * SRANDMEMBER_SUB_STRATEGY_MUL > size) {
        setTypeIterator *si;
        si = setTypeInitIterator(set);
        dictExpand(d, size);  // ★ 预分配，避免 rehash
        while ((encoding = setTypeNext(si,&ele,&llele)) != -1) {
            int retval = DICT_ERR;
            if (encoding == OBJ_ENCODING_INTSET) {
                retval = dictAdd(d,sdsfromlonglong(llele),NULL);
            } else {
                retval = dictAdd(d,sdsdup(ele),NULL);
            }
            serverAssert(retval == DICT_OK);
        }
        setTypeReleaseIterator(si);

        /* 随机删除直到剩余 count 个 */
        while (size > count) {
            dictEntry *de;
            de = dictGetFairRandomKey(d);
            // ★ dictUnlink：从 dict 中移除但不释放 entry（先 unlink 再手动 free）
            // ★ 原因：需要先获取 key 指针（sdsfree），再释放 entry
            dictUnlink(d,dictGetKey(de));
            sdsfree(dictGetKey(de));
            dictFreeUnlinkedEntry(d,de);
            size--;
        }
    }

    /* CASE 4: count * 3 <= size，count 远小于 size
     * 随机采样直到凑够 count 个不重复元素 */
    else {
        unsigned long added = 0;
        sds sdsele;
        dictExpand(d, count);
        while (added < count) {
            encoding = setTypeRandomElement(set,&ele,&llele);
            if (encoding == OBJ_ENCODING_INTSET) {
                sdsele = sdsfromlonglong(llele);
            } else {
                sdsele = sdsdup(ele);
            }
            // ★ dictAdd 失败（已存在）→ sdsfree，不计入 added
            // ★ dictAdd 成功（新元素）→ added++
            if (dictAdd(d,sdsele,NULL) == DICT_OK)
                added++;
            else
                sdsfree(sdsele);
        }
    }

    /* CASE 3 & 4: 输出临时 dict 中的元素 */
    {
        dictIterator *di;
        dictEntry *de;
        addReplyArrayLen(c,count);
        di = dictGetIterator(d);
        while((de = dictNext(di)) != NULL)
            // ★ addReplyBulkSds 接管 SDS 所有权（不需要 sdsfree）
            // ★ 这就是为什么 sdsReplyDictType 没有 key destructor
            addReplyBulkSds(c,dictGetKey(de));
        dictReleaseIterator(di);
        dictRelease(d);  // ★ dictRelease 时 key destructor=NULL，不会 double free
    }
}
```

**设计决策**：
- **`sdsReplyDictType` 无 key destructor**：`addReplyBulkSds` 接管了 SDS 的所有权（会在发送后 sdsfree），如果 `dictRelease` 时再次 sdsfree 会导致 double free。所以 `sdsReplyDictType` 的 key destructor 为 NULL
- **`dictUnlink` + `dictFreeUnlinkedEntry`**：CASE 3 中删除元素时，需要先获取 key 指针（用于 sdsfree），再释放 entry。`dictUnlink` 将 entry 从 dict 中移除但不释放，`dictFreeUnlinkedEntry` 再释放 entry 本身
- **CASE 3 vs CASE 4 的边界**：`count * 3 > size` 时用 CASE 3。例如 size=100，count=40：CASE 3 需要全量加入（100次）再删除60次=160次操作；CASE 4 需要随机采样约 40/(1-40/100)=67次（期望）。CASE 3 更优。当 count=10 时：CASE 3 需要 100+90=190次；CASE 4 需要约 10/(1-10/100)=11次。CASE 4 更优

---

### 2.6 `sinterGenericCommand` — SINTER/SINTERSTORE/SINTERCARD 统一实现

**源码位置**：`t_set.c:856`（sinterGenericCommand 实际位置）

**解决什么问题**：计算多个集合的交集，支持三种输出模式：直接返回元素、存储到目标键、只返回基数（SINTERCARD）。

```c
// t_set.c:856（核心交集算法）
void sinterGenericCommand(client *c, robj **setkeys,
                          unsigned long setnum, robj *dstkey,
                          int cardinality_only, unsigned long limit) {
    // ... 加载所有集合，检查空集合（省略）...

    /* ★ 关键优化：按集合大小升序排序
     * 原因：迭代最小集合，对每个元素检查其他集合是否包含
     * 最小集合的元素数最少，总迭代次数最少 */
    qsort(sets,setnum,sizeof(robj*),qsortCompareSetsByCardinality);

    /* ★ SINTERCARD 模式：不需要预先知道结果大小，直接计数
     * 非 SINTERCARD 模式：用 addReplyDeferredLen 占位，最后填充 */
    if (!dstkey && !cardinality_only) {
        replylen = addReplyDeferredLen(c);
    }

    /* ★ 迭代最小集合（sets[0]），对每个元素检查其他集合 */
    si = setTypeInitIterator(sets[0]);
    while((encoding = setTypeNext(si,&elesds,&intobj)) != -1) {
        for (j = 1; j < setnum; j++) {
            if (sets[j] == sets[0]) continue;  // ★ 同一个集合，跳过
            if (encoding == OBJ_ENCODING_INTSET) {
                /* ★ intset vs intset：直接 intsetFind（二分查找，O(log n)）*/
                if (sets[j]->encoding == OBJ_ENCODING_INTSET &&
                    !intsetFind((intset*)sets[j]->ptr,intobj))
                {
                    break;  // ★ 不在交集中，跳出内层循环
                /* ★ intset vs HT：将整数转为 SDS，再 setTypeIsMember */
                } else if (sets[j]->encoding == OBJ_ENCODING_HT) {
                    elesds = sdsfromlonglong(intobj);
                    if (!setTypeIsMember(sets[j],elesds)) {
                        sdsfree(elesds);
                        break;
                    }
                    sdsfree(elesds);
                }
            } else if (encoding == OBJ_ENCODING_HT) {
                if (!setTypeIsMember(sets[j],elesds)) {
                    break;
                }
            }
        }

        /* ★ j == setnum：所有集合都包含该元素，加入交集 */
        if (j == setnum) {
            if (cardinality_only) {
                cardinality++;
                /* ★ SINTERCARD LIMIT：达到 limit 提前终止，避免全量扫描 */
                if (limit && cardinality >= limit) break;
            } else if (!dstkey) {
                // 直接输出元素
                if (encoding == OBJ_ENCODING_HT)
                    addReplyBulkCBuffer(c,elesds,sdslen(elesds));
                else
                    addReplyBulkLongLong(c,intobj);
                cardinality++;
            } else {
                // 存储到目标键
                if (encoding == OBJ_ENCODING_INTSET) {
                    elesds = sdsfromlonglong(intobj);
                    setTypeAdd(dstset,elesds);
                    sdsfree(elesds);
                } else {
                    setTypeAdd(dstset,elesds);
                }
            }
        }
    }
    setTypeReleaseIterator(si);
    // ... 输出结果（省略）...
}
```

**设计决策**：
- **排序优化**：按集合大小升序排序，迭代最小集合。假设集合大小为 N1 ≤ N2 ≤ ... ≤ Nk，总操作数为 N1 × (k-1)，而不是 Nk × (k-1)
- **intset vs intset 快速路径**：两个 intset 之间的成员检查直接用 `intsetFind`（二分查找），避免将整数转为 SDS 字符串的开销
- **`SINTERCARD LIMIT` 提前终止**：当只需要知道交集基数是否超过某个阈值时，达到 limit 后立即停止，避免全量扫描

---

### 2.7 `sunionDiffGenericCommand` — SUNION/SDIFF 统一实现

**源码位置**：`t_set.c:1060`

**解决什么问题**：统一实现 SUNION 和 SDIFF，SDIFF 根据集合大小自动选择最优算法。

**SDIFF 算法选择逻辑**：

```c
// t_set.c:1090（算法选择）
if (op == SET_OP_DIFF && sets[0] && !sameset) {
    long long algo_one_work = 0, algo_two_work = 0;

    for (j = 0; j < setnum; j++) {
        if (sets[j] == NULL) continue;
        // ★ algo1 的工作量：N1 × M（N1=第一个集合大小，M=集合数量）
        algo_one_work += setTypeSize(sets[0]);
        // ★ algo2 的工作量：所有集合元素总数
        algo_two_work += setTypeSize(sets[j]);
    }

    // ★ algo1 有更好的常数因子（成员检查比插入+删除快），给它 2 倍优势
    algo_one_work /= 2;
    diff_algo = (algo_one_work <= algo_two_work) ? 1 : 2;

    if (diff_algo == 1 && setnum > 1) {
        // ★ algo1 时，将其他集合按大小降序排序
        // ★ 原因：大集合更可能包含第一个集合的元素，更早 break，减少检查次数
        qsort(sets+1,setnum-1,sizeof(robj*),qsortCompareSetsByRevCardinality);
    }
}
```

**两种 SDIFF 算法对比**：

| 算法 | 时间复杂度 | 适用场景 | 实现思路 |
|------|-----------|---------|---------|
| algo1 | O(N1 × M) | N1 小，M 少 | 迭代第一个集合，检查每个元素是否在其他集合中 |
| algo2 | O(N_total) | 所有集合元素总数少 | 先加入第一个集合，再逐个删除其他集合的元素 |

```c
// algo1 实现（t_set.c:1120）
si = setTypeInitIterator(sets[0]);
while((ele = setTypeNextObject(si)) != NULL) {
    for (j = 1; j < setnum; j++) {
        if (!sets[j]) continue;
        if (sets[j] == sets[0]) break;  // ★ sameset 检查
        if (setTypeIsMember(sets[j],ele)) break;  // ★ 在其他集合中，跳出
    }
    if (j == setnum) {
        setTypeAdd(dstset,ele);  // ★ 不在任何其他集合中，加入差集
        cardinality++;
    }
    sdsfree(ele);
}

// algo2 实现（t_set.c:1140）
for (j = 0; j < setnum; j++) {
    if (!sets[j]) continue;
    si = setTypeInitIterator(sets[j]);
    while((ele = setTypeNextObject(si)) != NULL) {
        if (j == 0) {
            if (setTypeAdd(dstset,ele)) cardinality++;  // ★ 加入第一个集合的所有元素
        } else {
            if (setTypeRemove(dstset,ele)) cardinality--;  // ★ 删除其他集合的元素
        }
        sdsfree(ele);
    }
    setTypeReleaseIterator(si);
    if (cardinality == 0) break;  // ★ 差集已空，提前终止
}
```

**设计决策**：
- **`algo_one_work /= 2`**：给 algo1 2 倍优势，因为 algo1 的成员检查（`setTypeIsMember`）比 algo2 的插入+删除操作更快（常数因子更小）
- **`sameset` 检查**：如果 `SDIFF key key`（源集合包含自身），结果必然为空，直接跳过所有计算
- **`lazyfree_lazy_server_del`**：非 STORE 模式下，临时 dstset 的释放支持懒删除（异步释放），避免大集合释放时阻塞主线程

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| intset 编码触发条件 | redis-cli OBJECT ENCODING | 纯整数 → intset |
| intset → HT 转换（非整数） | redis-cli OBJECT ENCODING | 插入非整数后 → hashtable |
| intset → HT 转换（超限） | redis-cli OBJECT ENCODING | 超过512个整数后 → hashtable |
| SPOP COUNT 两种策略 | redis-cli | 结果正确 |
| SRANDMEMBER 负数 count | redis-cli | 允许重复 |
| SINTERCARD LIMIT | redis-cli | 提前终止 |
| SDIFF sameset | redis-cli | 结果为空 |
| setTypeIterator sizeof | C 程序 | 32字节 |
| intset sizeof | C 程序 | 8字节（不含contents） |
| SPOP_MOVE_STRATEGY_MUL | C 程序 | 策略切换边界正确 |

### 3.2 C 程序验证结果

**验证 sizeof、策略切换边界（实测 ✅）**：

```c
// 验证 setTypeIterator 内存布局
// robj*(8) + encoding(4) + ii(4) + di*(8) + lpi*(8) = 32字节
sizeof(setTypeIterator_sim) = 32 ✅

// 验证 intset 内存布局
// encoding(4) + length(4) = 8字节（不含 contents）
sizeof(intset_sim) = 8 ✅

// 验证 SPOP 策略切换边界（SPOP_MOVE_STRATEGY_MUL=5）
size=100, count=17: remaining=83, 83*5=415 > 17 → 策略2 ✅
size=100, count=84: remaining=16, 16*5=80 <= 84 → 策略3 ✅
边界：remaining*5 == count 时用策略3
size=100, count=83: remaining=17, 17*5=85 > 83 → 策略2 ✅
size=100, count=84: remaining=16, 16*5=80 <= 84 → 策略3 ✅

// 验证 SRANDMEMBER 策略切换边界（SRANDMEMBER_SUB_STRATEGY_MUL=3）
size=100, count=34: 34*3=102 > 100 → 策略3 ✅
size=100, count=33: 33*3=99 <= 100 → 策略4 ✅
```

### 3.3 redis-cli 验证结果

**intset 编码验证（redis-cli 实测 ✅）**：

```bash
SADD intset_test 1 2 3 4 5
OBJECT ENCODING intset_test    → "intset" ✅（纯整数）

SADD intset_test "hello"
OBJECT ENCODING intset_test    → "hashtable" ✅（插入非整数后转换）

# 验证超限转换
for i in $(seq 1 513); do redis-cli SADD bigintset $i; done
OBJECT ENCODING bigintset      → "hashtable" ✅（超过512个整数后转换）
SCARD bigintset                → 513 ✅
```

**SRANDMEMBER 负数 count 验证（redis-cli 实测 ✅）**：

```bash
SADD myset a b c d e
SRANDMEMBER myset -10    → 10个元素，可能有重复 ✅（负数允许重复）
SRANDMEMBER myset 10     → 5个元素，无重复 ✅（正数不超过集合大小）
```

**SINTERCARD LIMIT 验证（redis-cli 实测 ✅）**：

```bash
SADD s1 a b c d e f g h i j
SADD s2 a b c d e f g h i j
SINTERCARD 2 s1 s2           → 10 ✅（完整交集基数）
SINTERCARD 2 s1 s2 LIMIT 3   → 3 ✅（提前终止，达到 limit=3 就停止）
```

**SDIFF sameset 验证（redis-cli 实测 ✅）**：

```bash
SADD myset a b c d e
SDIFF myset myset    → (empty array) ✅（自身差集为空）
```

**SPOP COUNT 策略验证（redis-cli 实测 ✅）**：

```bash
# 策略2：count 较小
SADD bigset $(seq 1 100 | tr '\n' ' ')
SPOP bigset 10    → 10个不重复元素 ✅
SCARD bigset      → 90 ✅

# 策略3：count 接近 size
SADD bigset2 $(seq 1 100 | tr '\n' ' ')
SPOP bigset2 90   → 90个不重复元素 ✅
SCARD bigset2     → 10 ✅
```

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class robj_SET {
        <<OBJ_SET>>
        type = OBJ_SET
        encoding = INTSET 或 HT
        ptr → intset 或 dict
        Redis 7.0 只有这两种编码
        setTypeIterator.lpi 为后续版本预留
    }

    class intset {
        encoding: INT16/INT32/INT64
        length: 元素数量
        contents[]: 有序整数数组
        sizeof = 8字节(不含contents)
        二分查找 O(log n)
        插入 O(n)（移动元素）
        自动升级编码（单向）
    }

    class dict_SET {
        <<setDictType>>
        no_value = 1（无value）
        keys_are_odd = 1（SDS优化）
        key: SDS字符串
        val: NULL
        O(1) 查找/插入/删除
    }

    class setTypeIterator {
        subject: robj*
        encoding: INTSET 或 HT
        ii: intset当前索引
        di: dictIterator*
        lpi: 预留(未使用)
        sizeof = 32字节
    }

    class setTypeCreate {
        首元素是整数 → intset
        首元素非整数 → hashtable
        编码由第一个元素决定
    }

    class setTypeAdd {
        intset + 整数 → intsetAdd
        intset + 非整数 → setTypeConvert(HT)
        超过512个整数 → setTypeConvert(HT)
        HT + 任意 → dictAdd
    }

    class spopWithCountCommand {
        CASE1: count>=size → 返回全集
        CASE2: remaining*5>count → 随机弹出
        CASE3: remaining*5<=count → 保留remaining个
        传播为SREM（保证主从一致）
    }

    class srandmemberWithCountCommand {
        CASE1: count<0 → 允许重复采样
        CASE2: count>=size → 返回全集
        CASE3: count*3>size → 全量加入再删除
        CASE4: count*3<=size → 随机采样去重
        临时dict用sdsReplyDictType
    }

    class sinterGenericCommand {
        按大小排序集合
        迭代最小集合
        intset vs intset: intsetFind
        intset vs HT: 转SDS再查找
        SINTERCARD LIMIT提前终止
    }

    class sunionDiffGenericCommand {
        UNION: 遍历所有集合setTypeAdd
        DIFF sameset: 结果为空
        DIFF algo1: O(N1*M) 迭代第一个集合
        DIFF algo2: O(N_total) 加入再删除
        algo选择: algo_one_work/2 vs algo_two_work
    }

    robj_SET --> intset : ptr(INTSET编码)
    robj_SET --> dict_SET : ptr(HT编码)
    setTypeIterator --> robj_SET : subject
    setTypeIterator --> dict_SET : di(dictIterator)
    setTypeCreate --> robj_SET : 创建
    setTypeAdd --> intset : intsetAdd
    setTypeAdd --> dict_SET : dictAdd
    setTypeAdd --> sinterGenericCommand : 存储交集结果
    spopWithCountCommand --> setTypeIterator : CASE3迭代
    srandmemberWithCountCommand --> setTypeIterator : CASE2/3迭代
    sinterGenericCommand --> setTypeIterator : 迭代最小集合
    sunionDiffGenericCommand --> setTypeIterator : 迭代各集合

    note for intset "升级规则(单向):\nINT16→INT32→INT64\n不会降级\n默认最大512个元素"
    note for dict_SET "no_value=1: 不存value\nkeys_are_odd=1: SDS指针优化\nsetDictType有key destructor\nsdsReplyDictType无key destructor"
    note for spopWithCountCommand "SPOP_MOVE_STRATEGY_MUL=5\nremaining*5>count → 策略2\nremaining*5<=count → 策略3\n传播为SREM保证主从一致"
```

---

## 第 5 部分：总结

### 5.1 数据结构层面

| 结构/常量 | 核心设计 |
|---------|---------|
| `setTypeIterator` | 封装 intset/hashtable 迭代器；防御性赋值（陷阱值）避免误用；`lpi` 字段预留未使用 |
| `intset` | 有序整数数组，8字节头部+柔性数组；自动升级编码（INT16→INT32→INT64，单向）；二分查找 O(log n) |
| `setDictType` | `no_value=1`（不存 value，节省内存）；`keys_are_odd=1`（SDS 指针优化）；有 key destructor |
| `sdsReplyDictType` | 无 key destructor（`addReplyBulkSds` 接管 SDS 所有权，避免 double free） |
| `set_max_intset_entries=512` | 512 个 int64 ≈ 4KB，适合 CPU 缓存；超限后单向转为 hashtable |
| `SPOP_MOVE_STRATEGY_MUL=5` | `remaining*5>count` 用策略2（随机弹出），否则用策略3（保留剩余） |
| `SRANDMEMBER_SUB_STRATEGY_MUL=3` | `count*3>size` 用策略3（全量加入再删除），否则用策略4（随机采样） |

### 5.2 算法层面

| 算法 | 核心思路 | 关键约束 |
|------|---------|---------|
| **`setTypeCreate`** | 首元素决定编码：整数→intset，非整数→HT | 编码由第一个元素决定，后续插入可能触发转换 |
| **`setTypeAdd`** | intset 插入整数时检查超限；插入非整数时立即转 HT | `subject->ptr = intsetAdd(...)` 必须更新指针（intset 可能 zrealloc） |
| **`setTypeConvert`** | intset→HT：`dictExpand` 预分配，迭代转换 | 单向转换，不支持 HT→intset |
| **`spopWithCountCommand`** | 两种策略：count 小时随机弹出，count 大时保留剩余 | `alsoPropagate` 传播 SREM，`preventCommandPropagation` 阻止 SPOP 传播 |
| **`srandmemberWithCountCommand`** | 四种策略：负数/全集/大count/小count | `sdsReplyDictType` 无 key destructor，`addReplyBulkSds` 接管所有权 |
| **`sinterGenericCommand`** | 排序后迭代最小集合；intset vs intset 快速路径；SINTERCARD LIMIT 提前终止 | `addReplyDeferredLen` 延迟长度 |
| **`sunionDiffGenericCommand`** | SDIFF 自动选择 algo1/algo2；`algo_one_work/2` 给 algo1 优势 | `sameset` 检查；`lazyfree_lazy_server_del` 支持异步释放 |

**t_set.c 的本质**：一个**双编码自适应 + 多策略随机采样 + 集合运算算法自动选择**的集合命令实现层。核心设计哲学是"根据数据特征自动选择最优策略"：编码选择（intset vs HT）、SPOP 策略（随机弹出 vs 保留剩余）、SRANDMEMBER 策略（四种）、SDIFF 算法（algo1 vs algo2）都是自动选择的，用户无需感知。
