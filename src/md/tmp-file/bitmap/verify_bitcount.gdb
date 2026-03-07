# GDB 脚本：验证 redisPopcount 的 SWAR 路径
# 验证目标：BITCOUNT 对 >=28 字节的 Bitmap 走 SWAR 路径

# 设置断点在 redisPopcount
break redisPopcount
commands
  printf "=== redisPopcount called ===\n"
  printf "  s=%p, count=%ld\n", $rdi, $rsi
  # 打印前几个字节
  printf "  bytes[0..3]: %02x %02x %02x %02x\n", \
    *(unsigned char*)$rdi, \
    *(unsigned char*)($rdi+1), \
    *(unsigned char*)($rdi+2), \
    *(unsigned char*)($rdi+3)
  continue
end

# 在 SWAR 循环入口处设置断点（count>=28 的分支）
break bitops.c:57
commands
  printf "  [SWAR path] count=%ld, p4=%p\n", $rdx, $rsi
  continue
end

run --loglevel debug --save ""
