set pagination off
set confirm off

break raxNew
commands 1
  printf "sizeof(rax) = %zu\n", sizeof(rax)
  printf "sizeof(*rax) = %zu\n", sizeof(*rax)
  printf "sizeof(rax->head) = %zu\n", sizeof(rax->head)
  printf "sizeof(rax->numele) = %zu\n", sizeof(rax->numele)
  printf "sizeof(rax->numnodes) = %zu\n", sizeof(rax->numnodes)
  continue
end

run --loglevel warning --save "" --port 7380
