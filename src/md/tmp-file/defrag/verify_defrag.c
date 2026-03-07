#include <stdio.h>
#include <stdint.h>

#define INTERPOLATE(x, x1, x2, y1, y2) ( (y1) + ((x)-(x1)) * ((y2)-(y1)) / ((x2)-(x1)) )
#define LIMIT(y, min, max) ((y)<(min)? min: ((y)>(max)? max: (y)))

int main() {
    printf("=== INTERPOLATE 验证（computeDefragCycles）===\n");
    float frag_pcts[] = {5.0, 10.0, 20.0, 55.0, 100.0, 150.0};
    const char *labels[] = {"5%", "10%", "20%", "55%", "100%", "150%"};
    for (int i = 0; i < 6; i++) {
        float frag_pct = frag_pcts[i];
        int cpu_pct = INTERPOLATE(frag_pct, 10, 100, 1, 25);
        cpu_pct = LIMIT(cpu_pct, 1, 25);
        printf("frag_pct=%-5s → cpu_pct=%d%%\n", labels[i], cpu_pct);
    }

    printf("\n=== timelimit 计算验证 ===\n");
    int runnings[] = {1, 13, 25};
    int hz = 100;
    for (int i = 0; i < 3; i++) {
        long timelimit = 1000000L * runnings[i] / hz / 100;
        printf("running=%2d%%, hz=%d → timelimit=%5ldμs (%.2fms)\n",
               runnings[i], hz, timelimit, timelimit/1000.0);
    }

    printf("\n=== 默认配置参数 ===\n");
    printf("active_defrag_enabled        = 0 (关闭)\n");
    printf("active_defrag_ignore_bytes   = %d (100MB)\n", 100<<20);
    printf("active_defrag_threshold_lower= 10%%\n");
    printf("active_defrag_threshold_upper= 100%%\n");
    printf("active_defrag_cycle_min      = 1%%\n");
    printf("active_defrag_cycle_max      = 25%%\n");
    printf("active_defrag_max_scan_fields= 1000\n");

    printf("\n=== 边界情况验证 ===\n");
    // frag_pct 刚好等于 threshold_lower
    float frag_pct = 10.0;
    int cpu_pct = INTERPOLATE(frag_pct, 10, 100, 1, 25);
    cpu_pct = LIMIT(cpu_pct, 1, 25);
    printf("frag_pct=threshold_lower(10%%) → cpu_pct=%d%% (应=cycle_min=1%%)\n", cpu_pct);

    // frag_pct 刚好等于 threshold_upper
    frag_pct = 100.0;
    cpu_pct = INTERPOLATE(frag_pct, 10, 100, 1, 25);
    cpu_pct = LIMIT(cpu_pct, 1, 25);
    printf("frag_pct=threshold_upper(100%%) → cpu_pct=%d%% (应=cycle_max=25%%)\n", cpu_pct);

    return 0;
}
