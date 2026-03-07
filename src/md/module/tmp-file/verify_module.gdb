# GDB 脚本：验证 Module 系统数据结构大小
set pagination off
set confirm off

break moduleInitModulesSystem
commands
  printf "=== Module 系统 sizeof 验证 ===\n"
  printf "sizeof(RedisModule)    = %d\n", sizeof(struct RedisModule)
  printf "sizeof(moduleValue)    = %d\n", sizeof(moduleValue)
  printf "sizeof(moduleType)     = %d\n", sizeof(moduleType)
  printf "sizeof(RedisModuleCtx) = %d\n", sizeof(RedisModuleCtx)
  printf "offsetof(RedisModuleCtx, getapifuncptr) = %d\n", &((RedisModuleCtx*)0)->getapifuncptr
  quit
end

run --loglevel warning --save "" --port 16399
