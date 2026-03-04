#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sds.h"

int main() {
    printf("========== 深入验证 ==========\n\n");

    // 1. 验证 sdsnew("hello") 的真实类型
    // "hello" 长度=5，< 32，应该是 TYPE_5
    sds s = sdsnew("hello");
    unsigned char flags = (unsigned char)s[-1];
    int type = flags & 7;
    printf("sdsnew(\"hello\") 验证:\n");
    printf("  flags 原始值 = %d (0x%02x)\n", flags, flags);
    printf("  type (低3位) = %d\n", type);
    printf("  TYPE_5=0, TYPE_8=1\n");
    if (type == 0) {
        // TYPE_5: 高5位存长度
        int len_in_flags = flags >> 3;
        printf("  TYPE_5: 高5位存的长度 = %d\n", len_in_flags);
        printf("  sdslen() = %zu\n", sdslen(s));
        printf("  sdsavail() = %zu (TYPE_5 无 alloc，永远为0)\n", sdsavail(s));
        printf("  sizeof(sdshdr5) = %zu，所以 header 只有 1 字节\n", sizeof(struct sdshdr5));
    }
    sdsfree(s);

    printf("\n");

    // 2. 验证 sdsempty() 是 TYPE_8
    sds empty = sdsempty();
    printf("sdsempty() 验证:\n");
    printf("  flags = %d, type = %d (应为1=TYPE_8)\n",
           (unsigned char)empty[-1], (unsigned char)empty[-1] & 7);
    sdsfree(empty);

    printf("\n");

    // 3. 深入验证 sdsResize bug
    // 创建 type32 字符串
    size_t big_len = 70000;
    char *big_buf = malloc(big_len);
    memset(big_buf, 'Z', big_len);
    sds sbig = sdsnewlen(big_buf, big_len);
    free(big_buf);

    printf("sdsResize bug 深入验证:\n");
    printf("  创建前: type=%d, len=%zu, alloc=%zu\n",
           (unsigned char)sbig[-1] & 7, sdslen(sbig), sdsalloc(sbig));

    // 缩小到 type16 范围
    sds sresized = sdsResize(sbig, 1000, 1);

    printf("  sdsResize(s, 1000, 1) 后:\n");
    printf("  flags 原始值 = %d (0x%02x)\n",
           (unsigned char)sresized[-1], (unsigned char)sresized[-1]);
    printf("  type (低3位) = %d (3=TYPE_32, 2=TYPE_16)\n",
           (unsigned char)sresized[-1] & 7);
    printf("  sdslen()  = %zu\n", sdslen(sresized));
    printf("  sdsalloc() = %zu\n", sdsalloc(sresized));

    // 验证 sdslen 内部是按什么类型解析的
    // 如果 flags 仍是 TYPE_32，sdslen 会读取 4 字节的 len
    // 如果 flags 是 TYPE_16，sdslen 会读取 2 字节的 len
    printf("\n  分析：\n");
    if (((unsigned char)sresized[-1] & 7) == 3) {
        printf("  ⚠️  flags 仍为 TYPE_32！\n");
        printf("  sdslen() 按 TYPE_32 解析：读取 4 字节 len\n");
        // 手动按 TYPE_32 读取
        struct sdshdr32 *hdr32 = (struct sdshdr32*)(sresized - sizeof(struct sdshdr32));
        printf("  按 TYPE_32 读取: len=%u, alloc=%u\n", hdr32->len, hdr32->alloc);
        // 手动按 TYPE_16 读取（如果 flags 被错误地保留为 TYPE_32）
        struct sdshdr16 *hdr16 = (struct sdshdr16*)(sresized - sizeof(struct sdshdr16));
        printf("  按 TYPE_16 读取: len=%u, alloc=%u\n", hdr16->len, hdr16->alloc);
        printf("\n  结论：sdslen() 返回 %zu，是按 TYPE_32 解析的\n", sdslen(sresized));
        printf("  但内存中实际存储的是 TYPE_16 的布局（因为 sdsResize 用了 oldhdrlen=9 偏移）\n");
        printf("  这是一个 flags 未更新的 bug！\n");
    }

    // 4. 验证 sdsResize 后能否正常使用
    printf("\n  验证 sdsResize 后 append 操作:\n");
    sds sappend = sdscatlen(sresized, "X", 1);
    printf("  append 'X' 后: len=%zu, type=%d\n",
           sdslen(sappend), (unsigned char)sappend[-1] & 7);
    sdsfree(sappend);

    printf("\n========== 验证完成 ==========\n");
    return 0;
}
