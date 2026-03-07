# Redis 7.0 ACL 访问控制完整分析

> **方法论**：程序 = 数据结构 + 算法

---

## 第 0 部分：核心原理 ⭐

### 0.1 本质

Redis ACL（Access Control List）的本质是：**每个连接绑定一个 `user` 对象，每次命令执行前用 `ACLCheckAllPerm()` 对该 user 做三重检查（命令位图 + 键模式 + 频道模式），任一不通过则拒绝并记录日志**。

```
client.user → user → selectors[] → aclSelector
                                      ├── allowed_commands[16×uint64] ← 1024-bit 命令位图
                                      ├── patterns list               ← 键模式列表
                                      └── channels list               ← 频道模式列表
```

### 0.2 为什么需要 ACL

Redis 4.x 之前只有单密码（`requirepass`），所有客户端权限相同：
- **安全隔离**：多业务共用一个 Redis 实例，A 业务不应读 B 业务的 key
- **最小权限**：只读副本客户端不应执行 FLUSHALL
- **审计追踪**：需要知道是哪个用户执行了危险命令

### 0.3 怎么解决

Redis 6.0 引入 ACL，Redis 7.0 新增 **Selector（选择器）** 机制：
- **用户（user）**：身份标识，持有密码列表 + 选择器列表
- **选择器（aclSelector）**：权限集合，1024-bit 命令位图 + 键模式 + 频道模式
- **多选择器**：一个用户可有多个选择器，任一选择器通过即允许（OR 语义）
- **根选择器**：第一个选择器，向后兼容旧版 ACL 规则

### 0.4 为什么这样设计

| 设计决策 | 原因 |
|---------|------|
| 1024-bit 命令位图 | O(1) 命令权限查找，比字符串匹配快 100 倍 |
| Radix Tree（rax）存储用户 | 前缀压缩，用户名查找 O(k)，k=用户名长度 |
| SHA-256 存储密码 | 不存明文，防止配置文件泄露导致密码泄露 |
| 时间无关字符串比较 | 防止时序攻击（timing attack）推断密码 |
| 多选择器 OR 语义 | 灵活组合权限，如"可读所有key OR 可写特定key" |
| ACL LOG 去重合并 | 高频拒绝不会撑爆内存，最多保留 acllog-max-len 条 |

---

## 第 1 部分：宏观理解

### 1.1 解决什么问题

ACL 解决的核心问题：**在单实例多租户场景下，对不同客户端实施细粒度的命令/键/频道访问控制，并提供审计日志**。

### 1.2 入口与调用链

```mermaid
flowchart TD
    A[客户端连接] --> B[createClient\nnetworking.c]
    B --> C[c->user = DefaultUser\n默认用户绑定]
    
    D[AUTH username password] --> E[authCommand\nacl.c:3003]
    E --> F[ACLAuthenticateUser\nacl.c:1435]
    F --> G[ACLCheckUserCredentials\nacl.c:1393]
    G --> H{密码匹配?}
    H -->|是| I[c->user = u\n更新绑定用户]
    H -->|否| J[addACLLogEntry\nACL_DENIED_AUTH]

    K[执行命令] --> L[processCommand\nserver.c]
    L --> M[ACLCheckAllPerm\nacl.c:1808]
    M --> N[ACLCheckAllUserCommandPerm\nacl.c:1767]
    N --> O{遍历 selectors}
    O --> P[ACLSelectorCheckCmd\nacl.c:1614]
    P --> Q{命令位图检查}
    Q -->|通过| R{键模式检查}
    R -->|通过| S{频道模式检查}
    S -->|通过| T[ACL_OK → 执行命令]
    Q -->|拒绝| U[ACL_DENIED_CMD]
    R -->|拒绝| V[ACL_DENIED_KEY]
    S -->|拒绝| W[ACL_DENIED_CHANNEL]
    U --> X[addACLLogEntry\n记录拒绝日志]
    V --> X
    W --> X

    Y[ACL SETUSER] --> Z[aclCommand\nacl.c:2655]
    Z --> AA[ACLSetUser\nacl.c:1233]
    AA --> AB[ACLSetSelector\nacl.c:997]
```

### 1.3 阶段划分

| 阶段 | 触发时机 | 核心函数 |
|------|---------|---------|
| **初始化** | Redis 启动 | `ACLInit()` → 创建 Users rax + DefaultUser |
| **用户管理** | ACL SETUSER / 配置文件 | `ACLSetUser()` → `ACLSetSelector()` |
| **认证** | AUTH 命令 / HELLO 命令 | `ACLAuthenticateUser()` → `ACLCheckUserCredentials()` |
| **权限检查** | 每条命令执行前 | `ACLCheckAllPerm()` → `ACLSelectorCheckCmd()` |
| **日志记录** | 权限拒绝时 | `addACLLogEntry()` |
| **持久化** | ACL SAVE / ACL LOAD | `ACLSaveToFile()` / `ACLLoadFromFile()` |

### 1.4 涉及的数据结构清单

| 结构体 | 定义位置 | 作用 |
|--------|---------|------|
| `user` | `server.h:1049` | 用户身份：名称 + flags + 密码列表 + 选择器列表 |
| `aclSelector` | `acl.c:113` | 权限集合：命令位图 + 键模式 + 频道模式 |
| `keyPattern` | `acl.c:257` | 键模式：pattern + 读写权限 flags |
| `ACLLogEntry` | `acl.c:2437` | 审计日志条目：原因 + 对象 + 用户 + 时间 |
| `aclKeyResultCache` | `acl.c:1594` | 多选择器检查时的键解析缓存 |
| `rax` (Users) | `acl.c:39` | Radix Tree，存储所有用户，key=用户名 |
| `ACLCategoryItem` | `acl.c:62` | 命令分类名称与 flag 的映射表 |

---

## 第 2 部分：数据结构全景 ⭐

### 2.1 `user`（用户）

**定义**：`server.h:1049`

```c
typedef struct {
    sds name;         /* ★ 用户名，SDS 字符串 */
    uint32_t flags;   /* ★ 用户状态标志，见 USER_FLAG_* */
    list *passwords;  /* ★ 密码哈希列表（SHA-256 hex，64字节/条） */
    list *selectors;  /* ★ 选择器列表，至少含1个根选择器 */
    robj *acl_string; /* ACL 规则的缓存字符串表示，修改后置 NULL */
} user;
```

**字段含义**：

| 字段 | 类型 | 含义 |
|------|------|------|
| `name` | `sds` | 用户名，存入 rax 时作为 key |
| `flags` | `uint32_t` | 位掩码，控制用户状态 |
| `passwords` | `list*` | SHA-256 哈希密码链表，`nopass` 时为空 |
| `selectors` | `list*` | 选择器链表，第一个是根选择器 |
| `acl_string` | `robj*` | 懒生成的 ACL 描述字符串，用于 ACL LIST |

**USER_FLAG_* 值域图**：

```
bit 0: USER_FLAG_ENABLED          (1<<0) = 0x01  用户已启用，可登录
bit 1: USER_FLAG_DISABLED         (1<<1) = 0x02  用户已禁用
bit 2: USER_FLAG_NOPASS           (1<<2) = 0x04  无需密码，任意密码均可
bit 3: USER_FLAG_SANITIZE_PAYLOAD (1<<3) = 0x08  RESTORE 时深度检查 payload
bit 4: USER_FLAG_SANITIZE_PAYLOAD_SKIP (1<<4) = 0x10  跳过 RESTORE payload 检查
```

**sizeof**：`sizeof(user) = 40 字节`（5个指针/整数，64位系统）

**创建位置**：`ACLCreateUser()` → `acl.c:390`，插入 `Users` rax

**关键字段生命周期**：
- `flags`：`ACLCreateUser()` 初始化为 `USER_FLAG_DISABLED`，`ACLSetUser("on")` 设置 `ENABLED`
- `passwords`：`ACLSetUser(">password")` 追加，`ACLSetUser("<password")` 删除，`ACLSetUser("nopass")` 清空
- `selectors`：创建时自动添加根选择器，`ACLSetUser("(options)")` 追加额外选择器
- `acl_string`：`ACLSetUser()` 调用时置 NULL（失效），`ACLDescribeUser()` 时懒生成

---

### 2.2 `aclSelector`（选择器）

**定义**：`acl.c:113`

```c
typedef struct {
    uint32_t flags;   /* ★ SELECTOR_FLAG_*，快速路径标志 */
    /* 命令权限位图：1024 个命令，每个占 1 bit */
    uint64_t allowed_commands[USER_COMMAND_BITS_COUNT/64]; /* ★ 16个uint64 = 128字节 */
    /* 子命令第一参数白名单：allowed_firstargs[cmd_id] = sds[] */
    sds **allowed_firstargs; /* 仅在使用 +cmd|subarg 时分配 */
    list *patterns;   /* ★ 键模式列表（keyPattern*），NULL=无权访问任何key */
    list *channels;   /* ★ 频道模式列表（sds），NULL=无权访问任何频道 */
} aclSelector;
```

**字段含义**：

| 字段 | 类型 | 含义 |
|------|------|------|
| `flags` | `uint32_t` | 快速路径：ALLKEYS/ALLCOMMANDS/ALLCHANNELS/ROOT |
| `allowed_commands` | `uint64_t[16]` | 1024-bit 命令位图，bit[i]=1 表示命令 id=i 被允许 |
| `allowed_firstargs` | `sds**` | 子命令第一参数白名单，通常为 NULL |
| `patterns` | `list*` | 键模式链表，每个节点是 `keyPattern*` |
| `channels` | `list*` | 频道模式链表，每个节点是 `sds` |

**SELECTOR_FLAG_* 值域图**：

```
bit 0: SELECTOR_FLAG_ROOT        (1<<0) = 0x01  根选择器（向后兼容）
bit 1: SELECTOR_FLAG_ALLKEYS     (1<<1) = 0x02  可访问所有 key（~*）
bit 2: SELECTOR_FLAG_ALLCOMMANDS (1<<2) = 0x04  可执行所有命令（+@all）
bit 3: SELECTOR_FLAG_ALLCHANNELS (1<<3) = 0x08  可访问所有频道（&*）
```

**sizeof**：`sizeof(aclSelector) = 160 字节`
- `flags(4)` + padding(4) + `allowed_commands(128)` + `allowed_firstargs(8)` + `patterns(8)` + `channels(8)` = 160

**命令位图布局**：

```
allowed_commands[0]  → 命令 id 0~63
allowed_commands[1]  → 命令 id 64~127
...
allowed_commands[15] → 命令 id 960~1023
                                        ↑
                              bit 63 = id 1023（保留位，标记"允许未来命令"）
```

**创建位置**：`ACLCreateSelector()` → `acl.c:307`，由 `ACLCreateUser()` 调用创建根选择器

**关键字段生命周期**：
- `allowed_commands`：`ACLSetSelector("+@all")` 全置 0xFF，`ACLSetSelector("-cmd")` 清对应 bit
- `flags`：`ACLSetSelector("allkeys")` 设置 `ALLKEYS`，`ACLSetSelector("resetkeys")` 清除
- `patterns`：`ACLSetSelector("~pattern")` 追加，`ACLSetSelector("resetkeys")` 清空

---

### 2.3 `keyPattern`（键模式）

**定义**：`acl.c:257`

```c
typedef struct {
    int flags;      /* ★ ACL_READ_PERMISSION / ACL_WRITE_PERMISSION / ACL_ALL_PERMISSION */
    sds pattern;    /* ★ glob 模式字符串，如 "user:*" */
} keyPattern;
```

**字段含义**：

| 字段 | 类型 | 含义 |
|------|------|------|
| `flags` | `int` | 读写权限位，控制该模式允许的操作类型 |
| `pattern` | `sds` | glob 模式，用 `stringmatchlen()` 匹配 key |

**flags 值域图**：

```
ACL_READ_PERMISSION  = (1<<0) = 0x01  → %R~pattern（只读）
ACL_WRITE_PERMISSION = (1<<1) = 0x02  → %W~pattern（只写）
ACL_ALL_PERMISSION   = 0x03          → ~pattern（读写）
```

**sizeof**：`sizeof(keyPattern) = 16 字节`（int(4) + padding(4) + sds(8)）

**创建位置**：`ACLKeyPatternCreate()` → `acl.c:263`，由 `ACLSetSelector("~pattern")` 调用

**关键字段生命周期**：
- `pattern`：创建时从 op 字符串截取，`ACLKeyPatternFree()` 时 `sdsfree()`
- `flags`：创建时根据 `~`（ALL）或 `%R~`/`%W~` 解析，可通过重复添加同模式来 OR 合并 flags

---

### 2.4 `ACLLogEntry`（审计日志条目）

**定义**：`acl.c:2437`

```c
typedef struct ACLLogEntry {
    uint64_t count;    /* ★ 该条目被触发的次数（去重合并后累加） */
    int reason;        /* ★ 拒绝原因：ACL_DENIED_CMD/KEY/AUTH/CHANNEL */
    int context;       /* 执行上下文：TOPLEVEL/LUA/MULTI/MODULE */
    sds object;        /* ★ 被拒绝的对象：命令名 or key名 or 频道名 */
    sds username;      /* 触发拒绝的用户名 */
    mstime_t ctime;    /* 最后一次触发的毫秒时间戳 */
    sds cinfo;         /* 客户端信息字符串（IP:port + 命令） */
} ACLLogEntry;
```

**reason 值域图**：

```
ACL_DENIED_CMD     = 1  命令不在允许列表
ACL_DENIED_KEY     = 2  key 不匹配任何模式
ACL_DENIED_AUTH    = 3  认证失败（仅用于 LOG）
ACL_DENIED_CHANNEL = 4  频道不匹配任何模式
```

**context 值域图**：

```
ACL_LOG_CTX_TOPLEVEL = 0  普通命令
ACL_LOG_CTX_LUA      = 1  Lua 脚本内
ACL_LOG_CTX_MULTI    = 2  MULTI/EXEC 事务内
ACL_LOG_CTX_MODULE   = 3  模块内
```

**sizeof**：`sizeof(ACLLogEntry) = 48 字节`
（`count(8)` + `reason(4)` + `context(4)` + `object*(8)` + `username*(8)` + `ctime(8)` + `cinfo*(8)` = 48）

**创建位置**：`addACLLogEntry()` → `acl.c:2485`，权限拒绝时调用

**关键字段生命周期**：
- `count`：初始为 1，`ACLLogMatchEntry()` 匹配到相同条目时 `match->count++`
- `ctime`：每次匹配更新为当前时间，用于 `ACL LOG` 显示 `age-seconds`
- 列表长度超过 `acllog-max-len`（默认 128）时，从尾部删除最旧条目

---

### 2.5 `aclKeyResultCache`（键解析缓存）

**定义**：`acl.c:1594`

```c
typedef struct {
    int keys_init;       /* 是否已初始化（避免重复解析） */
    getKeysResult keys;  /* 命令的 key 解析结果 */
} aclKeyResultCache;
```

**作用**：多选择器场景下，`getKeysFromCommandWithSpecs()` 只调用一次，结果缓存在此结构中，后续选择器复用。

**sizeof**：`sizeof(aclKeyResultCache) = 2072 字节`
（`keys_init(4)` + padding(4) + `getKeysResult(2064)` = 2072；其中 `getKeysResult` 含 `keysbuf[256]×8=2048` + `keys*(8)` + `numkeys(4)` + `size(4)` = 2064）

---

## 第 3 部分：算法/流程分析

### 3.1 `ACLInit()`（初始化）

**位置**：`acl.c:1379`

**解决什么问题**：Redis 启动时初始化 ACL 子系统，创建全局用户表和默认用户。

```c
// acl.c:1379
void ACLInit(void) {
    Users = raxNew();           // ★ 创建 Radix Tree，存储所有用户（key=用户名）
    UsersToLoad = listCreate(); // ★ 配置文件中待加载的用户列表（延迟加载）
    listSetMatchMethod(UsersToLoad, ACLListMatchLoadedUser);
    ACLLog = listCreate();      // ★ 审计日志链表
    DefaultUser = ACLCreateDefaultUser(); // ★ 创建默认用户（nopass + allcommands + allkeys）
}
```

**默认用户初始权限**（`ACLCreateDefaultUser()` → `acl.c:1370`）：

```c
user *ACLCreateDefaultUser(void) {
    user *new = ACLCreateUser("default",7);
    ACLSetUser(new,"+@all",-1);  // ★ 允许所有命令
    ACLSetUser(new,"~*",-1);     // ★ 允许所有 key
    ACLSetUser(new,"&*",-1);     // ★ 允许所有频道
    ACLSetUser(new,"on",-1);     // ★ 启用
    ACLSetUser(new,"nopass",-1); // ★ 无需密码（向后兼容）
    return new;
}
```

**设计决策**：默认用户拥有全部权限且无需密码，保证未配置 ACL 时行为与旧版完全一致（向后兼容）。

---

### 3.2 `ACLSetUser()`（设置用户属性）

**位置**：`acl.c:1233`

**解决什么问题**：解析 ACL 规则字符串（如 `on`、`>password`、`+@read`、`~key:*`），更新用户的 flags、密码列表、选择器权限。

```c
// acl.c:1233
int ACLSetUser(user *u, const char *op, ssize_t oplen) {
    // ★ 修改 ACL 时，缓存的 acl_string 失效
    if (u->acl_string) {
        decrRefCount(u->acl_string);
        u->acl_string = NULL;
    }

    if (oplen == -1) oplen = strlen(op);
    if (oplen == 0) return C_OK;

    if (!strcasecmp(op,"on")) {
        u->flags |= USER_FLAG_ENABLED;   // ★ 启用用户
        u->flags &= ~USER_FLAG_DISABLED;
    } else if (!strcasecmp(op,"off")) {
        u->flags |= USER_FLAG_DISABLED;  // ★ 禁用用户（已有连接不断开）
        u->flags &= ~USER_FLAG_ENABLED;
    } else if (!strcasecmp(op,"nopass")) {
        u->flags |= USER_FLAG_NOPASS;
        listEmpty(u->passwords);         // ★ 清空密码列表
    } else if (op[0] == '>' || op[0] == '#') {
        sds newpass;
        if (op[0] == '>') {
            newpass = ACLHashPassword((unsigned char*)op+1,oplen-1); // ★ SHA-256 哈希
        } else {
            // op[0]=='#'：直接使用已哈希的密码
            newpass = sdsnewlen(op+1,oplen-1);
        }
        listNode *ln = listSearchKey(u->passwords,newpass);
        if (ln == NULL)
            listAddNodeTail(u->passwords,newpass); // ★ 避免重复添加
        else
            sdsfree(newpass);
        u->flags &= ~USER_FLAG_NOPASS;   // ★ 添加密码后清除 nopass
    } else if (op[0] == '(' && op[oplen-1] == ')') {
        // ★ 括号内是新选择器规则，创建并追加到 selectors 列表
        aclSelector *selector = aclCreateSelectorFromOpSet(op, oplen);
        listAddNodeTail(u->selectors, selector);
        return C_OK;
    } else if (!strcasecmp(op,"reset")) {
        // ★ 重置用户到初始状态：清密码 + 清key + 清频道 + off + -@all
        serverAssert(ACLSetUser(u,"resetpass",-1) == C_OK);
        serverAssert(ACLSetUser(u,"resetkeys",-1) == C_OK);
        serverAssert(ACLSetUser(u,"resetchannels",-1) == C_OK);
        serverAssert(ACLSetUser(u,"off",-1) == C_OK);
        serverAssert(ACLSetUser(u,"clearselectors",-1) == C_OK);
        serverAssert(ACLSetUser(u,"-@all",-1) == C_OK);
    } else {
        // ★ 其他规则（+cmd、-cmd、~pattern、&channel 等）委托给根选择器
        aclSelector *selector = ACLUserGetRootSelector(u);
        if (ACLSetSelector(selector, op, oplen) == C_ERR) {
            return C_ERR;
        }
    }
    return C_OK;
}
```

**设计决策**：`ACLSetUser()` 只处理用户级别的属性（flags、密码、选择器管理），命令/键/频道权限委托给 `ACLSetSelector()`，职责分离清晰。

---

### 3.3 `ACLSetSelector()`（设置选择器权限）

**位置**：`acl.c:997`

**解决什么问题**：解析命令/键/频道权限规则，更新 `aclSelector` 的位图和模式列表。

```c
// acl.c:997（核心分支）
int ACLSetSelector(aclSelector *selector, const char* op, size_t oplen) {
    if (!strcasecmp(op,"allkeys") || !strcasecmp(op,"~*")) {
        selector->flags |= SELECTOR_FLAG_ALLKEYS; // ★ 快速路径：跳过模式匹配
        listEmpty(selector->patterns);
    } else if (!strcasecmp(op,"allcommands") || !strcasecmp(op,"+@all")) {
        memset(selector->allowed_commands,255,sizeof(selector->allowed_commands)); // ★ 全置1
        selector->flags |= SELECTOR_FLAG_ALLCOMMANDS;
        ACLResetFirstArgs(selector);
    } else if (!strcasecmp(op,"nocommands") || !strcasecmp(op,"-@all")) {
        memset(selector->allowed_commands,0,sizeof(selector->allowed_commands));   // ★ 全置0
        selector->flags &= ~SELECTOR_FLAG_ALLCOMMANDS;
    } else if (op[0] == '~' || op[0] == '%') {
        // ★ 键模式：~pattern（读写）或 %R~pattern（只读）或 %W~pattern（只写）
        int flags = 0;
        size_t offset = 1;
        if (op[0] == '%') {
            for (; offset < oplen; offset++) {
                if (toupper(op[offset]) == 'R') flags |= ACL_READ_PERMISSION;
                else if (toupper(op[offset]) == 'W') flags |= ACL_WRITE_PERMISSION;
                else if (op[offset] == '~') { offset++; break; }
            }
        } else {
            flags = ACL_ALL_PERMISSION; // ★ ~pattern 默认读写
        }
        keyPattern *newpat = ACLKeyPatternCreate(sdsnewlen(op+offset,oplen-offset), flags);
        listNode *ln = listSearchKey(selector->patterns,newpat);
        if (ln == NULL) {
            listAddNodeTail(selector->patterns,newpat); // ★ 新模式追加
        } else {
            ((keyPattern *)listNodeValue(ln))->flags |= flags; // ★ 已有模式 OR 合并 flags
            ACLKeyPatternFree(newpat);
        }
    } else if (op[0] == '+' && op[1] != '@') {
        // ★ +command：允许单个命令，同时允许其所有子命令
        struct redisCommand *cmd = ACLLookupCommand(op+1);
        ACLChangeSelectorPerm(selector,cmd,1);
    } else if (op[0] == '-' && op[1] != '@') {
        // ★ -command：禁止单个命令
        struct redisCommand *cmd = ACLLookupCommand(op+1);
        ACLChangeSelectorPerm(selector,cmd,0);
    } else if ((op[0] == '+' || op[0] == '-') && op[1] == '@') {
        // ★ +@category / -@category：按分类批量设置
        int bitval = op[0] == '+' ? 1 : 0;
        ACLSetSelectorCommandBitsForCategory(selector,op+2,bitval);
    }
    return C_OK;
}
```

**设计决策**：`allkeys`/`allcommands`/`allchannels` 设置快速路径 flag，检查时直接返回 OK，避免遍历列表，是高频路径的关键优化。

---

### 3.4 `ACLGetCommandBitCoordinates()` + `ACLGetSelectorCommandBit()`（命令位图操作）

**位置**：`acl.c:496`、`acl.c:510`

**解决什么问题**：将命令 ID（0~1023）映射到 `allowed_commands[16]` 数组中的具体 word 和 bit 位置，实现 O(1) 命令权限查找。

```c
// acl.c:496
int ACLGetCommandBitCoordinates(uint64_t id, uint64_t *word, uint64_t *bit) {
    if (id >= USER_COMMAND_BITS_COUNT) return C_ERR; // ★ 越界检查
    *word = id / sizeof(uint64_t) / 8;               // ★ word = id / 64（每个uint64有64位）
    *bit  = 1ULL << (id % (sizeof(uint64_t) * 8));   // ★ bit = 1 << (id % 64)
    return C_OK;
}

// acl.c:510
int ACLGetSelectorCommandBit(const aclSelector *selector, unsigned long id) {
    uint64_t word, bit;
    if (ACLGetCommandBitCoordinates(id,&word,&bit) == C_ERR) return 0;
    return (selector->allowed_commands[word] & bit) != 0; // ★ 位与操作，O(1)
}
```

**示例**：命令 id=70
- `word = 70 / 64 = 1`（`allowed_commands[1]`）
- `bit = 1ULL << (70 % 64) = 1ULL << 6 = 0x40`
- 检查：`(allowed_commands[1] & 0x40) != 0`

**设计决策**：1024-bit 位图只需 128 字节，全部放入 CPU 缓存行（2个 cache line），位操作比字符串匹配快 100 倍以上。

---

### 3.5 `ACLSelectorCheckCmd()`（选择器权限检查核心）

**位置**：`acl.c:1614`

**解决什么问题**：对单个选择器执行三重检查：命令位图 → 键模式 → 频道模式，任一失败立即返回拒绝原因。

```c
// acl.c:1614
static int ACLSelectorCheckCmd(aclSelector *selector, struct redisCommand *cmd,
                                robj **argv, int argc, int *keyidxptr,
                                aclKeyResultCache *cache) {
    uint64_t id = cmd->id;

    // ★ 第一重：命令位图检查
    if (!(selector->flags & SELECTOR_FLAG_ALLCOMMANDS) && !(cmd->flags & CMD_NO_AUTH)) {
        if (ACLGetSelectorCommandBit(selector,id) == 0) {
            // ★ 命令位未设置，检查是否有 first-arg 白名单
            if (argc < 2 || selector->allowed_firstargs == NULL ||
                selector->allowed_firstargs[id] == NULL)
            {
                return ACL_DENIED_CMD; // ★ 无 first-arg 白名单，直接拒绝
            }
            // ★ 遍历 first-arg 白名单
            long subid = 0;
            while (1) {
                if (selector->allowed_firstargs[id][subid] == NULL)
                    return ACL_DENIED_CMD;
                int idx = cmd->parent ? 2 : 1;
                if (!strcasecmp(argv[idx]->ptr,selector->allowed_firstargs[id][subid]))
                    break; // ★ 找到匹配的 first-arg，继续检查 key
                subid++;
            }
        }
    }

    // ★ 第二重：键模式检查（仅当命令有 key 参数时）
    if (!(selector->flags & SELECTOR_FLAG_ALLKEYS) && doesCommandHaveKeys(cmd)) {
        if (!(cache->keys_init)) {
            cache->keys = (getKeysResult) GETKEYS_RESULT_INIT;
            getKeysFromCommandWithSpecs(cmd, argv, argc, GET_KEYSPEC_DEFAULT, &(cache->keys));
            cache->keys_init = 1; // ★ 缓存键解析结果，多选择器时只解析一次
        }
        getKeysResult *result = &(cache->keys);
        keyReference *resultidx = result->keys;
        for (int j = 0; j < result->numkeys; j++) {
            int idx = resultidx[j].pos;
            ret = ACLSelectorCheckKey(selector, argv[idx]->ptr,
                                      sdslen(argv[idx]->ptr), resultidx[j].flags);
            if (ret != ACL_OK) {
                if (keyidxptr) *keyidxptr = resultidx[j].pos;
                return ret; // ★ 任一 key 不匹配，立即返回 ACL_DENIED_KEY
            }
        }
    }

    // ★ 第三重：频道模式检查（仅 PUBLISH/SUBSCRIBE 类命令）
    const int channel_flags = CMD_CHANNEL_PUBLISH | CMD_CHANNEL_SUBSCRIBE;
    if (!(selector->flags & SELECTOR_FLAG_ALLCHANNELS) &&
        doesCommandHaveChannelsWithFlags(cmd, channel_flags)) {
        getKeysResult channels = (getKeysResult) GETKEYS_RESULT_INIT;
        getChannelsFromCommand(cmd, argv, argc, &channels);
        for (int j = 0; j < channels.numkeys; j++) {
            int idx = channelref[j].pos;
            int is_pattern = channelref[j].flags & CMD_CHANNEL_PATTERN;
            int ret = ACLCheckChannelAgainstList(selector->channels,
                          argv[idx]->ptr, sdslen(argv[idx]->ptr), is_pattern);
            if (ret != ACL_OK) {
                if (keyidxptr) *keyidxptr = channelref[j].pos;
                getKeysFreeResult(&channels);
                return ret; // ★ 频道不匹配，返回 ACL_DENIED_CHANNEL
            }
        }
        getKeysFreeResult(&channels);
    }
    return ACL_OK; // ★ 三重检查全部通过
}
```

**设计决策**：
1. **快速路径优先**：先检查 `ALLCOMMANDS`/`ALLKEYS`/`ALLCHANNELS` flag，大多数用户（default user）直接跳过所有检查
2. **键解析缓存**：`aclKeyResultCache` 避免多选择器时重复调用 `getKeysFromCommandWithSpecs()`
3. **短路返回**：任一 key 不匹配立即返回，不继续检查其他 key

---

### 3.6 `ACLCheckAllUserCommandPerm()`（多选择器 OR 语义）

**位置**：`acl.c:1767`

**解决什么问题**：遍历用户的所有选择器，任一选择器通过即允许（OR 语义），并在全部拒绝时返回最具体的错误。

```c
// acl.c:1767
int ACLCheckAllUserCommandPerm(user *u, struct redisCommand *cmd,
                                robj **argv, int argc, int *idxptr) {
    if (u == NULL) return ACL_OK; // ★ 无用户绑定，允许所有（内部连接）

    // ★ 错误优先级：KEY/CHANNEL > CMD（更具体的错误优先上报）
    int relevant_error = ACL_DENIED_CMD;
    int local_idxptr = 0, last_idx = 0;

    aclKeyResultCache cache;
    initACLKeyResultCache(&cache); // ★ 初始化键解析缓存

    listIter li;
    listNode *ln;
    listRewind(u->selectors,&li);
    while((ln = listNext(&li))) {
        aclSelector *s = (aclSelector *) listNodeValue(ln);
        int acl_retval = ACLSelectorCheckCmd(s, cmd, argv, argc, &local_idxptr, &cache);
        if (acl_retval == ACL_OK) {
            cleanupACLKeyResultCache(&cache);
            return ACL_OK; // ★ 任一选择器通过，立即返回 OK（OR 语义）
        }
        // ★ 记录最具体的错误（KEY/CHANNEL 比 CMD 更具体）
        if (acl_retval > relevant_error ||
            (acl_retval == relevant_error && local_idxptr > last_idx))
        {
            relevant_error = acl_retval;
            last_idx = local_idxptr;
        }
    }

    *idxptr = last_idx;
    cleanupACLKeyResultCache(&cache);
    return relevant_error; // ★ 所有选择器都拒绝，返回最具体的错误
}
```

**设计决策**：错误优先级 `ACL_DENIED_KEY(2) > ACL_DENIED_CMD(1)`，返回最具体的错误，帮助用户诊断权限问题（"是命令不允许"还是"是 key 不匹配"）。

---

### 3.7 `ACLCheckUserCredentials()` + `ACLAuthenticateUser()`（认证流程）

**位置**：`acl.c:1393`、`acl.c:1435`

**解决什么问题**：验证用户名+密码，成功后将 `client.user` 绑定到对应用户对象。

```c
// acl.c:1393
int ACLCheckUserCredentials(robj *username, robj *password) {
    user *u = ACLGetUserByName(username->ptr,sdslen(username->ptr));
    if (u == NULL) { errno = ENOENT; return C_ERR; } // ★ 用户不存在

    if (u->flags & USER_FLAG_DISABLED) { errno = EINVAL; return C_ERR; } // ★ 用户已禁用

    if (u->flags & USER_FLAG_NOPASS) return C_OK; // ★ nopass 用户，任意密码通过

    // ★ 遍历密码列表，时间无关比较（防时序攻击）
    listIter li;
    listNode *ln;
    listRewind(u->passwords,&li);
    sds hashed = ACLHashPassword(password->ptr,sdslen(password->ptr)); // ★ SHA-256
    while((ln = listNext(&li))) {
        sds thispass = listNodeValue(ln);
        if (!time_independent_strcmp(hashed, thispass, HASH_PASSWORD_LEN)) {
            sdsfree(hashed);
            return C_OK; // ★ 找到匹配密码
        }
    }
    sdsfree(hashed);
    errno = EINVAL;
    return C_ERR; // ★ 所有密码均不匹配
}

// acl.c:1435
int ACLAuthenticateUser(client *c, robj *username, robj *password) {
    if (ACLCheckUserCredentials(username,password) == C_OK) {
        c->authenticated = 1;
        c->user = ACLGetUserByName(username->ptr,sdslen(username->ptr)); // ★ 绑定用户
        moduleNotifyUserChanged(c); // ★ 通知模块用户变更
        return C_OK;
    } else {
        // ★ 认证失败，记录 ACL LOG
        addACLLogEntry(c,ACL_DENIED_AUTH,
            (c->flags & CLIENT_MULTI) ? ACL_LOG_CTX_MULTI : ACL_LOG_CTX_TOPLEVEL,
            0,username->ptr,NULL);
        return C_ERR;
    }
}
```

**设计决策**：
1. **时间无关比较**：`time_independent_strcmp()` 用 XOR 累积差异，无论是否匹配都执行相同次数的操作，防止攻击者通过响应时间推断密码
2. **SHA-256 存储**：密码以哈希形式存储，即使配置文件泄露也无法还原明文

---

### 3.8 `addACLLogEntry()`（审计日志）

**位置**：`acl.c:2485`

**解决什么问题**：记录权限拒绝事件，相同类型的拒绝在时间窗口内合并（去重），避免日志爆炸。

```c
// acl.c:2485
void addACLLogEntry(client *c, int reason, int context, int argpos, sds username, sds object) {
    struct ACLLogEntry *le = zmalloc(sizeof(*le));
    le->count = 1;
    le->reason = reason;
    le->username = sdsdup(username ? username : c->user->name);
    le->ctime = mstime();

    // ★ 根据拒绝原因确定 object（命令名/key名/频道名）
    switch(reason) {
        case ACL_DENIED_CMD:     le->object = sdsdup(c->cmd->fullname); break;
        case ACL_DENIED_KEY:     le->object = sdsdup(c->argv[argpos]->ptr); break;
        case ACL_DENIED_CHANNEL: le->object = sdsdup(c->argv[argpos]->ptr); break;
        case ACL_DENIED_AUTH:    le->object = sdsdup(c->argv[0]->ptr); break;
    }
    le->cinfo = catClientInfoString(sdsempty(),realclient);
    le->context = context;

    // ★ 去重：扫描最近 10 条，找到相同 reason+object+username 且时间差 < 60s 的条目
    long toscan = 10;
    ACLLogEntry *match = NULL;
    listRewind(ACLLog,&li);
    while (toscan-- && (ln = listNext(&li)) != NULL) {
        ACLLogEntry *current = listNodeValue(ln);
        if (ACLLogMatchEntry(current,le)) {
            match = current;
            listDelNode(ACLLog,ln);
            listAddNodeHead(ACLLog,current); // ★ 移到头部（最近访问）
            break;
        }
    }

    if (match) {
        // ★ 找到匹配：更新时间和客户端信息，计数+1
        sdsfree(match->cinfo);
        match->cinfo = le->cinfo;
        match->ctime = le->ctime;
        match->count++;
        le->cinfo = NULL;
        ACLFreeLogEntry(le);
    } else {
        // ★ 新条目：插入头部，超出 acllog-max-len 时删除尾部最旧条目
        listAddNodeHead(ACLLog, le);
        while(listLength(ACLLog) > server.acllog_max_len) {
            listNode *ln = listLast(ACLLog);
            ACLFreeLogEntry(listNodeValue(ln));
            listDelNode(ACLLog,ln);
        }
    }
}
```

**设计决策**：
1. **只扫描最近 10 条**：O(1) 近似去重，避免全表扫描影响性能
2. **时间窗口 60s**（`ACL_LOG_GROUPING_MAX_TIME_DELTA`）：同一攻击行为在 60s 内合并为一条，count 字段记录频率
3. **头部插入**：最新条目在头部，`ACL LOG` 命令默认返回最近 10 条

---

## 第 4 部分：运行时验证

### 4.1 验证计划

| 编号 | 验证项 | 方法 |
|------|--------|------|
| V1 | `sizeof(user)` / `sizeof(aclSelector)` / `sizeof(keyPattern)` / `sizeof(ACLLogEntry)` | C 程序 |
| V2 | 命令位图坐标计算（id=70 → word=1, bit=0x40） | C 程序 |
| V3 | ACL SETUSER 创建用户 + 权限验证 | redis-cli |
| V4 | ACL 拒绝命令 → ACL LOG 记录 | redis-cli |
| V5 | 多选择器 OR 语义验证 | redis-cli |
| V6 | 键模式读写权限分离（%R~ / %W~） | redis-cli |
| V7 | 默认用户 nopass 行为 | redis-cli |
| V8 | ACL GENPASS 生成随机密码 | redis-cli |

### 4.2 验证结果

#### Level 2：C 程序验证（实际运行结果）

```
=== ACL 数据结构 sizeof 验证 ===
sizeof(user_t)             = 40
sizeof(aclSelector_t)      = 160
sizeof(keyPattern_t)       = 16
sizeof(ACLLogEntry_t)      = 48
sizeof(aclKeyResultCache_t)= 2072   ← keysbuf[256]×8=2048 + keys*(8) + numkeys(4) + size(4) + keys_init(4) + padding(4)
sizeof(allowed_commands)   = 128 (= 16 × uint64)

=== 命令位图坐标验证 ===
id=0:    word=0, bit=0x1
id=63:   word=0, bit=0x8000000000000000
id=64:   word=1, bit=0x1
id=70:   word=1, bit=0x40
id=127:  word=1, bit=0x8000000000000000
id=128:  word=2, bit=0x1
id=1023: word=15, bit=0x8000000000000000 (保留位)

=== USER_FLAG 位掩码验证 ===
USER_FLAG_ENABLED                = 0x01 (1)
USER_FLAG_DISABLED               = 0x02 (2)
USER_FLAG_NOPASS                 = 0x04 (4)
USER_FLAG_SANITIZE_PAYLOAD       = 0x08 (8)
USER_FLAG_SANITIZE_PAYLOAD_SKIP  = 0x10 (16)

=== SELECTOR_FLAG 位掩码验证 ===
SELECTOR_FLAG_ROOT        = 0x01 (1)
SELECTOR_FLAG_ALLKEYS     = 0x02 (2)
SELECTOR_FLAG_ALLCOMMANDS = 0x04 (4)
SELECTOR_FLAG_ALLCHANNELS = 0x08 (8)

=== ACL_PERMISSION 验证 ===
ACL_READ_PERMISSION  = 0x01 (1)
ACL_WRITE_PERMISSION = 0x02 (2)
ACL_ALL_PERMISSION   = 0x03 (3)

=== ACL_DENIED 值验证 ===
ACL_DENIED_CMD     = 1
ACL_DENIED_KEY     = 2
ACL_DENIED_AUTH    = 3
ACL_DENIED_CHANNEL = 4
错误优先级: KEY(2) > CMD(1) ✓

=== 命令位图操作验证 ===
allcommands 后 id=70 权限: YES (预期 YES)
清除 id=70 后权限: NO (预期 NO)
```

#### Level 1：redis-cli 验证（实际运行结果）

```
=== V3: ACL SETUSER 创建用户 ===
ACL SETUSER alice on >password123 ~user:* +@read → OK
AUTH alice password123 → OK
GET user:1 (alice) → ""  [key不存在，有读权限]
SET user:1 test (alice) → NOPERM this user has no permissions to run the 'set' command ✓

=== V4: ACL LOG 记录 ===
ACL LOG RESET → OK
SET user:1 test (alice) → NOPERM
ACL LOG → count=1, reason=command, context=toplevel, object=set, username=alice ✓

=== V5: 多选择器 OR 语义 ===
ACL SETUSER bob on nopass (~cache:* +@read) (~session:* +@write) → OK
GET cache:1 (bob) → ""   [通过第一个选择器 ~cache:* +@read] ✓
SET session:1 x (bob) → OK  [通过第二个选择器 ~session:* +@write] ✓
SET cache:1 x (bob) → NOPERM ... can't access at least one of the keys ✓
  [两个选择器都不允许写 cache:*，OR 语义下仍拒绝]

=== V6: 键模式读写权限分离 ===
ACL SETUSER carol on nopass %R~data:* %W~log:* +@all → OK
GET data:1 (carol) → ""   [读 data:*，通过] ✓
SET data:1 x (carol) → NOPERM ... can't access at least one of the keys ✓
SET log:1 x (carol) → OK  [写 log:*，通过] ✓
GET log:1 (carol) → NOPERM ... can't access at least one of the keys ✓

=== V7: 默认用户 nopass ===
ACL WHOAMI → "default" ✓
ACL GETUSER default flags → on, nopass ✓

=== V8: ACL GENPASS ===
ACL GENPASS     → 65字符（64字符hex + 换行，256 bits）✓
ACL GENPASS 128 → 33字符（32字符hex + 换行，128 bits）✓
ACL GENPASS 64  → 17字符（16字符hex + 换行，64 bits）✓

=== V9: ACL DELUSER default 应报错 ===
ACL DELUSER default → ERR The 'default' user cannot be removed ✓
```

---

## 第 5 部分：查漏补缺

### 5.1 问题清单

1. **为什么命令 ID 是 1024 而不是按实际命令数量动态分配？**
2. **`allowed_firstargs` 是什么场景用的？为什么被标记为 deprecated？**
3. **多选择器的 OR 语义 vs 旧版 ACL 的单选择器有什么区别？**
4. **`ACL SAVE` 和 `CONFIG REWRITE` 有什么区别？**
5. **`ACL LOAD` 是原子操作吗？加载失败会怎样？**
6. **`USER_FLAG_SANITIZE_PAYLOAD` 是什么？**
7. **`ACL LOG` 的去重时间窗口是多少？**
8. **为什么 `ACL DELUSER default` 会报错？**

### 5.2 解答

**Q1：为什么命令 ID 是 1024？**

`USER_COMMAND_BITS_COUNT = 1024`，这是一个固定上限。Redis 7.0 实际命令数约 200+，但预留 1024 是为了：
- 模块动态加载的命令也需要分配 ID（`ACLGetCommandID()`）
- bit 1023 被保留为"允许未来命令"标志（`ACLSelectorCanExecuteFutureCommands()`）
- 1024 = 16 × 64，正好是 16 个 `uint64_t`，内存对齐友好

**Q2：`allowed_firstargs` 的场景和 deprecated 原因？**

用于 `+DEBUG|OBJECT` 这类"允许命令的特定第一参数"的场景。例如允许 `DEBUG OBJECT` 但禁止 `DEBUG SLEEP`。
被标记为 deprecated 是因为：Redis 7.0 已将 DEBUG 的子命令（OBJECT、SLEEP 等）注册为真正的子命令，可以直接用 `+DEBUG|OBJECT` 的子命令 ID 机制处理，不再需要 first-arg 白名单。

**Q3：多选择器 OR 语义 vs 旧版单选择器？**

旧版（Redis 6.x）：一个用户只有一个权限集合，规则是 AND 语义（命令 AND 键 AND 频道都要满足）。
新版（Redis 7.0）：一个用户可有多个选择器，选择器之间是 OR 语义（任一选择器通过即允许）。
这使得"可读所有 key 或可写特定 key"这类复合权限成为可能。

**Q4：`ACL SAVE` vs `CONFIG REWRITE`？**

| 操作 | 作用 |
|------|------|
| `ACL SAVE` | 将当前 ACL 规则写入 `aclfile` 配置的文件 |
| `CONFIG REWRITE` | 将当前配置（包括 `user` 指令）写回 `redis.conf` |
| 区别 | 如果使用独立 ACL 文件（`aclfile`），用 `ACL SAVE`；如果 ACL 规则在 `redis.conf` 中，用 `CONFIG REWRITE` |

**Q5：`ACL LOAD` 是原子操作吗？**

是的。`ACLLoadFromFile()` 先解析所有规则到临时列表，全部解析成功后才替换 `Users` rax。如果任一规则解析失败，返回错误字符串，原有 ACL 不变。

**Q6：`USER_FLAG_SANITIZE_PAYLOAD` 是什么？**

控制 `RESTORE` 命令的 payload 深度检查。`sanitize-payload`（默认）：对 RESTORE 的 RDB payload 做深度安全检查，防止恶意 payload 导致内存破坏。`skip-sanitize-payload`：跳过检查，用于受信任的内部复制场景，提升性能。

**Q7：`ACL LOG` 去重时间窗口？**

`ACL_LOG_GROUPING_MAX_TIME_DELTA = 60000`（60秒）。在 60 秒内，相同 reason + object + username 的拒绝事件合并为一条，`count` 字段累加。

**Q8：为什么 `ACL DELUSER default` 报错？**

`default` 用户是 Redis 的内置用户，所有新连接默认绑定到它。删除 `default` 用户会导致新连接无法建立，因此被硬编码禁止（`aclCommand()` 中显式检查）。

---

## 数据结构关系图

```mermaid
classDiagram
    class rax_Users {
        +raxInsert(name, user*)
        +raxFind(name) user*
        +raxRemove(name)
        note: 全局用户表，key=用户名
    }

    class user {
        +sds name
        +uint32_t flags
        +list* passwords
        +list* selectors
        +robj* acl_string
        +sizeof = 40
    }

    class aclSelector {
        +uint32_t flags
        +uint64_t allowed_commands[16]
        +sds** allowed_firstargs
        +list* patterns
        +list* channels
        +sizeof = 160
        note: 1024-bit命令位图
    }

    class keyPattern {
        +int flags
        +sds pattern
        +sizeof = 16
        note: ACL_READ/WRITE_PERMISSION
    }

    class ACLLogEntry {
        +uint64_t count
        +int reason
        +int context
        +sds object
        +sds username
        +mstime_t ctime
        +sds cinfo
        +sizeof = 56
    }

    class aclKeyResultCache {
        +int keys_init
        +getKeysResult keys
        +sizeof = 40
    }

    class client {
        +user* user
        +int authenticated
    }

    rax_Users "1" --> "*" user : 存储
    user "1" --> "1..*" aclSelector : selectors链表
    user "1" --> "*" sds : passwords链表
    aclSelector "1" --> "*" keyPattern : patterns链表
    aclSelector "1" --> "*" sds : channels链表
    client "1" --> "1" user : 绑定
    ACLLogEntry "*" --> "1" list_ACLLog : 存储
    aclKeyResultCache ..> aclSelector : 检查时使用
```

---

## 总结

### 7.1 数据结构层面

1. **两层结构设计**：`user`（身份）→ `aclSelector`（权限），职责分离。用户管理密码和选择器列表，选择器管理具体权限
2. **1024-bit 命令位图**：`allowed_commands[16]` 共 128 字节，命令权限查找 O(1)，全部放入 2 个 CPU cache line
3. **Radix Tree 用户表**：`rax` 存储用户，前缀压缩节省内存，用户名查找 O(k)
4. **键模式读写分离**：`keyPattern.flags` 区分 `ACL_READ_PERMISSION` 和 `ACL_WRITE_PERMISSION`，支持 `%R~` / `%W~` 细粒度控制
5. **ACL LOG 去重设计**：`ACLLogEntry.count` 合并高频拒绝，只扫描最近 10 条做去重，O(1) 近似

### 7.2 算法层面

1. **三重检查短路**：`ACLSelectorCheckCmd()` 按命令→键→频道顺序检查，任一失败立即返回，避免不必要的计算
2. **快速路径 flag**：`ALLCOMMANDS`/`ALLKEYS`/`ALLCHANNELS` flag 让 default user 的权限检查几乎零开销
3. **多选择器 OR 语义**：`ACLCheckAllUserCommandPerm()` 遍历选择器，任一通过即返回 OK，错误优先级 KEY > CMD
4. **时间无关密码比较**：`time_independent_strcmp()` 防时序攻击，SHA-256 存储防明文泄露
5. **键解析缓存**：`aclKeyResultCache` 在多选择器场景下避免重复调用 `getKeysFromCommandWithSpecs()`，减少 CPU 开销
