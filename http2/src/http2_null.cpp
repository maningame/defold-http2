// Platforms without a native transport: http2.request goes to http.request

#if !defined(DM_PLATFORM_ANDROID) && !defined(DM_PLATFORM_IOS)

#include <dmsdk/sdk.h>

#include "http2_platform.h"

bool Http2Platform_Initialize(HConfigFile config, const Http2Settings* settings)
{
    return false;
}

void Http2Platform_Request(const Http2PlatformRequest* request)
{
    // Never called: without a native transport every call is forwarded
    Http2Result result;
    result.m_Error = Http2_StrDup("No native transport");
    result.m_ErrorKind = Http2_StrDup("invalid_request");

    Http2_DeliverResult(request->m_Id, &result);
}

Http2CancelResult Http2Platform_Cancel(uint64_t id)
{
    return HTTP2_CANCEL_SENT;
}

void Http2Platform_CancelAll()
{
}

void Http2Platform_OnActivate(bool is_active)
{
}

const char* Http2Platform_Name()
{
    return "http";
}

#endif
