#if defined(DM_PLATFORM_ANDROID)

#ifndef HTTP2_PRIVATE_H
#define HTTP2_PRIVATE_H

#include <dmsdk/sdk.h>

enum EHttp2Command
{
    HTTP2_REQUEST_RESULT,
};

struct DM_ALIGNED(16) Http2Command
{
    Http2Command()
    {
        memset(this, 0, sizeof(Http2Command));
    }

    // Used for storing eventual callback info (if needed)
    dmScript::LuaCallbackInfo* m_Callback;

    // The actual command payload
    int32_t  	m_Command;
    int32_t  	m_ResponseCode;
    void*    	m_Data;
    void*    	m_Url;
    void*    	m_Headers;
    void*    	m_Response;
    void*    	m_Error;
};

// An in flight request. The queue owns the callback until the result is
// delivered, so java only ever holds an id and can never reach freed memory
struct Http2Request
{
    uint64_t                   m_Id;
    dmScript::LuaCallbackInfo* m_Callback;
};

struct Http2CommandQueue
{
    Http2CommandQueue()
    : m_Mutex(0)
    , m_NextRequestId(0)
    , m_IsOpen(false)
    {
    }

    dmArray<Http2Command>  m_Commands;
    dmArray<Http2Request>  m_Requests;
    dmMutex::HMutex      m_Mutex;
    uint64_t                m_NextRequestId;
    bool                    m_IsOpen;
};

typedef void (*Http2CommandFn)(Http2Command* cmd, void* ctx);

// Opens the queue. The mutex is created once and is never destroyed: java
// callbacks may still arrive after the extension has been finalized
void Http2_Queue_Create(Http2CommandQueue* queue);
// Closes the queue and hands every queued command and every in flight callback
// to fn, so the caller can release them while its lua state is still alive
void Http2_Queue_Destroy(Http2CommandQueue* queue, Http2CommandFn fn, void* ctx);
// Stores an in flight request and returns its id, 0 if the queue is closed
uint64_t Http2_Queue_AddRequest(Http2CommandQueue* queue, dmScript::LuaCallbackInfo* callback);
// Removes an in flight request and returns its callback, 0 if the id is unknown
dmScript::LuaCallbackInfo* Http2_Queue_TakeRequest(Http2CommandQueue* queue, uint64_t id);
// Resolves the request id and copies the command (by value) into the queue.
// Returns false if the id is unknown (already delivered, or the request belongs
// to a destroyed lua state) or if the queue is closed
bool Http2_Queue_PushResult(Http2CommandQueue* queue, uint64_t id, Http2Command* cmd);
void Http2_Queue_Flush(Http2CommandQueue* queue, Http2CommandFn fn, void* ctx);

#endif

#endif // DM_PLATFORM_ANDROID
