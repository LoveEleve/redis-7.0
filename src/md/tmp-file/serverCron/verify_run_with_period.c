#include <stdio.h>

/* 精确复制 server.h:728 的宏定义 */
#define run_with_period(_ms_) \
    if (((_ms_) <= 1000/hz) || !(cronloops%((_ms_)/(1000/hz))))

int main() {
    int hz = 10;
    int cronloops;
    printf("hz=%d, 间隔=%dms\n", hz, 1000/hz);
    printf("\n验证 run_with_period 触发次数（前50次 cronloops）：\n");

    int count_100 = 0, count_1000 = 0, count_5000 = 0;
    for (cronloops = 0; cronloops < 50; cronloops++) {
        run_with_period(100)  { count_100++;  }
        run_with_period(1000) { count_1000++; }
        run_with_period(5000) { count_5000++; }
    }
    printf("run_with_period(100)  触发 %d 次（期望50次）%s\n", count_100,  count_100==50  ? "✅" : "❌");
    printf("run_with_period(1000) 触发 %d 次（期望5次） %s\n",  count_1000, count_1000==5  ? "✅" : "❌");
    printf("run_with_period(5000) 触发 %d 次（期望1次） %s\n",  count_5000, count_5000==1  ? "✅" : "❌");

    printf("\n验证动态 hz 计算（MAX_CLIENTS_PER_CLOCK_TICK=200）：\n");
    int numclients_cases[] = {100, 500, 1000, 2000, 5000, 10000};
    int config_hz = 10;
    for (int i = 0; i < 6; i++) {
        int nc = numclients_cases[i];
        hz = config_hz;
        while (nc / hz > 200) {
            hz *= 2;
            if (hz > 500) { hz = 500; break; }
        }
        printf("  numclients=%5d → hz=%3d（每次处理 %d 个客户端）\n",
               nc, hz, nc/hz);
    }

    printf("\n验证 RDB 触发条件（save 900 1）：\n");
    int dirty = 5, seconds_since_save = 1000, sp_changes = 1, sp_seconds = 900;
    int CONFIG_BGSAVE_RETRY_DELAY = 5;
    int lastbgsave_status_ok = 1;
    int time_since_try = 10;
    if (dirty >= sp_changes &&
        seconds_since_save > sp_seconds &&
        (time_since_try > CONFIG_BGSAVE_RETRY_DELAY || lastbgsave_status_ok)) {
        printf("  dirty=%d, 距上次保存=%ds → 触发 RDB ✅\n", dirty, seconds_since_save);
    }

    return 0;
}
