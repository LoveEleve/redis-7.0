#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef struct { uint64_t bits; uint8_t step; } GeoHashBits;
typedef struct { double min; double max; } GeoHashRange;
typedef struct { GeoHashBits hash; GeoHashRange longitude; GeoHashRange latitude; } GeoHashArea;
typedef struct {
    GeoHashBits north, east, west, south;
    GeoHashBits north_east, south_east, north_west, south_west;
} GeoHashNeighbors;
#define CIRCULAR_TYPE 1
#define RECTANGLE_TYPE 2
typedef struct {
    int type;
    double xy[2];
    double conversion;
    double bounds[4];
    union {
        double radius;
        struct { double height; double width; } r;
    } t;
} GeoShape;
typedef struct { GeoHashBits hash; GeoHashArea area; GeoHashNeighbors neighbors; } GeoHashRadius;
typedef struct { double longitude, latitude, dist, score; char *member; } geoPoint;
typedef struct { geoPoint *array; size_t buckets; size_t used; } geoArray;

static inline uint64_t interleave64(uint32_t xlo, uint32_t ylo) {
    static const uint64_t B[] = {0x5555555555555555ULL, 0x3333333333333333ULL,
                                 0x0F0F0F0F0F0F0F0FULL, 0x00FF00FF00FF00FFULL,
                                 0x0000FFFF0000FFFFULL};
    static const unsigned int S[] = {1, 2, 4, 8, 16};
    uint64_t x = xlo, y = ylo;
    x = (x | (x << S[4])) & B[4]; y = (y | (y << S[4])) & B[4];
    x = (x | (x << S[3])) & B[3]; y = (y | (y << S[3])) & B[3];
    x = (x | (x << S[2])) & B[2]; y = (y | (y << S[2])) & B[2];
    x = (x | (x << S[1])) & B[1]; y = (y | (y << S[1])) & B[1];
    x = (x | (x << S[0])) & B[0]; y = (y | (y << S[0])) & B[0];
    return x | (y << 1);
}

int main() {
    printf("=== Geo 数据结构 sizeof 验证 ===\n");
    printf("sizeof(geoPoint)         = %zu\n", sizeof(geoPoint));
    printf("sizeof(geoArray)         = %zu\n", sizeof(geoArray));
    printf("sizeof(GeoHashBits)      = %zu\n", sizeof(GeoHashBits));
    printf("sizeof(GeoHashRange)     = %zu\n", sizeof(GeoHashRange));
    printf("sizeof(GeoHashArea)      = %zu\n", sizeof(GeoHashArea));
    printf("sizeof(GeoHashNeighbors) = %zu\n", sizeof(GeoHashNeighbors));
    printf("sizeof(GeoShape)         = %zu\n", sizeof(GeoShape));
    printf("sizeof(GeoHashRadius)    = %zu\n", sizeof(GeoHashRadius));

    printf("\n=== interleave64 验证 ===\n");
    printf("interleave64(1, 1) = 0x%llx (预期 0x3)\n", (unsigned long long)interleave64(1, 1));
    printf("interleave64(2, 1) = 0x%llx (预期 0x6)\n", (unsigned long long)interleave64(2, 1));
    printf("interleave64(3, 3) = 0x%llx (预期 0xf)\n", (unsigned long long)interleave64(3, 3));
    printf("interleave64(0, 0) = 0x%llx (预期 0x0)\n", (unsigned long long)interleave64(0, 0));

    printf("\n=== geohashAlign52Bits 验证 ===\n");
    GeoHashBits h26 = {.bits = 0x000FFFFFFFFFFFFFULL, .step = 26};
    uint64_t a26 = h26.bits << (52 - h26.step * 2);
    printf("step=26: shift=%d, bits=0x%llx, aligned=0x%llx (应相同)\n",
           52 - h26.step*2, (unsigned long long)h26.bits, (unsigned long long)a26);

    GeoHashBits h10 = {.bits = 0x3FFULL, .step = 10};
    uint64_t a10 = h10.bits << (52 - h10.step * 2);
    printf("step=10: shift=%d, bits=0x%llx, aligned=0x%llx\n",
           52 - h10.step*2, (unsigned long long)h10.bits, (unsigned long long)a10);

    printf("\n=== scoresOfGeoHashBox 验证 ===\n");
    // 模拟 step=3, bits=0b101010=42
    GeoHashBits hbox = {.bits = 42, .step = 3};
    uint64_t min_score = hbox.bits << (52 - hbox.step * 2);
    hbox.bits++;
    uint64_t max_score = hbox.bits << (52 - hbox.step * 2);
    printf("step=3, bits=42: min=0x%llx, max=0x%llx\n",
           (unsigned long long)min_score, (unsigned long long)max_score);
    printf("差值 = 0x%llx (应为 2^(52-6) = 2^46 = 0x%llx)\n",
           (unsigned long long)(max_score - min_score),
           (unsigned long long)(1ULL << 46));

    return 0;
}
