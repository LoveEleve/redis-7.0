#include <stdio.h>
#include <stdint.h>

#define OBJ_NO_FLAGS  0
#define OBJ_SET_NX   (1<<0)
#define OBJ_SET_XX   (1<<1)
#define OBJ_EX       (1<<2)
#define OBJ_PX       (1<<3)
#define OBJ_KEEPTTL  (1<<4)
#define OBJ_SET_GET  (1<<5)
#define OBJ_EXAT     (1<<6)
#define OBJ_PXAT     (1<<7)
#define OBJ_PERSIST  (1<<8)

#define ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP 20
#define ACTIVE_EXPIRE_CYCLE_FAST_DURATION 1000
#define ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC 25
#define ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE 10

int main() {
    printf("=== SET 命令 flags 位掩码验证 ===\n");
    printf("OBJ_SET_NX   = 0x%02x (%d)\n", OBJ_SET_NX, OBJ_SET_NX);
    printf("OBJ_SET_XX   = 0x%02x (%d)\n", OBJ_SET_XX, OBJ_SET_XX);
    printf("OBJ_EX       = 0x%02x (%d)\n", OBJ_EX, OBJ_EX);
    printf("OBJ_PX       = 0x%02x (%d)\n", OBJ_PX, OBJ_PX);
    printf("OBJ_KEEPTTL  = 0x%02x (%d)\n", OBJ_KEEPTTL, OBJ_KEEPTTL);
    printf("OBJ_SET_GET  = 0x%02x (%d)\n", OBJ_SET_GET, OBJ_SET_GET);
    printf("OBJ_EXAT     = 0x%02x (%d)\n", OBJ_EXAT, OBJ_EXAT);
    printf("OBJ_PXAT     = 0x%02x (%d)\n", OBJ_PXAT, OBJ_PXAT);
    printf("OBJ_PERSIST  = 0x%03x (%d)\n", OBJ_PERSIST, OBJ_PERSIST);

    printf("\n=== 分布式锁 flags 组合验证 ===\n");
    int lock_flags = OBJ_SET_NX | OBJ_PX;
    printf("SET lock uuid NX PX 30000 → flags = 0x%02x (%d)\n", lock_flags, lock_flags);
    printf("  OBJ_SET_NX set: %s\n", (lock_flags & OBJ_SET_NX) ? "YES" : "NO");
    printf("  OBJ_PX set:     %s\n", (lock_flags & OBJ_PX) ? "YES" : "NO");

    printf("\n=== activeExpireCycle 参数验证（effort=1）===\n");
    int effort = 1 - 1;
    int keys_per_loop = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP + ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP/4*effort;
    int fast_duration = ACTIVE_EXPIRE_CYCLE_FAST_DURATION + ACTIVE_EXPIRE_CYCLE_FAST_DURATION/4*effort;
    int slow_time_perc = ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC + 2*effort;
    int acceptable_stale = ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE - effort;
    printf("keys_per_loop    = %d\n", keys_per_loop);
    printf("fast_duration    = %dμs\n", fast_duration);
    printf("slow_time_perc   = %d%%\n", slow_time_perc);
    printf("acceptable_stale = %d%%\n", acceptable_stale);

    int hz = 100;
    long timelimit_slow = (long)slow_time_perc * 1000000 / hz / 100;
    printf("SLOW timelimit   = %ldμs = %.2fms\n", timelimit_slow, timelimit_slow/1000.0);
    printf("FAST timelimit   = %dμs = %.2fms\n", fast_duration, fast_duration/1000.0);

    printf("\n=== effort=10 时的参数 ===\n");
    effort = 10 - 1;
    keys_per_loop = ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP + ACTIVE_EXPIRE_CYCLE_KEYS_PER_LOOP/4*effort;
    fast_duration = ACTIVE_EXPIRE_CYCLE_FAST_DURATION + ACTIVE_EXPIRE_CYCLE_FAST_DURATION/4*effort;
    slow_time_perc = ACTIVE_EXPIRE_CYCLE_SLOW_TIME_PERC + 2*effort;
    acceptable_stale = ACTIVE_EXPIRE_CYCLE_ACCEPTABLE_STALE - effort;
    printf("keys_per_loop    = %d\n", keys_per_loop);
    printf("fast_duration    = %dμs\n", fast_duration);
    printf("slow_time_perc   = %d%%\n", slow_time_perc);
    printf("acceptable_stale = %d%%\n", acceptable_stale);

    return 0;
}
