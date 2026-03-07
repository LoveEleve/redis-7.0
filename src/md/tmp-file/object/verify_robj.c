#include <stdio.h>
#include <stdint.h>
#include <limits.h>
#include <stddef.h>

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

    printf("\n=== 字段偏移 ===\n");
    printf("offsetof(redisObject, refcount) = %zu\n", __builtin_offsetof(struct redisObject, refcount));
    printf("offsetof(redisObject, ptr)      = %zu\n", __builtin_offsetof(struct redisObject, ptr));

    printf("\n=== 特殊 refcount 值 ===\n");
    printf("OBJ_SHARED_REFCOUNT  = %d (INT_MAX)\n", INT_MAX);
    printf("OBJ_STATIC_REFCOUNT  = %d (INT_MAX-1)\n", INT_MAX-1);

    printf("\n=== EMBSTR 内存布局 ===\n");
    printf("sizeof(robj)    = %zu\n", sizeof(struct redisObject));
    printf("sizeof(sdshdr8) = 3 字节（len1+alloc1+flags1）\n");
    size_t embstr_total = sizeof(struct redisObject) + 3 + 44 + 1;
    printf("EMBSTR 44字节时总大小 = %zu + 3 + 44 + 1 = %zu 字节（恰好64字节）\n",
           sizeof(struct redisObject), embstr_total);
    printf("是否恰好64字节: %s\n", embstr_total == 64 ? "✅ 是" : "❌ 否");

    return 0;
}
