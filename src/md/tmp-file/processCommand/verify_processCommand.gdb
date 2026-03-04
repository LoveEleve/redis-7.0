# verify_processCommand.gdb
set args --loglevel warning --save "" --port 7379

break processCommand
commands 1
  silent
  printf "[processCommand] argc=%d, argv[0]=%s\n", $rdi->argc, (char*)$rdi->argv[0]->ptr
  continue
end

break call
commands 2
  silent
  printf "[call] cmd=%s, dirty_before=%lld\n", (char*)$rdi->cmd->declared_name, server.dirty
  continue
end

run
