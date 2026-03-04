/* 独立验证程序：只验证数据结构大小，不依赖 Redis 完整编译环境 */
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* 手动复制关键结构体定义，与 server.h/rio.h 保持一致 */

/* ---- rio ---- */
typedef struct connection connection;
typedef char* sds;
typedef struct _rio {
    size_t (*read)(struct _rio *, void *buf, size_t len);
    size_t (*write)(struct _rio *, const void *buf, size_t len);
    off_t  (*tell)(struct _rio *);
    int    (*flush)(struct _rio *);
    void   (*update_cksum)(struct _rio *, const void *buf, size_t len);
    uint64_t cksum, flags;
    size_t   processed_bytes;
    size_t   max_processing_chunk;
    union {
        struct { sds ptr; off_t pos; } buffer;
        struct { FILE *fp; off_t buffered; off_t autosync; } file;
        struct { connection *conn; off_t pos; sds buf;
                 size_t read_limit; size_t read_so_far; } conn;
        struct { int fd; off_t pos; sds buf; } fd;
    } io;
} rio;

/* ---- rdbSaveInfo ---- */
#define CONFIG_RUN_ID_SIZE 40
typedef struct rdbSaveInfo {
    int repl_stream_db;
    int repl_id_is_set;
    char repl_id[CONFIG_RUN_ID_SIZE+1];
    long long repl_offset;
} rdbSaveInfo;

/* ---- aofInfo ---- */
typedef enum {
    AOF_FILE_TYPE_BASE  = 'b',
    AOF_FILE_TYPE_HIST  = 'h',
    AOF_FILE_TYPE_INCR  = 'i',
} aof_file_type;

typedef struct {
    sds           file_name;
    long long     file_seq;
    aof_file_type file_type;
} aofInfo;

/* ---- aofManifest ---- */
typedef struct list list;
typedef struct {
    aofInfo     *base_aof_info;
    list        *incr_aof_list;
    list        *history_aof_list;
    long long   curr_base_file_seq;
    long long   curr_incr_file_seq;
    int         dirty;
} aofManifest;

/* ---- saveparam ---- */
struct saveparam {
    time_t seconds;
    int changes;
};

int main(void) {
    printf("=== 持久化相关数据结构大小验证 ===\n\n");

    printf("sizeof(rio)          = %zu bytes\n", sizeof(rio));
    printf("sizeof(rdbSaveInfo)  = %zu bytes\n", sizeof(rdbSaveInfo));
    printf("sizeof(aofInfo)      = %zu bytes\n", sizeof(aofInfo));
    printf("sizeof(aofManifest)  = %zu bytes\n", sizeof(aofManifest));
    printf("sizeof(saveparam)    = %zu bytes\n", sizeof(struct saveparam));

    printf("\n=== rio 字段偏移量 ===\n");
    printf("offsetof(rio, read)               = %zu\n", offsetof(rio, read));
    printf("offsetof(rio, cksum)              = %zu\n", offsetof(rio, cksum));
    printf("offsetof(rio, flags)              = %zu\n", offsetof(rio, flags));
    printf("offsetof(rio, processed_bytes)    = %zu\n", offsetof(rio, processed_bytes));
    printf("offsetof(rio, max_processing_chunk)= %zu\n", offsetof(rio, max_processing_chunk));
    printf("offsetof(rio, io)                 = %zu\n", offsetof(rio, io));

    printf("\n=== aofManifest 字段偏移量 ===\n");
    printf("offsetof(aofManifest, base_aof_info)      = %zu\n", offsetof(aofManifest, base_aof_info));
    printf("offsetof(aofManifest, incr_aof_list)      = %zu\n", offsetof(aofManifest, incr_aof_list));
    printf("offsetof(aofManifest, history_aof_list)   = %zu\n", offsetof(aofManifest, history_aof_list));
    printf("offsetof(aofManifest, curr_base_file_seq) = %zu\n", offsetof(aofManifest, curr_base_file_seq));
    printf("offsetof(aofManifest, curr_incr_file_seq) = %zu\n", offsetof(aofManifest, curr_incr_file_seq));
    printf("offsetof(aofManifest, dirty)              = %zu\n", offsetof(aofManifest, dirty));

    printf("\n=== rdbSaveInfo 字段偏移量 ===\n");
    printf("offsetof(rdbSaveInfo, repl_stream_db) = %zu\n", offsetof(rdbSaveInfo, repl_stream_db));
    printf("offsetof(rdbSaveInfo, repl_id_is_set) = %zu\n", offsetof(rdbSaveInfo, repl_id_is_set));
    printf("offsetof(rdbSaveInfo, repl_id)        = %zu\n", offsetof(rdbSaveInfo, repl_id));
    printf("offsetof(rdbSaveInfo, repl_offset)    = %zu\n", offsetof(rdbSaveInfo, repl_offset));

    printf("\n=== 内存布局图 ===\n");
    printf("rio (total %zu bytes):\n", sizeof(rio));
    printf("  0x%03zx  read/write/tell/flush/update_cksum (5 fn ptrs = %zu bytes)\n",
           offsetof(rio, read), 5 * sizeof(void*));
    printf("  0x%03zx  cksum (8 bytes)\n", offsetof(rio, cksum));
    printf("  0x%03zx  flags (8 bytes)\n", offsetof(rio, flags));
    printf("  0x%03zx  processed_bytes (8 bytes)\n", offsetof(rio, processed_bytes));
    printf("  0x%03zx  max_processing_chunk (8 bytes)\n", offsetof(rio, max_processing_chunk));
    printf("  0x%03zx  io union (%zu bytes)\n", offsetof(rio, io),
           sizeof(rio) - offsetof(rio, io));

    return 0;
}