// Lua API of the extension, shared by every platform.
//
// http2.request has the signature and the response of the engine's
// http.request. Android (OkHttp) and iOS (NSURLSession) send the request
// natively; on other platforms, or when the native transport failed to start,
// the call goes to http.request as is.

#define LIB_NAME "Http2"
#define MODULE_NAME "http2"

#include <dmsdk/sdk.h>

// Defold 1.14.2 declares extensions through a register callback and sends one
// generic engine event, and warns about the event callback of older versions.
// 1.12.4-1.14.1 have neither. DM_DECLARE_EXTENSION_3 tells them apart
#if defined(DM_DECLARE_EXTENSION_3)
#define HTTP2_ENGINE_EVENTS 1
#include <dmsdk/engine/engine_event.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http2_platform.h"
#include "http2_queue.h"

struct Http2Context
{
    Http2Context()
    : m_TempToken(0)
    , m_DefaultTimeout(0.0f)
    , m_IsNative(false)
    , m_IsLog(false)
    {
    }

    Http2Queue m_Queue;
    uint64_t   m_TempToken;         // tells the temporary files of this run from those a killed app left
    float      m_DefaultTimeout;    // network.http_timeout, seconds, like http.request
    bool       m_IsNative;
    bool       m_IsLog;
};

static Http2Context g_Http2;

char* Http2_StrDup(const char* text)
{
    return text != 0 ? strdup(text) : 0;
}

void Http2_FreeResult(Http2Result* result)
{
    free(result->m_Body);
    free(result->m_Headers);
    free(result->m_Url);
    free(result->m_Error);
    free(result->m_ErrorKind);
    free(result->m_Protocol);

    if (result->m_TempPath != 0)
    {
        remove(result->m_TempPath);
        free(result->m_TempPath);
    }

    *result = Http2Result();
}

void Http2_DeliverResult(uint64_t id, Http2Result* result)
{
    // An unknown id means the result was already delivered, or the lua state
    // that owned the callback is gone (sys.reboot, shutdown)
    if (!Http2_Queue_PushResult(&g_Http2.m_Queue, id, result))
    {
        Http2_FreeResult(result);
    }
}

void Http2_ReportProgress(uint64_t id, const Http2Progress* progress)
{
    Http2_Queue_SetProgress(&g_Http2.m_Queue, id, progress);
}

// ---------------------------------------------------------------------------
// http2.request, http2.cancel

// The call is passed to http.request with the arguments untouched. http is
// registered by another engine extension, so it is looked up on every call
static int Forward(lua_State* L)
{
    int top = lua_gettop(L);

    lua_getglobal(L, "http");

    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return luaL_error(L, "http2.request: http.request is not available");
    }

    lua_getfield(L, -1, "request");
    lua_remove(L, -2);
    lua_insert(L, 1);
    lua_call(L, top, LUA_MULTRET);

    return lua_gettop(L);
}

// Options the native transport does not implement keep the engine's behaviour
static bool NeedsForward(lua_State* L, int top)
{
    if (top < 6 || !lua_istable(L, 6))
    {
        return false;
    }

    lua_getfield(L, 6, "proxy");
    bool is_proxy = !lua_isnil(L, -1);
    lua_pop(L, 1);

    return is_proxy;
}

// The body is written next to the target, so that renaming it is atomic. Each
// request has a file of its own: downloads to one path do not mix
static char* MakeTempPath(const char* path, uint64_t id)
{
    size_t size = strlen(path) + 64;
    char* temp = (char*)malloc(size);

    if (temp != 0)
    {
        snprintf(temp, size, "%s._http2tmp-%llx-%llu", path, (unsigned long long)g_Http2.m_TempToken, (unsigned long long)id);
    }

    return temp;
}

// "METHOD scheme://host/path" without the query: queries carry keys and ids
static char* MakeLabel(const char* method, const char* url)
{
    size_t url_length = strcspn(url, "?#");
    size_t size = strlen(method) + 1 + url_length + 1;
    char* label = (char*)malloc(size);

    if (label != 0)
    {
        snprintf(label, size, "%s %.*s", method, (int)url_length, url);
    }

    return label;
}

static void AppendHeader(dmArray<char>& headers, const char* name, const char* value)
{
    uint32_t name_length = (uint32_t)strlen(name);
    uint32_t value_length = (uint32_t)strlen(value);
    uint32_t required = name_length + value_length + 2;

    if (headers.Remaining() < required)
    {
        headers.OffsetCapacity(required > 1024 ? required : 1024);
    }

    headers.PushArray(name, name_length);
    headers.Push('\0');
    headers.PushArray(value, value_length);
    headers.Push('\0');
}

static int Http2_Request(lua_State* L)
{
    int top = lua_gettop(L);

    if (!g_Http2.m_IsNative || NeedsForward(L, top))
    {
        return Forward(L);
    }

    // Every argument is checked before anything is allocated: luaL_error
    // jumps over C++ destructors
    size_t url_length = 0;
    size_t method_length = 0;
    const char* url = luaL_checklstring(L, 1, &url_length);
    const char* method = luaL_checklstring(L, 2, &method_length);
    luaL_checktype(L, 3, LUA_TFUNCTION);

    bool has_headers = top >= 4 && !lua_isnil(L, 4);

    if (has_headers)
    {
        luaL_checktype(L, 4, LUA_TTABLE);
    }

    const char* body = 0;
    size_t body_length = 0;

    if (top >= 5 && !lua_isnil(L, 5))
    {
        luaL_checktype(L, 5, LUA_TSTRING);
        body = lua_tolstring(L, 5, &body_length);
    }

    if (body_length > 0xffffffffu)
    {
        return luaL_error(L, "http2.request does not support request data larger than 4 GiB");
    }

    double timeout = g_Http2.m_DefaultTimeout;
    double max_response_size = 0.0;
    bool is_progress = false;
    const char* path = 0;

    if (top >= 6 && !lua_isnil(L, 6))
    {
        luaL_checktype(L, 6, LUA_TTABLE);

        lua_getfield(L, 6, "timeout");
        if (!lua_isnil(L, -1))
        {
            if (lua_type(L, -1) != LUA_TNUMBER)
            {
                return luaL_error(L, "http2.request: options.timeout must be a number");
            }
            timeout = lua_tonumber(L, -1);
        }
        lua_pop(L, 1);

        lua_getfield(L, 6, "max_response_size");
        if (!lua_isnil(L, -1))
        {
            if (lua_type(L, -1) != LUA_TNUMBER)
            {
                return luaL_error(L, "http2.request: options.max_response_size must be a number");
            }
            max_response_size = lua_tonumber(L, -1);
        }
        lua_pop(L, 1);

        lua_getfield(L, 6, "report_progress");
        is_progress = lua_toboolean(L, -1);
        lua_pop(L, 1);

        // The value stays on the stack until the call returns, so the string
        // cannot be collected before it is copied (options may be a proxy table)
        lua_getfield(L, 6, "path");
        if (!lua_isnil(L, -1))
        {
            if (lua_type(L, -1) != LUA_TSTRING)
            {
                return luaL_error(L, "http2.request: options.path must be a string");
            }
            path = lua_tostring(L, -1);
        }
    }

    dmScript::LuaCallbackInfo* callback = dmScript::CreateCallback(L, 3);

    if (callback == 0)
    {
        return luaL_error(L, "http2.request: failed to create the callback");
    }

    // No lua errors past this point

    double timeout_ms = timeout > 0.0 ? timeout * 1000.0 : 0.0;
    uint32_t request_timeout_ms = timeout_ms > 4e9 ? 4000000000u : (uint32_t)(timeout_ms + 0.5);

    if (timeout_ms > 0.0 && request_timeout_ms == 0)
    {
        request_timeout_ms = 1;
    }

    char* path_copy = Http2_StrDup(path);
    char* label = g_Http2.m_IsLog ? MakeLabel(method, url) : 0;
    uint64_t id = Http2_Queue_AddRequest(&g_Http2.m_Queue, callback, path_copy, label, (uint64_t)request_timeout_ms * 1000);

    if (id == 0)
    {
        dmScript::DestroyCallback(callback);
        free(path_copy);
        free(label);
        dmLogWarning("The http2 queue is closed, the request was not sent");

        return 0;
    }

    dmArray<char> headers;

    if (has_headers)
    {
        lua_pushnil(L);

        while (lua_next(L, 4) != 0)
        {
            // lua_tostring must never be called on the key: converting a number
            // key in place breaks the lua_next traversal
            int value_type = lua_type(L, -1);

            if (lua_type(L, -2) == LUA_TSTRING && (value_type == LUA_TSTRING || value_type == LUA_TNUMBER))
            {
                AppendHeader(headers, lua_tostring(L, -2), lua_tostring(L, -1));
            }
            else
            {
                dmLogWarning("Ignoring non-string data passed as http2 request header data");
            }

            lua_pop(L, 1);
        }
    }

    Http2PlatformRequest request;
    memset(&request, 0, sizeof(request));
    request.m_Id = id;
    request.m_Url = url;
    request.m_UrlLength = (uint32_t)url_length;
    request.m_Method = method;
    request.m_MethodLength = (uint32_t)method_length;
    request.m_Headers = headers.Empty() ? 0 : headers.Begin();
    request.m_HeadersLength = headers.Size();
    request.m_Body = body;
    request.m_BodyLength = (uint32_t)body_length;
    request.m_TimeoutMs = request_timeout_ms;
    request.m_IsProgress = is_progress;

    if (max_response_size > 0.0)
    {
        request.m_MaxResponseSize = max_response_size < 1.0 ? 1 : max_response_size > 9e15 ? 9000000000000000ull : (uint64_t)max_response_size;
    }

    char* temp_path = path != 0 ? MakeTempPath(path, id) : 0;
    request.m_TempPath = temp_path;

    if (path != 0 && temp_path == 0)
    {
        Http2Result result;
        result.m_ErrorKind = Http2_StrDup("memory");
        Http2_DeliverResult(id, &result);
    }
    else
    {
        Http2Platform_Request(&request);
    }

    free(temp_path);

    // A counter from 1: exact in a lua number up to 2^53
    lua_pushnumber(L, (lua_Number)id);

    return 1;
}

// Stops a request that MarkAborted or MarkExpired has marked. Its failure is
// delivered with the next flush
static void StopRequest(uint64_t id)
{
    Http2CancelResult canceled = Http2Platform_Cancel(id);

    if (canceled == HTTP2_CANCEL_PENDING)
    {
        return;
    }

    // Becomes the failure the request was marked with
    Http2Result result;
    result.m_Sent = canceled == HTTP2_CANCEL_SENT;
    Http2_DeliverResult(id, &result);
}

// http2.cancel(id): true if the request was running. The callback is not called
// from here, it gets error_kind "canceled" from a later update
static int Http2_Cancel(lua_State* L)
{
    double number = 0.0;

    // nil is what a forwarded http2.request returns
    if (!lua_isnoneornil(L, 1))
    {
        luaL_checktype(L, 1, LUA_TNUMBER);
        number = lua_tonumber(L, 1);
    }

    bool is_id = g_Http2.m_IsNative && number >= 1.0 && number <= 9007199254740992.0;
    uint64_t id = is_id ? (uint64_t)number : 0;
    bool is_running = is_id && (double)id == number && Http2_Queue_MarkAborted(&g_Http2.m_Queue, id, "canceled");

    if (is_running)
    {
        StopRequest(id);
    }

    lua_pushboolean(L, is_running);

    return 1;
}

// ---------------------------------------------------------------------------
// Delivery on the main thread

// The platform has streamed the body into a temporary file. The target is
// replaced here, on the main thread, once it is certain that the game gets this
// result: a canceled or failed download leaves the old file alone
static void FinishFile(Http2Delivery* delivery)
{
    Http2Result* result = &delivery->m_Result;

    if (delivery->m_Path == 0 || result->m_Status != 200 || result->m_ErrorKind != 0)
    {
        return;
    }

    if (result->m_TempPath != 0 && rename(result->m_TempPath, delivery->m_Path) == 0)
    {
        free(result->m_TempPath);
        result->m_TempPath = 0;
        return;
    }

    dmLogError("Failed to write the http2 response to '%s'", delivery->m_Path);
    result->m_Error = Http2_StrDup("Failed to write to temp file");
    result->m_ErrorKind = Http2_StrDup("file");
}

// Walks the "name\0value\0" pairs. Returns false at the end
static bool NextHeader(const Http2Result* result, uint32_t* offset, const char** name, const char** value)
{
    const char* begin = result->m_Headers;
    uint32_t length = result->m_HeadersLength;

    if (begin == 0 || *offset >= length)
    {
        return false;
    }

    const char* n = begin + *offset;
    const char* n_end = (const char*)memchr(n, '\0', length - *offset);

    if (n_end == 0)
    {
        return false;
    }

    const char* v = n_end + 1;
    uint32_t v_offset = (uint32_t)(v - begin);

    if (v_offset >= length)
    {
        return false;
    }

    const char* v_end = (const char*)memchr(v, '\0', length - v_offset);

    if (v_end == 0)
    {
        return false;
    }

    *name = n;
    *value = v;
    *offset = (uint32_t)(v_end + 1 - begin);

    return true;
}

static void PushResponse(lua_State* L, const Http2Delivery* delivery)
{
    const Http2Result* result = &delivery->m_Result;

    lua_newtable(L);

    lua_pushinteger(L, result->m_Status);
    lua_setfield(L, -2, "status");

    if (delivery->m_Path != 0)
    {
        lua_pushstring(L, delivery->m_Path);
        lua_setfield(L, -2, "path");
    }
    else
    {
        lua_pushlstring(L, result->m_Body != 0 ? result->m_Body : "", result->m_Body != 0 ? (size_t)result->m_BodyLength : 0);
        lua_setfield(L, -2, "response");
    }

    if (result->m_Url != 0)
    {
        lua_pushstring(L, result->m_Url);
        lua_setfield(L, -2, "url");
    }

    // Like the engine: the range comes from Content-Range, otherwise the
    // document is the whole body
    long long range_start = 0;
    long long range_end = 0;
    long long document_size = 0;
    bool has_range = false;

    lua_newtable(L);

    uint32_t offset = 0;
    const char* name = 0;
    const char* value = 0;

    while (NextHeader(result, &offset, &name, &value))
    {
        lua_pushstring(L, value);
        lua_setfield(L, -2, name);

        if (!has_range && strcmp(name, "content-range") == 0)
        {
            has_range = sscanf(value, "bytes %lld-%lld/%lld", &range_start, &range_end, &document_size) == 3;
        }
    }

    lua_setfield(L, -2, "headers");

    if (!has_range && result->m_Status != 0)
    {
        document_size = (long long)result->m_BodyLength;
        range_start = 0;
        range_end = document_size > 0 ? document_size - 1 : 0;
    }

    // Numbers, not integers: lua_Integer has 32 bits on armv7
    lua_pushnumber(L, (lua_Number)range_start);
    lua_setfield(L, -2, "range_start");
    lua_pushnumber(L, (lua_Number)range_end);
    lua_setfield(L, -2, "range_end");
    lua_pushnumber(L, (lua_Number)document_size);
    lua_setfield(L, -2, "document_size");

    // A failure whose text did not get memory is still a failure
    if (result->m_Error != 0 || result->m_ErrorKind != 0)
    {
        lua_pushstring(L, result->m_Error != 0 ? result->m_Error : result->m_ErrorKind);
        lua_setfield(L, -2, "error");
        lua_pushstring(L, result->m_ErrorKind != 0 ? result->m_ErrorKind : "io");
        lua_setfield(L, -2, "error_kind");
    }

    lua_pushboolean(L, result->m_Sent);
    lua_setfield(L, -2, "sent");

    if (result->m_Protocol != 0)
    {
        lua_pushstring(L, result->m_Protocol);
        lua_setfield(L, -2, "protocol");
    }
}

static void LogDelivery(const Http2Delivery* delivery)
{
    const Http2Result* result = &delivery->m_Result;
    double ms = (double)(dmTime::GetMonotonicTime() - delivery->m_StartTime) / 1000.0;
    const char* detail = result->m_Protocol;

    if (result->m_ErrorKind != 0)
    {
        detail = result->m_ErrorKind;
    }

    dmLogInfo("%s -> %d %s %.0f ms, %llu bytes", delivery->m_Label, result->m_Status,
              detail != 0 ? detail : "", ms, (unsigned long long)result->m_BodyLength);
}

static void FreeDelivery(Http2Delivery* delivery)
{
    Http2_FreeResult(&delivery->m_Result);
    free(delivery->m_Path);
    free(delivery->m_Label);
    delivery->m_Path = 0;
    delivery->m_Label = 0;
}

struct Http2Call
{
    Http2Call()
    : m_Callback(0)
    , m_Delivery(0)
    , m_Progress(0)
    , m_IsCollect(false)
    , m_IsSetupFailed(false)
    {
    }

    dmScript::LuaCallbackInfo* m_Callback;
    const Http2Delivery*       m_Delivery;      // the final result, or
    const Http2Progress*       m_Progress;      // the progress so far
    bool                       m_IsCollect;     // the previous try ran out of memory: collect garbage first
    bool                       m_IsSetupFailed;
};

// The table of the engine's http.request for report_progress
static void PushProgress(lua_State* L, const Http2Progress* progress)
{
    lua_newtable(L);
    lua_pushnumber(L, (lua_Number)progress->m_Sent);
    lua_setfield(L, -2, "bytes_sent");
    lua_pushnumber(L, (lua_Number)progress->m_Received);
    lua_setfield(L, -2, "bytes_received");
    lua_pushnumber(L, (lua_Number)progress->m_Total);
    lua_setfield(L, -2, "bytes_total");
}

// Runs under lua_cpcall. The extension update has no protected call above it:
// a Lua error here, "not enough memory" for a large body above all, would
// reach the panic handler, and the app would exit
static int Http2_CallProtected(lua_State* L)
{
    Http2Call* call = (Http2Call*)lua_touserdata(L, 1);
    lua_pop(L, 1);

    if (call->m_IsCollect)
    {
        lua_gc(L, LUA_GCCOLLECT, 0);
    }

    if (!dmScript::SetupCallback(call->m_Callback))
    {
        call->m_IsSetupFailed = true;
        return 0;
    }

    static const dmhash_t HTTP_RESPONSE = dmHashString64("http_response");
    static const dmhash_t HTTP_REQUEST_PROGRESS = dmHashString64("http_request_progress");

    if (call->m_Progress != 0)
    {
        dmScript::PushHash(L, HTTP_REQUEST_PROGRESS);
        PushProgress(L, call->m_Progress);
    }
    else
    {
        dmScript::PushHash(L, HTTP_RESPONSE);
        PushResponse(L, call->m_Delivery);
    }

    dmScript::PCall(L, 3, 0);
    dmScript::TeardownCallback(call->m_Callback);

    return 0;
}

// Makes the instance saved at index current again, the saved copy stays
static void RestoreInstance(lua_State* L, int index)
{
    lua_pushvalue(L, index);
    dmScript::SetInstance(L);
}

// A body that did not fit into the Lua memory becomes a failure without a
// response, like a broken connection: the game gets its callback and may repeat
static void ToMemoryFailure(Http2Result* result)
{
    char error[80];
    snprintf(error, sizeof(error), "Not enough memory for the response, %llu bytes", (unsigned long long)result->m_BodyLength);

    char* url = result->m_Url;
    bool is_sent = result->m_Sent;

    result->m_Url = 0;
    Http2_FreeResult(result);

    result->m_Url = url;
    result->m_Error = Http2_StrDup(error);
    result->m_ErrorKind = Http2_StrDup("memory");
    result->m_Sent = is_sent;
}

// Shows the progress to the game. Out of memory here only skips it
static void CallProgress(dmScript::LuaCallbackInfo* callback, const Http2Progress* progress)
{
    if (!dmScript::IsCallbackValid(callback))
    {
        return;
    }

    lua_State* L = dmScript::GetCallbackLuaContext(callback);
    int top = lua_gettop(L);

    dmScript::GetInstance(L);

    Http2Call call;
    call.m_Callback = callback;
    call.m_Progress = progress;

    if (lua_cpcall(L, Http2_CallProtected, &call) != 0)
    {
        lua_pop(L, 1);
        RestoreInstance(L, top + 1);
    }

    lua_settop(L, top);
}

static void Http2_OnDelivery(Http2Delivery* delivery, void*)
{
    dmScript::LuaCallbackInfo* callback = delivery->m_Callback;

    if (delivery->m_Label != 0)
    {
        LogDelivery(delivery);
    }

    if (callback == 0)
    {
        FreeDelivery(delivery);
        return;
    }

    // The script that made the request is gone: like http.request, whose
    // response goes to a deleted sender, nothing is called
    if (!dmScript::IsCallbackValid(callback))
    {
        dmScript::DestroyCallback(callback);
        FreeDelivery(delivery);
        return;
    }

    // The last report, 100% as a rule, comes before the result
    if (delivery->m_HasProgress)
    {
        CallProgress(callback, &delivery->m_Progress);
    }

    FinishFile(delivery);

    lua_State* L = dmScript::GetCallbackLuaContext(callback);
    int top = lua_gettop(L);

    // The current script instance: an error between SetupCallback and
    // TeardownCallback would leave the instance of the callback current
    dmScript::GetInstance(L);

    Http2Call call;
    call.m_Callback = callback;
    call.m_Delivery = delivery;

    int error = lua_cpcall(L, Http2_CallProtected, &call);

    if (error == LUA_ERRMEM)
    {
        lua_pop(L, 1);
        RestoreInstance(L, top + 1);
        dmLogError("http2: not enough memory for the response of %s, %llu bytes",
                   delivery->m_Label != 0 ? delivery->m_Label : "a request", (unsigned long long)delivery->m_Result.m_BodyLength);

        ToMemoryFailure(&delivery->m_Result);
        call.m_IsCollect = true;
        call.m_IsSetupFailed = false;
        error = lua_cpcall(L, Http2_CallProtected, &call);
    }

    if (error != 0)
    {
        dmLogError("http2: failed to call the callback: %s", lua_isstring(L, -1) ? lua_tostring(L, -1) : "?");
        lua_pop(L, 1);
        RestoreInstance(L, top + 1);
    }
    else if (call.m_IsSetupFailed)
    {
        dmLogWarning("http2: failed to set up the callback");
    }

    lua_settop(L, top);
    dmScript::DestroyCallback(callback);
    FreeDelivery(delivery);
}

// Used while the lua state is still alive (extension finalize)
static void Http2_OnDiscard(Http2Delivery* delivery, void*)
{
    if (delivery->m_Callback != 0)
    {
        dmScript::DestroyCallback(delivery->m_Callback);
    }

    FreeDelivery(delivery);
}

// Used when the owning lua state is already gone: the callback cannot be
// unregistered anymore, only the payload is released
static void Http2_OnDiscardStale(Http2Delivery* delivery, void*)
{
    FreeDelivery(delivery);
}

// ---------------------------------------------------------------------------
// Extension lifecycle

static const luaL_reg Module_methods[] =
{
    {"request", Http2_Request},
    {"cancel", Http2_Cancel},
    {0, 0}
};

static void LuaInit(lua_State* L, const char* backend)
{
    int top = lua_gettop(L);

    luaL_register(L, MODULE_NAME, Module_methods);

    lua_pushstring(L, backend);
    lua_setfield(L, -2, "backend");

    lua_pop(L, 1);
    assert(top == lua_gettop(L));
}

static ExtensionResult AppInitializeHttp2Ext(ExtensionAppParams* params)
{
    return EXTENSION_RESULT_OK;
}

static ExtensionResult AppFinalizeHttp2Ext(ExtensionAppParams* params)
{
    return EXTENSION_RESULT_OK;
}

static ExtensionResult InitializeHttp2Ext(ExtensionParams* params)
{
    // The queue lives for the whole process, so anything left over from a
    // previous lua state is dropped before it can be flushed into the new one
    Http2_Queue_Destroy(&g_Http2.m_Queue, Http2_OnDiscardStale, 0);
    Http2_Queue_Create(&g_Http2.m_Queue);

    if (g_Http2.m_TempToken == 0)
    {
        g_Http2.m_TempToken = dmTime::GetTime();
    }

    HConfigFile config = params->m_ConfigFile;

    g_Http2.m_DefaultTimeout = ConfigFileGetFloat(config, "network.http_timeout", 0.0f);
    g_Http2.m_IsLog = ConfigFileGetInt(config, "http2.log", 0) != 0;

    Http2Settings settings;
    settings.m_ConnectTimeout = ConfigFileGetInt(config, "http2.connect_timeout", 10);
    settings.m_ReadTimeout = ConfigFileGetInt(config, "http2.read_timeout", 10);
    settings.m_WriteTimeout = ConfigFileGetInt(config, "http2.write_timeout", 10);
    settings.m_MaxIdleConnections = ConfigFileGetInt(config, "http2.max_idle_connections", 5);
    settings.m_KeepAliveDuration = ConfigFileGetInt(config, "http2.keep_alive_duration", 5);
    settings.m_MaxRequestsPerHost = ConfigFileGetInt(config, "http2.max_requests_per_host", 16);
    settings.m_PingInterval = ConfigFileGetInt(config, "http2.ping_interval", 30);

    g_Http2.m_IsNative = Http2Platform_Initialize(config, &settings);

    const char* backend = g_Http2.m_IsNative ? Http2Platform_Name() : "http";

    LuaInit(params->m_L, backend);

    dmLogInfo("Registered %s extension (%s)", MODULE_NAME, backend);

    return EXTENSION_RESULT_OK;
}

static ExtensionResult FinalizeHttp2Ext(ExtensionParams* params)
{
    // Closes the queue and releases every callback that will never be called,
    // while the lua state they belong to is still alive. The calls themselves
    // are canceled afterwards: their results find the queue closed
    Http2_Queue_Destroy(&g_Http2.m_Queue, Http2_OnDiscard, 0);

    if (g_Http2.m_IsNative)
    {
        Http2Platform_CancelAll();
    }

    return EXTENSION_RESULT_OK;
}

// The limit of the whole request is enforced here and not by the platforms: a
// request may wait in the queue of OkHttp or hang in DNS, where its own call
// timeout does not work. No extra threads or timers are needed, and a result
// that comes later finds its id gone
static void ExpireRequests()
{
    dmArray<uint64_t> ids;
    Http2_Queue_MarkExpired(&g_Http2.m_Queue, dmTime::GetMonotonicTime(), ids);

    for (uint32_t i = 0; i != ids.Size(); ++i)
    {
        StopRequest(ids[i]);
    }
}

static void FlushProgress()
{
    dmArray<Http2ProgressDelivery> progress;
    Http2_Queue_TakeProgress(&g_Http2.m_Queue, progress);

    // Callbacks are destroyed by the flush of results only, so a callback that
    // cancels requests does not invalidate the rest of the list
    for (uint32_t i = 0; i != progress.Size(); ++i)
    {
        CallProgress(progress[i].m_Callback, &progress[i].m_Progress);
    }
}

static ExtensionResult OnUpdateHttp2Ext(ExtensionParams* params)
{
    if (g_Http2.m_IsNative)
    {
        ExpireRequests();
        FlushProgress();
    }

    Http2_Queue_Flush(&g_Http2.m_Queue, Http2_OnDelivery, 0);

    return EXTENSION_RESULT_OK;
}

#if defined(HTTP2_ENGINE_EVENTS)
// Window focus gained and lost are what older versions sent as ACTIVATEAPP
// and DEACTIVATEAPP. Every other event, and a payload of another size, is ignored
static void OnEventHttp2Ext(ExtensionParams* params, dmhash_t event_id, const void* data, uint32_t data_size)
{
    if (!g_Http2.m_IsNative || event_id != ENGINE_WINDOW_EVENT || !data || data_size != sizeof(EngineWindowEvent))
    {
        return;
    }

    EngineWindowEventType type = ((const EngineWindowEvent*)data)->m_Type;

    if (type == ENGINE_WINDOW_EVENT_FOCUS_GAINED)
    {
        Http2Platform_OnActivate(true);
    }
    else if (type == ENGINE_WINDOW_EVENT_FOCUS_LOST)
    {
        Http2Platform_OnActivate(false);
    }
}

// Called before AppInitialize on every engine start, sys.reboot included
static ExtensionResult RegisterHttp2Ext(HExtension extension)
{
    ExtensionSetAppInitializeFn(extension, AppInitializeHttp2Ext);
    ExtensionSetAppFinalizeFn(extension, AppFinalizeHttp2Ext);
    ExtensionSetInitializeFn(extension, InitializeHttp2Ext);
    ExtensionSetFinalizeFn(extension, FinalizeHttp2Ext);
    ExtensionSetUpdateFn(extension, OnUpdateHttp2Ext);
    ExtensionSetEventFn(extension, OnEventHttp2Ext);

    return EXTENSION_RESULT_OK;
}

DM_DECLARE_EXTENSION(Http2Ext, RegisterHttp2Ext, 0)
#else
static void OnEventHttp2Ext(ExtensionParams* params, const ExtensionEvent* event)
{
    if (!g_Http2.m_IsNative)
    {
        return;
    }

    if (event->m_Event == EXTENSION_EVENT_ID_ACTIVATEAPP)
    {
        Http2Platform_OnActivate(true);
    }
    else if (event->m_Event == EXTENSION_EVENT_ID_DEACTIVATEAPP)
    {
        Http2Platform_OnActivate(false);
    }
}

DM_DECLARE_EXTENSION(Http2Ext, LIB_NAME, AppInitializeHttp2Ext, AppFinalizeHttp2Ext, InitializeHttp2Ext, OnUpdateHttp2Ext, OnEventHttp2Ext, FinalizeHttp2Ext)
#endif
