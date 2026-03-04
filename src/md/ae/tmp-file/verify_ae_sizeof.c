#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>

/* 直接包含 ae.h */
#include "/data/workspace/redis-7.0/src/ae.h"

/* 模拟 aeApiState（ae_epoll.c 中定义，不对外暴露） */
typedef struct aeApiState_sim {
    int epfd;
    struct epoll_event *events;
} aeApiState_sim;

int main() {
    printf("===== ae 数据结构 sizeof 验证 =====\n");
    printf("sizeof(aeEventLoop)   = %zu bytes\n", sizeof(aeEventLoop));
    printf("sizeof(aeFileEvent)   = %zu bytes\n", sizeof(aeFileEvent));
    printf("sizeof(aeFiredEvent)  = %zu bytes\n", sizeof(aeFiredEvent));
    printf("sizeof(aeTimeEvent)   = %zu bytes\n", sizeof(aeTimeEvent));
    printf("sizeof(aeApiState)    = %zu bytes\n", sizeof(aeApiState_sim));
    printf("sizeof(epoll_event)   = %zu bytes\n", sizeof(struct epoll_event));
    printf("\n");
    printf("===== aeEventLoop 字段偏移 =====\n");
    printf("offsetof(maxfd)           = %zu\n", offsetof(aeEventLoop, maxfd));
    printf("offsetof(setsize)         = %zu\n", offsetof(aeEventLoop, setsize));
    printf("offsetof(timeEventNextId) = %zu\n", offsetof(aeEventLoop, timeEventNextId));
    printf("offsetof(events)          = %zu\n", offsetof(aeEventLoop, events));
    printf("offsetof(fired)           = %zu\n", offsetof(aeEventLoop, fired));
    printf("offsetof(timeEventHead)   = %zu\n", offsetof(aeEventLoop, timeEventHead));
    printf("offsetof(stop)            = %zu\n", offsetof(aeEventLoop, stop));
    printf("offsetof(apidata)         = %zu\n", offsetof(aeEventLoop, apidata));
    printf("offsetof(beforesleep)     = %zu\n", offsetof(aeEventLoop, beforesleep));
    printf("offsetof(aftersleep)      = %zu\n", offsetof(aeEventLoop, aftersleep));
    printf("offsetof(flags)           = %zu\n", offsetof(aeEventLoop, flags));
    printf("\n");
    printf("===== aeFileEvent 字段偏移 =====\n");
    printf("offsetof(mask)       = %zu\n", offsetof(aeFileEvent, mask));
    printf("offsetof(rfileProc)  = %zu\n", offsetof(aeFileEvent, rfileProc));
    printf("offsetof(wfileProc)  = %zu\n", offsetof(aeFileEvent, wfileProc));
    printf("offsetof(clientData) = %zu\n", offsetof(aeFileEvent, clientData));
    printf("\n");
    printf("===== aeTimeEvent 字段偏移 =====\n");
    printf("offsetof(id)             = %zu\n", offsetof(aeTimeEvent, id));
    printf("offsetof(when)           = %zu\n", offsetof(aeTimeEvent, when));
    printf("offsetof(timeProc)       = %zu\n", offsetof(aeTimeEvent, timeProc));
    printf("offsetof(finalizerProc)  = %zu\n", offsetof(aeTimeEvent, finalizerProc));
    printf("offsetof(clientData)     = %zu\n", offsetof(aeTimeEvent, clientData));
    printf("offsetof(prev)           = %zu\n", offsetof(aeTimeEvent, prev));
    printf("offsetof(next)           = %zu\n", offsetof(aeTimeEvent, next));
    printf("offsetof(refcount)       = %zu\n", offsetof(aeTimeEvent, refcount));
    printf("\n");
    printf("===== 关键常量 =====\n");
    printf("AE_NONE     = %d\n", AE_NONE);
    printf("AE_READABLE = %d\n", AE_READABLE);
    printf("AE_WRITABLE = %d\n", AE_WRITABLE);
    printf("AE_BARRIER  = %d\n", AE_BARRIER);
    printf("AE_NOMORE   = %d\n", AE_NOMORE);
    printf("AE_DELETED_EVENT_ID = %d\n", AE_DELETED_EVENT_ID);
    return 0;
}
