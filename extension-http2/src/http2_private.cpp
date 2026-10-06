#if defined(DM_PLATFORM_ANDROID)

#include <dmsdk/sdk.h>

#include "http2_private.h"

static const uint32_t QUEUE_CAPACITY_STEP = 8;

static int32_t FindRequest(Http2CommandQueue* queue, uint64_t id)
{
    for(uint32_t i = 0; i != queue->m_Requests.Size(); ++i)
    {
        if (queue->m_Requests[i].m_Id == id)
        {
            return (int32_t)i;
        }
    }

    return -1;
}

// Expects queue->m_Mutex to be held
static dmScript::LuaCallbackInfo* TakeRequest(Http2CommandQueue* queue, uint64_t id)
{
    int32_t index = FindRequest(queue, id);

    if (index < 0)
    {
        return 0;
    }

    dmScript::LuaCallbackInfo* callback = queue->m_Requests[index].m_Callback;
    queue->m_Requests.EraseSwap(index);

    return callback;
}

void Http2_Queue_Create(Http2CommandQueue* queue)
{
    if (queue->m_Mutex == 0)
    {
        queue->m_Mutex = dmMutex::New();
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    queue->m_Commands.SetSize(0);
    queue->m_Requests.SetSize(0);
    queue->m_IsOpen = true;

    // m_NextRequestId is deliberately not reset: ids issued by a previous lua
    // state must never become resolvable again
}

void Http2_Queue_Destroy(Http2CommandQueue* queue, Http2CommandFn fn, void* ctx)
{
    assert(fn != 0);

    if (queue->m_Mutex == 0)
    {
        return;
    }

    dmArray<Http2Command> commands;
    dmArray<Http2Request> requests;
    {
        DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);
        queue->m_IsOpen = false;
        commands.Swap(queue->m_Commands);
        requests.Swap(queue->m_Requests);
    }

    for(uint32_t i = 0; i != commands.Size(); ++i)
    {
        fn(&commands[i], ctx);
    }

    for(uint32_t i = 0; i != requests.Size(); ++i)
    {
        Http2Command cmd;
        cmd.m_Command = HTTP2_REQUEST_RESULT;
        cmd.m_Callback = requests[i].m_Callback;

        fn(&cmd, ctx);
    }
}

uint64_t Http2_Queue_AddRequest(Http2CommandQueue* queue, dmScript::LuaCallbackInfo* callback)
{
    if (queue->m_Mutex == 0)
    {
        return 0;
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    if (!queue->m_IsOpen)
    {
        return 0;
    }

    Http2Request request;
    request.m_Id = ++queue->m_NextRequestId;
    request.m_Callback = callback;

    if(queue->m_Requests.Full())
    {
        queue->m_Requests.OffsetCapacity(QUEUE_CAPACITY_STEP);
    }
    queue->m_Requests.Push(request);

    return request.m_Id;
}

dmScript::LuaCallbackInfo* Http2_Queue_TakeRequest(Http2CommandQueue* queue, uint64_t id)
{
    if (queue->m_Mutex == 0)
    {
        return 0;
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    return TakeRequest(queue, id);
}

bool Http2_Queue_PushResult(Http2CommandQueue* queue, uint64_t id, Http2Command* cmd)
{
    if (queue->m_Mutex == 0)
    {
        return false;
    }

    // Taking the callback and queueing the result happen under the same lock, so
    // a result can never end up owning a callback that nobody will release
    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    if (!queue->m_IsOpen)
    {
        return false;
    }

    dmScript::LuaCallbackInfo* callback = TakeRequest(queue, id);

    if (callback == 0)
    {
        return false;
    }

    cmd->m_Callback = callback;

    if(queue->m_Commands.Full())
    {
        queue->m_Commands.OffsetCapacity(QUEUE_CAPACITY_STEP);
    }
    queue->m_Commands.Push(*cmd);

    return true;
}

void Http2_Queue_Flush(Http2CommandQueue* queue, Http2CommandFn fn, void* ctx)
{
    assert(fn != 0);

    if (queue->m_Mutex == 0)
    {
        return;
    }

    dmArray<Http2Command> tmp;
    {
        DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);
        if (queue->m_Commands.Empty())
        {
            return;
        }
        tmp.Swap(queue->m_Commands);
    }

    for(uint32_t i = 0; i != tmp.Size(); ++i)
    {
        fn(&tmp[i], ctx);
    }
}

#endif // DM_PLATFORM_ANDROID
