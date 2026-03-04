#!/bin/bash
# verify_persistence.sh - 验证 RDB 文件格式和 Multi-Part AOF 文件结构

REDIS_DIR="/data/workspace/redis-7.0"
REDIS_SERVER="$REDIS_DIR/src/redis-server"
REDIS_CLI="$REDIS_DIR/src/redis-cli"
WORK_DIR="$REDIS_DIR/src/md/persistence/tmp-file"
PORT=16399

echo "=== 验证 1：RDB 文件格式 ==="
# 启动 Redis，使用 RDB 持久化
$REDIS_SERVER --port $PORT --save "1 1" --dbfilename verify_test.rdb \
    --dir $WORK_DIR --loglevel warning --daemonize yes \
    --pidfile $WORK_DIR/redis_verify.pid

sleep 0.5

# 写入测试数据
$REDIS_CLI -p $PORT SET hello world
$REDIS_CLI -p $PORT SET counter 42
$REDIS_CLI -p $PORT HSET myhash f1 v1 f2 v2
$REDIS_CLI -p $PORT SAVE

sleep 0.3

echo ""
echo "--- RDB 文件头（前 20 字节 hexdump）---"
hexdump -C $WORK_DIR/verify_test.rdb | head -5

echo ""
echo "--- RDB 文件尾（最后 16 字节）---"
hexdump -C $WORK_DIR/verify_test.rdb | tail -3

echo ""
echo "--- RDB 文件大小 ---"
ls -la $WORK_DIR/verify_test.rdb

# 停止 RDB 测试实例
$REDIS_CLI -p $PORT SHUTDOWN NOSAVE 2>/dev/null || true
sleep 0.3

echo ""
echo "=== 验证 2：Multi-Part AOF 文件结构 ==="
# 启动 Redis，使用 AOF 持久化
$REDIS_SERVER --port $PORT --save "" --appendonly yes \
    --appendfilename "verify_test.aof" \
    --appenddirname "$WORK_DIR/aofdir" \
    --aof-use-rdb-preamble yes \
    --loglevel warning --daemonize yes \
    --pidfile $WORK_DIR/redis_verify.pid

sleep 0.5

# 写入测试数据
$REDIS_CLI -p $PORT SET key1 value1
$REDIS_CLI -p $PORT SET key2 value2
$REDIS_CLI -p $PORT LPUSH mylist a b c

echo ""
echo "--- AOF 目录结构 ---"
ls -la $WORK_DIR/aofdir/ 2>/dev/null || echo "目录不存在"

echo ""
echo "--- manifest 文件内容 ---"
cat $WORK_DIR/aofdir/verify_test.aof.manifest 2>/dev/null || echo "manifest 不存在"

echo ""
echo "--- INCR AOF 文件内容（前 30 行）---"
find $WORK_DIR/aofdir -name "*.incr.aof" -exec head -30 {} \; 2>/dev/null || echo "INCR 文件不存在"

echo ""
echo "=== 验证 3：BGREWRITEAOF 触发重写 ==="
$REDIS_CLI -p $PORT BGREWRITEAOF
sleep 2

echo "--- 重写后 AOF 目录结构 ---"
ls -la $WORK_DIR/aofdir/ 2>/dev/null

echo ""
echo "--- 重写后 manifest 文件内容 ---"
cat $WORK_DIR/aofdir/verify_test.aof.manifest 2>/dev/null

echo ""
echo "--- BASE 文件头（hexdump，验证是否为 RDB 格式）---"
find $WORK_DIR/aofdir -name "*.base.rdb" -exec hexdump -C {} \; 2>/dev/null | head -3

# 停止 AOF 测试实例
$REDIS_CLI -p $PORT SHUTDOWN NOSAVE 2>/dev/null || true
sleep 0.3

echo ""
echo "=== 验证完成 ==="
