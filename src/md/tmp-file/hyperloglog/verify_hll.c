#include <stdio.h>
#include <stdint.h>
#include <string.h>

struct hllhdr {
    char magic[4];
    uint8_t encoding;
    uint8_t notused[3];
    uint8_t card[8];
    uint8_t registers[];
};

#define HLL_P 14
#define HLL_REGISTERS (1<<HLL_P)
#define HLL_BITS 6
#define HLL_HDR_SIZE sizeof(struct hllhdr)
#define HLL_DENSE_SIZE (HLL_HDR_SIZE+((HLL_REGISTERS*HLL_BITS+7)/8))

int main() {
    printf("=== HyperLogLog 数据结构验证 ===\n");
    printf("sizeof(struct hllhdr) = %zu\n", sizeof(struct hllhdr));
    printf("HLL_HDR_SIZE = %zu\n", HLL_HDR_SIZE);
    printf("HLL_P = %d\n", HLL_P);
    printf("HLL_REGISTERS = %d\n", HLL_REGISTERS);
    printf("HLL_BITS = %d\n", HLL_BITS);
    printf("HLL_DENSE_SIZE = %zu (= %zu + %d)\n",
           HLL_DENSE_SIZE, HLL_HDR_SIZE, (HLL_REGISTERS*HLL_BITS+7)/8);

    struct hllhdr h;
    printf("offsetof(magic)    = %zu\n", (size_t)((char*)h.magic - (char*)&h));
    printf("offsetof(encoding) = %zu\n", (size_t)((char*)&h.encoding - (char*)&h));
    printf("offsetof(notused)  = %zu\n", (size_t)((char*)h.notused - (char*)&h));
    printf("offsetof(card)     = %zu\n", (size_t)((char*)h.card - (char*)&h));

    // 验证 XZERO:16384 编码
    int len = 16384;
    int stored = len - 1; // = 16383 = 0x3FFF
    uint8_t b0 = 0x40 | (stored >> 8);  // 0x40 | 0x3F = 0x7F
    uint8_t b1 = stored & 0xFF;          // 0xFF
    printf("\nXZERO:16384 编码 = 0x%02X 0x%02X\n", b0, b1);
    // 解码验证
    int decoded = (((b0 & 0x3f) << 8) | b1) + 1;
    printf("XZERO 解码 = %d (应为 16384)\n", decoded);

    // 验证 VAL 操作码
    // VAL: value=5, len=3 → 1vvvvvxx = 1_00100_10 = 0x92
    uint8_t val_byte = (((5-1) << 2) | (3-1)) | 0x80;
    printf("\nVAL(value=5,len=3) = 0x%02X\n", val_byte);
    int val_value = ((val_byte >> 2) & 0x1f) + 1;
    int val_len   = (val_byte & 0x3) + 1;
    printf("VAL 解码: value=%d, len=%d\n", val_value, val_len);

    // 验证 6-bit 寄存器读写
    printf("\n=== 6-bit 寄存器读写验证 ===\n");
    uint8_t regs[3] = {0};
    // 写入 regnum=1, val=42 (0b101010)
    int regnum = 1, val = 42;
    unsigned long _byte = regnum*6/8;   // = 0
    unsigned long _fb   = regnum*6%8;   // = 6
    unsigned long _fb8  = 8 - _fb;      // = 2
    regs[_byte]   &= ~(63 << _fb);
    regs[_byte]   |= val << _fb;
    regs[_byte+1] &= ~(63 >> _fb8);
    regs[_byte+1] |= val >> _fb8;
    printf("写入 reg[1]=42: bytes = 0x%02X 0x%02X\n", regs[0], regs[1]);
    // 读取
    unsigned long b0r = regs[_byte];
    unsigned long b1r = regs[_byte+1];
    unsigned long read_val = ((b0r >> _fb) | (b1r << _fb8)) & 63;
    printf("读取 reg[1] = %lu (应为 42)\n", read_val);

    return 0;
}
