break processCommand
commands
  set $c = (client*)$rdi
  printf "[processCommand] argc=%d, argv[0]=%s\n", $c->argc, (char*)$c->argv[0]->ptr
  continue
end

break server.c:3347
commands
  set $c2 = (client*)$rdi
  printf "[call BEFORE] cmd=%s, dirty=%lld\n", $c2->cmd->declared_name, server.dirty
  continue
end

break server.c:3543
commands
  printf "[call AFTER] dirty=%lld, stat_numcommands=%lld\n", server.dirty, server.stat_numcommands
  continue
end

continue
