---
name: source-code-depth
description: "源码深度分析规范。分析 Redis C 源码时，确保算法描述达到源码级深度而非伪代码级别。核心要求：禁止伪代码，必须使用真实源码+逐行注释+设计解释，达到 L4 深度标准。"
---

# Source-Code-Depth：源码级深度分析规范

## 核心教训

**用伪代码/自然语言概括算法流程 = 没有深度 = 必然返工。**

---

## 硬性规则

### 规则 1：算法描述必须使用真实源码（禁止伪代码）

**禁止**的做法：
```
// 渐进式 rehash：每次操作迁移一个 bucket，直到迁移完成
function dictRehash(d, n): move n buckets from ht[0] to ht[1]
```

**正确**的做法：
```c
// dict.c:195  ← 标注源码文件和行号
int dictRehash(dict *d, int n) {
    int empty_visits = n*10; /* Max number of empty buckets to visit. */
    if (!dictIsRehashing(d)) return 0;  // ★ 未在 rehash 直接返回

    while(n-- && d->ht_used[0] != 0) {
        dictEntry *de, *nextde;
        assert(DICTHT_SIZE(d->ht_size_exp[0]) > (unsigned long)d->rehashidx);
        while(d->ht_table[0][d->rehashidx] == NULL) {  // ★ 跳过空 bucket
            d->rehashidx++;
            if (--empty_visits == 0) return 1;  // ★ 防止空 bucket 过多导致阻塞主线程
        }
        de = d->ht_table[0][d->rehashidx];
        /* Move all the keys in this bucket from the old to the new hash HT */
        while(de) {
            uint64_t h;
            nextde = de->next;
            /* Get the index in the new hash table */
            h = dictHashKey(d, de->key) & DICTHT_SIZE_MASK(d->ht_size_exp[1]);  // ★ 重新计算 hash
            de->next = d->ht_table[1][h];  // ★ 头插法插入新表
            d->ht_table[1][h] = de;
            d->ht_used[0]--;
            d->ht_used[1]++;
            de = nextde;
        }
        d->ht_table[0][d->rehashidx] = NULL;  // ★ 清空旧表 bucket
        d->rehashidx++;
    }

    /* Check if we already rehashed the whole table... */
    if (d->ht_used[0] == 0) {  // ★ 迁移完成
        zfree(d->ht_table[0]);
        /* Copy the new ht onto the old one */
        d->ht_table[0] = d->ht_table[1];
        d->ht_used[0] = d->ht_used[1];
        d->ht_size_exp[0] = d->ht_size_exp[1];
        _dictReset(d, 1);  // ★ 重置 ht[1]
        d->rehashidx = -1;  // ★ 标记 rehash 完成
        return 0;
    }
    return 1;  // ★ 还有更多 bucket 需要迁移
}
```

### 规则 2：每个函数必须包含的 4 个要素

| # | 要素 | 说明 | 反例（禁止） |
|---|------|------|-------------|
| 1 | **源码文件:行号** | `dict.c:195` | 不标注位置 |
| 2 | **解决什么问题** | 一句话：为什么需要这个函数 | 直接贴代码不解释 |
| 3 | **真实源码 + 逐行注释** | 关键行全部有中文注释 | 伪代码或只贴源码不注释 |
| 4 | **设计决策解释** | 为什么这样而不是那样 | 只说"做了什么"不说"为什么" |

### 规则 3：源码裁剪标准

**保留**：
- 核心逻辑代码
- 关键条件判断
- 状态转换代码
- 内存操作（zmalloc/zfree）

**省略**（用 `// ... 省略：XXX` 标注）：
- 纯日志/调试输出（`serverLog`）
- 纯断言（`serverAssert`）
- 统计计数（`server.stat_*++`）

**禁止省略**：
- 关键分支逻辑
- 错误处理的分支条件
- 关键状态转换

### 规则 4：长函数的分段描述

对于超过 100 行的函数：
1. 先给出**整体阶段划分**（表格，不超过 10 行）
2. 然后**逐阶段**贴源码 + 注释

### 规则 5：对比表是加分项

当函数有多种策略/模式时，**必须**用对比表总结：

```markdown
| 编码 | 触发条件 | 底层结构 | 优点 | 缺点 |
|------|---------|---------|------|------|
| listpack | 元素数≤128 且每个≤64B | 紧凑数组 | 内存紧凑 | 修改O(n) |
| hashtable | 超出上述限制 | dict | 增删O(1) | 内存开销大 |
```

### 规则 6：深度层级量表

| 层级 | 描述 | 是否达标 |
|------|------|---------|
| L1 | 自然语言概括 | ❌ |
| L2 | 伪代码流程 | ❌ |
| L3 | 真实源码 + 少量注释 | ⚠️ 勉强 |
| **L4** | **真实源码 + 逐行注释 + 设计解释** | **✅ 标准** |
| L5 | L4 + 对比表 + 状态机图 | ✅✅ 优秀 |

**目标**：所有算法描述达到 **L4 或 L5**。

---

## 反模式清单（禁止）

| 反模式 | 问题 | 正确做法 |
|--------|------|---------|
| `// 渐进式 rehash：迁移 bucket` | 伪代码，信息量为零 | 贴真实源码 + 逐行注释 |
| "然后调用了 dictRehash 函数" | 只说调了什么，不说怎么调 | 贴调用处源码 + 解释参数 |
| "SDS 会自动扩容" | 正确但无深度 | 解释 `sdsMakeRoomFor` 的预分配策略 |
| 一个节点覆盖多个函数 | 每个函数草草几行 | 每个函数独立一节，充分展开 |

---

## 与其他规则的关系

```
Source-Analysis-Loop（整体流程）
  ├── 第一轮：宏观理解
  ├── 第二轮：数据结构全景 ← Doc-DataStructure-First
  ├── 第三轮：算法/流程分析 ← ★ Source-Code-Depth（本规则）
  ├── 第四轮：GDB 验证 ← Read-Runtime-Verify
  └── 第五轮：查漏补缺
```
