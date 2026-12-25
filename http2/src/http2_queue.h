#ifndef HTTP2_QUEUE_H
#define HTTP2_QUEUE_H

#include <dmsdk/sdk.h>

#include "http2_platform.h"

// A finished request waiting for the main thread
struct Http2Delivery
{
    Http2Delivery()
    : m_Callback(0)
    , m_Path(0)
    , m_Label(0)
    , m_StartTime(0)
    , m_HasProgress(false)
    {
    }

    dmScript::LuaCallbackInfo* m_Callback;
    char*                      m_Path;      // options.path, 0 if none
    char*                      m_Label;     // "METHOD url" for the log, 0 if logging is off
    uint64_t                   m_StartTime; // dmTime::GetMonotonicTime() at the request
    Http2Result                m_Result;
    bool                       m_HasProgress;   // m_Progress has not been shown to the game yet
    Http2Progress              m_Progress;
};

// Progress of a request that is still running; the queue keeps the callback
struct Http2ProgressDelivery
{
    dmScript::LuaCallbackInfo* m_Callback;
    Http2Progress              m_Progress;
};

// An in flight request. The queue owns the callback until the result is
// delivered, so a network thread only ever holds an id and can never reach
// freed memory
struct Http2Request
{
    uint64_t                   m_Id;
    dmScript::LuaCallbackInfo* m_Callback;
    char*                      m_Path;
    char*                      m_Label;
    uint64_t                   m_StartTime;
    uint64_t                   m_Deadline;  // 0 for none
    // Set when the shared layer gave up on the request ("timeout", "canceled"), 0 otherwise.
    // Whatever the platform delivers afterwards becomes a failure of this kind
    const char*                m_AbortKind;
    bool                       m_HasProgress;
    Http2Progress              m_Progress;
};

struct Http2Queue
{
    Http2Queue()
    : m_Mutex(0)
    , m_NextRequestId(0)
    , m_IsOpen(false)
    {
    }

    dmArray<Http2Delivery> m_Deliveries;
    dmArray<Http2Request>  m_Requests;
    dmMutex::HMutex        m_Mutex;
    uint64_t               m_NextRequestId;
    bool                   m_IsOpen;
};

typedef void (*Http2DeliveryFn)(Http2Delivery* delivery, void* ctx);

// Opens the queue. The mutex is created once and is never destroyed: network
// threads may still deliver results after the extension has been finalized
void Http2_Queue_Create(Http2Queue* queue);
// Closes the queue and hands every queued result and every in flight request
// (as a delivery without result) to fn, so the caller can release them while
// its lua state is still alive
void Http2_Queue_Destroy(Http2Queue* queue, Http2DeliveryFn fn, void* ctx);
// Stores an in flight request and returns its id, 0 if the queue is closed.
// The queue takes ownership of path and label. The request expires timeout_us
// after this call, 0 for never
uint64_t Http2_Queue_AddRequest(Http2Queue* queue, dmScript::LuaCallbackInfo* callback, char* path, char* label, uint64_t timeout_us);
// Gives up on one request. False if the id is unknown: the request is finished,
// was aborted before, or belongs to a destroyed lua state
bool Http2_Queue_MarkAborted(Http2Queue* queue, uint64_t id, const char* kind);
// Marks every request past its deadline as timed out and appends their ids.
// Each of them is marked once
void Http2_Queue_MarkExpired(Http2Queue* queue, uint64_t now, dmArray<uint64_t>& ids);
// Resolves the request id and moves the result (by value) into the queue.
// Returns false if the id is unknown (already delivered, or the request
// belongs to a destroyed lua state) or if the queue is closed; the result is
// then left untouched for the caller to free.
// The result of an aborted request is turned into its failure first
bool Http2_Queue_PushResult(Http2Queue* queue, uint64_t id, Http2Result* result);
void Http2_Queue_SetProgress(Http2Queue* queue, uint64_t id, const Http2Progress* progress);
// Takes the progress of running requests that the game has not seen. The
// callbacks stay valid until the next flush or destroy
void Http2_Queue_TakeProgress(Http2Queue* queue, dmArray<Http2ProgressDelivery>& out);
// Hands every queued result to fn, on the main thread
void Http2_Queue_Flush(Http2Queue* queue, Http2DeliveryFn fn, void* ctx);

#endif // HTTP2_QUEUE_H
