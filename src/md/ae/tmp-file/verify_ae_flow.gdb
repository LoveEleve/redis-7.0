set pagination off
set logging on
set logging file /data/workspace/redis-7.0/src/md/ae/tmp-file/gdb_ae_output.txt
set logging overwrite on

file /data/workspace/redis-7.0/src/redis-server

# 验证 aeCreateEventLoop 参数（setsize）
break aeCreateEventLoop
commands
  silent
  printf "\n===== aeCreateEventLoop called =====\n"
  printf "setsize = %d\n", (int)$rdi
  continue
end

# 验证 serverCron 触发（只记录前5次）
set $cron_count = 0
break serverCron
commands
  silent
  set $cron_count = $cron_count + 1
  if $cron_count <= 5
    printf "serverCron #%d triggered\n", $cron_count
  end
  if $cron_count == 5
    printf "===== serverCron 已触发5次，退出 =====\n"
    quit
  end
  continue
end

run --save "" --loglevel warning --port 7400
