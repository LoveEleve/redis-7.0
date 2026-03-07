set pagination off
set confirm off

break raxNew
commands 1
  printf "=== raxNew called ===\n"
  printf "sizeof(raxNode) = %zu\n", sizeof(raxNode)
  printf "sizeof(rax) = %zu\n", sizeof(rax)
  printf "sizeof(raxIterator) = %zu\n", sizeof(raxIterator)
  printf "sizeof(raxStack) = %zu\n", sizeof(raxStack)
  continue
end

break streamNew
commands 2
  printf "=== streamNew called ===\n"
  printf "sizeof(stream) = %zu\n", sizeof(stream)
  printf "sizeof(streamID) = %zu\n", sizeof(streamID)
  printf "sizeof(streamCG) = %zu\n", sizeof(streamCG)
  printf "sizeof(streamConsumer) = %zu\n", sizeof(streamConsumer)
  printf "sizeof(streamNACK) = %zu\n", sizeof(streamNACK)
  printf "sizeof(streamIterator) = %zu\n", sizeof(streamIterator)
  continue
end

run --loglevel warning --save "" --port 7379
