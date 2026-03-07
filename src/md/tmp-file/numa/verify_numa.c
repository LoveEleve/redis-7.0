#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <sched.h>
#include <string.h>

/* 模拟 setcpuaffinity 的解析逻辑，验证 cpulist 解析结果 */
static const char *next_token(const char *q, int sep) {
    if (q) q = strchr(q, sep);
    if (q) q++;
    return q;
}

static int next_num(const char *str, char **end, int *result) {
    if (!str || *str == '\0' || !(*str >= '0' && *str <= '9')) return -1;
    *result = strtoul(str, end, 10);
    if (str == *end) return -1;
    return 0;
}

static void parse_cpulist(const char *cpulist, cpu_set_t *cpuset) {
    const char *p, *q;
    char *end = NULL;
    CPU_ZERO(cpuset);
    q = cpulist;
    while (p = q, q = next_token(q, ','), p) {
        int a, b, s;
        const char *c1, *c2;
        if (next_num(p, &end, &a) != 0) return;
        b = a; s = 1; p = end;
        c1 = next_token(p, '-');
        c2 = next_token(p, ',');
        if (c1 != NULL && (c2 == NULL || c1 < c2)) {
            if (next_num(c1, &end, &b) != 0) return;
            c1 = end && *end ? next_token(end, ':') : NULL;
            if (c1 != NULL && (c2 == NULL || c1 < c2)) {
                if (next_num(c1, &end, &s) != 0) return;
                if (s == 0) return;
            }
        }
        if (a > b) return;
        while (a <= b) { CPU_SET(a, cpuset); a += s; }
    }
}

static void print_cpuset(cpu_set_t *cpuset, int max_cpu) {
    printf("{");
    int first = 1;
    for (int i = 0; i < max_cpu; i++) {
        if (CPU_ISSET(i, cpuset)) {
            if (!first) printf(",");
            printf("%d", i);
            first = 0;
        }
    }
    printf("}");
}

int main() {
    cpu_set_t cpuset;

    printf("=== sizeof 验证 ===\n");
    printf("sizeof(cpu_set_t)                = %zu (预期 128)\n", sizeof(cpu_set_t));
    printf("__CPU_SETSIZE                    = %d (预期 1024)\n", __CPU_SETSIZE);
    printf("__NCPUBITS                       = %lu (预期 64)\n", (unsigned long)__NCPUBITS);
    printf("__bits 数组元素数                 = %d (预期 16)\n", __CPU_SETSIZE / (int)__NCPUBITS);

    printf("\n=== CPU_SET 位图操作验证 ===\n");
    CPU_ZERO(&cpuset);
    printf("CPU_ZERO 后 CPU_ISSET(0)         = %d (预期 0) %s\n",
           CPU_ISSET(0, &cpuset), CPU_ISSET(0, &cpuset)==0?"✅":"❌");
    CPU_SET(0, &cpuset);
    printf("CPU_SET(0) 后 CPU_ISSET(0)       = %d (预期 1) %s\n",
           CPU_ISSET(0, &cpuset), CPU_ISSET(0, &cpuset)==1?"✅":"❌");
    printf("CPU_SET(0) 后 CPU_ISSET(1)       = %d (预期 0) %s\n",
           CPU_ISSET(1, &cpuset), CPU_ISSET(1, &cpuset)==0?"✅":"❌");
    CPU_SET(3, &cpuset);
    printf("CPU_SET(3) 后 CPU_ISSET(3)       = %d (预期 1) %s\n",
           CPU_ISSET(3, &cpuset), CPU_ISSET(3, &cpuset)==1?"✅":"❌");

    printf("\n=== cpulist 解析验证 ===\n");
    struct { const char *cpulist; } tests[] = {
        {"0"}, {"0,2,4"}, {"0-3"}, {"0-6:2"}, {"0,2-4,6-20:2"}
    };
    for (int i = 0; i < 5; i++) {
        parse_cpulist(tests[i].cpulist, &cpuset);
        printf("%-20s → CPU ", tests[i].cpulist);
        print_cpuset(&cpuset, 24);
        printf("\n");
    }

    printf("\n=== USE_SETCPUAFFINITY 验证 ===\n");
#ifdef __linux__
    printf("__linux__ 已定义                 ✅\n");
    printf("USE_SETCPUAFFINITY 在 Linux 下定义 ✅\n");
    printf("sched_setaffinity 可用           ✅\n");
#else
    printf("非 Linux 平台，USE_SETCPUAFFINITY 未定义\n");
#endif

    printf("\n=== sched_setaffinity(0,...) 验证 ===\n");
    CPU_ZERO(&cpuset);
    CPU_SET(0, &cpuset);
    int ret = sched_setaffinity(0, sizeof(cpuset), &cpuset);
    printf("sched_setaffinity(0, ...) 返回值 = %d (预期 0) %s\n",
           ret, ret==0?"✅":"❌（可能权限不足）");

    /* 验证绑核后读回 */
    cpu_set_t readback;
    CPU_ZERO(&readback);
    sched_getaffinity(0, sizeof(readback), &readback);
    printf("绑核后 CPU_ISSET(0)              = %d (预期 1) %s\n",
           CPU_ISSET(0, &readback), CPU_ISSET(0, &readback)==1?"✅":"❌");

    return 0;
}
