#include <stdio.h>
#include <stdint.h>

/* 复制 sds.h 中的结构定义 */
struct __attribute__ ((__packed__)) sdshdr8 {
    uint8_t len;
    uint8_t alloc;
    unsigned char flags;
    char buf[];
};

struct __attribute__ ((__packed__)) sdshdr16 {
    uint16_t len;
    uint16_t alloc;
    unsigned char flags;
    char buf[];
};

struct __attribute__ ((__packed__)) sdshdr32 {
    uint32_t len;
    uint32_t alloc;
    unsigned char flags;
    char buf[];
};

struct __attribute__ ((__packed__)) sdshdr64 {
    uint64_t len;
    uint64_t alloc;
    unsigned char flags;
    char buf[];
};

/* 复制 bitops.c 中的 bitfieldOp 结构 */
struct bitfieldOp {
    uint64_t offset;
    int64_t i64;
    int opcode;
    int owtype;
    int bits;
    int sign;
};

/* 复制 server.h 中的 redisObject（简化版） */
#define LRU_BITS 24
typedef struct redisObject {
    unsigned type:4;
    unsigned encoding:4;
    unsigned lru:LRU_BITS;
    int refcount;
    void *ptr;
} robj;

int main() {
    printf("=== SDS 头部大小验证 ===\n");
    printf("sizeof(sdshdr8)  = %zu (预期: 3)\n", sizeof(struct sdshdr8));
    printf("sizeof(sdshdr16) = %zu (预期: 5)\n", sizeof(struct sdshdr16));
    printf("sizeof(sdshdr32) = %zu (预期: 9)\n", sizeof(struct sdshdr32));
    printf("sizeof(sdshdr64) = %zu (预期: 17)\n", sizeof(struct sdshdr64));

    printf("\n=== bitfieldOp 大小验证 ===\n");
    printf("sizeof(bitfieldOp) = %zu (预期: 32)\n", sizeof(struct bitfieldOp));
    printf("  offset: offset=%zu, size=%zu\n",
           __builtin_offsetof(struct bitfieldOp, offset), sizeof(uint64_t));
    printf("  i64:    offset=%zu, size=%zu\n",
           __builtin_offsetof(struct bitfieldOp, i64), sizeof(int64_t));
    printf("  opcode: offset=%zu, size=%zu\n",
           __builtin_offsetof(struct bitfieldOp, opcode), sizeof(int));
    printf("  owtype: offset=%zu, size=%zu\n",
           __builtin_offsetof(struct bitfieldOp, owtype), sizeof(int));
    printf("  bits:   offset=%zu, size=%zu\n",
           __builtin_offsetof(struct bitfieldOp, bits), sizeof(int));
    printf("  sign:   offset=%zu, size=%zu\n",
           __builtin_offsetof(struct bitfieldOp, sign), sizeof(int));

    printf("\n=== redisObject 大小验证 ===\n");
    printf("sizeof(robj) = %zu (预期: 16)\n", sizeof(robj));
    printf("  type+encoding+lru: 4 bits + 4 bits + 24 bits = 32 bits = 4 bytes\n");
    printf("  refcount: 4 bytes\n");
    printf("  ptr: 8 bytes\n");

    printf("\n=== 位排列验证 ===\n");
    /* 验证大端序位排列公式 */
    uint64_t bitoffset;
    for (bitoffset = 0; bitoffset <= 15; bitoffset++) {
        size_t byte = bitoffset >> 3;
        size_t bit  = 7 - (bitoffset & 0x7);
        printf("  bit_offset=%2llu → byte[%zu], bit_in_byte=%zu (mask=0x%02X)\n",
               (unsigned long long)bitoffset, byte, bit, (1 << bit));
    }

    printf("\n=== SWAR 算法验证（0xAB = 10101011，应有5个1）===\n");
    uint32_t aux = 0xAB;
    printf("  原始值: 0x%08X = %u\n", aux, aux);
    aux = aux - ((aux >> 1) & 0x55555555);
    printf("  步骤1(每2位统计): 0x%08X\n", aux);
    aux = (aux & 0x33333333) + ((aux >> 2) & 0x33333333);
    printf("  步骤2(每4位合并): 0x%08X\n", aux);
    uint32_t result = (((aux + (aux >> 4)) & 0x0F0F0F0F) * 0x01010101) >> 24;
    printf("  步骤3(最终结果): %u (预期: 5)\n", result);

    return 0;
}
