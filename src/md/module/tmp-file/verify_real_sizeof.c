#include <stdio.h>
#include "../../server.h"
#include "../../module.c"

int main() {
    printf("=== 真实 sizeof 验证 ===\n");
    printf("sizeof(RedisModule)    = %zu\n", sizeof(struct RedisModule));
    printf("sizeof(moduleValue)    = %zu\n", sizeof(moduleValue));
    printf("sizeof(moduleType)     = %zu\n", sizeof(moduleType));
    return 0;
}
