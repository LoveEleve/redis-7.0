#include <stdio.h>
#include <stdint.h>
#include <string.h>

/* 从 server.h 复制的关键定义 */
#define USER_COMMAND_BITS_COUNT 1024
#define USER_FLAG_ENABLED  (1<<0)
#define USER_FLAG_DISABLED (1<<1)
#define USER_FLAG_NOPASS   (1<<2)
#define USER_FLAG_SANITIZE_PAYLOAD      (1<<3)
#define USER_FLAG_SANITIZE_PAYLOAD_SKIP (1<<4)

#define SELECTOR_FLAG_ROOT        (1<<0)
#define SELECTOR_FLAG_ALLKEYS     (1<<1)
#define SELECTOR_FLAG_ALLCOMMANDS (1<<2)
#define SELECTOR_FLAG_ALLCHANNELS (1<<3)

#define ACL_READ_PERMISSION  (1<<0)
#define ACL_WRITE_PERMISSION (1<<1)
#define ACL_ALL_PERMISSION   (ACL_READ_PERMISSION|ACL_WRITE_PERMISSION)

#define ACL_DENIED_CMD     1
#define ACL_DENIED_KEY     2
#define ACL_DENIED_AUTH    3
#define ACL_DENIED_CHANNEL 4

#define ACL_LOG_CTX_TOPLEVEL 0
#define ACL_LOG_CTX_LUA      1
#define ACL_LOG_CTX_MULTI    2
#define ACL_LOG_CTX_MODULE   3

/* 模拟结构体 */
typedef struct {
    char *name;       /* sds */
    uint32_t flags;
    void *passwords;  /* list* */
    void *selectors;  /* list* */
    void *acl_string; /* robj* */
} user_t;

typedef struct {
    uint32_t flags;
    uint64_t allowed_commands[USER_COMMAND_BITS_COUNT/64];
    void *allowed_firstargs; /* sds** */
    void *patterns;  /* list* */
    void *channels;  /* list* */
} aclSelector_t;

typedef struct {
    int flags;
    char *pattern; /* sds */
} keyPattern_t;

typedef struct {
    uint64_t count;
    int reason;
    int context;
    char *object;   /* sds */
    char *username; /* sds */
    long long ctime; /* mstime_t */
    char *cinfo;    /* sds */
} ACLLogEntry_t;

typedef struct {
    int keys_init;
    /* getKeysResult 简化为固定大小 */
    int numkeys;
    int keys[128]; /* 简化 */
} aclKeyResultCache_t;

/* 命令位图坐标计算（与 acl.c:496 完全一致） */
int ACLGetCommandBitCoordinates(uint64_t id, uint64_t *word, uint64_t *bit) {
    if (id >= USER_COMMAND_BITS_COUNT) return -1;
    *word = id / sizeof(uint64_t) / 8;
    *bit  = 1ULL << (id % (sizeof(uint64_t) * 8));
    return 0;
}

int main() {
    printf("=== ACL 数据结构 sizeof 验证 ===\n");
    printf("sizeof(user_t)             = %zu\n", sizeof(user_t));
    printf("sizeof(aclSelector_t)      = %zu\n", sizeof(aclSelector_t));
    printf("sizeof(keyPattern_t)       = %zu\n", sizeof(keyPattern_t));
    printf("sizeof(ACLLogEntry_t)      = %zu\n", sizeof(ACLLogEntry_t));
    printf("sizeof(aclKeyResultCache_t)= %zu\n", sizeof(aclKeyResultCache_t));
    printf("sizeof(allowed_commands)   = %zu (= %d × uint64)\n",
           sizeof(((aclSelector_t*)0)->allowed_commands),
           USER_COMMAND_BITS_COUNT/64);

    printf("\n=== 命令位图坐标验证 ===\n");
    uint64_t word, bit;
    struct { uint64_t id; const char *desc; } cases[] = {
        {0,    "id=0"},
        {63,   "id=63"},
        {64,   "id=64"},
        {70,   "id=70"},
        {127,  "id=127"},
        {128,  "id=128"},
        {1023, "id=1023 (保留位)"},
    };
    for (int i = 0; i < 7; i++) {
        ACLGetCommandBitCoordinates(cases[i].id, &word, &bit);
        printf("%s: word=%llu, bit=0x%llx\n",
               cases[i].desc,
               (unsigned long long)word,
               (unsigned long long)bit);
    }

    printf("\n=== USER_FLAG 位掩码验证 ===\n");
    printf("USER_FLAG_ENABLED                = 0x%02x (%d)\n", USER_FLAG_ENABLED, USER_FLAG_ENABLED);
    printf("USER_FLAG_DISABLED               = 0x%02x (%d)\n", USER_FLAG_DISABLED, USER_FLAG_DISABLED);
    printf("USER_FLAG_NOPASS                 = 0x%02x (%d)\n", USER_FLAG_NOPASS, USER_FLAG_NOPASS);
    printf("USER_FLAG_SANITIZE_PAYLOAD       = 0x%02x (%d)\n", USER_FLAG_SANITIZE_PAYLOAD, USER_FLAG_SANITIZE_PAYLOAD);
    printf("USER_FLAG_SANITIZE_PAYLOAD_SKIP  = 0x%02x (%d)\n", USER_FLAG_SANITIZE_PAYLOAD_SKIP, USER_FLAG_SANITIZE_PAYLOAD_SKIP);

    printf("\n=== SELECTOR_FLAG 位掩码验证 ===\n");
    printf("SELECTOR_FLAG_ROOT        = 0x%02x (%d)\n", SELECTOR_FLAG_ROOT, SELECTOR_FLAG_ROOT);
    printf("SELECTOR_FLAG_ALLKEYS     = 0x%02x (%d)\n", SELECTOR_FLAG_ALLKEYS, SELECTOR_FLAG_ALLKEYS);
    printf("SELECTOR_FLAG_ALLCOMMANDS = 0x%02x (%d)\n", SELECTOR_FLAG_ALLCOMMANDS, SELECTOR_FLAG_ALLCOMMANDS);
    printf("SELECTOR_FLAG_ALLCHANNELS = 0x%02x (%d)\n", SELECTOR_FLAG_ALLCHANNELS, SELECTOR_FLAG_ALLCHANNELS);

    printf("\n=== ACL_PERMISSION 验证 ===\n");
    printf("ACL_READ_PERMISSION  = 0x%02x (%d)\n", ACL_READ_PERMISSION, ACL_READ_PERMISSION);
    printf("ACL_WRITE_PERMISSION = 0x%02x (%d)\n", ACL_WRITE_PERMISSION, ACL_WRITE_PERMISSION);
    printf("ACL_ALL_PERMISSION   = 0x%02x (%d)\n", ACL_ALL_PERMISSION, ACL_ALL_PERMISSION);

    printf("\n=== ACL_DENIED 值验证 ===\n");
    printf("ACL_DENIED_CMD     = %d\n", ACL_DENIED_CMD);
    printf("ACL_DENIED_KEY     = %d\n", ACL_DENIED_KEY);
    printf("ACL_DENIED_AUTH    = %d\n", ACL_DENIED_AUTH);
    printf("ACL_DENIED_CHANNEL = %d\n", ACL_DENIED_CHANNEL);
    printf("错误优先级: KEY(%d) > CMD(%d) ✓\n", ACL_DENIED_KEY, ACL_DENIED_CMD);

    printf("\n=== 命令位图操作验证 ===\n");
    aclSelector_t sel;
    memset(&sel, 0, sizeof(sel));
    /* 模拟 +@all：全置 0xFF */
    memset(sel.allowed_commands, 0xFF, sizeof(sel.allowed_commands));
    /* 检查 id=70 */
    ACLGetCommandBitCoordinates(70, &word, &bit);
    int has_perm = (sel.allowed_commands[word] & bit) != 0;
    printf("allcommands 后 id=70 权限: %s (预期 YES)\n", has_perm ? "YES" : "NO");
    /* 模拟 -cmd(id=70) */
    sel.allowed_commands[word] &= ~bit;
    has_perm = (sel.allowed_commands[word] & bit) != 0;
    printf("清除 id=70 后权限: %s (预期 NO)\n", has_perm ? "YES" : "NO");

    return 0;
}
