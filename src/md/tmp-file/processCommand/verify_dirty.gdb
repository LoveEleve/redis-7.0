break call
commands 1
  silent
  set $c2 = (client*)$rdi
  printf "[call BEFORE] cmd=%s, dirty=%lld\n", $c2->cmd->declared_name, server.dirty
  continue
end

# 在 call() 结束前验证 dirty 变化（server.c:3543 afterCommand 之前）
break server.c:3543
commands 2
  silent
  printf "[call AFTER] dirty=%lld, stat_numcommands=%lld\n", server.dirty, server.stat_numcommands
  continue
end

continue
