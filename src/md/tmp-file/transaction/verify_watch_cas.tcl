# 验证 WATCH CAS 触发场景
package require Tcl 8.5

proc redis_connect {host port} {
    set fd [socket $host $port]
    fconfigure $fd -translation binary -buffering full
    return $fd
}

proc redis_send {fd args} {
    set cmd "*[llength $args]\r\n"
    foreach arg $args {
        append cmd "\$[string length $arg]\r\n$arg\r\n"
    }
    puts -nonewline $fd $cmd
    flush $fd
}

proc redis_read {fd} {
    set line [gets $fd]
    set type [string index $line 0]
    set data [string range $line 1 end]
    switch $type {
        "+" { return $data }
        "-" { error $data }
        ":" { return $data }
        "$" {
            if {$data == -1} { return {} }
            set bulk [read $fd [expr {$data + 2}]]
            return [string range $bulk 0 end-2]
        }
        "*" {
            if {$data == -1} { return {} }
            set result {}
            for {set i 0} {$i < $data} {incr i} {
                lappend result [redis_read $fd]
            }
            return $result
        }
    }
}

# 连接1：执行 WATCH + MULTI/EXEC
set fd1 [redis_connect 127.0.0.1 6399]
# 连接2：在 WATCH 和 EXEC 之间修改 key
set fd2 [redis_connect 127.0.0.1 6399]

# 设置初始值
redis_send $fd1 SET watch_cas_key 100
puts "SET: [redis_read $fd1]"

# 连接1 WATCH
redis_send $fd1 WATCH watch_cas_key
puts "WATCH: [redis_read $fd1]"

# 连接2 修改 key（模拟并发修改）
redis_send $fd2 SET watch_cas_key 999
puts "并发修改: [redis_read $fd2]"

# 连接1 MULTI/EXEC
redis_send $fd1 MULTI
puts "MULTI: [redis_read $fd1]"
redis_send $fd1 GET watch_cas_key
puts "GET (入队): [redis_read $fd1]"
redis_send $fd1 EXEC
set result [redis_read $fd1]
puts "EXEC 结果: $result"
if {$result eq {}} {
    puts "✅ WATCH CAS 正确触发：EXEC 返回 nil（事务取消）"
} else {
    puts "❌ WATCH CAS 未触发，结果: $result"
}

close $fd1
close $fd2
