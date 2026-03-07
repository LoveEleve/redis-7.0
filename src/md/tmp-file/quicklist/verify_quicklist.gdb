break quicklistPushHead
commands
  silent
  printf "=== sizeof 验证 ===\n"
  printf "sizeof(quicklist)      = %zu\n", sizeof(quicklist)
  printf "sizeof(quicklistNode)  = %zu\n", sizeof(quicklistNode)
  printf "sizeof(quicklistLZF)   = %zu\n", sizeof(quicklistLZF)
  printf "sizeof(quicklistIter)  = %zu\n", sizeof(quicklistIter)
  printf "sizeof(quicklistEntry) = %zu\n", sizeof(quicklistEntry)
  printf "quicklist->fill        = %d\n", quicklist->fill
  printf "quicklist->compress    = %d\n", quicklist->compress
  printf "quicklist->len         = %lu\n", quicklist->len
  printf "quicklist->count       = %lu\n", quicklist->count
  continue
end
run --loglevel debug --save ""
