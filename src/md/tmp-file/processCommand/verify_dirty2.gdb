handle SIGTRAP nostop noprint pass

break call
commands 1
  silent
  set $c2 = (client*)$rdi
  printf "[call BEFORE] cmd=%s, dirty=%lld\n", $c2->cmd->declared_name, server.dirty
  continue
end

break server.c:3543
commands 2
  silent
  printf "[call AFTER] dirty=%lld, stat_numcommands=%lld\n", server.dirty, server.stat_numcommands
  continue
end

continue
