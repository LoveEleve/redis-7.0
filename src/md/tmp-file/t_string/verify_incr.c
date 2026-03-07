#include <stdio.h>
#include <limits.h>
#include <stdint.h>

/* 精确复制 t_string.c:598 的溢出检测逻辑 */
int incrDecrOverflowCheck(long long oldvalue, long long incr) {
    if ((incr < 0 && oldvalue < 0 && incr < (LLONG_MIN - oldvalue)) ||
        (incr > 0 && oldvalue > 0 && incr > (LLONG_MAX - oldvalue))) {
        return 1; /* overflow */
    }
    return 0;
}

/* 精确复制 t_string.c:609 的原地修改条件 */
#define OBJ_SHARED_INTEGERS 10000
#define OBJ_ENCODING_INT 1

int canInPlaceModify(int refcount, int encoding, long long value) {
    return (refcount == 1 &&
            encoding == OBJ_ENCODING_INT &&
            (value < 0 || value >= OBJ_SHARED_INTEGERS) &&
            value >= LONG_MIN && value <= LONG_MAX);
}

int main() {
    printf("=== INCR 溢出检测验证 ===\n");
    
    /* 正溢出 */
    long long max = LLONG_MAX;
    printf("LLONG_MAX + 1 溢出: %s\n", incrDecrOverflowCheck(max, 1) ? "✅ 检测到" : "❌ 未检测");
    printf("LLONG_MAX + (-1) 不溢出: %s\n", !incrDecrOverflowCheck(max, -1) ? "✅ 正常" : "❌ 误报");
    
    /* 负溢出 */
    long long min = LLONG_MIN;
    printf("LLONG_MIN - 1 溢出: %s\n", incrDecrOverflowCheck(min, -1) ? "✅ 检测到" : "❌ 未检测");
    printf("LLONG_MIN + 1 不溢出: %s\n", !incrDecrOverflowCheck(min, 1) ? "✅ 正常" : "❌ 误报");
    
    /* 边界：两个负数相加不溢出 */
    printf("(-1) + (-1) 不溢出: %s\n", !incrDecrOverflowCheck(-1, -1) ? "✅ 正常" : "❌ 误报");
    
    printf("\n=== INCR 原地修改条件验证 ===\n");
    /* 可以原地修改的情况 */
    printf("refcount=1, INT, value=10001: %s\n", 
           canInPlaceModify(1, OBJ_ENCODING_INT, 10001) ? "✅ 可原地修改" : "❌");
    printf("refcount=1, INT, value=-1: %s\n",
           canInPlaceModify(1, OBJ_ENCODING_INT, -1) ? "✅ 可原地修改" : "❌");
    
    /* 不能原地修改的情况 */
    printf("refcount=2, INT, value=10001: %s\n",
           !canInPlaceModify(2, OBJ_ENCODING_INT, 10001) ? "✅ 不可原地修改（共享对象）" : "❌");
    printf("refcount=1, INT, value=5000: %s\n",
           !canInPlaceModify(1, OBJ_ENCODING_INT, 5000) ? "✅ 不可原地修改（共享整数范围）" : "❌");
    
    printf("\n=== SET flags 位掩码验证 ===\n");
    #define OBJ_SET_NX  (1<<0)
    #define OBJ_SET_XX  (1<<1)
    #define OBJ_EX      (1<<2)
    #define OBJ_PX      (1<<3)
    #define OBJ_KEEPTTL (1<<4)
    #define OBJ_SET_GET (1<<5)
    #define OBJ_EXAT    (1<<6)
    #define OBJ_PXAT    (1<<7)
    #define OBJ_PERSIST (1<<8)
    
    int flags = OBJ_SET_NX | OBJ_EX | OBJ_SET_GET;
    printf("NX|EX|GET flags=0x%x\n", flags);
    printf("  NX: %s\n", (flags & OBJ_SET_NX) ? "✅" : "❌");
    printf("  XX: %s\n", !(flags & OBJ_SET_XX) ? "✅ 未设置" : "❌");
    printf("  EX: %s\n", (flags & OBJ_EX) ? "✅" : "❌");
    printf("  GET: %s\n", (flags & OBJ_SET_GET) ? "✅" : "❌");
    
    printf("\n=== LCS DP 表索引宏验证 ===\n");
    /* 验证 LCS(A,B) = lcs[(B)+((A)*(blen+1))] */
    uint32_t blen = 4;
    #define LCS_IDX(A,B) ((B)+((A)*(blen+1)))
    printf("LCS(0,0) index = %u (期望 0)\n", LCS_IDX(0,0));
    printf("LCS(1,0) index = %u (期望 %u)\n", LCS_IDX(1,0), blen+1);
    printf("LCS(0,1) index = %u (期望 1)\n", LCS_IDX(0,1));
    printf("LCS(2,3) index = %u (期望 %u)\n", LCS_IDX(2,3), 3+2*(blen+1));
    
    return 0;
}
