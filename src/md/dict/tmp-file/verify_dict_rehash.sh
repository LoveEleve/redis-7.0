#!/bin/bash
# verify_dict_rehash.sh
# 验证 dict rehash 触发条件：通过 redis-cli 插入 key 并观察 INFO stats

REDIS_CLI="/data/workspace/redis-7.0/src/redis-cli"
REDIS_SERVER="/data/workspace/redis-7.0/src/redis-server"

echo "========== 启动 Redis 服务器 =========="
$REDIS_SERVER --port 7379 --save "" --daemonize yes --logfile /tmp/redis_dict_test.log
sleep 0.5

echo "========== 清空数据库 =========="
$REDIS_CLI -p 7379 FLUSHALL

echo "========== 插入 key 观察 rehash =========="
echo "--- 插入前 ---"
$REDIS_CLI -p 7379 DEBUG RELOAD
$REDIS_CLI -p 7379 INFO keyspace

echo "--- 插入 4 个 key（负载因子=1，触发扩容）---"
for i in $(seq 1 4); do
    $REDIS_CLI -p 7379 SET "key$i" "val$i" > /dev/null
done
$REDIS_CLI -p 7379 INFO keyspace
$REDIS_CLI -p 7379 DEBUG DICT-RESIZE-RATIO 2>/dev/null || true

echo "--- 插入 8 个 key ---"
for i in $(seq 5 8); do
    $REDIS_CLI -p 7379 SET "key$i" "val$i" > /dev/null
done
$REDIS_CLI -p 7379 INFO keyspace

echo "--- 插入 100 个 key ---"
for i in $(seq 9 100); do
    $REDIS_CLI -p 7379 SET "key$i" "val$i" > /dev/null
done
$REDIS_CLI -p 7379 INFO keyspace

echo "--- 查看 DEBUG DICT-STATS ---"
$REDIS_CLI -p 7379 DEBUG DICT-STATS 0

echo "========== 验证 DICT_RESIZE_AVOID（模拟 BGSAVE）=========="
echo "--- 触发 BGSAVE ---"
$REDIS_CLI -p 7379 BGSAVE
sleep 0.1
echo "--- BGSAVE 期间的 resize 状态（通过 INFO persistence 观察）---"
$REDIS_CLI -p 7379 INFO persistence | grep -E "rdb_bgsave_in_progress|rdb_last_bgsave"

echo "========== 关闭服务器 =========="
$REDIS_CLI -p 7379 SHUTDOWN NOSAVE 2>/dev/null || true

echo "========== 验证完成 =========="
