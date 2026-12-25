#include <dmsdk/sdk.h>

#include "http2_queue.h"

static const uint32_t QUEUE_CAPACITY_STEP = 8;

static int32_t FindRequest(Http2Queue* queue, uint64_t id)
{
    for (uint32_t i = 0; i != queue->m_Requests.Size(); ++i)
    {
        if (queue->m_Requests[i].m_Id == id)
        {
            return (int32_t)i;
        }
    }

    return -1;
}

void Http2_Queue_Create(Http2Queue* queue)
{
    if (queue->m_Mutex == 0)
    {
        queue->m_Mutex = dmMutex::New();
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    queue->m_Deliveries.SetSize(0);
    queue->m_Requests.SetSize(0);
    queue->m_IsOpen = true;

    // m_NextRequestId is deliberately not reset: ids issued by a previous lua
    // state must never become resolvable again
}

void Http2_Queue_Destroy(Http2Queue* queue, Http2DeliveryFn fn, void* ctx)
{
    assert(fn != 0);

    if (queue->m_Mutex == 0)
    {
        return;
    }

    dmArray<Http2Delivery> deliveries;
    dmArray<Http2Request>  requests;
    {
        DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);
        queue->m_IsOpen = false;
        deliveries.Swap(queue->m_Deliveries);
        requests.Swap(queue->m_Requests);
    }

    for (uint32_t i = 0; i != deliveries.Size(); ++i)
    {
        fn(&deliveries[i], ctx);
    }

    for (uint32_t i = 0; i != requests.Size(); ++i)
    {
        Http2Delivery delivery;
        delivery.m_Callback = requests[i].m_Callback;
        delivery.m_Path = requests[i].m_Path;
        delivery.m_Label = requests[i].m_Label;
        delivery.m_StartTime = requests[i].m_StartTime;

        fn(&delivery, ctx);
    }
}

uint64_t Http2_Queue_AddRequest(Http2Queue* queue, dmScript::LuaCallbackInfo* callback, char* path, char* label, uint64_t timeout_us)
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
    request.m_Path = path;
    request.m_Label = label;
    request.m_StartTime = dmTime::GetMonotonicTime();
    request.m_Deadline = timeout_us != 0 ? request.m_StartTime + timeout_us : 0;
    request.m_AbortKind = 0;
    request.m_HasProgress = false;

    if (queue->m_Requests.Full())
    {
        queue->m_Requests.OffsetCapacity(QUEUE_CAPACITY_STEP);
    }
    queue->m_Requests.Push(request);

    return request.m_Id;
}

bool Http2_Queue_MarkAborted(Http2Queue* queue, uint64_t id, const char* kind)
{
    if (queue->m_Mutex == 0)
    {
        return false;
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    int32_t index = FindRequest(queue, id);

    if (index < 0 || queue->m_Requests[index].m_AbortKind != 0)
    {
        return false;
    }

    queue->m_Requests[index].m_AbortKind = kind;

    return true;
}

void Http2_Queue_SetProgress(Http2Queue* queue, uint64_t id, const Http2Progress* progress)
{
    if (queue->m_Mutex == 0)
    {
        return;
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    int32_t index = FindRequest(queue, id);

    if (index >= 0 && queue->m_Requests[index].m_AbortKind == 0)
    {
        queue->m_Requests[index].m_HasProgress = true;
        queue->m_Requests[index].m_Progress = *progress;
    }
}

void Http2_Queue_TakeProgress(Http2Queue* queue, dmArray<Http2ProgressDelivery>& out)
{
    if (queue->m_Mutex == 0)
    {
        return;
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    for (uint32_t i = 0; i != queue->m_Requests.Size(); ++i)
    {
        Http2Request& request = queue->m_Requests[i];

        if (!request.m_HasProgress || request.m_AbortKind != 0)
        {
            continue;
        }

        request.m_HasProgress = false;

        Http2ProgressDelivery delivery;
        delivery.m_Callback = request.m_Callback;
        delivery.m_Progress = request.m_Progress;

        if (out.Full())
        {
            out.OffsetCapacity(QUEUE_CAPACITY_STEP);
        }
        out.Push(delivery);
    }
}

void Http2_Queue_MarkExpired(Http2Queue* queue, uint64_t now, dmArray<uint64_t>& ids)
{
    if (queue->m_Mutex == 0)
    {
        return;
    }

    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    for (uint32_t i = 0; i != queue->m_Requests.Size(); ++i)
    {
        Http2Request& request = queue->m_Requests[i];

        if (request.m_Deadline == 0 || now < request.m_Deadline || request.m_AbortKind != 0)
        {
            continue;
        }

        request.m_AbortKind = "timeout";

        if (ids.Full())
        {
            ids.OffsetCapacity(QUEUE_CAPACITY_STEP);
        }
        ids.Push(request.m_Id);
    }
}

// The game was promised a timeout or a cancelation, so a response that made it in the last
// moment is dropped too. What is known about sending is kept
static void ToAborted(Http2Result* result, const char* kind)
{
    char* url = result->m_Url;
    bool is_sent = result->m_Sent;

    result->m_Url = 0;
    Http2_FreeResult(result);

    result->m_Url = url;
    result->m_Error = Http2_StrDup(kind);
    result->m_ErrorKind = Http2_StrDup(kind);
    result->m_Sent = is_sent;
}

bool Http2_Queue_PushResult(Http2Queue* queue, uint64_t id, Http2Result* result)
{
    if (queue->m_Mutex == 0)
    {
        return false;
    }

    // Taking the request and queueing the result happen under the same lock,
    // so a result can never end up owning a callback that nobody will release
    DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);

    if (!queue->m_IsOpen)
    {
        return false;
    }

    int32_t index = FindRequest(queue, id);

    if (index < 0)
    {
        return false;
    }

    Http2Request request = queue->m_Requests[index];
    queue->m_Requests.EraseSwap(index);

    if (request.m_AbortKind != 0)
    {
        ToAborted(result, request.m_AbortKind);
    }

    Http2Delivery delivery;
    delivery.m_Callback = request.m_Callback;
    delivery.m_Path = request.m_Path;
    delivery.m_Label = request.m_Label;
    delivery.m_StartTime = request.m_StartTime;
    delivery.m_Result = *result;
    delivery.m_HasProgress = request.m_HasProgress && request.m_AbortKind == 0;
    delivery.m_Progress = request.m_Progress;

    if (queue->m_Deliveries.Full())
    {
        queue->m_Deliveries.OffsetCapacity(QUEUE_CAPACITY_STEP);
    }
    queue->m_Deliveries.Push(delivery);

    return true;
}

void Http2_Queue_Flush(Http2Queue* queue, Http2DeliveryFn fn, void* ctx)
{
    assert(fn != 0);

    if (queue->m_Mutex == 0)
    {
        return;
    }

    dmArray<Http2Delivery> tmp;
    {
        DM_MUTEX_SCOPED_LOCK(queue->m_Mutex);
        if (queue->m_Deliveries.Empty())
        {
            return;
        }
        tmp.Swap(queue->m_Deliveries);
    }

    for (uint32_t i = 0; i != tmp.Size(); ++i)
    {
        fn(&tmp[i], ctx);
    }
}
