#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int refcount;
    long long id;
    long long repl_offset;
    size_t size, used;
    char buf[];
} FakeReplBufBlock;

typedef struct {
    void *ref_repl_buf_node;
    size_t unindexed_count;
    void *blocks_index;
    long long histlen;
    long long offset;
} FakeReplBacklog;

int main() {
    printf("sizeof(FakeReplBufBlock) = %zu\n", sizeof(FakeReplBufBlock));
    printf("  int refcount:       offset=%zu size=%zu\n", offsetof(FakeReplBufBlock, refcount), sizeof(int));
    printf("  long long id:       offset=%zu size=%zu\n", offsetof(FakeReplBufBlock, id), sizeof(long long));
    printf("  long long offset:   offset=%zu size=%zu\n", offsetof(FakeReplBufBlock, repl_offset), sizeof(long long));
    printf("  size_t size:        offset=%zu size=%zu\n", offsetof(FakeReplBufBlock, size), sizeof(size_t));
    printf("  size_t used:        offset=%zu size=%zu\n", offsetof(FakeReplBufBlock, used), sizeof(size_t));
    printf("\n");
    printf("sizeof(FakeReplBacklog)  = %zu\n", sizeof(FakeReplBacklog));
    printf("  void* ref_node:     offset=%zu\n", offsetof(FakeReplBacklog, ref_repl_buf_node));
    printf("  size_t unindexed:   offset=%zu\n", offsetof(FakeReplBacklog, unindexed_count));
    printf("  void* blocks_index: offset=%zu\n", offsetof(FakeReplBacklog, blocks_index));
    printf("  long long histlen:  offset=%zu\n", offsetof(FakeReplBacklog, histlen));
    printf("  long long offset:   offset=%zu\n", offsetof(FakeReplBacklog, offset));
    return 0;
}
