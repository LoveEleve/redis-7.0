---
name: redis-mastery
description: "Redis 源码精通技能。当用户要求深入学习 Redis 源码、分析 Redis 内部实现时使用此技能。支持六大学习模式：宏观架构、源码分析、GDB 调试、执行流程追踪、对比学习、问题驱动学习。"
---

# Redis 源码精通技能

## ⚠️ 强制约束条件

### 1. 工作目录约束
- **所有源码分析、搜索、调试操作必须限定在 `/data/workspace/redis-7.0` 目录下**
- 不得在其他目录进行 Redis 源码相关的分析操作

### 2. 输出文件存放约束
- **所有生成的临时文件、分析文档、GDB 脚本必须存放在 `src/md/{topic}/` 目录下**
- 目录结构示例：
  ```
  src/md/
  ├── dict/                       # 哈希表相关
  │   ├── dict-Complete.md
  │   └── tmp-file/
  │       └── verify_rehash.gdb
  ├── ae/                         # 事件循环相关
  ├── sds/                        # SDS 相关
  ├── server/                     # 服务器核心相关
  ├── persistence/                # 持久化相关
  ├── replication/                # 复制相关
  ├── cluster/                    # 集群相关
  ├── tmp-file/                   # GDB 临时文件
  └── Redis7.0源码分析大纲.md      # 总进度
  ```

---

## 核心理念

**"先见森林，再见树木，最后能种树"**

1. **宏观理解**：先知道整体架构和设计哲学
2. **深入细节**：再钻研具体数据结构和算法
3. **实践验证**：通过 GDB 调试、redis-cli 来巩固理解

---

## 六大学习模式

### 模式 1：宏观架构模式

**触发词**：整体架构、设计思想、为什么这样设计、全景图

**输出要求**：
1. **设计哲学**：这个子系统要解决什么核心问题？
2. **核心组件图**（Mermaid）
3. **数据流/控制流**
4. **关键抽象**：核心结构体有哪些？

---

### 模式 2：源码深潜模式

**触发词**：源码分析、实现细节、数据结构、字段含义、内存布局

**输出要求**（必须全部满足）：

#### 2.1 功能定位（必须首先说明！）
- 一句话说明这个结构体/函数是干什么的
- 它在整体流程中的位置（上游是谁、下游是谁）
- 如果没有它会怎样？

#### 2.2 关键字段详解

**不要只列表格！** 每个重要字段必须回答：
- **是什么**：字段类型、大小
- **为什么**：为什么需要这个字段？
- **怎么用**：谁读、谁写、什么时候读写？
- **特殊值**：有没有特殊值/魔数？

**示例**：
```
字段：rehashidx (long)
━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
【是什么】渐进式 rehash 的当前进度指针

【为什么需要】
  问题：一次性迁移所有 bucket 会阻塞主线程
  解决：记录当前迁移到哪个 bucket，每次操作只迁移一个

【怎么用】
  读取：每次 CRUD 操作前检查 rehashidx != -1
  写入：每次迁移一个 bucket 后 rehashidx++
  重置：迁移完成后 rehashidx = -1

【特殊值】
  -1：未在 rehash
  >=0：正在 rehash，值为当前迁移的 bucket 索引
```

#### 2.3 内存布局图

```
dict (总大小: XX bytes)
偏移      字段名                 大小    说明
──────────────────────────────────────────────
0x000    type                  8      类型特定函数指针
0x008    ht_table[0]           8      哈希表0指针
0x010    ht_table[1]           8      哈希表1指针（rehash用）
0x018    ht_used[0]            8      哈希表0已用节点数
0x020    ht_used[1]            8      哈希表1已用节点数
0x028    rehashidx             8      rehash进度（-1=未进行）
0x030    pauserehash           2      暂停rehash计数
0x032    ht_size_exp[0]        1      哈希表0大小指数
0x033    ht_size_exp[1]        1      哈希表1大小指数
──────────────────────────────────────────────
```

---

### 模式 3：GDB 实战模式

**触发词**：GDB 调试、验证、实际数据、运行时状态

**执行流程**：

#### 3.1 自动生成 GDB 脚本

```gdb
# verify_dict.gdb
set pagination off
set print pretty on
set logging on
set logging file /data/workspace/redis-7.0/src/md/tmp-file/dict/gdb_output.txt

file /data/workspace/redis-7.0/src/redis-server

break dictRehash
commands
  silent
  printf "\n========== dictRehash ==========\n"
  printf "rehashidx: %ld\n", $rdi->rehashidx
  printf "ht_used[0]: %lu\n", $rdi->ht_used[0]
  printf "ht_used[1]: %lu\n", $rdi->ht_used[1]
  continue
end

run --loglevel debug --save ""
```

#### 3.2 GDB 数据标注格式

```
【GDB 验证】标准条件：redis-server --loglevel debug --save ""
┌────────────────────────────────────────────────────────┐
│ sizeof(dict)         = 56 bytes                        │
│ sizeof(dictEntry)    = 32 bytes                        │
│ sizeof(robj)         = 16 bytes                        │
│ sizeof(sdshdr8)      = 3 bytes (header only)           │
└────────────────────────────────────────────────────────┘
```

---

### 模式 4：执行流程追踪模式

**触发词**：执行流程、调用链、从哪里开始、经过哪些步骤

**输出要求**：

#### 4.1 触发条件
#### 4.2 调用链图（Mermaid flowchart）
#### 4.3 关键节点详解
#### 4.4 状态变化时间线

---

### 模式 5：对比学习模式

**触发词**：和...的区别、为什么不用...、对比、演进

**对比维度**：
- 不同编码的对比（如 listpack vs hashtable）
- 不同版本的对比（如 ziplist vs listpack）
- 不同策略的对比（如 LRU vs LFU）

---

### 模式 6：问题驱动模式

**触发词**：为什么要、如何解决、什么问题、设计考虑

**输出结构**：
```
## 问题：{具体问题}
### 1. 问题场景
### 2. 如果不解决会怎样？
### 3. 可选的解决方案
### 4. Redis 的实际选择
### 5. 实现细节（源码位置）
```

---

## Redis 学习路径

### 推荐学习顺序

```
Level 1: 基础数据结构
├── SDS 动态字符串（sds.h/sds.c）
├── dict 哈希表（dict.h/dict.c）
├── listpack（listpack.h/listpack.c）
└── quicklist（quicklist.h/quicklist.c）

Level 2: 核心对象模型
├── redisObject（server.h）
├── 六大数据类型编码（t_*.c）
└── 编码转换触发条件（object.c）

Level 3: 事件驱动框架
├── ae 事件循环（ae.h/ae.c）
├── ae_epoll 多路复用（ae_epoll.c）
└── 命令处理全链路（networking.c + server.c）

Level 4: 持久化
├── RDB 持久化（rdb.c）
├── AOF 持久化（aof.c）
└── Multi-Part AOF（7.0 新特性）

Level 5: 内存管理
├── 过期键处理（expire.c）
├── 内存淘汰策略（evict.c）
└── LRU/LFU 算法

Level 6: 高可用
├── 主从复制（replication.c）
├── Redis Cluster（cluster.c）
└── Sentinel（sentinel.c）

Level 7: 高级特性
├── IO 多线程（networking.c）
├── 事务与脚本（multi.c/eval.c）
└── ACL 访问控制（acl.c）
```

---

## 质量检查清单

### 宏观层面
- [ ] 是否说明了设计哲学和核心问题？
- [ ] 是否画出了整体架构图（Mermaid）？
- [ ] 是否说明了在 Redis 中的位置？

### 细节层面
- [ ] 每个字段是否都解释了"为什么需要"？
- [ ] 是否提供了内存布局图（含偏移量）？
- [ ] 是否分析了所有关联结构？

### 验证层面
- [ ] 是否提供了 GDB 脚本或 redis-cli 验证？
- [ ] 验证数据是否有详细解读？
- [ ] 理论分析是否与验证数据一致？

---

## 标准调试环境

```bash
# 编译 Redis（带调试符号）
cd /data/workspace/redis-7.0
make CFLAGS="-g -O0" -j4

# 启动 Redis（调试模式）
./src/redis-server --loglevel debug --save "" --daemonize no

# GDB 调试
gdb ./src/redis-server

# redis-cli 验证
./src/redis-cli
./src/redis-cli DEBUG SLEEP 0
./src/redis-cli OBJECT ENCODING key
./src/redis-cli DEBUG OBJECT key
./src/redis-cli INFO memory
./src/redis-cli INFO stats
```
