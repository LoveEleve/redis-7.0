#!/bin/bash
TMPDIR=/data/workspace/redis-7.0/src/md/tmp-file/sentinel
REDIS=/data/workspace/redis-7.0/src/redis-server
CLI=/data/workspace/redis-7.0/src/redis-cli

rm -f $TMPDIR/*.log $TMPDIR/sentinel-*.conf $TMPDIR/sentinel-*.conf.bak

# 启动主节点（6379）
$REDIS --port 6379 --save "" --loglevel warning --daemonize yes --logfile $TMPDIR/master.log

# 启动从节点（6380）
$REDIS --port 6380 --save "" --loglevel warning --daemonize yes --replicaof 127.0.0.1 6379 --logfile $TMPDIR/slave.log

sleep 0.5

# 生成哨兵配置
for port in 26379 26380 26381; do
    printf "port %s\nsentinel monitor mymaster 127.0.0.1 6379 2\nsentinel down-after-milliseconds mymaster 3000\nsentinel failover-timeout mymaster 15000\nsentinel parallel-syncs mymaster 1\nloglevel warning\nlogfile %s/sentinel-%s.log\ndaemonize yes\n" $port $TMPDIR $port > $TMPDIR/sentinel-$port.conf
    $REDIS --sentinel $TMPDIR/sentinel-$port.conf
done

sleep 2
echo "=== 集群状态 ==="
$CLI -p 26379 SENTINEL masters | head -20

echo "=== kill 主节点 ==="
$CLI -p 6379 SHUTDOWN NOSAVE 2>/dev/null; true

echo "=== 等待故障转移（20秒）==="
sleep 20

echo "=== 哨兵日志（INSTRUMENT 行）==="
grep "INSTRUMENT\|+sdown\|+odown\|+elected\|+failover\|+selected\|+promoted" $TMPDIR/sentinel-26379.log | head -30

echo "=== 新主节点 ==="
$CLI -p 26379 SENTINEL get-master-addr-by-name mymaster

# 清理
$CLI -p 6380 SHUTDOWN NOSAVE 2>/dev/null; true
for port in 26379 26380 26381; do
    $CLI -p $port SHUTDOWN NOSAVE 2>/dev/null; true
done
