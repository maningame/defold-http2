#ifndef HTTP2_PLATFORM_H
#define HTTP2_PLATFORM_H

#include <dmsdk/sdk.h>

// Result of one request. Filled on a network thread, every buffer is malloc'ed
// and owned by the result until it is delivered or freed
struct Http2Result
{
    Http2Result()
    : m_Status(0)
    , m_Body(0)
    , m_BodyLength(0)
    , m_Headers(0)
    , m_HeadersLength(0)
    , m_Url(0)
    , m_Error(0)
    , m_ErrorKind(0)
    , m_Protocol(0)
    , m_TempPath(0)
    , m_Sent(false)
    {
    }

    int32_t     m_Status;           // HTTP status, 0 without a response
    char*       m_Body;             // response body, m_BodyLength bytes (+ terminating zero), 0 if it went to a file
    uint64_t    m_BodyLength;
    char*       m_Headers;          // "name\0value\0" pairs, names in lower case
    uint32_t    m_HeadersLength;
    char*       m_Url;              // final url
    char*       m_Error;            // 0 on success
    char*       m_ErrorKind;        // 0 on success: dns, connect, timeout, ssl, io, canceled, invalid_request, memory, file, too_large
    char*       m_Protocol;         // "h2", "http/1.1", 0 without a response
    char*       m_TempPath;         // the complete body for options.path. The result owns the file: freeing the result deletes it
    bool        m_Sent;             // the request started going out to the server
};

void Http2_FreeResult(Http2Result* result);

// Hands a finished request to the extension. Thread safe, may be called from
// any thread, also re-entrantly from Http2Platform_Request. Takes ownership of
// the result buffers: they are freed here if the request is unknown (already
// delivered, or it belonged to a destroyed lua state)
void Http2_DeliverResult(uint64_t id, Http2Result* result);

// Latest state of a request with report_progress. Thread safe. Reports between
// two frames replace each other, the game sees the last one
struct Http2Progress
{
    int64_t m_Sent;
    int64_t m_Received;
    int64_t m_Total;    // -1 if unknown
};
void Http2_ReportProgress(uint64_t id, const Http2Progress* progress);

// Time between two reports of one request that are worth making
static const uint32_t HTTP2_PROGRESS_INTERVAL_MS = 30;

// Copies a string with malloc, 0 for 0
char* Http2_StrDup(const char* text);

struct Http2Settings
{
    int32_t m_ConnectTimeout;       // seconds
    int32_t m_ReadTimeout;          // seconds
    int32_t m_WriteTimeout;         // seconds
    int32_t m_MaxIdleConnections;
    int32_t m_KeepAliveDuration;    // minutes
    int32_t m_MaxRequestsPerHost;
    int32_t m_PingInterval;         // seconds, 0 = off
};

struct Http2PlatformRequest
{
    uint64_t    m_Id;
    const char* m_Url;
    uint32_t    m_UrlLength;
    const char* m_Method;
    uint32_t    m_MethodLength;
    const char* m_Headers;          // "name\0value\0" pairs, may be 0
    uint32_t    m_HeadersLength;
    const char* m_Body;             // may be 0
    uint32_t    m_BodyLength;
    const char* m_TempPath;         // options.path: stream the body of a 200 into this file, 0 to keep it in memory
    uint64_t    m_MaxResponseSize;  // decoded bytes, 0 = no limit
    bool        m_IsProgress;       // call Http2_ReportProgress
    uint32_t    m_TimeoutMs;        // whole call, 0 = no limit. The shared layer enforces it, see http2_queue.h
};

enum Http2CancelResult
{
    HTTP2_CANCEL_NOT_SENT,
    HTTP2_CANCEL_SENT,      // it was sent, or it may have been
    HTTP2_CANCEL_PENDING,
};

// Platform transport (OkHttp on Android, NSURLSession on iOS, none elsewhere).
// Every function is called on the engine main thread.

// The transport lives for the whole process and survives sys.reboot. Returns
// false if there is no native transport: requests then go to http.request
bool        Http2Platform_Initialize(HConfigFile config, const Http2Settings* settings);
// Starts a request. Its result must reach Http2_DeliverResult exactly once,
// also when the request cannot be built
void        Http2Platform_Request(const Http2PlatformRequest* request);
// Stops one request. After HTTP2_CANCEL_NOT_SENT the platform guarantees that
// the request will never reach the server. HTTP2_CANCEL_PENDING: the platform
// delivers the result itself, right away, and that result carries `sent`
Http2CancelResult Http2Platform_Cancel(uint64_t id);
// Cancels every request in flight (lua state finalize)
void        Http2Platform_CancelAll();
// App focus changes: pooled connections may be dead after the background
void        Http2Platform_OnActivate(bool is_active);
// "okhttp", "nsurlsession"
const char* Http2Platform_Name();

#endif // HTTP2_PLATFORM_H
