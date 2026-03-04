set pagination off
set print pretty on
set logging enabled on
set logging file /data/workspace/redis-7.0/src/md/dict/tmp-file/gdb_dict_output.txt

file /data/workspace/redis-7.0/src/redis-server

# 验证点1：dictRehash 执行时的关键字段
break dictRehash
commands
  silent
  printf "\n========== dictRehash called ==========\n"
  printf "rehashidx  = %ld\n", ((struct dict*)$rdi)->rehashidx
  printf "ht_used[0] = %lu\n", ((struct dict*)$rdi)->ht_used[0]
  printf "ht_used[1] = %lu\n", ((struct dict*)$rdi)->ht_used[1]
  printf "ht_size_exp[0] = %d\n", (int)((struct dict*)$rdi)->ht_size_exp[0]
  printf "ht_size_exp[1] = %d\n", (int)((struct dict*)$rdi)->ht_size_exp[1]
  printf "n (steps)  = %d\n", (int)$rsi
  continue
end

# 验证点2：_dictExpand 触发时
break _dictExpand
commands
  silent
  printf "\n========== _dictExpand called ==========\n"
  printf "current ht_used[0]    = %lu\n", ((struct dict*)$rdi)->ht_used[0]
  printf "current ht_size_exp[0]= %d\n", (int)((struct dict*)$rdi)->ht_size_exp[0]
  printf "requested size        = %lu\n", $rsi
  continue
end

# 验证点3：updateDictResizePolicy
break updateDictResizePolicy
commands
  silent
  printf "\n========== updateDictResizePolicy called ==========\n"
  continue
end

run --port 7379 --save "" --enable-debug-command local --loglevel warning
