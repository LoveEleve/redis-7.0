set pagination off
set logging enabled on
set logging file /data/workspace/redis-7.0/src/md/tmp-file/server/gdb_sizeof_output.txt

file /data/workspace/redis-7.0/src/redis-server

break initServer
commands
  silent
  printf "\n=== sizeof 验证 ===\n"
  printf "sizeof(robj)        = %lu bytes\n", sizeof(robj)
  printf "sizeof(redisDb)     = %lu bytes\n", sizeof(redisDb)
  printf "sizeof(client)      = %lu bytes\n", sizeof(client)
  printf "sizeof(redisServer) = %lu bytes\n", sizeof(struct redisServer)
  printf "LFU_INIT_VAL        = %d\n", LFU_INIT_VAL
  quit
end

run --save "" --loglevel warning --port 7380
