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
    : m_DefaultTimeout(0.0f)
    , m_IsNative(false)
    , m_IsLog(false)
    {
    }

    Http2Queue m_Queue;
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

// ---------------------------------------------------------------------------
// http2.request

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

    lua_getfield(L, 6, "report_progress");
    bool is_progress = lua_toboolean(L, -1);
    lua_pop(L, 1);

    lua_getfield(L, 6, "proxy");
    bool is_proxy = !lua_isnil(L, -1);
    lua_pop(L, 1);

    return is_progress || is_proxy;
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

    Http2Platform_Request(&request);

    return 0;
}

// ---------------------------------------------------------------------------
// Delivery on the main thread

// Same as the engine: the file is written only for status 200, through a
// temporary file, so a failed download never leaves half a file behind
static bool WriteResponseFile(const char* path, const char* data, uint32_t length)
{
    size_t tmp_size = strlen(path) + sizeof("._httptmp");
    char* tmp = (char*)malloc(tmp_size);

    if (tmp == 0)
    {
        return false;
    }

    snprintf(tmp, tmp_size, "%s._httptmp", path);

    FILE* file = fopen(tmp, "wb");
    bool is_ok = file != 0;

    if (is_ok)
    {
        is_ok = length == 0 || fwrite(data, 1, length, file) == length;
        is_ok = (fclose(file) == 0) && is_ok;
    }

    if (is_ok)
    {
        is_ok = rename(tmp, path) == 0;
    }

    if (!is_ok)
    {
        dmLogError("Failed to write the http2 response to '%s'", path);
        remove(tmp);
    }

    free(tmp);

    return is_ok;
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
        if (result->m_Status == 200 && !WriteResponseFile(delivery->m_Path, result->m_Body, result->m_BodyLength))
        {
            lua_pushliteral(L, "Failed to write to temp file");
            lua_setfield(L, -2, "error");
            lua_pushliteral(L, "file");
            lua_setfield(L, -2, "error_kind");
        }

        lua_pushstring(L, delivery->m_Path);
        lua_setfield(L, -2, "path");
    }
    else
    {
        lua_pushlstring(L, result->m_Body != 0 ? result->m_Body : "", result->m_BodyLength);
        lua_setfield(L, -2, "response");
    }

    if (result->m_Url != 0)
    {
        lua_pushstring(L, result->m_Url);
        lua_setfield(L, -2, "url");
    }

    // Like the engine: the range comes from Content-Range, otherwise the
    // document is the whole body
    int range_start = 0;
    int range_end = 0;
    int document_size = 0;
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
            has_range = sscanf(value, "bytes %d-%d/%d", &range_start, &range_end, &document_size) == 3;
        }
    }

    lua_setfield(L, -2, "headers");

    if (!has_range && result->m_Status != 0)
    {
        document_size = (int)result->m_BodyLength;
        range_start = 0;
        range_end = document_size > 0 ? document_size - 1 : 0;
    }

    lua_pushinteger(L, range_start);
    lua_setfield(L, -2, "range_start");
    lua_pushinteger(L, range_end);
    lua_setfield(L, -2, "range_end");
    lua_pushinteger(L, document_size);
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

    dmLogInfo("%s -> %d %s %.0f ms, %u bytes", delivery->m_Label, result->m_Status,
              detail != 0 ? detail : "", ms, result->m_BodyLength);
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
    , m_IsCollect(false)
    , m_IsSetupFailed(false)
    {
    }

    dmScript::LuaCallbackInfo* m_Callback;
    const Http2Delivery*       m_Delivery;
    bool                       m_IsCollect;     // the previous try ran out of memory: collect garbage first
    bool                       m_IsSetupFailed;
};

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

    dmScript::PushHash(L, HTTP_RESPONSE);
    PushResponse(L, call->m_Delivery);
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
    snprintf(error, sizeof(error), "Not enough memory for the response, %u bytes", result->m_BodyLength);

    char* url = result->m_Url;
    bool is_sent = result->m_Sent;

    result->m_Url = 0;
    Http2_FreeResult(result);

    result->m_Url = url;
    result->m_Error = Http2_StrDup(error);
    result->m_ErrorKind = Http2_StrDup("memory");
    result->m_Sent = is_sent;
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
        dmLogError("http2: not enough memory for the response of %s, %u bytes",
                   delivery->m_Label != 0 ? delivery->m_Label : "a request", delivery->m_Result.m_BodyLength);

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
        Http2CancelResult canceled = Http2Platform_Cancel(ids[i]);

        if (canceled == HTTP2_CANCEL_PENDING)
        {
            continue;
        }

        // Becomes the failure the request was marked with
        Http2Result result;
        result.m_Sent = canceled == HTTP2_CANCEL_SENT;
        Http2_DeliverResult(ids[i], &result);
    }
}

static ExtensionResult OnUpdateHttp2Ext(ExtensionParams* params)
{
    if (g_Http2.m_IsNative)
    {
        ExpireRequests();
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
