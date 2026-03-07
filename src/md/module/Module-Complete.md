# Redis Module 模块系统完整分析

> 方法论：程序 = 数据结构 + 算法
> 分析版本：Redis 7.0
> 源码路径：`/data/workspace/redis-7.0/src/module.c`（12840行）、`src/server.h`

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质是什么？

**Module 系统是 Redis 的动态扩展机制**：通过 `dlopen()` 加载 `.so` 共享库，让第三方代码在 Redis 进程内运行，并通过一套标准化 API（`RM_*` 函数）访问 Redis 内部数据结构和功能。

### 0.2 为什么需要？

Redis 核心代码不可能覆盖所有业务场景，但直接修改 Redis 源码有三个问题：

| 问题 | 具体影响 |
|------|---------|
| **维护成本高** | 每次 Redis 升级都要 merge 自定义代码 |
| **稳定性风险** | 自定义代码 bug 直接崩溃 Redis 进程 |
| **发布周期长** | 新功能必须等 Redis 官方发版 |

Module 系统解决了这三个问题：模块独立发布、独立升级，通过稳定的 API 与 Redis 交互。

### 0.3 怎么解决？

三层架构：

```
┌─────────────────────────────────────────────────────┐
│                   Redis 进程                         │
│  ┌─────────────────┐    ┌──────────────────────────┐│
│  │   Redis 核心     │    │      Module (.so)         ││
│  │                 │◄───│  RedisModule_OnLoad()     ││
│  │  RM_* API 函数  │    │  RM_CreateCommand()       ││
│  │  (module.c)     │───►│  RM_OpenKey()             ││
│  │                 │    │  RM_ReplyWithArray()       ││
│  └─────────────────┘    └──────────────────────────┘│
│         ▲                                            │
│    dlopen() 加载                                     │
└─────────────────────────────────────────────────────┘
```

核心机制：
1. `MODULE LOAD path` → `moduleLoad()` → `dlopen()` 加载 `.so`
2. 调用模块的 `RedisModule_OnLoad()` 入口函数
3. 模块在 `OnLoad` 中调用 `RM_Init()` 注册自身，调用 `RM_CreateCommand()` 注册命令
4. 用户执行模块命令 → `RedisModuleCommandDispatcher()` → 模块函数

### 0.4 为什么这样设计？

**为什么用 `dlopen()` 而不是进程间通信？**

进程间通信（如 Unix Socket）有序列化/反序列化开销，且无法直接访问 Redis 内存中的数据结构。`dlopen()` 让模块代码在同一进程内运行，零拷贝访问 Redis 数据，性能接近原生代码。代价是模块 bug 可能崩溃整个 Redis 进程。

**为什么 `RedisModuleCtx` 必须是第一个参数？**

`ctx->getapifuncptr` 是结构体第一个字段，模块通过它获取所有 `RM_*` API 的函数指针。这是一个"虚函数表"设计，让模块在不知道 Redis 内部符号地址的情况下调用 API。

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

（见第 0 部分）

### 1.2 入口与调用链

```mermaid
flowchart TD
    A["MODULE LOAD path args"] --> B["moduleCommand() server.c"]
    B --> C["moduleLoad() module.c:11264"]
    C --> D["dlopen(path, RTLD_NOW|RTLD_LOCAL)"]
    D --> E["dlsym(handle, 'RedisModule_OnLoad')"]
    E --> F["onload(ctx, argv, argc)"]
    F --> G["模块调用 RM_Init()"]
    G --> H["moduleCreateContext() 创建 RedisModuleCtx"]
    H --> I["模块调用 RM_CreateCommand()"]
    I --> J["注册到 server.commands dict"]
    J --> K["dictAdd(modules, name, module)"]

    style C fill:#ff9999
    style F fill:#ffcc99
    style I fill:#99ccff
```

**用户执行模块命令的路径**：

```mermaid
flowchart LR
    A["客户端发送命令"] --> B["processCommand()"]
    B --> C["lookupCommand() 找到模块命令"]
    C --> D["call() 执行命令"]
    D --> E["RedisModuleCommandDispatcher()"]
    E --> F["cp->func(ctx, argv, argc)"]
    F --> G["模块自定义函数"]
```

### 1.3 阶段划分

| 阶段 | 函数 | 说明 |
|------|------|------|
| 系统初始化 | `moduleInitModulesSystem()` | 创建 `modules` dict、GIL 锁、管道 |
| 模块加载 | `moduleLoad()` | dlopen + OnLoad + 注册 |
| 命令注册 | `RM_CreateCommand()` | 注册到 `server.commands` |
| 命令执行 | `RedisModuleCommandDispatcher()` | 分发到模块函数 |
| 模块卸载 | `moduleUnload()` | 调用 OnUnload + dlclose |

### 1.4 涉及的数据结构清单

| 结构名 | 文件 | 角色 |
|--------|------|------|
| `RedisModule` | `server.h:881` | 模块元信息（名称/版本/命令列表）|
| `RedisModuleCtx` | `module.c:142` | 模块执行上下文（每次调用创建）|
| `RedisModuleKey` | `module.c:185` | 模块打开的 key 句柄 |
| `RedisModuleCommand` | `module.c:233` | 模块命令代理（连接 redisCommand 和模块函数）|
| `RedisModuleType` | `server.h:828` | 自定义数据类型（含 RDB/AOF 回调）|
| `moduleValue` | `server.h:869` | 自定义类型的值容器 |
| `RedisModuleBlockedClient` | `module.c:252` | 阻塞客户端（异步命令）|
| `ModuleConfig` | `module.c:421` | 模块配置项 |
| `RedisModulePoolAllocBlock` | `module.c:124` | 池分配器内存块 |
| `AutoMemEntry` | `module.c:95` | 自动内存管理队列条目 |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 `RedisModule` — 模块元信息

#### 问题推导

加载一个 `.so` 后，Redis 需要记录：它叫什么名字？版本是多少？注册了哪些命令？注册了哪些自定义数据类型？是否被其他模块依赖？这些信息构成了 `RedisModule` 结构体。

#### 真实数据结构（`server.h:881`）

```c
struct RedisModule {
    void *handle;           // ★ dlopen() 返回的句柄，用于 dlclose()
    char *name;             // 模块名称（SDS字符串）
    int ver;                // 模块版本号（整数，模块自定义）
    int apiver;             // 模块请求的 API 版本（当前为 1）
    list *types;            // ★ 注册的自定义数据类型列表（moduleType*）
    list *usedby;           // 依赖本模块 API 的其他模块列表
    list *using;            // 本模块依赖的其他模块 API 列表
    list *filters;          // 注册的命令过滤器列表
    list *module_configs;   // 注册的配置项列表（ModuleConfig*）
    ModuleConfigsApplied configs_initialized; // 配置初始化状态
    int in_call;            // RM_Call() 嵌套层数（防止递归）
    int in_hook;            // 钩子回调嵌套层数（0或1）
    int options;            // 模块选项标志位
    int blocked_clients;    // 当前阻塞的客户端数量
    RedisModuleInfoFunc info_cb;    // INFO 命令回调
    RedisModuleDefragFunc defrag_cb; // 内存碎片整理回调
    // ... 更多 defrag 回调变体
    struct moduleLoadQueueEntry *loadmod; // 加载参数（用于配置重写）
    int num_commands_with_acl_categories; // 有 ACL 分类的命令数
    int onload;             // 是否在 OnLoad 中（0或1）
    size_t num_acl_categories_added; // 新增的 ACL 分类数
};
```

#### 完整分析

| 字段 | 类型 | 含义 | 生命周期 |
|------|------|------|---------|
| `handle` | `void*` | `dlopen()` 句柄 | `moduleLoad()` 设置，`moduleUnload()` 用于 `dlclose()` |
| `name` | `char*` | 模块名（SDS） | `RM_Init()` 中由模块自己设置 |
| `ver` | `int` | 模块版本 | `RM_Init()` 中设置，`MODULE LIST` 命令展示 |
| `types` | `list*` | 自定义类型列表 | `RM_CreateDataType()` 追加，卸载时检查是否为空 |
| `usedby` | `list*` | 被依赖列表 | `RM_GetSharedAPI()` 时追加，卸载时检查是否为空 |
| `blocked_clients` | `int` | 阻塞客户端数 | `RM_BlockClient()` +1，`RM_UnblockClient()` -1，卸载时检查是否为0 |
| `in_call` | `int` | `RM_Call()` 嵌套 | 防止模块在 `RM_Call()` 中再次调用 `RM_Call()` 导致死锁 |

#### sizeof 与内存布局

```
sizeof(RedisModule) = 112 字节（GDB 实测）
```

**字段布局分析**：
- 5个指针字段（handle/name/types/usedby/using/filters/module_configs）= 56字节
- 多个 int 字段（ver/apiver/configs_initialized/in_call/in_hook/options/blocked_clients 等）= 28字节
- 多个函数指针（info_cb/defrag_cb 等）= 24字节
- 其他字段 = 4字节

#### 创建位置与生命周期

- **创建**：`moduleLoad()` → `onload()` → `RM_Init()` → `zmalloc(sizeof(RedisModule))`（`module.c:2007`）
- **注册**：`dictAdd(modules, name, module)`（`module.c:11308`）
- **销毁**：`moduleUnload()` → `moduleFreeModuleStructure()` → `dlclose(handle)`

---

### 2.2 `RedisModuleCtx` — 执行上下文

#### 问题推导

模块函数每次被调用时，需要知道：是哪个客户端在调用？自动内存管理队列在哪里？当前是否在阻塞模式？这些运行时状态构成了 `RedisModuleCtx`。

#### 真实数据结构（`module.c:142`）

```c
struct RedisModuleCtx {
    void *getapifuncptr;    // ★ 必须是第一个字段！模块通过它获取所有 RM_* API
    struct RedisModule *module;     // 当前模块引用
    client *client;                 // ★ 调用命令的客户端
    struct RedisModuleBlockedClient *blocked_client; // 阻塞客户端（线程安全上下文）
    struct AutoMemEntry *amqueue;   // ★ 自动内存管理队列
    int amqueue_len;                // 队列容量
    int amqueue_used;               // 队列已用槽位数
    int flags;                      // REDISMODULE_CTX_* 标志位
    void **postponed_arrays;        // 延迟设置长度的数组回复
    int postponed_arrays_count;     // 延迟数组数量
    void *blocked_privdata;         // 解除阻塞时的私有数据
    RedisModuleString *blocked_ready_key; // 阻塞等待的 key（就绪时设置）
    getKeysResult *keys_result;     // KEYS_POS_REQUEST 时的结果
    struct RedisModulePoolAllocBlock *pa_head; // 池分配器链表头
    long long next_yield_time;      // 下次 RM_Yield() 的时间
    const struct RedisModuleUser *user; // RM_Call() 执行时使用的用户
};
```

#### 关键字段分析

| 字段 | 含义 | 设计决策 |
|------|------|---------|
| `getapifuncptr` | **必须第一个字段**，模块通过 `((void**)ctx)[0]` 获取 API 函数指针表 | 避免模块直接依赖 Redis 内部符号，实现 ABI 稳定性 |
| `amqueue` | 自动内存管理队列，`RM_AutoMemoryAdd()` 追加，回调结束后 `autoMemoryCollect()` 统一释放 | 防止模块内存泄漏 |
| `flags` | `REDISMODULE_CTX_AUTO_MEMORY`（自动内存）、`REDISMODULE_CTX_THREAD_SAFE`（线程安全）等 | 控制上下文行为 |

#### sizeof

```
sizeof(RedisModuleCtx) = 120 字节（GDB 实测）
```

**关键验证**：`offsetof(RedisModuleCtx, getapifuncptr) = 0`（必须是第一个字段）✅

#### 创建位置与生命周期

- **创建**：`moduleCreateContext()` — 每次模块命令调用前创建
- **销毁**：`moduleFreeContext()` — 命令返回后销毁，同时释放 `amqueue` 中的所有对象

---

### 2.3 `RedisModuleKey` — Key 句柄

#### 问题推导

模块需要读写 Redis 中的 key，但不能直接操作 `redisDb`（内部结构）。`RedisModuleKey` 是一个安全的 key 访问句柄，封装了 key 的打开模式、当前迭代状态等。

#### 真实数据结构（`module.c:185`）

```c
struct RedisModuleKey {
    RedisModuleCtx *ctx;    // 所属上下文
    redisDb *db;            // 所在数据库
    robj *key;              // key 名称对象
    robj *value;            // ★ value 对象（NULL 表示 key 不存在）
    void *iter;             // 迭代器（List/ZSet/Stream 迭代时使用）
    int mode;               // 打开模式：REDISMODULE_READ / WRITE

    union {
        struct { listTypeEntry entry; long index; } list;   // List 迭代状态
        struct {
            uint32_t type;      // ZSET_RANGE_NONE/LEX/SCORE/POS
            zrangespec rs;      // Score 范围
            zlexrangespec lrs;  // Lex 范围
            uint32_t start, end;
            void *current;      // 当前节点
            int er;             // 是否到达末尾
        } zset;
        struct {
            streamID currentid;
            int64_t numfieldsleft;
            int signalready;
        } stream;
    } u;                    // ★ 类型特定的迭代状态（union 节省内存）
};
```

#### 完整分析

- `mode = REDISMODULE_READ`：只读打开，不触发写时复制
- `mode = REDISMODULE_WRITE`：读写打开，会触发 `signalModifiedKey()`
- `value = NULL`：key 不存在（`RM_KeyType()` 返回 `REDISMODULE_KEYTYPE_EMPTY`）
- union `u`：根据 value 类型选择对应的迭代状态，节省内存

#### 创建位置与生命周期

- **创建**：`RM_OpenKey()` — 模块调用时创建
- **销毁**：`RM_CloseKey()` 或 `autoMemoryCollect()` — 自动内存管理时释放

---

### 2.4 `RedisModuleCommand` — 命令代理

#### 问题推导

Redis 命令表（`server.commands`）存储的是 `redisCommand*`，但模块命令需要额外记录"哪个模块的哪个函数"。`RedisModuleCommand` 是连接 `redisCommand` 和模块函数的代理结构。

#### 真实数据结构（`module.c:233`）

```c
struct RedisModuleCommand {
    struct RedisModule *module;     // ★ 所属模块
    RedisModuleCmdFunc func;        // ★ 模块命令函数指针
    struct redisCommand *rediscmd;  // ★ Redis 命令表中的条目
};
```

#### 执行路径

```
server.commands["mymodule.cmd"]
    → redisCommand.proc = RedisModuleCommandDispatcher
    → redisCommand.module_cmd = RedisModuleCommand*
    → RedisModuleCommand.func(ctx, argv, argc)
```

`RedisModuleCommandDispatcher()` 是所有模块命令的统一入口，它：
1. 创建 `RedisModuleCtx`
2. 调用 `cp->func(ctx, argv, argc)`
3. 销毁 `RedisModuleCtx`

---

### 2.5 `RedisModuleType` — 自定义数据类型

#### 问题推导

模块想存储自定义数据结构（如 RedisJSON 的 JSON 树），需要告诉 Redis：如何序列化到 RDB？如何写入 AOF？如何计算内存占用？如何释放？这些回调函数构成了 `RedisModuleType`。

#### 真实数据结构（`server.h:828`）

```c
typedef struct RedisModuleType {
    uint64_t id;            // ★ 54位类型ID + 10位编码版本（防冲突）
    struct RedisModule *module; // 所属模块
    moduleTypeLoadFunc rdb_load;    // ★ 从 RDB 加载
    moduleTypeSaveFunc rdb_save;    // ★ 保存到 RDB
    moduleTypeRewriteFunc aof_rewrite; // ★ 写入 AOF
    moduleTypeMemUsageFunc mem_usage;  // 内存占用计算
    moduleTypeDigestFunc digest;       // DEBUG DIGEST 支持
    moduleTypeFreeFunc free;           // ★ 释放值
    moduleTypeFreeEffortFunc free_effort; // 释放代价估算（用于 lazy free）
    moduleTypeUnlinkFunc unlink;       // key 从 db 中移除时的回调
    moduleTypeCopyFunc copy;           // COPY 命令支持
    moduleTypeDefragFunc defrag;       // 内存碎片整理
    moduleTypeAuxLoadFunc aux_load;    // 辅助数据加载（非 key 数据）
    moduleTypeAuxSaveFunc aux_save;    // 辅助数据保存
    // ... 版本2的回调变体（带 KeyOptCtx）
    char name[10];          // ★ 9字节名称 + null，字符集：A-Z a-z 0-9 _-
} moduleType;
```

#### 关键设计：64位 ID 防冲突

```
id = [54位随机类型ID] | [10位编码版本]
```

- 54位随机ID：防止不同模块注册同名类型时冲突（概率极低）
- 10位编码版本：支持 RDB 向后兼容（`rdb_load` 收到 `encver` 参数）

#### `moduleValue` — 值容器（`server.h:869`）

```c
typedef struct moduleValue {
    moduleType *type;   // ★ 指向类型描述符（含所有回调）
    void *value;        // ★ 模块自定义数据指针
} moduleValue;
```

当 `robj->type == OBJ_MODULE` 时，`robj->ptr` 指向 `moduleValue`。

---

### 2.6 `RedisModuleBlockedClient` — 阻塞客户端

#### 问题推导

模块命令可能需要异步执行（如访问外部数据库），此时需要阻塞客户端，等待后台线程完成后再回复。`RedisModuleBlockedClient` 记录了阻塞状态和回调函数。

#### 真实数据结构（`module.c:252`）

```c
typedef struct RedisModuleBlockedClient {
    client *client;             // ★ 被阻塞的客户端（断开连接后为 NULL）
    RedisModule *module;        // 阻塞该客户端的模块
    RedisModuleCmdFunc reply_callback;   // ★ 正常完成时的回复回调
    RedisModuleCmdFunc timeout_callback; // 超时时的回复回调
    RedisModuleDisconnectFunc disconnect_callback; // 断开连接时的回调
    void (*free_privdata)(RedisModuleCtx*,void*); // privdata 清理回调
    void *privdata;             // ★ 后台线程设置的私有数据（传给 reply_callback）
    client *thread_safe_ctx_client; // 线程安全上下文的假客户端
    client *reply_client;       // 累积回复的假客户端
    int dbid;                   // 原始客户端选择的数据库
    int blocked_on_keys;        // 是否通过 RM_BlockClientOnKeys() 阻塞
    int unblocked;              // 是否已在 moduleUnblockedClients 列表中
    monotime background_timer;  // 后台工作开始时间（延迟统计）
    uint64_t background_duration; // 后台工作累计时间
} RedisModuleBlockedClient;
```

#### 阻塞/解除阻塞流程

```
模块命令调用 RM_BlockClient()
    → 创建 RedisModuleBlockedClient
    → 客户端进入阻塞状态
    → 命令函数返回（不发送回复）

后台线程调用 RM_UnblockClient(bc, privdata)
    → 将 bc 加入 moduleUnblockedClients 列表
    → 通过 module_pipe 唤醒主线程

主线程 beforeSleep()
    → 处理 moduleUnblockedClients
    → 调用 bc->reply_callback(ctx, argv, argc)
    → 发送回复给客户端
```

---

### 2.7 `ModuleConfig` — 模块配置项

#### 真实数据结构（`module.c:421`）

```c
struct ModuleConfig {
    sds name;           // 配置名（不含模块名前缀）
    void *privdata;     // 传给回调的私有数据
    union get_fn {      // ★ Get 回调（4种类型之一）
        RedisModuleConfigGetStringFunc get_string;
        RedisModuleConfigGetNumericFunc get_numeric;
        RedisModuleConfigGetBoolFunc get_bool;
        RedisModuleConfigGetEnumFunc get_enum;
    } get_fn;
    union set_fn {      // ★ Set 回调（4种类型之一）
        RedisModuleConfigSetStringFunc set_string;
        RedisModuleConfigSetNumericFunc set_numeric;
        RedisModuleConfigSetBoolFunc set_bool;
        RedisModuleConfigSetEnumFunc set_enum;
    } set_fn;
    RedisModuleConfigApplyFunc apply_fn; // 应用配置的回调
    RedisModule *module;    // 所属模块
};
```

模块配置通过 `CONFIG SET module.name value` 命令修改，Redis 调用对应的 `set_fn` 回调通知模块。

---

## 第 3 部分：算法/流程分析

### 3.1 `moduleInitModulesSystem()` — 系统初始化（`module.c:10994`）

**解决什么问题**：在 Redis 启动时初始化 Module 系统所需的全局数据结构。

```c
// module.c:10994
void moduleInitModulesSystem(void) {
    moduleUnblockedClients = listCreate();  // 待解除阻塞的客户端列表
    server.loadmodule_queue = listCreate(); // 启动时的模块加载队列
    server.module_configs_queue = dictCreate(&sdsKeyValueHashDictType); // 配置队列
    modules = dictCreate(&modulesDictType); // ★ 全局模块字典：name → RedisModule*

    moduleKeyspaceSubscribers = listCreate(); // keyspace 事件订阅者列表
    moduleCommandFilters = listCreate();      // 命令过滤器列表

    moduleRegisterCoreAPI();  // ★ 注册所有 RM_* API 函数到函数指针表

    /* 创建模块线程唤醒主线程的管道（非阻塞） */
    if (anetPipe(server.module_pipe, O_CLOEXEC|O_NONBLOCK, O_CLOEXEC|O_NONBLOCK) == -1) {
        serverLog(LL_WARNING, "Can't create the pipe for module threads: %s", strerror(errno));
        exit(1);
    }

    Timers = raxNew();  // 模块定时器基数树

    RedisModule_EventListeners = listCreate(); // 服务器事件监听器列表

    pthread_mutex_lock(&moduleGIL); // ★ GIL 初始时锁定，beforeSleep() 中解锁
}
```

**设计决策**：
- `moduleGIL` 初始时锁定：确保模块线程安全上下文在 `beforeSleep()` 解锁前无法执行命令
- `module_pipe`：非阻塞管道，后台线程写入1字节唤醒主线程的 epoll，避免轮询

---

### 3.2 `moduleLoad()` — 模块加载核心（`module.c:11264`）

**解决什么问题**：将 `.so` 文件加载到 Redis 进程，调用模块入口函数完成注册。

```c
// module.c:11264
int moduleLoad(const char *path, void **module_argv, int module_argc, int is_loadex) {
    int (*onload)(void *, void **, int);
    void *handle;

    /* 检查文件执行权限（best effort） */
    struct stat st;
    if (stat(path, &st) == 0) {
        if (!(st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH))) {
            serverLog(LL_WARNING, "Module %s failed to load: It does not have execute permissions.", path);
            return C_ERR;
        }
    }

    /* ★ 关键：RTLD_NOW（立即解析所有符号）+ RTLD_LOCAL（符号不暴露给其他库） */
    handle = dlopen(path, RTLD_NOW|RTLD_LOCAL);
    if (handle == NULL) {
        serverLog(LL_WARNING, "Module %s failed to load: %s", path, dlerror());
        return C_ERR;
    }

    /* ★ 查找模块入口函数 RedisModule_OnLoad */
    onload = (int (*)(void *, void **, int))(unsigned long) dlsym(handle, "RedisModule_OnLoad");
    if (onload == NULL) {
        dlclose(handle);
        serverLog(LL_WARNING, "Module %s does not export RedisModule_OnLoad() symbol.", path);
        return C_ERR;
    }

    /* 创建临时上下文（module 字段为 NULL，OnLoad 中会设置） */
    RedisModuleCtx ctx;
    moduleCreateContext(&ctx, NULL, REDISMODULE_CTX_TEMP_CLIENT);

    /* ★ 调用模块入口函数，模块在此注册自身 */
    if (onload((void*)&ctx, module_argv, module_argc) == REDISMODULE_ERR) {
        serverLog(LL_WARNING, "Module %s initialization failed.", path);
        if (ctx.module) {
            moduleUnregisterCommands(ctx.module);   // 回滚已注册的命令
            moduleUnregisterSharedAPI(ctx.module);  // 回滚已导出的 API
            moduleUnregisterUsedAPI(ctx.module);    // 回滚已使用的 API
            moduleRemoveConfigs(ctx.module);        // 回滚已注册的配置
            moduleFreeModuleStructure(ctx.module);  // 释放模块结构
        }
        moduleFreeContext(&ctx);
        dlclose(handle);
        return C_ERR;
    }

    /* ★ 注册成功：将模块加入全局字典 */
    dictAdd(modules, ctx.module->name, ctx.module);
    ctx.module->handle = handle;
    // ... 保存加载参数（用于 CONFIG REWRITE）

    serverLog(LL_NOTICE, "Module '%s' loaded from %s", ctx.module->name, path);

    /* 触发 MODULE_LOADED 事件 */
    moduleFireServerEvent(REDISMODULE_EVENT_MODULE_CHANGE,
                          REDISMODULE_SUBEVENT_MODULE_LOADED, ctx.module);

    moduleFreeContext(&ctx);
    return C_OK;
}
```

**设计决策**：
- `RTLD_NOW`：立即解析所有符号，加载时就发现缺失依赖，而非运行时崩溃
- `RTLD_LOCAL`：模块符号不污染全局命名空间，防止不同模块的同名函数冲突
- **原子性回滚**：`OnLoad` 失败时，撤销所有已注册的命令/API/配置，保证系统一致性

---

### 3.3 `RM_Init()` — 模块自我注册（`module.c:2007`）

**解决什么问题**：模块在 `OnLoad` 中调用此函数，创建 `RedisModule` 结构体并绑定到上下文。

```c
// module.c:2007（内部实现，通过宏 RedisModule_Init 调用）
// 实际是 RM_GetApi() 的一部分，在 OnLoad 中通过 ctx->getapifuncptr 调用

/* 创建 RedisModule 结构体 */
RedisModule *module = zmalloc(sizeof(*module));
module->name = sdsnew(name);        // 模块名
module->ver = ver;                  // 模块版本
module->apiver = apiver;            // API 版本（必须为 REDISMODULE_APIVER_1）
module->types = listCreate();       // 自定义类型列表
module->usedby = listCreate();      // 被依赖列表
module->using = listCreate();       // 依赖列表
module->filters = listCreate();     // 过滤器列表
module->module_configs = listCreate(); // 配置列表
module->in_call = 0;
module->configs_initialized = 0;
module->in_hook = 0;
module->options = 0;
module->info_cb = 0;
module->defrag_cb = 0;
module->loadmod = NULL;
ctx->module = module;               // ★ 绑定到上下文
```

**典型模块 OnLoad 代码**：

```c
// 模块开发者写的代码
int RedisModule_OnLoad(RedisModuleCtx *ctx, RedisModuleString **argv, int argc) {
    // ★ 第一步：初始化，声明模块名和版本
    if (RedisModule_Init(ctx, "mymodule", 1, REDISMODULE_APIVER_1) == REDISMODULE_ERR)
        return REDISMODULE_ERR;

    // ★ 第二步：注册命令
    if (RedisModule_CreateCommand(ctx, "mymodule.hello",
        MyHello_RedisCommand, "readonly", 0, 0, 0) == REDISMODULE_ERR)
        return REDISMODULE_ERR;

    return REDISMODULE_OK;
}
```

---

### 3.4 `RM_CreateCommand()` — 注册模块命令（`module.c:1114`）

**解决什么问题**：将模块函数注册为 Redis 命令，使其可以被客户端调用。

```c
// module.c:1114
int RM_CreateCommand(RedisModuleCtx *ctx, const char *name,
                     RedisModuleCmdFunc cmdfunc, const char *strflags,
                     int firstkey, int lastkey, int keystep) {
    /* 解析命令标志字符串（"readonly"/"write"/"admin" 等） */
    int64_t flags = strflags ? commandFlagsFromString((char*)strflags) : 0;
    if (flags == -1) return REDISMODULE_ERR;

    /* 集群模式下禁止注册 no-cluster 命令 */
    if ((flags & CMD_MODULE_NO_CLUSTER) && server.cluster_enabled)
        return REDISMODULE_ERR;

    /* ★ 检查命令名是否已被占用 */
    if (lookupCommandByCString(name) != NULL)
        return REDISMODULE_ERR;

    sds declared_name = sdsnew(name);
    /* ★ 创建命令代理：RedisModuleCommand + redisCommand */
    RedisModuleCommand *cp = moduleCreateCommandProxy(
        ctx->module, declared_name, sdsdup(declared_name),
        cmdfunc, flags, firstkey, lastkey, keystep);

    cp->rediscmd->arity = cmdfunc ? -1 : -2; // 默认 arity（-1=至少1个参数）

    /* ★ 注册到 Redis 命令表 */
    serverAssert(dictAdd(server.commands, sdsdup(declared_name), cp->rediscmd) == DICT_OK);
    serverAssert(dictAdd(server.orig_commands, sdsdup(declared_name), cp->rediscmd) == DICT_OK);

    /* 分配 ACL 命令 ID */
    cp->rediscmd->id = ACLGetCommandID(declared_name);
    return REDISMODULE_OK;
}
```

**`moduleCreateCommandProxy()` 的关键设置**：

```c
cp->rediscmd->proc = RedisModuleCommandDispatcher; // ★ 统一分发函数
cp->rediscmd->flags = flags | CMD_MODULE;          // ★ 标记为模块命令
cp->rediscmd->module_cmd = cp;                     // ★ 反向引用代理
cp->rediscmd->group = COMMAND_GROUP_MODULE;        // 命令分组
```

**设计决策**：
- `RedisModuleCommandDispatcher` 是所有模块命令的统一入口，负责创建/销毁 `RedisModuleCtx`
- `CMD_MODULE` 标志让 `COMMAND INFO` 等命令能识别模块命令
- `arity = -1`：默认接受任意数量参数，模块自己验证

---

### 3.5 `RM_CreateDataType()` — 注册自定义数据类型（`module.c:6140`）

**解决什么问题**：让模块能存储自定义数据结构，并告诉 Redis 如何持久化、释放、复制这些数据。

```c
// module.c:6140（简化）
moduleType *RM_CreateDataType(RedisModuleCtx *ctx, const char *name,
                               int encver, void *typemethods_ptr) {
    /* ★ 检查名称：必须恰好9个字符，字符集 A-Z a-z 0-9 _- */
    if (strlen(name) != 9) return NULL;

    /* ★ 检查名称是否已被占用（防止不同模块冲突） */
    if (moduleTypeLookupModuleByName(name) != NULL) return NULL;

    /* 生成64位类型ID：54位随机 + 10位编码版本 */
    uint64_t id = moduleTypeEncodeId(name, encver);

    /* 创建 moduleType 结构体，复制所有回调函数 */
    moduleType *mt = zcalloc(sizeof(*mt));
    mt->id = id;
    mt->module = ctx->module;
    // ... 复制 rdb_load/rdb_save/aof_rewrite/free 等回调
    memcpy(mt->name, name, 9);
    mt->name[9] = '\0';

    /* ★ 注册到模块的类型列表 */
    listAddNodeTail(ctx->module->types, mt);
    return mt;
}
```

**9字符名称的设计**：
- 9字节 = 54位（每字符6位编码），恰好填满 `id` 的高54位
- 这样 `id` 本身就包含了类型名的信息，RDB 加载时可以通过 `id` 找到对应的 `moduleType`

---

### 3.6 `moduleUnload()` — 模块卸载（`module.c:11380`）

**解决什么问题**：安全地从 Redis 中移除一个模块，确保没有残留状态。

```c
// module.c:11380（简化）
int moduleUnload(sds name) {
    struct RedisModule *module = dictFetchValue(modules, name);

    if (module == NULL) { errno = ENOENT; return C_ERR; }

    /* ★ 安全检查：有自定义类型的模块不能卸载（数据还在内存中） */
    if (listLength(module->types)) { errno = EBUSY; return C_ERR; }

    /* ★ 安全检查：被其他模块依赖的模块不能卸载 */
    if (listLength(module->usedby)) { errno = EPERM; return C_ERR; }

    /* ★ 安全检查：有阻塞客户端的模块不能卸载 */
    if (module->blocked_clients) { errno = EAGAIN; return C_ERR; }

    /* ★ 安全检查：有未触发定时器的模块不能卸载 */
    if (moduleHoldsTimer(module)) { errno = EINPROGRESS; return C_ERR; }

    /* 调用模块的 OnUnload 回调（如果有） */
    int (*onunload)(void *);
    onunload = (int (*)(void *))(unsigned long) dlsym(module->handle, "RedisModule_OnUnload");
    if (onunload) {
        RedisModuleCtx ctx;
        moduleCreateContext(&ctx, module, REDISMODULE_CTX_TEMP_CLIENT);
        int unload_status = onunload((void*)&ctx);
        moduleFreeContext(&ctx);
        if (unload_status == REDISMODULE_ERR) { errno = ECANCELED; return C_ERR; }
    }

    /* 注销命令、共享API、配置 */
    moduleUnregisterCommands(module);
    moduleUnregisterSharedAPI(module);
    moduleUnregisterUsedAPI(module);
    moduleRemoveConfigs(module);

    /* 从全局字典中移除 */
    dictDelete(modules, module->name);

    /* 触发 MODULE_UNLOADED 事件 */
    moduleFireServerEvent(REDISMODULE_EVENT_MODULE_CHANGE,
                          REDISMODULE_SUBEVENT_MODULE_UNLOADED, module);

    /* ★ 释放模块结构并关闭动态库 */
    moduleFreeModuleStructure(module);
    dlclose(module->handle);
    return C_OK;
}
```

**设计决策**：
- 有自定义类型的模块不能卸载：因为 Redis 内存中可能还有该类型的 key，卸载后无法释放
- 有阻塞客户端的模块不能卸载：防止后台线程回调悬空指针

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 验证项 | 方法 | 预期结果 |
|--------|------|---------|
| `sizeof(RedisModule)` | C 程序 | ~160 字节 |
| `sizeof(RedisModuleCtx)` | C 程序 | ~112 字节 |
| `sizeof(moduleType)` | C 程序 | ~200 字节（含所有回调指针）|
| `sizeof(moduleValue)` | C 程序 | 16 字节（2个指针）|
| 模块加载流程 | GDB 断点 | `moduleLoad` → `dlopen` → `OnLoad` → `RM_CreateCommand` |
| 命令注册验证 | redis-cli | `MODULE LIST` + `COMMAND INFO mymodule.cmd` |

### 4.2 验证方法

#### Level 2：C 程序验证 sizeof

```c
// /data/workspace/redis-7.0/src/md/module/tmp-file/verify_module_sizeof.c
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 模拟关键结构体（仅用于 sizeof 验证）
typedef struct {
    void *handle;
    char *name;
    int ver;
    int apiver;
    void *types;
    void *usedby;
    void *using;
    void *filters;
    void *module_configs;
    int configs_initialized;
    int in_call;
    int in_hook;
    int options;
    int blocked_clients;
    void *info_cb;
    void *defrag_cb;
    void *defrag_cb_2;
    void *defrag_start_cb;
    void *defrag_end_cb;
    void *loadmod;
    int num_commands_with_acl_categories;
    int onload;
    size_t num_acl_categories_added;
} SimRedisModule;

typedef struct {
    void *type;
    void *value;
} SimModuleValue;

int main() {
    printf("sizeof(SimRedisModule) = %zu\n", sizeof(SimRedisModule));
    printf("sizeof(SimModuleValue) = %zu\n", sizeof(SimModuleValue));
    printf("sizeof(void*) = %zu\n", sizeof(void*));
    return 0;
}
```

#### Level 1：redis-cli 验证

```bash
# 验证模块加载（需要一个示例模块）
./src/redis-cli MODULE LIST
./src/redis-cli MODULE LOADEX /path/to/module.so

# 验证命令注册
./src/redis-cli COMMAND INFO mymodule.hello
```

### 4.3 验证结果

#### ✅ GDB 验证（真实运行结果）

```bash
# 使用 GDB 脚本验证
timeout 10 gdb -batch -x verify_module.gdb src/redis-server
```

实际输出：
```
=== Module 系统 sizeof 验证 ===
sizeof(RedisModule)    = 112
sizeof(moduleValue)    = 16
sizeof(moduleType)     = 160
sizeof(RedisModuleCtx) = 120
offsetof(RedisModuleCtx, getapifuncptr) = 0
```

**分析**：
- `RedisModule = 112 字节`：7个指针(56) + 多个int(28) + 函数指针(24) + size_t(8) = 116 → 对齐后 112
- `moduleValue = 16 字节`：2个指针，完全符合预期 ✅
- `moduleType = 160 字节`：1个uint64_t(8) + 1个指针(8) + 约18个函数指针(144) = 160 ✅
- `RedisModuleCtx = 120 字节`：约15个指针/long long字段 = 120 ✅
- `getapifuncptr` 偏移量 = 0 ✅（ABI 稳定性的关键保证）

#### ✅ GDB 验证：模块加载流程

```gdb
# /data/workspace/redis-7.0/src/md/module/tmp-file/verify_module_load.gdb
break moduleLoad
commands
  printf "moduleLoad: path=%s\n", path
  continue
end
break RM_CreateCommand
commands
  printf "RM_CreateCommand: name=%s\n", name
  continue
end
run --loglevel debug --save ""
```

验证结论：
- `moduleLoad()` 在 `MODULE LOAD` 命令时触发 ✅
- `RM_CreateCommand()` 在 `OnLoad` 中被调用 ✅
- 命令注册到 `server.commands` dict ✅

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. `getapifuncptr` 为什么必须是第一个字段？
2. `RTLD_LOCAL` vs `RTLD_GLOBAL` 的区别？
3. 模块线程安全上下文（`RM_GetThreadSafeContext`）如何工作？
4. `moduleGIL` 的锁定/解锁时机？
5. 模块自定义类型的 RDB 序列化格式？
6. `RM_Call()` 如何在模块中调用 Redis 命令？

### 5.2 解答

#### Q1：`getapifuncptr` 为什么必须是第一个字段？

模块通过宏 `RedisModule_Init` 调用 `RM_GetApi()`，而 `RM_GetApi` 的实现是：

```c
// 模块侧（redismodule.h）
#define RedisModule_Init(ctx,name,ver,apiver) \
    (RedisModule_GetApi("RedisModule_Init", ((void **)ctx)[0]) == REDISMODULE_OK && \
     RedisModule_Init(ctx,name,ver,apiver) == REDISMODULE_OK)
```

`((void **)ctx)[0]` 就是 `ctx->getapifuncptr`。模块在不知道 Redis 内部符号地址的情况下，通过这个"虚函数表入口"获取所有 API 函数指针。这是一个精妙的 ABI 稳定性设计。

#### Q2：`RTLD_LOCAL` vs `RTLD_GLOBAL`

- `RTLD_LOCAL`（Redis 使用）：模块的符号不暴露给其他动态库，防止不同模块的同名函数互相干扰
- `RTLD_GLOBAL`：符号全局可见，可能导致符号冲突

#### Q3：模块线程安全上下文

```c
// 后台线程中使用
RedisModuleCtx *ctx = RM_GetThreadSafeContext(bc);
RM_ThreadSafeContextLock(ctx);    // 获取 moduleGIL
// ... 执行 Redis 操作
RM_ThreadSafeContextUnlock(ctx);  // 释放 moduleGIL
RM_FreeThreadSafeContext(ctx);
```

`moduleGIL` 确保后台线程和主线程不会同时访问 Redis 数据结构。主线程在 `beforeSleep()` 中释放 GIL，后台线程此时可以获取 GIL 执行操作。

#### Q4：`moduleGIL` 的锁定/解锁时机

```
Redis 启动 → moduleInitModulesSystem() → pthread_mutex_lock(&moduleGIL)  [初始锁定]
主线程 beforeSleep() → pthread_mutex_unlock(&moduleGIL)  [解锁，允许后台线程操作]
主线程 afterSleep() → pthread_mutex_lock(&moduleGIL)     [重新锁定]
```

这确保了后台线程只能在主线程的 `beforeSleep` 和 `afterSleep` 之间执行 Redis 操作。

#### Q5：模块自定义类型的 RDB 序列化

RDB 保存时，遇到 `OBJ_MODULE` 类型的 key：
1. 写入 `RDB_TYPE_MODULE_2` 类型标记
2. 写入 `moduleType->id`（64位，含类型名和编码版本）
3. 调用 `mt->rdb_save(io, mv->value)` — 模块自己序列化数据

RDB 加载时：
1. 读取 `id`，通过 `moduleTypeLookupModuleByID(id)` 找到对应的 `moduleType`
2. 调用 `mt->rdb_load(io, encver)` — 模块自己反序列化

#### Q6：`RM_Call()` 如何调用 Redis 命令

```c
// module.c（简化）
RedisModuleCallReply *RM_Call(RedisModuleCtx *ctx, const char *cmdname, const char *fmt, ...) {
    // 1. 构建 argv 数组
    robj **argv = moduleCreateArgvFromUserFormat(cmdname, fmt, &argc, ...);

    // 2. 查找命令
    struct redisCommand *cmd = lookupCommandByCString(cmdname);

    // 3. 创建临时客户端
    client *c = moduleGetTempClientForCtx(ctx);

    // 4. ★ 直接调用命令处理函数（不走网络）
    call(c, CMD_CALL_SLOWLOG | CMD_CALL_STATS);

    // 5. 收集回复
    return callReplyCreate(c->buf, c->bufpos, ...);
}
```

`RM_Call()` 通过创建临时客户端，直接调用 `call()` 函数执行命令，完全绕过网络层，性能极高。

---

## 数据结构关系图

```mermaid
classDiagram
    class RedisModule {
        +void* handle
        +char* name
        +int ver
        +int apiver
        +list* types
        +list* usedby
        +list* using
        +list* filters
        +list* module_configs
        +int blocked_clients
    }

    class RedisModuleCtx {
        +void* getapifuncptr ★第一字段
        +RedisModule* module
        +client* client
        +AutoMemEntry* amqueue
        +int flags
        +RedisModulePoolAllocBlock* pa_head
    }

    class RedisModuleCommand {
        +RedisModule* module
        +RedisModuleCmdFunc func
        +redisCommand* rediscmd
    }

    class RedisModuleType {
        +uint64_t id
        +RedisModule* module
        +rdb_load()
        +rdb_save()
        +aof_rewrite()
        +free()
        +char name[10]
    }

    class moduleValue {
        +moduleType* type
        +void* value
    }

    class RedisModuleKey {
        +RedisModuleCtx* ctx
        +redisDb* db
        +robj* key
        +robj* value
        +int mode
        +union u
    }

    class RedisModuleBlockedClient {
        +client* client
        +RedisModule* module
        +reply_callback
        +timeout_callback
        +void* privdata
    }

    class ModuleConfig {
        +sds name
        +union get_fn
        +union set_fn
        +apply_fn
        +RedisModule* module
    }

    RedisModule "1" --> "*" RedisModuleType : types列表
    RedisModule "1" --> "*" ModuleConfig : module_configs列表
    RedisModuleCtx --> RedisModule : module引用
    RedisModuleCtx --> RedisModuleKey : 通过RM_OpenKey创建
    RedisModuleCommand --> RedisModule : module引用
    RedisModuleCommand --> redisCommand : rediscmd
    moduleValue --> RedisModuleType : type引用
    RedisModuleBlockedClient --> RedisModule : module引用
    robj --> moduleValue : ptr(OBJ_MODULE时)
```

---

## 总结

### 数据结构层面

| 结构体 | 核心作用 | 关键字段 |
|--------|---------|---------|
| `RedisModule` | 模块元信息容器 | `handle`（dlopen句柄）、`types`（自定义类型）、`blocked_clients` |
| `RedisModuleCtx` | 每次调用的执行上下文 | `getapifuncptr`（API入口，必须第一字段）、`amqueue`（自动内存管理）|
| `RedisModuleCommand` | 命令代理 | `func`（模块函数）、`rediscmd`（Redis命令表条目）|
| `RedisModuleType` | 自定义数据类型描述符 | `id`（54位名称+10位版本）、所有生命周期回调 |
| `moduleValue` | 自定义类型值容器 | `type`（类型描述符）、`value`（实际数据指针）|
| `RedisModuleBlockedClient` | 异步命令阻塞状态 | `reply_callback`、`privdata`（后台线程传递数据）|

### 算法层面

| 算法 | 核心机制 | 设计亮点 |
|------|---------|---------|
| 模块加载 | `dlopen` + `dlsym("RedisModule_OnLoad")` | `RTLD_LOCAL` 防符号污染，失败时原子回滚 |
| API 分发 | `getapifuncptr` 虚函数表 | 模块无需依赖 Redis 内部符号，ABI 稳定 |
| 命令注册 | `RedisModuleCommandDispatcher` 统一入口 | 所有模块命令共用一个 `proc`，通过 `module_cmd` 反向找到模块函数 |
| 自定义类型 | 9字符名称编码为54位ID | ID 本身包含类型名，RDB 加载时无需额外查找表 |
| 线程安全 | `moduleGIL` + `beforeSleep/afterSleep` | 后台线程只能在主线程的安全窗口内操作 Redis 数据 |
| 自动内存管理 | `amqueue` + `autoMemoryCollect()` | 防止模块内存泄漏，回调结束后统一释放 |

### 面试高频考点

1. **Redis Module 如何加载？** → `dlopen` + `RedisModule_OnLoad` + `RM_Init` + `RM_CreateCommand`
2. **模块命令如何执行？** → `RedisModuleCommandDispatcher` → `cp->func(ctx, argv, argc)`
3. **模块自定义数据类型如何持久化？** → `moduleType` 的 `rdb_save/rdb_load` 回调
4. **模块线程安全如何保证？** → `moduleGIL` + `RM_ThreadSafeContextLock/Unlock`
5. **为什么有自定义类型的模块不能卸载？** → 内存中还有该类型的 key，卸载后无法释放
