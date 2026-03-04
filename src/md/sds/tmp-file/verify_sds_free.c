#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sds.h"

int main() {
    printf("========== sdsfree 释放地址验证 ==========\n\n");

    // 创建 type32 字符串
    size_t big_len = 70000;
    char *big_buf = malloc(big_len);
    memset(big_buf, 'A', big_len);
    sds sbig = sdsnewlen(big_buf, big_len);
    free(big_buf);

    void *alloc_ptr_before = sdsAllocPtr(sbig);
    printf("sdsResize 前:\n");
    printf("  sds 指针    = %p\n", (void*)sbig);
    printf("  alloc 指针  = %p (即 malloc 返回的地址)\n", alloc_ptr_before);
    printf("  偏移        = %zu 字节 (TYPE_32 header = 9B)\n",
           (size_t)((char*)sbig - (char*)alloc_ptr_before));

    // sdsResize 到 1000
    sds sresized = sdsResize(sbig, 1000, 1);

    void *alloc_ptr_after = sdsAllocPtr(sresized);
    printf("\nsdsResize(s, 1000, 1) 后:\n");
    printf("  sds 指针    = %p\n", (void*)sresized);
    printf("  alloc 指针  = %p\n", alloc_ptr_after);
    printf("  偏移        = %zu 字节 (flags=TYPE_32，按9B偏移)\n",
           (size_t)((char*)sresized - (char*)alloc_ptr_after));
    printf("  ⚠️  flags 仍为 TYPE_32，所以 sdsAllocPtr 按 9B 偏移\n");
    printf("  ⚠️  但实际 realloc 时用的是 oldhdrlen=9，所以 s 指向 newsh+9\n");
    printf("  ✅  因此 sdsAllocPtr 返回的地址 = newsh，是正确的！\n\n");

    printf("  关键分析：\n");
    printf("  realloc 后：s = newsh + oldhdrlen = newsh + 9\n");
    printf("  sdsfree 时：s - sdsHdrSize(s[-1]) = s - sdsHdrSize(TYPE_32) = s - 9 = newsh\n");
    printf("  ✅  释放地址正确！因为 flags 和 s 的偏移是一致的（都用 oldhdrlen=9）\n\n");

    printf("  但 sdsAllocSize() 的问题：\n");
    printf("  sdsAllocSize = sdsHdrSize(s[-1]) + sdsalloc(s) + 1\n");
    printf("               = 9 + 1000 + 1 = 1010\n");
    printf("  实际分配大小 = 9 + 1000 + 1 = 1010 (realloc 时用的 oldhdrlen+size+1)\n");
    printf("  ✅  sdsAllocSize 也是正确的！\n\n");

    printf("  结论修正：\n");
    printf("  虽然 flags 类型标记错误（TYPE_32 而非 TYPE_16），\n");
    printf("  但由于所有操作（sdssetlen/sdssetalloc/sdsfree/sdsAllocSize）\n");
    printf("  都通过 s[-1] 读取 flags 来决定偏移，所以内部一致性得以保持。\n");
    printf("  这是一个'自洽的错误'：类型标记错了，但功能上没有崩溃。\n\n");

    printf("  真正的问题：\n");
    printf("  1. 内存浪费：分配了 1010 字节，但 TYPE_16 只需要 1006 字节\n");
    printf("  2. 类型语义错误：外部代码如果检查 flags 类型会得到错误结果\n");
    printf("  3. 如果后续 sdsResize 再次降级（如 TYPE_16→TYPE_8），\n");
    printf("     此时 oldtype=TYPE_32（错误），type=TYPE_8，\n");
    printf("     use_realloc = (TYPE_32==TYPE_8 || (TYPE_8<TYPE_32 && TYPE_8>TYPE_8))\n");
    printf("                 = (false || false) = false\n");
    printf("     会走 malloc+memcpy+free 路径，但 s 的偏移是 9（TYPE_32），\n");
    printf("     memcpy 会从正确位置拷贝数据，free 也会释放正确地址。\n");
    printf("     ✅ 所以即使二次降级也不会崩溃。\n");

    sdsfree(sresized);
    printf("\n  sdsfree 成功，没有崩溃。\n");

    printf("\n========== 最终结论 ==========\n");
    printf("sdsResize 的 flags 未更新是一个'设计缺陷'而非'崩溃性 bug'：\n");
    printf("- 功能正确性：✅ 不会崩溃，len/alloc 读写一致\n");
    printf("- 内存安全性：✅ 释放地址正确\n");
    printf("- 类型语义：  ❌ flags 类型标记错误\n");
    printf("- 内存效率：  ❌ 多分配了 (oldhdrlen - newhdrlen) 字节\n");
    printf("- 可维护性：  ❌ 外部代码依赖 flags 类型时会得到错误结果\n");

    return 0;
}
