# verify_watch.gdb - 验证 WATCH CAS 机制
set pagination off
set confirm off

break touchWatchedKey
commands
  printf "[touchWatchedKey] db=%p key=%s\n", $rdi, ((robj*)$rsi)->ptr
  continue
end

break execCommand
commands
  printf "[execCommand] client flags=0x%llx CLIENT_DIRTY_CAS=%d\n", ((client*)$rdi)->flags, (((client*)$rdi)->flags & (1<<5)) != 0
  continue
end

run --port 6399 --loglevel warning --save ""
