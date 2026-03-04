#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// 直接包含 SDS 头文件
#include "sds.h"

int main() {
    printf("========== SDS 数据结构 sizeof 验证 ==========\n\n");

    // 1. 各类型 header 大小
    printf("--- Header sizeof ---\n");
    printf("sizeof(sdshdr5)  = %zu bytes\n", sizeof(struct sdshdr5));
    printf("sizeof(sdshdr8)  = %zu bytes\n", sizeof(struct sdshdr8));
    printf("sizeof(sdshdr16) = %zu bytes\n", sizeof(struct sdshdr16));
    printf("sizeof(sdshdr32) = %zu bytes\n", sizeof(struct sdshdr32));
    printf("sizeof(sdshdr64) = %zu bytes\n", sizeof(struct sdshdr64));

    printf("\n--- 内存布局验证 ---\n");

    // 2. 创建一个 sdshdr8 字符串，验证内存布局
    sds s8 = sdsnew("hello");
    printf("sdsnew(\"hello\"):\n");
    printf("  sdslen(s8)   = %zu\n", sdslen(s8));
    printf("  sdsavail(s8) = %zu\n", sdsavail(s8));
    printf("  s8[-1]       = %d (flags, 低3位=%d 应为1=TYPE_8)\n",
           (unsigned char)s8[-1], (unsigned char)s8[-1] & 7);
    printf("  s8[0..4]     = %c%c%c%c%c\n", s8[0],s8[1],s8[2],s8[3],s8[4]);

    // 3. 验证 sds 指针与 header 的偏移
    struct sdshdr8 *hdr8 = (struct sdshdr8*)(s8 - sizeof(struct sdshdr8));
    printf("  hdr8->len    = %d\n", hdr8->len);
    printf("  hdr8->alloc  = %d\n", hdr8->alloc);
    printf("  hdr8->flags  = %d\n", hdr8->flags);

    printf("\n--- 预分配策略验证 ---\n");

    // 4. 验证 sdsMakeRoomFor 的预分配策略
    sds s = sdsnew("x");
    printf("初始: len=%zu alloc=%zu\n", sdslen(s), sdsalloc(s));

    // 追加到接近 1MB
    // 先追加到 512KB
    char *buf = malloc(512*1024);
    memset(buf, 'A', 512*1024);
    s = sdscatlen(s, buf, 512*1024);
    printf("追加512KB后: len=%zu alloc=%zu (预期alloc约为1MB)\n",
           sdslen(s), sdsalloc(s));

    // 再追加 1 字节，触发 >= 1MB 的加法策略
    s = sdscatlen(s, "B", 1);
    printf("再追加1B后: len=%zu alloc=%zu (预期alloc=len+1MB)\n",
           sdslen(s), sdsalloc(s));

    free(buf);
    sdsfree(s);

    printf("\n--- sdsResize 类型降级验证（潜在 bug 检测）---\n");

    // 5. 验证 sdsResize 从 type32 降级到 type16 时 flags 是否正确
    // 创建一个 type32 字符串（长度 > 65535）
    size_t big_len = 70000;
    char *big_buf = malloc(big_len);
    memset(big_buf, 'Z', big_len);
    sds sbig = sdsnewlen(big_buf, big_len);
    free(big_buf);

    printf("创建 70000B 字符串:\n");
    printf("  flags = %d (低3位=%d, 应为3=TYPE_32)\n",
           (unsigned char)sbig[-1], (unsigned char)sbig[-1] & 7);
    printf("  len   = %zu\n", sdslen(sbig));
    printf("  alloc = %zu\n", sdsalloc(sbig));

    // 缩小到 type16 范围（< 65536）
    sds sresized = sdsResize(sbig, 1000, 1);
    printf("\nsdsResize 到 1000B 后:\n");
    printf("  flags = %d (低3位=%d, 应为2=TYPE_16)\n",
           (unsigned char)sresized[-1], (unsigned char)sresized[-1] & 7);
    printf("  len   = %zu\n", sdslen(sresized));
    printf("  alloc = %zu\n", sdsalloc(sresized));

    // 验证 sdslen 是否正确
    size_t reported_len = sdslen(sresized);
    printf("  sdslen() 报告长度 = %zu (应为 1000)\n", reported_len);
    if (reported_len != 1000) {
        printf("  ⚠️  BUG CONFIRMED: sdslen() 返回错误值！\n");
    } else {
        printf("  ✅ sdslen() 正确\n");
    }

    // 验证 flags 是否正确
    int actual_type = (unsigned char)sresized[-1] & 7;
    if (actual_type != 2) {  // 2 = SDS_TYPE_16
        printf("  ⚠️  BUG CONFIRMED: flags 未更新！仍为 type%d，应为 type16\n", actual_type);
    } else {
        printf("  ✅ flags 正确更新为 TYPE_16\n");
    }

    sdsfree(sresized);

    printf("\n--- sdshdr5 验证 ---\n");

    // 6. 验证 sdshdr5 的使用
    sds s5 = sdsnewlen("hi", 2);  // 长度 2，应该是 type5
    printf("sdsnewlen(\"hi\", 2):\n");
    printf("  flags = %d (低3位=%d, 0=TYPE_5, 1=TYPE_8)\n",
           (unsigned char)s5[-1], (unsigned char)s5[-1] & 7);
    printf("  sdslen = %zu\n", sdslen(s5));
    printf("  sdsavail = %zu (type5 应为 0)\n", sdsavail(s5));
    sdsfree(s5);

    sds s5_empty = sdsempty();  // 空字符串，应该强制 type8
    printf("sdsempty():\n");
    printf("  flags = %d (低3位=%d, 应为1=TYPE_8)\n",
           (unsigned char)s5_empty[-1], (unsigned char)s5_empty[-1] & 7);
    sdsfree(s5_empty);

    printf("\n========== 验证完成 ==========\n");
    return 0;
}
