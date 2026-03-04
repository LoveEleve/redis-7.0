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

set fd_sub [redis_connect 127.0.0.1 6398]
set fd_pub [redis_connect 127.0.0.1 6398]
set fd_psub [redis_connect 127.0.0.1 6398]

puts "=== 1. SUBSCRIBE + PUBLISH 精确匹配 ==="
redis_send $fd_sub SUBSCRIBE news
set resp [redis_read $fd_sub]
puts "SUBSCRIBE 响应: $resp"

redis_send $fd_pub PUBLISH news "hello_world"
set receivers [redis_read $fd_pub]
puts "PUBLISH 接收者数: $receivers"

# 读取推送消息
fconfigure $fd_sub -blocking 0
after 200
set msg [redis_read $fd_sub]
fconfigure $fd_sub -blocking 1
puts "收到推送消息: $msg"
if {[lindex $msg 0] eq "message" && [lindex $msg 1] eq "news" && [lindex $msg 2] eq "hello_world"} {
    puts "✅ 精确订阅推送正常"
} else {
    puts "❌ 精确订阅推送异常"
}

puts ""
puts "=== 2. PSUBSCRIBE 模式匹配 ==="
redis_send $fd_psub PSUBSCRIBE "news.*"
set resp [redis_read $fd_psub]
puts "PSUBSCRIBE 响应: $resp"

redis_send $fd_pub PUBLISH news.sports "goal!"
set receivers [redis_read $fd_pub]
puts "PUBLISH 接收者数: $receivers"

fconfigure $fd_psub -blocking 0
after 200
set pmsg [redis_read $fd_psub]
fconfigure $fd_psub -blocking 1
puts "收到模式推送消息: $pmsg"
if {[lindex $pmsg 0] eq "pmessage" && [lindex $pmsg 1] eq "news.*" && [lindex $pmsg 2] eq "news.sports"} {
    puts "✅ 模式订阅推送正常（4元素格式）"
} else {
    puts "❌ 模式订阅推送异常"
}

puts ""
puts "=== 3. PUBSUB CHANNELS / NUMSUB ==="
set fd_info [redis_connect 127.0.0.1 6398]
redis_send $fd_info PUBSUB CHANNELS
set channels [redis_read $fd_info]
puts "PUBSUB CHANNELS: $channels"

redis_send $fd_info PUBSUB NUMSUB news
set numsub [redis_read $fd_info]
puts "PUBSUB NUMSUB news: $numsub"

redis_send $fd_info PUBSUB NUMPAT
set numpat [redis_read $fd_info]
puts "PUBSUB NUMPAT: $numpat"

if {[lsearch $channels "news"] >= 0 && [lindex $numsub 1] == 1 && $numpat == 1} {
    puts "✅ 内省命令正常"
} else {
    puts "❌ 内省命令异常"
}

puts ""
puts "=== 4. SSUBSCRIBE + SPUBLISH（单机模式）==="
set fd_ssub [redis_connect 127.0.0.1 6398]
redis_send $fd_ssub SSUBSCRIBE shard_ch
set resp [redis_read $fd_ssub]
puts "SSUBSCRIBE 响应: $resp"

redis_send $fd_pub SPUBLISH shard_ch "shard_msg"
set receivers [redis_read $fd_pub]
puts "SPUBLISH 接收者数: $receivers"

fconfigure $fd_ssub -blocking 0
after 200
set smsg [redis_read $fd_ssub]
fconfigure $fd_ssub -blocking 1
puts "收到 Shard 推送消息: $smsg"
if {[lindex $smsg 0] eq "smessage" && [lindex $smsg 1] eq "shard_ch"} {
    puts "✅ Shard Pub/Sub 单机模式正常"
} else {
    puts "❌ Shard Pub/Sub 异常"
}

close $fd_sub
close $fd_pub
close $fd_psub
close $fd_info
close $fd_ssub
