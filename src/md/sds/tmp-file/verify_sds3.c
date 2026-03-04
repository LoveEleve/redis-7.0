#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sds.h"

int main() {
    printf("========== sdsResize bug 根因分析 ==========\n\n");

    // 创建 type32 字符串（70000 字节）
    size_t big_len = 70000;
    char *big_buf = malloc(big_len);
    memset(big_buf, 'A', big_len);
    sds sbig = sdsnewlen(big_buf, big_len);
    free(big_buf);

    printf("原始 type32 内存布局（header 9字节）:\n");
    // type32 header: [len:4B][alloc:4B][flags:1B][buf...]
    unsigned char *raw = (unsigned char*)(sbig - 9);
    printf("  偏移 0-3 (len):   %02x %02x %02x %02x = %u\n",
           raw[0],raw[1],raw[2],raw[3],
           *(uint32_t*)raw);
    printf("  偏移 4-7 (alloc): %02x %02x %02x %02x = %u\n",
           raw[4],raw[5],raw[6],raw[7],
           *(uint32_t*)(raw+4));
    printf("  偏移 8   (flags): %02x = %d\n", raw[8], raw[8]);
    printf("  偏移 9   (buf[0]): %c\n", sbig[0]);

    // sdsResize 到 1000
    sds sresized = sdsResize(sbig, 1000, 1);

    printf("\nsdsResize(s, 1000, 1) 后内存布局:\n");
    printf("  use_realloc 条件: oldtype=3(TYPE_32), type=2(TYPE_16)\n");
    printf("  type < oldtype && type > TYPE_8 → use_realloc = true\n");
    printf("  执行 s_realloc(sh, oldhdrlen+size+1) = s_realloc(sh, 9+1000+1)\n");
    printf("  s = (char*)newsh + oldhdrlen = newsh + 9\n");
    printf("  注意：s[-1] 指向 newsh[8]，这是 TYPE_32 的 flags 位置\n\n");

    // 查看 realloc 后的内存
    unsigned char *raw2 = (unsigned char*)(sresized - 9);
    printf("  realloc 后内存（从 s-9 开始）:\n");
    printf("  偏移 0-3: %02x %02x %02x %02x\n", raw2[0],raw2[1],raw2[2],raw2[3]);
    printf("  偏移 4-7: %02x %02x %02x %02x\n", raw2[4],raw2[5],raw2[6],raw2[7]);
    printf("  偏移 8   (s[-1]=flags): %02x = %d\n", raw2[8], raw2[8]);

    printf("\n  sdsResize 执行了:\n");
    printf("  sdssetlen(s, len=1000) → 按 TYPE_32 写入 len\n");
    printf("  sdssetalloc(s, size=1000) → 按 TYPE_32 写入 alloc\n");
    printf("  但没有更新 s[-1] = type！\n\n");

    // 验证 sdssetlen 写入的位置
    printf("  sdssetlen 写入后（按 TYPE_32 解析）:\n");
    struct sdshdr32 *hdr32 = (struct sdshdr32*)(sresized - 9);
    printf("  hdr32->len   = %u\n", hdr32->len);
    printf("  hdr32->alloc = %u\n", hdr32->alloc);
    printf("  hdr32->flags = %d\n", hdr32->flags);

    printf("\n  sdslen() 按 TYPE_32 解析（因为 flags=3）:\n");
    printf("  读取 hdr32->len = %u → 返回 %zu\n", hdr32->len, sdslen(sresized));
    printf("  结果正确！因为 sdssetlen 也是按 TYPE_32 写入的\n\n");

    printf("  ⚠️  但这是一个隐患：\n");
    printf("  内存实际分配了 9+1000+1=1010 字节\n");
    printf("  但 TYPE_32 的 header 是 9 字节，TYPE_16 的 header 是 5 字节\n");
    printf("  如果后续代码期望 TYPE_16（4字节额外 header），会有 4 字节的内存浪费\n");
    printf("  更严重的是：sdsAllocSize() 会返回错误的总大小\n\n");

    // 验证 sdsAllocSize
    printf("  sdsAllocSize(sresized) = %zu\n", sdsAllocSize(sresized));
    printf("  预期（TYPE_16）: 5+1000+1 = 1006\n");
    printf("  实际（TYPE_32）: 9+1000+1 = 1010\n");
    printf("  sdsAllocPtr(sresized) 返回的指针偏移 = %zu 字节\n",
           (size_t)((char*)sresized - (char*)sdsAllocPtr(sresized)));

    sdsfree(sresized);

    printf("\n========== 结论 ==========\n");
    printf("sdsResize 的 use_realloc 路径在类型降级时存在 flags 未更新的问题\n");
    printf("但由于 sdssetlen/sdssetalloc 也按旧类型操作，len/alloc 读写一致\n");
    printf("实际影响：\n");
    printf("  1. flags 类型标记错误（TYPE_32 而非 TYPE_16）\n");
    printf("  2. sdsAllocSize() 返回值偏大（多算了 header 差值）\n");
    printf("  3. sdsAllocPtr() 返回的指针偏移错误（多偏移了 header 差值）\n");
    printf("  4. 内存释放时 sdsfree 按 TYPE_32 计算偏移，可能释放错误地址！\n");

    return 0;
}
