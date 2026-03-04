set pagination off
set confirm off
break main
run --loglevel debug --save "" --daemonize no
printf "sizeof(redisDb) = %d\n", sizeof(redisDb)
printf "offsetof dict = %d\n", (int)&((redisDb*)0)->dict
printf "offsetof expires = %d\n", (int)&((redisDb*)0)->expires
printf "offsetof blocking_keys = %d\n", (int)&((redisDb*)0)->blocking_keys
printf "offsetof ready_keys = %d\n", (int)&((redisDb*)0)->ready_keys
printf "offsetof watched_keys = %d\n", (int)&((redisDb*)0)->watched_keys
printf "offsetof id = %d\n", (int)&((redisDb*)0)->id
printf "offsetof avg_ttl = %d\n", (int)&((redisDb*)0)->avg_ttl
printf "offsetof expires_cursor = %d\n", (int)&((redisDb*)0)->expires_cursor
printf "offsetof defrag_later = %d\n", (int)&((redisDb*)0)->defrag_later
printf "offsetof slots_to_keys = %d\n", (int)&((redisDb*)0)->slots_to_keys
quit
