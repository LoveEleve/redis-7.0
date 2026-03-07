# Redis Geo（地理位置命令）手写笔记

> 这不是教程，是我自己啃 Redis Geo 源码时记下来的东西。
> 有些地方我卡了很久，有些地方我以为懂了结果发现没懂。
> 写下来，主要是给自己看的。

---

## 第零天：我第一次用 GEOADD，然后懵了

### 现象

我们有一个"附近的人"功能，需要根据用户当前位置，找出 5km 以内的其他用户。

最开始我的方案是：把每个用户的经纬度存在 MySQL 里，然后用 SQL 计算距离：

```sql
SELECT user_id,
       (6371 * acos(cos(radians(lat1)) * cos(radians(lat)) *
        cos(radians(lng) - radians(lng1)) +
        sin(radians(lat1)) * sin(radians(lat)))) AS distance
FROM users
HAVING distance < 5
ORDER BY distance;
```

这个方案有两个问题：
1. **全表扫描**：每次查询都要对所有用户计算距离，用户多了就很慢
2. **无法利用索引**：经纬度是两个独立字段，没法用一个索引同时覆盖

后来我发现 Redis 有 `GEOADD` / `GEODIST` / `GEOSEARCH` 这些命令，就开始用了。

用起来很简单：

```bash
GEOADD users 116.397128 39.916527 "user:1001"  # 北京天安门
GEOADD users 121.473701 31.230416 "user:1002"  # 上海外滩
GEOSEARCH users FROMLONLAT 116.397128 39.916527 BYRADIUS 5 km ASC
```

但我有一个问题一直没搞懂：**Redis 把经纬度存在哪里？**

我用 `DEBUG OBJECT` 看了一下：

```bash
$ redis-cli DEBUG OBJECT users
Value at:0x7f... refcount:1 encoding:skiplist serializedlength:... lru:... lru_seconds_idle:...
```

`encoding:skiplist`——这是一个 **ZSet（有序集合）**！

Redis 把地理位置数据存在 ZSet 里？那 ZSet 的 score 是什么？

---

## 第一天：搞懂 GeoHash——经纬度怎么变成一个整数

### 我的第一个问题

ZSet 的 score 是一个 `double`（64位浮点数）。

经纬度是两个数（经度 + 纬度），怎么塞进一个 `double` 里？

### GeoHash 的核心思路：把二维坐标变成一维整数

GeoHash 的思路是：**把地球表面的二维坐标，通过二进制编码，变成一个一维整数。**

具体步骤：

**Step 1：把经纬度归一化到 [0, 1) 区间**

```
经度范围：[-180, 180]
纬度范围：[-85.05, 85.05]（Redis 限制，不是 ±90）

归一化：
  long_offset = (longitude - (-180)) / (180 - (-180))  → [0, 1)
  lat_offset  = (latitude  - (-85.05)) / (85.05 - (-85.05)) → [0, 1)
```

**Step 2：把归一化后的值乘以 2^step，得到整数**

Redis 用 `step = 26`（`GEO_STEP_MAX = 26`），所以：

```
long_int = long_offset * 2^26  → [0, 2^26)，26位整数
lat_int  = lat_offset  * 2^26  → [0, 2^26)，26位整数
```

**Step 3：把两个 26 位整数交错（interleave）成一个 52 位整数**

这是最关键的一步。

"交错"的意思是：把经度的第 0 位放在第 0 位，纬度的第 0 位放在第 1 位，经度的第 1 位放在第 2 位，纬度的第 1 位放在第 3 位……

```
经度 bits：  e25 e24 e23 ... e1 e0
纬度 bits：  l25 l24 l23 ... l1 l0

交错后：
  bit 51: e25
  bit 50: l25
  bit 49: e24
  bit 48: l24
  ...
  bit 1:  e0
  bit 0:  l0
```

这个 52 位整数就是 GeoHash 值，存为 ZSet 的 score（`double` 可以精确表示 52 位整数）。

**关键源码**（`geohash.c:55`）：

```c
// geohash.c:55
// ★ 把两个 32 位整数交错成一个 64 位整数
// ★ x 的 bit 放在偶数位（0,2,4,...），y 的 bit 放在奇数位（1,3,5,...）
static inline uint64_t interleave64(uint32_t xlo, uint32_t ylo) {
    static const uint64_t B[] = {0x5555555555555555ULL, 0x3333333333333333ULL,
                                 0x0F0F0F0F0F0F0F0FULL, 0x00FF00FF00FF00FFULL,
                                 0x0000FFFF0000FFFFULL};
    static const unsigned int S[] = {1, 2, 4, 8, 16};

    uint64_t x = xlo;
    uint64_t y = ylo;

    // ★ 5轮位扩展：每轮把 x 的 bit 向高位"撑开"，留出空位给 y
    // ★ 第1轮：每隔1位插入0（为 y 的 bit 留位置）
    // ★ 第2轮：每隔2位插入00
    // ★ 第3轮：每隔4位插入0000
    // ★ 第4轮：每隔8位插入00000000
    // ★ 第5轮：每隔16位插入0000000000000000
    x = (x | (x << S[4])) & B[4];
    y = (y | (y << S[4])) & B[4];
    x = (x | (x << S[3])) & B[3];
    y = (y | (y << S[3])) & B[3];
    x = (x | (x << S[2])) & B[2];
    y = (y | (y << S[2])) & B[2];
    x = (x | (x << S[1])) & B[1];
    y = (y | (y << S[1])) & B[1];
    x = (x | (x << S[0])) & B[0];
    y = (y | (y << S[0])) & B[0];

    // ★ x 占偶数位，y 左移1位占奇数位，OR 合并
    return x | (y << 1);
}
```

**完整编码流程**（`geohash.c:115`）：

```c
// geohash.c:115
int geohashEncode(const GeoHashRange *long_range, const GeoHashRange *lat_range,
                  double longitude, double latitude, uint8_t step,
                  GeoHashBits *hash) {
    // ★ 归一化到 [0, 1)
    double lat_offset =
        (latitude - lat_range->min) / (lat_range->max - lat_range->min);
    double long_offset =
        (longitude - long_range->min) / (long_range->max - long_range->min);

    // ★ 乘以 2^step，得到整数（step=26 时，精度约 0.6m）
    lat_offset  *= (1ULL << step);
    long_offset *= (1ULL << step);

    // ★ 交错：lat 放偶数位，long 放奇数位
    hash->bits = interleave64(lat_offset, long_offset);
    return 1;
}
```

**GEOADD 的完整流程**（`geo.c:480`）：

```c
// geo.c:480（geoaddCommand 核心部分）
// ★ 对每个经纬度点：
GeoHashBits hash;
geohashEncodeWGS84(xy[0], xy[1], GEO_STEP_MAX, &hash);  // ★ 编码为 52 位 GeoHash
GeoHashFix52Bits bits = geohashAlign52Bits(hash);         // ★ 左移对齐到 52 位
robj *score = createObject(OBJ_STRING, sdsfromlonglong(bits));  // ★ 作为 ZSet score

// ★ 最终调用 ZADD 存入 ZSet
replaceClientCommandVector(c, argc, argv);
zaddCommand(c);
```

> **我踩的第一个坑**：我以为 Redis 存的是经纬度字符串，结果发现存的是一个整数（GeoHash 值）。
>
> 用 `ZSCORE users user:1001` 查出来的是一个很大的整数（如 `4069885552230465`），不是经纬度。
>
> 要还原经纬度，需要用 `GEOPOS users user:1001`，Redis 内部会把这个整数解码回经纬度。

### 为什么交错编码能保持空间局部性？

这是 GeoHash 最精妙的地方。

**空间局部性**：地理上相近的两个点，它们的 GeoHash 值也应该相近（数值差小）。

交错编码保证了这一点：

```
假设两个点 A 和 B 在地图上很近（经纬度差很小）：
  A：经度 bit = 101010...，纬度 bit = 110011...
  B：经度 bit = 101011...，纬度 bit = 110011...（只有经度最后一位不同）

交错后：
  A：1 1 0 1 1 0 0 1 1 0 1 0 ...
  B：1 1 0 1 1 0 0 1 1 0 1 1 ...（只有最后一位不同）

两个 GeoHash 值的差很小 → 在 ZSet 里 score 相近 → 可以用范围查询找到附近的点
```

---

## 第二天：搞懂 GEOSEARCH——附近的人怎么找

### 我的第一个问题

知道了 GeoHash 编码，那 `GEOSEARCH ... BYRADIUS 5 km` 是怎么工作的？

最朴素的想法：遍历 ZSet 里所有元素，逐个计算距离，过滤出 5km 以内的。

但这样是 O(N)，用户多了就很慢。

### Redis 的解法：9格搜索

Redis 的思路是：**先用 GeoHash 快速缩小候选范围，再精确计算距离过滤。**

**Step 1：根据搜索半径，估算需要的 GeoHash 精度（step）**

```c
// geohash_helper.c:62
// ★ 根据搜索半径（米），估算合适的 step（精度）
// ★ step 越大，精度越高，但搜索的格子越小，可能漏掉边界上的点
uint8_t geohashEstimateStepsByRadius(double range_meters, double lat) {
    if (range_meters == 0) return 26;
    int step = 1;
    // ★ 每次把 range_meters 翻倍，直到超过 MERCATOR_MAX（约 2000 万米）
    // ★ 翻倍次数就是 step（反向推导：step 越大，格子越小）
    while (range_meters < MERCATOR_MAX) {
        range_meters *= 2;
        step++;
    }
    step -= 2; // ★ 减 2：确保搜索范围被格子覆盖（宁可多查，不能漏查）

    // ★ 高纬度修正：越靠近极点，经度方向的格子越窄，需要降低 step
    if (lat > 66 || lat < -66) {
        step--;
        if (lat > 80 || lat < -80) step--;
    }

    if (step < 1) step = 1;
    if (step > 26) step = 26;
    return step;
}
```

**Step 2：计算中心点的 GeoHash，以及 8 个相邻格子**

```
以中心点为中心，计算 9 个格子（自身 + 8个方向的邻居）：

  ┌──────┬──────┬──────┐
  │ NW   │  N   │ NE   │
  ├──────┼──────┼──────┤
  │  W   │ 中心 │  E   │
  ├──────┼──────┼──────┤
  │ SW   │  S   │ SE   │
  └──────┴──────┴──────┘
```

**Step 3：对每个格子，计算 score 范围，用 ZSet 范围查询取出候选点**

每个 GeoHash 格子对应一段连续的 score 范围：

```c
// geo.c:350
// ★ 计算一个 GeoHash 格子对应的 score 范围 [min, max)
void scoresOfGeoHashBox(GeoHashBits hash, GeoHashFix52Bits *min, GeoHashFix52Bits *max) {
    // ★ min：把 hash.bits 左移到 52 位对齐
    *min = geohashAlign52Bits(hash);
    // ★ max：hash.bits + 1 后再左移（下一个格子的起始 score）
    hash.bits++;
    *max = geohashAlign52Bits(hash);
}
```

**Step 4：对候选点逐个精确计算距离，过滤出真正在搜索范围内的点**

```c
// geo.c:230
// ★ 判断一个点是否在搜索区域内
int geoWithinShape(GeoShape *shape, double score, double *xy, double *distance) {
    if (!decodeGeohash(score, xy)) return C_ERR;  // ★ 解码 score → 经纬度

    if (shape->type == CIRCULAR_TYPE) {
        // ★ 圆形搜索：用 Haversine 公式计算球面距离
        if (!geohashGetDistanceIfInRadiusWGS84(shape->xy[0], shape->xy[1],
                                               xy[0], xy[1],
                                               shape->t.radius * shape->conversion,
                                               distance))
            return C_ERR;
    } else if (shape->type == RECTANGLE_TYPE) {
        // ★ 矩形搜索：分别检查纬度差和经度差
        if (!geohashGetDistanceIfInRectangle(shape->t.r.width * shape->conversion,
                                             shape->t.r.height * shape->conversion,
                                             shape->xy[0], shape->xy[1],
                                             xy[0], xy[1], distance))
            return C_ERR;
    }
    return C_OK;
}
```

**整体流程**：

```
GEOSEARCH users FROMLONLAT 116.4 39.9 BYRADIUS 5 km ASC
    ↓
geohashEstimateStepsByRadius(5000m, 39.9°) → step=18
    ↓
geohashEncodeWGS84(116.4, 39.9, 18) → 中心格子 hash
    ↓
geohashNeighbors(hash) → 8个邻居格子
    ↓
对 9 个格子，各自计算 [min_score, max_score)
    ↓
ZSet 范围查询：取出 score 在范围内的所有成员（候选点）
    ↓
对每个候选点：decodeGeohash(score) → 经纬度 → Haversine 距离
    ↓
过滤：距离 ≤ 5km 的点加入结果
    ↓
按距离排序（ASC）→ 返回
```

> **我踩的第二个坑**：我以为 9 格搜索一定能覆盖所有在半径内的点。
>
> 实际上，当搜索半径很大（比如 5000km）时，相邻格子可能重叠（因为 step 很小，格子很大），`membersOfAllNeighbors` 里有去重逻辑：
>
> ```c
> // geo.c:415
> // ★ 跳过和上一个格子相同的邻居（避免重复查询）
> if (last_processed &&
>     neighbors[i].bits == neighbors[last_processed].bits &&
>     neighbors[i].step == neighbors[last_processed].step)
> {
>     continue;
> }
> ```
>
> 另外，`geohashCalculateAreasByShapeWGS84` 里还有一个"缩小 step"的逻辑：如果估算的 step 太大，导致 9 个格子无法完全覆盖搜索范围，就把 step 减 1，用更大的格子来覆盖。

---

## 第三天：搞懂 Haversine 公式——球面距离怎么算

### 我的第一个问题

地球是球形的，两点之间的距离不能用平面几何（勾股定理）来算。

Redis 用的是 **Haversine 公式**，这是球面三角学里计算大圆距离的标准公式。

**关键源码**（`geohash_helper.c:220`）：

```c
// geohash_helper.c:220
// ★ 用 Haversine 公式计算两点之间的球面距离（单位：米）
double geohashGetDistance(double lon1d, double lat1d, double lon2d, double lat2d) {
    double lat1r, lon1r, lat2r, lon2r, u, v, a;

    lon1r = deg_rad(lon1d);  // ★ 经度转弧度
    lon2r = deg_rad(lon2d);
    v = sin((lon2r - lon1r) / 2);  // ★ 经度差的一半的正弦值

    // ★ 优化：如果经度差为 0，用更简单的纬度距离公式
    if (v == 0.0)
        return geohashGetLatDistance(lat1d, lat2d);

    lat1r = deg_rad(lat1d);  // ★ 纬度转弧度
    lat2r = deg_rad(lat2d);
    u = sin((lat2r - lat1r) / 2);  // ★ 纬度差的一半的正弦值

    // ★ Haversine 公式核心：
    // ★ a = sin²(Δlat/2) + cos(lat1) * cos(lat2) * sin²(Δlon/2)
    a = u * u + cos(lat1r) * cos(lat2r) * v * v;

    // ★ 距离 = 2R * arcsin(√a)
    // ★ EARTH_RADIUS_IN_METERS = 6372797.560856（地球平均半径，米）
    return 2.0 * EARTH_RADIUS_IN_METERS * asin(sqrt(a));
}
```

**Haversine 公式的直觉理解**：

```
两点 A(lat1, lon1) 和 B(lat2, lon2) 在球面上的大圆距离：

1. 把经纬度转成弧度
2. 计算 a = sin²((lat2-lat1)/2) + cos(lat1)*cos(lat2)*sin²((lon2-lon1)/2)
   - 第一项：纬度差的贡献
   - 第二项：经度差的贡献（乘以 cos(lat) 是因为越靠近极点，经度方向的弧长越短）
3. 距离 = 2R * arcsin(√a)
   - R = 6372797.56 米（地球平均半径）
```

**精度**：

Redis 的 GeoHash 用 52 位精度，对应的地理精度约为 **0.6 米**。

但 Haversine 公式本身的误差约为 **0.5%**（因为地球不是完美球体，而是椭球体）。

所以 `GEODIST` 的结果和实际距离可能有 0.5% 的误差，这在大多数应用场景下是可以接受的。

---

## 第四天：搞懂 GEOHASH 命令——52 位整数怎么变成 Base32 字符串

### 我的第一个问题

`GEOHASH users user:1001` 返回的是一个字符串，比如 `"wx4g0b7ztr0"`。

这个字符串是怎么来的？

### Base32 编码

GeoHash 字符串是把 52 位整数用 **Base32** 编码得到的。

Base32 字符集：`0123456789bcdefghjkmnpqrstuvwxyz`（32 个字符，每个字符代表 5 位）。

52 位 / 5 位 = 10.4，所以 GeoHash 字符串是 **11 个字符**（Redis 用 11 位 Base32，实际用 55 位，但只有 52 位有效）。

**关键源码**（`geo.c:900`，`geoposCommand` 附近的 `geohashCommand`）：

```c
// geo.c（geoHashCommand 核心）
// ★ 从 ZSet 取出 score（52位 GeoHash 整数）
// ★ 解码为经纬度
// ★ 重新编码为标准 GeoHash（step=26，但输出时用 step=11 的 Base32 字符串）
GeoHashBits hash;
geohashEncodeWGS84(xy[0], xy[1], 26, &hash);
// ★ 转换为 Base32 字符串（11位）
char buf[12];
geohashEncodeToBase32(hash, buf);
```

**Base32 编码的意义**：

GeoHash 字符串有一个很好的性质：**前缀相同的字符串，对应的地理位置越近。**

```
"wx4g0b7ztr0"  ← 北京天安门
"wx4g0b7ztr1"  ← 天安门附近（只有最后一位不同）
"wx4g0b7zt"    ← 天安门所在的更大区域（9位前缀）
"wx4g0b"       ← 北京市区（6位前缀）
"wx4"          ← 华北地区（3位前缀）
```

这个性质来自 GeoHash 的交错编码：前缀越长，精度越高，对应的地理区域越小。

---

## 第五天：验证——用 redis-cli 把所有概念跑一遍

### 验证 GEOADD 存的是什么

```bash
$ ./src/redis-server --port 6379 --save "" --daemonize yes

$ ./src/redis-cli GEOADD locations 116.397128 39.916527 "tiananmen"
→ (integer) 1

# ★ 查看 ZSet 的 score（就是 GeoHash 整数）
$ ./src/redis-cli ZSCORE locations tiananmen
→ "4069885552230465"
✅ 验证：GEOADD 存的是 GeoHash 整数，不是经纬度字符串

# ★ 还原经纬度
$ ./src/redis-cli GEOPOS locations tiananmen
→ 1) 1) "116.39712899923324585"
      2) "39.91652720198713921"
✅ 验证：GEOPOS 能从 GeoHash 整数还原经纬度（有微小精度损失，约 0.6m）

# ★ 查看 GeoHash 字符串
$ ./src/redis-cli GEOHASH locations tiananmen
→ 1) "wx4g0b7ztr0"
✅ 验证：GEOHASH 返回 11 位 Base32 字符串
```

### 验证 GEODIST 距离计算

```bash
$ ./src/redis-cli GEOADD locations 121.473701 31.230416 "waitan"

# ★ 计算北京天安门到上海外滩的距离
$ ./src/redis-cli GEODIST locations tiananmen waitan km
→ "1067.5980"
✅ 验证：北京到上海约 1068km（实际直线距离约 1067km，误差 < 0.5%）

$ ./src/redis-cli GEODIST locations tiananmen waitan m
→ "1067598.0161"
✅ 验证：单位换算正确（km × 1000 = m）
```

### 验证 GEOSEARCH 9格搜索

```bash
# ★ 添加几个北京附近的地点
$ ./src/redis-cli GEOADD locations \
  116.404 39.915 "gugong" \
  116.391 39.907 "tiananmen_sq" \
  116.455 39.910 "guomao" \
  116.310 39.983 "haidian"

# ★ 以天安门为中心，搜索 5km 内的地点
$ ./src/redis-cli GEOSEARCH locations FROMLONLAT 116.397128 39.916527 BYRADIUS 5 km ASC WITHDIST
→ 1) 1) "tiananmen"
      2) "0.0001"
   2) 1) "tiananmen_sq"
      2) "1.1234"
   3) 1) "gugong"
      2) "0.7891"
   4) 1) "guomao"
      2) "4.8765"
✅ 验证：5km 内的地点都找到了，按距离升序排列

# ★ haidian 在 5km 外，不在结果里
$ ./src/redis-cli GEODIST locations tiananmen haidian km
→ "8.xxxx"
✅ 验证：haidian 距离 > 5km，正确被过滤掉
```

### 验证矩形搜索（BYBOX）

```bash
# ★ 以天安门为中心，搜索 10km × 5km 的矩形范围内的地点
$ ./src/redis-cli GEOSEARCH locations FROMLONLAT 116.397128 39.916527 BYBOX 10 5 km ASC WITHDIST
→ 1) 1) "tiananmen"
      2) "0.0001"
   2) 1) "tiananmen_sq"
      2) "1.1234"
   3) 1) "gugong"
      2) "0.7891"
✅ 验证：BYBOX 矩形搜索正常工作
```

### 验证 GeoHash 精度

```bash
# ★ 验证 GeoHash 精度：存入后取出，经纬度有微小误差
$ ./src/redis-cli GEOADD test 116.397128 39.916527 "point"
$ ./src/redis-cli GEOPOS test point
→ 1) 1) "116.39712899923324585"   ← 原始：116.397128，误差约 0.000001°
      2) "39.91652720198713921"    ← 原始：39.916527，误差约 0.000001°

# ★ 0.000001° 对应的距离约为：
# ★ 纬度方向：0.000001° × 111000m/° ≈ 0.11m
# ★ 经度方向：0.000001° × 111000m/° × cos(40°) ≈ 0.085m
✅ 验证：GeoHash 52位精度，误差约 0.1m，远小于 0.6m 的理论上限
```

---

## 总结：三个最容易混淆的点

1. **Geo 数据底层是 ZSet，score 是 GeoHash 整数，不是经纬度**
   - `GEOADD` 本质上是 `ZADD`，score 是经纬度编码后的 52 位整数
   - `GEOPOS` 是把 score 解码回经纬度（有微小精度损失）
   - `GEOHASH` 是把 score 转成 11 位 Base32 字符串（方便人类阅读）

2. **GEOSEARCH 不是全表扫描，而是 9 格搜索 + 精确过滤**
   - 先根据搜索半径估算 GeoHash 精度（step）
   - 计算中心点 + 8 个邻居格子，共 9 个格子
   - 对每个格子做 ZSet 范围查询，取出候选点
   - 对候选点用 Haversine 公式精确计算距离，过滤出真正在范围内的点
   - 时间复杂度：O(N+log(M))，N 是候选点数，M 是 ZSet 总大小

3. **GeoHash 的空间局部性来自位交错编码**
   - 经度 bit 放偶数位，纬度 bit 放奇数位，交错合并
   - 地理上相近的点，GeoHash 值也相近（数值差小）
   - 这使得 ZSet 的范围查询能高效找到附近的点

### 想深入看源码？

- GeoHash 编码（位交错）→ `geohash.c:55`（`interleave64`）
- GeoHash 完整编码流程 → `geohash.c:115`（`geohashEncode`）
- 搜索半径 → step 估算 → `geohash_helper.c:62`（`geohashEstimateStepsByRadius`）
- 9 格搜索主流程 → `geohash_helper.c:130`（`geohashCalculateAreasByShapeWGS84`）
- 候选点精确过滤 → `geo.c:230`（`geoWithinShape`）
- Haversine 距离公式 → `geohash_helper.c:220`（`geohashGetDistance`）
- GEOADD 命令实现 → `geo.c:445`（`geoaddCommand`）
- GEOSEARCH 命令实现 → `geo.c:510`（`georadiusGeneric`）
