break processCommand
commands 1
  silent
  set $c = (client*)$rdi
  printf "[processCommand] argc=%d, argv[0]=%s\n", $c->argc, (char*)$c->argv[0]->ptr
  continue
end

break call
commands 2
  silent
  set $c2 = (client*)$rdi
  printf "[call] cmd=%s, dirty_before=%lld\n", $c2->cmd->declared_name, server.dirty
  continue
end

continue
