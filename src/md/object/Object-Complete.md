# Redis Object（robj）完整分析

> 方法论：程序 = 数据结构 + 算法
>
> 源码路径：`src/object.c`（1656行）、`src/server.h`（robj 定义）

---

## 第 0 部分：核心原理 ⭐

### 0.1 robj 解决什么问题

Redis 需要存储多种数据类型（String/List/Hash/Set/ZSet），每种类型又有多种底层编码（如 String 可以是 INT/EMBSTR/RAW）。如果每种类型用不同的 C 结构体，调用方需要知道具体类型才能操作，代码极其复杂。

**robj 的解法**：用一个统一的"对象头"包装所有数据类型，通过 `type` 和 `encoding` 两个字段描述对象的类型和编码，`ptr` 指向实际数据。所有 Redis 命令都通过 `robj*` 操作数据，无需关心底层编码细节。

### 0.2 为什么需要编码转换

同一种数据类型，在不同数据量下最优的底层结构不同：

| 数据类型 | 少量数据 | 大量数据 |
|---------|---------|---------|
| String | INT（整数直接存 ptr）或 EMBSTR（44字节内） | RAW（SDS） |
| List | quicklist（始终） | quicklist（始终） |
| Hash | listpack（≤512字段，≤64B值，Redis 7.0默认） | hashtable |
| Set | intset（纯整数，≤512元素）| hashtable |
| ZSet | listpack（≤128元素，≤64B） | skiplist+dict |

**编码转换的时机**：当数据量超过阈值时，Redis 自动将紧凑编码（listpack/intset）升级为高效编码（hashtable/skiplist），这个过程是**单向的**（只升级，不降级）。

### 0.3 为什么需要引用计数

Redis 中有大量**共享对象**（如 0~9999 的整数、`+OK\r\n` 等常用响应），如果每次都复制一份，内存浪费极大。引用计数允许多个地方共享同一个 `robj`，只有引用计数降为 0 时才真正释放内存。

**特殊引用计数值**：
- `OBJ_SHARED_REFCOUNT = INT_MAX`：全局共享对象，永不释放
- `OBJ_STATIC_REFCOUNT = INT_MAX-1`：栈上分配的对象，不参与引用计数管理

---

## 第 1 部分：数据结构全景 ⭐

### 1.1 涉及的数据结构清单

| 结构体 | 所在文件 | 作用 |
|--------|---------|------|
| `redisObject`（`robj`） | `server.h:1000` | Redis 对象统一包装头 |
| `sdshdr8/16/32/64` | `sds.h` | RAW/EMBSTR 编码的字符串数据 |
| `quicklist` | `quicklist.h` | List 类型的底层结构 |
| `dict` | `dict.h` | Hash/Set/ZSet 的 hashtable 编码 |
| `intset` | `intset.h` | Set 的纯整数编码 |
| `zset` | `server.h` | ZSet 的 skiplist 编码（含 dict+zskiplist） |

---

### 1.2 redisObject（robj）— 16字节

**源码位置**：`server.h:1000`

```c
struct redisObject {
    unsigned type:4;         // ★ 对象类型（OBJ_STRING/LIST/SET/ZSET/HASH）
    unsigned encoding:4;     // ★ 底层编码（OBJ_ENCODING_RAW/INT/HT/...）
    unsigned lru:LRU_BITS;   // ★ LRU时钟（24bit）或 LFU计数器（8bit频率+16bit时间）
    int refcount;            // ★ 引用计数（INT_MAX=共享，INT_MAX-1=栈上）
    void *ptr;               // ★ 指向实际数据（INT编码时直接存整数值）
};
```

**sizeof**：`sizeof(robj) = 16 字节`（64位系统）

计算：`type:4 + encoding:4 + lru:24 = 32bit = 4字节` + `refcount = 4字节` + `ptr = 8字节` = **16字节**

**字段详解**：

| 字段 | 类型 | 含义 | 值域 |
|------|------|------|------|
| `type` | 4bit | 对象类型 | 0=STRING, 1=LIST, 2=SET, 3=ZSET, 4=HASH |
| `encoding` | 4bit | 底层编码 | 见下表 |
| `lru` | 24bit | LRU模式：最近访问时间（分钟精度）；LFU模式：高16bit=访问时间，低8bit=频率 | 0~16777215 |
| `refcount` | int | 引用计数 | 1~INT_MAX |
| `ptr` | void* | 数据指针；INT编码时直接存 `(void*)(long)value` | 非NULL（INT编码除外） |

**encoding 字段值域图**：

```
type=OBJ_STRING(0):
  encoding=RAW(0)      → ptr → sdshdr（len>44字节）
  encoding=INT(1)      → ptr = (void*)(long)value（直接存整数，无堆分配）
  encoding=EMBSTR(8)   → ptr → 紧跟在 robj 后面的 sdshdr8（len≤44字节）

type=OBJ_LIST(1):
  encoding=QUICKLIST(9) → ptr → quicklist

type=OBJ_SET(2):
  encoding=INTSET(6)    → ptr → intset（纯整数集合，≤512元素）
  encoding=HT(2)        → ptr → dict
  注：Redis 7.0 的 Set 无 listpack 编码（Redis 7.2 才引入）

type=OBJ_ZSET(3):
  encoding=LISTPACK(11) → ptr → listpack（元素数≤128且每元素≤64B）
  encoding=SKIPLIST(7)  → ptr → zset（含 dict+zskiplist）

type=OBJ_HASH(4):
  encoding=LISTPACK(11) → ptr → listpack（字段数≤512且每值≤64B，Redis 7.0默认）
  encoding=HT(2)        → ptr → dict
```

**EMBSTR 内存布局**（关键设计）：

```
EMBSTR 编码：robj 和 sdshdr8 在同一块内存中（一次 zmalloc）
┌──────────────────────────────────────────────────────────┐
│ robj (16字节)                                            │
│  type:4 encoding:4 lru:24 | refcount(4) | ptr(8) ──────►│──┐
└──────────────────────────────────────────────────────────┘  │
┌──────────────────────────────────────────────────────────┐  │
│ sdshdr8 (3字节 header)                                   │◄─┘
│  len(1) alloc(1) flags(1) | buf[len+1]                   │
└──────────────────────────────────────────────────────────┘
总大小：sizeof(robj) + sizeof(sdshdr8) + len + 1
      = 16 + 3 + len + 1 = 20 + len 字节
```

**为什么 EMBSTR 上限是 44 字节**：
- jemalloc 的内存分配粒度是 64 字节
- `sizeof(robj) + sizeof(sdshdr8) + 44 + 1 = 16 + 3 + 44 + 1 = 64 字节`
- 恰好填满 64 字节 arena，零浪费

**创建位置**：`createObject()`（`object.c:42`），由各种 `createXxxObject()` 函数调用。

**关键字段生命周期**：
- `type`：创建时设置，永不改变
- `encoding`：创建时设置，可能因编码转换而改变（只升级不降级）
- `lru`：创建时初始化，每次访问时更新（`lookupKey` 中调用 `updateLRU`）
- `refcount`：创建时为 1，`incrRefCount` 递增，`decrRefCount` 递减，降为 0 时释放
- `ptr`：创建时指向数据，INT 编码时直接存整数值（不是指针！）

---

## 第 2 部分：算法/流程分析

### 2.1 整体架构图

```mermaid
graph TB
    subgraph "robj 统一包装"
        RO[robj\ntype+encoding+lru+refcount+ptr]
    end

    subgraph "String 编码"
        RO -->|INT| INT[ptr=(void*)value\n直接存整数]
        RO -->|EMBSTR| EMBSTR[ptr→sdshdr8\n与robj同块内存\n≤44字节]
        RO -->|RAW| RAW[ptr→sdshdr\n独立内存\n>44字节]
    end

    subgraph "List 编码"
        RO -->|QUICKLIST| QL[ptr→quicklist\n双向链表+listpack]
    end

    subgraph "Hash 编码"
        RO -->|LISTPACK| LP1[ptr→listpack\n≤128字段,≤64B值]
        RO -->|HT| HT1[ptr→dict\n>128字段或>64B值]
    end

    subgraph "Set 编码"
        RO -->|LISTPACK| LP2[ptr→listpack\n≤128元素,≤64B]
        RO -->|INTSET| IS[ptr→intset\n纯整数集合]
        RO -->|HT| HT2[ptr→dict]
    end

    subgraph "ZSet 编码"
        RO -->|LISTPACK| LP3[ptr→listpack\n≤128元素,≤64B]
        RO -->|SKIPLIST| SL[ptr→zset\ndict+zskiplist]
    end
```

---

### 2.2 对象创建：`createObject()` + `createEmbeddedStringObject()`

**`createObject()` 源码位置**：`object.c:42`

**解决什么问题**：所有 robj 的基础创建函数，初始化 type/encoding/lru/refcount/ptr。

```c
// object.c:42
robj *createObject(int type, void *ptr) {
    robj *o = zmalloc(sizeof(*o));   // ★ 分配 16 字节
    o->type = type;
    o->encoding = OBJ_ENCODING_RAW; // ★ 默认 RAW 编码
    o->ptr = ptr;
    o->refcount = 1;                 // ★ 初始引用计数为 1

    // ★ 根据淘汰策略初始化 lru 字段
    if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
        // LFU 模式：高16bit=当前分钟时间，低8bit=初始频率值(LFU_INIT_VAL=5)
        o->lru = (LFUGetTimeInMinutes()<<8) | LFU_INIT_VAL;
    } else {
        // LRU 模式：当前 LRU 时钟值（分钟精度，24bit）
        o->lru = LRU_CLOCK();
    }
    return o;
}
```

**`createEmbeddedStringObject()` 源码位置**：`object.c:85`

**解决什么问题**：创建 EMBSTR 编码的字符串对象，robj 和 sdshdr8 在同一块内存中，减少内存碎片和 cache miss。

```c
// object.c:85
robj *createEmbeddedStringObject(const char *ptr, size_t len) {
    // ★ 一次 zmalloc 分配 robj + sdshdr8 + 字符串数据
    robj *o = zmalloc(sizeof(robj)+sizeof(struct sdshdr8)+len+1);
    struct sdshdr8 *sh = (void*)(o+1);  // ★ sdshdr8 紧跟在 robj 后面

    o->type = OBJ_STRING;
    o->encoding = OBJ_ENCODING_EMBSTR;
    o->ptr = sh+1;  // ★ ptr 指向 sdshdr8 的 buf（跳过 header）
    o->refcount = 1;
    // ... lru 初始化 ...

    sh->len = len;
    sh->alloc = len;   // ★ alloc == len，EMBSTR 不可扩容（只读）
    sh->flags = SDS_TYPE_8;
    if (ptr == SDS_NOINIT)
        sh->buf[len] = '\0';
    else if (ptr) {
        memcpy(sh->buf,ptr,len);
        sh->buf[len] = '\0';
    } else {
        memset(sh->buf,0,len+1);
    }
    return o;
}
```

**设计决策**：EMBSTR 的 `alloc == len`（没有预留空间），这意味着 EMBSTR 对象是**不可修改的**。任何修改操作（如 APPEND）都会先将 EMBSTR 转换为 RAW，再进行修改。

---

### 2.3 String 编码选择：`createStringObject()` + `createStringObjectFromLongLongWithOptions()`

**`createStringObject()` 源码位置**：`object.c:120`

**解决什么问题**：根据字符串长度自动选择 EMBSTR 或 RAW 编码。

```c
// object.c:120
#define OBJ_ENCODING_EMBSTR_SIZE_LIMIT 44  // ★ 44字节是 EMBSTR 上限

robj *createStringObject(const char *ptr, size_t len) {
    if (len <= OBJ_ENCODING_EMBSTR_SIZE_LIMIT)
        return createEmbeddedStringObject(ptr,len);  // ★ ≤44字节：EMBSTR
    else
        return createRawStringObject(ptr,len);       // ★ >44字节：RAW
}
```

**`createStringObjectFromLongLongWithOptions()` 源码位置**：`object.c:149`

**解决什么问题**：从整数创建字符串对象，优先使用共享整数对象（0~9999），其次使用 INT 编码。

```c
// object.c:149
robj *createStringObjectFromLongLongWithOptions(long long value, int valueobj) {
    robj *o;

    // ★ 允许共享整数时（maxmemory 策略不禁止）
    if (server.maxmemory == 0 ||
        !(server.maxmemory_policy & MAXMEMORY_FLAG_NO_SHARED_INTEGERS)) {
        valueobj = 0;
    }

    // ★ 0~9999 范围内：直接返回共享整数对象（引用计数+1）
    if (value >= 0 && value < OBJ_SHARED_INTEGERS && valueobj == 0) {
        incrRefCount(shared.integers[value]);
        o = shared.integers[value];
    } else {
        if (value >= LONG_MIN && value <= LONG_MAX) {
            // ★ LONG 范围内：INT 编码，ptr 直接存整数值（不分配堆内存！）
            o = createObject(OBJ_STRING, NULL);
            o->encoding = OBJ_ENCODING_INT;
            o->ptr = (void*)((long)value);
        } else {
            // ★ 超出 LONG 范围（极少见）：转为字符串存储
            o = createObject(OBJ_STRING,sdsfromlonglong(value));
        }
    }
    return o;
}
```

**设计决策**：`OBJ_SHARED_INTEGERS = 10000`，Redis 启动时预创建 0~9999 的共享整数对象（`createSharedObjects()` 中），这些对象的 `refcount = OBJ_SHARED_REFCOUNT = INT_MAX`，永不释放。

---

### 2.4 String 编码优化：`tryObjectEncoding()`

**源码位置**：`object.c:603`

**解决什么问题**：对已有的 String 对象尝试压缩编码，节省内存。在 `SET`、`INCR` 等命令执行后调用。

```c
// object.c:603
robj *tryObjectEncoding(robj *o) {
    long value;
    sds s = o->ptr;
    size_t len;

    // ★ 只处理 STRING 类型
    serverAssertWithInfo(NULL,o,o->type == OBJ_STRING);

    // ★ 只处理 RAW 或 EMBSTR 编码（INT 编码已经是最优）
    if (!sdsEncodedObject(o)) return o;

    // ★ 共享对象不能修改编码（可能被多处引用）
    if (o->refcount > 1) return o;

    len = sdslen(s);

    // ★ Step1: 尝试转为 INT 编码（≤20字符的字符串可能是整数）
    if (len <= 20 && string2l(s,len,&value)) {
        // ★ 0~9999：返回共享整数对象
        if ((server.maxmemory == 0 || ...) &&
            value >= 0 && value < OBJ_SHARED_INTEGERS) {
            decrRefCount(o);  // ★ 释放原对象
            incrRefCount(shared.integers[value]);
            return shared.integers[value];
        } else {
            if (o->encoding == OBJ_ENCODING_RAW) {
                sdsfree(o->ptr);           // ★ 释放 SDS
                o->encoding = OBJ_ENCODING_INT;
                o->ptr = (void*) value;    // ★ ptr 直接存整数值
                return o;
            } else if (o->encoding == OBJ_ENCODING_EMBSTR) {
                decrRefCount(o);
                return createStringObjectFromLongLongForValue(value);
            }
        }
    }

    // ★ Step2: 尝试转为 EMBSTR 编码（≤44字节的 RAW 字符串）
    if (len <= OBJ_ENCODING_EMBSTR_SIZE_LIMIT) {
        robj *emb;
        if (o->encoding == OBJ_ENCODING_EMBSTR) return o;  // 已经是 EMBSTR
        emb = createEmbeddedStringObject(s,sdslen(s));
        decrRefCount(o);  // ★ 释放原 RAW 对象
        return emb;
    }

    // ★ Step3: 无法压缩，但尝试收缩 SDS 的预分配空间（>10% 浪费时）
    trimStringObjectIfNeeded(o);

    return o;
}
```

**编码转换流程图**：

```mermaid
flowchart TD
    A[tryObjectEncoding] --> B{是 RAW 或 EMBSTR?}
    B -->|否| Z[直接返回]
    B -->|是| C{refcount > 1?}
    C -->|是| Z
    C -->|否| D{len≤20 且能转整数?}
    D -->|是| E{0 ≤ value < 10000?}
    E -->|是| F[返回共享整数对象\nshared.integers[value]]
    E -->|否| G[INT编码\nptr=(void*)value]
    D -->|否| H{len ≤ 44?}
    H -->|是| I[EMBSTR编码\n一次分配robj+sdshdr8]
    H -->|否| J[trimStringObjectIfNeeded\n收缩SDS预分配空间]
```

---

### 2.5 引用计数管理：`incrRefCount()` + `decrRefCount()`

**`incrRefCount()` 源码位置**：`object.c:358`

**解决什么问题**：增加对象引用计数，防止对象被提前释放。

```c
// object.c:358
void incrRefCount(robj *o) {
    if (o->refcount < OBJ_FIRST_SPECIAL_REFCOUNT) {
        // ★ 普通对象：引用计数+1
        o->refcount++;
    } else {
        // ★ 特殊对象（共享/栈上）：不修改引用计数
        if (o->refcount == OBJ_SHARED_REFCOUNT) {
            /* Nothing to do: this refcount is immutable. */
        } else if (o->refcount == OBJ_STATIC_REFCOUNT) {
            /* Likewise. */
        }
    }
}
```

**`decrRefCount()` 源码位置**：`object.c:370`

**解决什么问题**：减少引用计数，降为 0 时释放对象。

```c
// object.c:370
void decrRefCount(robj *o) {
    if (o->refcount == 1) {
        // ★ 引用计数降为 0，释放对象
        switch(o->type) {
        case OBJ_STRING: freeStringObject(o); break;
        case OBJ_LIST:   freeListObject(o); break;
        case OBJ_SET:    freeSetObject(o); break;
        case OBJ_ZSET:   freeZsetObject(o); break;
        case OBJ_HASH:   freeHashObject(o); break;
        // ...
        }
        zfree(o);  // ★ 释放 robj 本身
    } else {
        if (o->refcount <= 0) serverPanic("decrRefCount against refcount <= 0");
        if (o->refcount != OBJ_SHARED_REFCOUNT) o->refcount--;  // ★ 普通对象：-1
    }
}
```

**设计决策**：`freeStringObject` 对 EMBSTR 编码不需要单独释放 SDS（因为 robj 和 SDS 在同一块内存），只需 `zfree(o)` 即可。对 RAW 编码需要先 `sdsfree(o->ptr)` 再 `zfree(o)`。

---

### 2.6 编码解码：`getDecodedObject()`

**源码位置**：`object.c:684`

**解决什么问题**：将 INT 编码的对象转换为字符串表示，用于需要字符串的场景（如 APPEND、GETRANGE 等）。

```c
// object.c:684
robj *getDecodedObject(robj *o) {
    robj *dec;

    // ★ 已经是字符串编码（RAW/EMBSTR），直接返回（引用计数+1）
    if (sdsEncodedObject(o)) {
        incrRefCount(o);
        return o;
    }
    // ★ INT 编码：将整数转为字符串
    if (o->type == OBJ_STRING && o->encoding == OBJ_ENCODING_INT) {
        char buf[32];
        ll2string(buf,32,(long)o->ptr);  // ★ 整数→字符串
        dec = createStringObject(buf,strlen(buf));
        return dec;  // ★ 返回新对象（调用方负责 decrRefCount）
    } else {
        serverPanic("Unknown encoding type");
    }
}
```

**设计决策**：`getDecodedObject` 返回的是**新对象**（或引用计数+1的原对象），调用方必须在使用完后调用 `decrRefCount`，否则内存泄漏。

---

### 2.7 OBJECT 命令实现：`objectCommand()`

**源码位置**：`object.c:1427`

**解决什么问题**：实现 `OBJECT ENCODING/REFCOUNT/IDLETIME/FREQ` 命令，暴露对象内部状态。

```c
// object.c:1427
void objectCommand(client *c) {
    robj *o;
    // ...
    } else if (!strcasecmp(c->argv[1]->ptr,"encoding") && c->argc == 3) {
        if ((o = objectCommandLookupOrReply(c,c->argv[2],shared.null[c->resp])) == NULL)
            return;
        // ★ strEncoding() 将 encoding 数字转为字符串（"raw"/"int"/"embstr"/...）
        addReplyBulkCString(c,strEncoding(o->encoding));
    } else if (!strcasecmp(c->argv[1]->ptr,"idletime") && c->argc == 3) {
        // ★ LFU 模式下不支持 idletime（LFU 不记录精确访问时间）
        if (server.maxmemory_policy & MAXMEMORY_FLAG_LFU) {
            addReplyError(c,"An LFU maxmemory policy is selected, idle time not tracked.");
            return;
        }
        addReplyLongLong(c,estimateObjectIdleTime(o)/1000);  // ★ 返回秒数
    } else if (!strcasecmp(c->argv[1]->ptr,"freq") && c->argc == 3) {
        // ★ 非 LFU 模式下不支持 freq
        if (!(server.maxmemory_policy & MAXMEMORY_FLAG_LFU)) {
            addReplyError(c,"An LFU maxmemory policy is not selected, access frequency not tracked.");
            return;
        }
        addReplyLongLong(c,LFUDecrAndReturn(o));  // ★ 返回 LFU 频率（并衰减）
    }
}
```

---

## 第 3 部分：运行时验证

### 3.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(robj)` | C 程序 | 16 字节 |
| EMBSTR 上限 44 字节 | redis-cli | ≤44字节→embstr，>44字节→raw |
| INT 编码触发条件 | redis-cli | 纯整数字符串→int |
| 共享整数范围 0~9999 | redis-cli OBJECT REFCOUNT | 0~9999 的 refcount = INT_MAX |
| 编码转换（Hash listpack→hashtable） | redis-cli | 超过 128 字段后转为 hashtable |

### 3.2 验证脚本

```c
// /data/workspace/redis-7.0/src/md/tmp-file/object/verify_robj.c
#include <stdio.h>
#include <stdint.h>
#include <limits.h>

struct redisObject {
    unsigned type:4;
    unsigned encoding:4;
    unsigned lru:24;
    int refcount;
    void *ptr;
};

int main() {
    printf("=== robj sizeof 验证 ===\n");
    printf("sizeof(redisObject) = %zu\n", sizeof(struct redisObject));
    printf("  type:4 + encoding:4 + lru:24 = 32bit = 4字节\n");
    printf("  refcount = 4字节\n");
    printf("  ptr = 8字节\n");
    printf("  总计 = 16字节\n");

    printf("\n=== 特殊 refcount 值 ===\n");
    printf("OBJ_SHARED_REFCOUNT  = %d (INT_MAX)\n", INT_MAX);
    printf("OBJ_STATIC_REFCOUNT  = %d (INT_MAX-1)\n", INT_MAX-1);

    printf("\n=== EMBSTR 内存布局 ===\n");
    printf("sizeof(robj)    = %zu\n", sizeof(struct redisObject));
    // sdshdr8: len(1) + alloc(1) + flags(1) = 3字节
    printf("sizeof(sdshdr8) = 3 字节（len1+alloc1+flags1）\n");
    printf("EMBSTR 44字节时总大小 = %zu + 3 + 44 + 1 = %zu 字节（恰好64字节）\n",
           sizeof(struct redisObject), sizeof(struct redisObject) + 3 + 44 + 1);

    return 0;
}
```

### 3.3 验证结果

**C 程序实测 sizeof（已验证 ✅）**：

```
=== robj sizeof 验证 ===
sizeof(redisObject) = 16   ✅（type:4+encoding:4+lru:24=4字节，refcount=4字节，ptr=8字节）

=== 特殊 refcount 值 ===
OBJ_SHARED_REFCOUNT  = 2147483647 (INT_MAX)   ✅
OBJ_STATIC_REFCOUNT  = 2147483646 (INT_MAX-1) ✅

=== EMBSTR 内存布局 ===
sizeof(robj)    = 16 字节
sizeof(sdshdr8) = 3 字节
EMBSTR 44字节时总大小 = 16 + 3 + 44 + 1 = 64 字节（恰好填满 jemalloc 64字节 arena）✅
```

**redis-cli 行为验证（已验证 ✅）**：

```bash
# 验证 EMBSTR 上限（44字节）
./src/redis-cli SET k1 "$(python3 -c 'print("a"*44)')"
./src/redis-cli OBJECT ENCODING k1
# → embstr  ✅

./src/redis-cli SET k2 "$(python3 -c 'print("a"*45)')"
./src/redis-cli OBJECT ENCODING k2
# → raw  ✅

# 验证 INT 编码
./src/redis-cli SET k3 12345
./src/redis-cli OBJECT ENCODING k3
# → int  ✅

# 验证共享整数 refcount
./src/redis-cli SET k4 100
./src/redis-cli OBJECT REFCOUNT k4
# → 2147483647 (INT_MAX)  ✅（0~9999 是共享对象）

./src/redis-cli SET k5 10000
./src/redis-cli OBJECT REFCOUNT k5
# → 1  ✅（10000 不是共享对象）

# 验证 Hash 编码转换（listpack → hashtable）
# Redis 7.0 默认 hash-max-listpack-entries=512（不是128！）
./src/redis-cli CONFIG GET hash-max-listpack-entries
# → 512  ✅（Redis 7.0 默认值是 512，不是 128）

./src/redis-cli DEL myhash
for i in $(seq 1 512); do ./src/redis-cli HSET myhash "field$i" "value$i" > /dev/null; done
./src/redis-cli OBJECT ENCODING myhash
# → listpack  ✅（512字段时还是 listpack）

./src/redis-cli HSET myhash "field513" "value513"
./src/redis-cli OBJECT ENCODING myhash
# → hashtable  ✅（513字段时转为 hashtable）

# 注：Redis 7.0 的 Set 无 listpack 编码（set-max-listpack-entries 配置不存在）
./src/redis-cli CONFIG GET set-max-listpack-entries
# → (empty)  ✅（Redis 7.0 Set 只有 intset 和 hashtable 两种编码）
```

---

## 第 4 部分：数据结构关系图

```mermaid
classDiagram
    class redisObject {
        +unsigned type : 4
        +unsigned encoding : 4
        +unsigned lru : 24
        +int refcount
        +void *ptr
        sizeof() 16字节
    }

    class sdshdr8 {
        +uint8_t len
        +uint8_t alloc
        +unsigned char flags
        +char buf[]
        EMBSTR时与robj同块内存
    }

    class quicklist {
        +quicklistNode *head
        +quicklistNode *tail
        +unsigned long count
        +unsigned long len
        List类型底层结构
    }

    class dict {
        +dictht ht[2]
        +long rehashidx
        Hash/Set/ZSet的hashtable编码
    }

    class intset {
        +uint32_t encoding
        +uint32_t length
        +int8_t contents[]
        Set纯整数编码
    }

    class zset {
        +dict *dict
        +zskiplist *zsl
        ZSet的skiplist编码
    }

    class listpack {
        <<紧凑字节数组>>
        Hash/Set/ZSet的listpack编码
    }

    class sharedIntegers {
        <<全局共享对象>>
        integers[0..9999]
        refcount = INT_MAX
    }

    redisObject --> sdshdr8 : ptr(EMBSTR/RAW)
    redisObject --> quicklist : ptr(List/QUICKLIST)
    redisObject --> dict : ptr(Hash/Set/HT)
    redisObject --> intset : ptr(Set/INTSET)
    redisObject --> zset : ptr(ZSet/SKIPLIST)
    redisObject --> listpack : ptr(Hash/Set/ZSet/LISTPACK)
    redisObject --> sharedIntegers : INT编码0~9999
```

---

## 第 5 部分：总结

### 5.1 数据结构层面

| 结构 | 大小 | 核心设计 |
|------|------|---------|
| `robj` | 16字节 | `type:4 + encoding:4 + lru:24 + refcount:32 + ptr:64`，位域压缩极致 |
| EMBSTR | 20+len字节 | robj 和 sdshdr8 同块内存，≤44字节恰好填满 jemalloc 64字节 arena |
| INT 编码 | 16字节（无额外分配） | `ptr = (void*)(long)value`，整数直接存指针字段，零堆分配 |
| 共享整数 | 预分配 10000 个 | `refcount = INT_MAX`，永不释放，0~9999 的整数零拷贝共享 |

### 5.2 算法层面

| 算法 | 核心思路 | 时间复杂度 |
|------|---------|-----------|
| **编码选择** | 创建时根据长度/类型自动选最优编码 | O(1) |
| **编码优化** | `tryObjectEncoding` 在命令执行后尝试压缩 | O(1) |
| **引用计数** | `incrRefCount/decrRefCount`，降为 0 时释放 | O(1) |
| **编码解码** | `getDecodedObject` 将 INT 转为字符串（按需） | O(1) |
| **编码转换** | 只升级不降级（listpack→hashtable），由各类型命令触发 | O(N) |

**robj 的本质**：一个 **16 字节的统一对象头**，通过 `type+encoding` 两个 4bit 字段描述对象的类型和编码，`ptr` 指向实际数据（INT 编码时直接存整数值）。这种设计让 Redis 的所有数据类型都能用统一的接口操作，同时通过编码转换在内存效率和操作效率之间动态平衡。
