// Desktop test of the shared C++ layer: http2.cpp + http2_queue.cpp run on plain
// Lua 5.1 with a stub dmsdk and a recording platform. The test cases are in
// test.lua; this file is the glue they drive through the global `test` table.

#include <dmsdk/sdk.h>
#if defined(DM_DECLARE_EXTENSION_3)
#include <dmsdk/engine/engine_event.h>
#endif

#include <stdarg.h>

#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "http2_platform.h"

// ---- stub dmsdk implementation

static std::string g_Logs;
static std::mutex  g_LogMutex;

void TestLog(const char* level, const char* format, ...)
{
    char buffer[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    std::lock_guard<std::mutex> lock(g_LogMutex);
    g_Logs += std::string(level) + ": " + buffer + "\n";
}

namespace dmTime { std::atomic<uint64_t> g_Offset(0); }

struct ConfigFile
{
    std::map<std::string, std::string> m_Values;
};

int32_t ConfigFileGetInt(HConfigFile config, const char* key, int32_t default_value)
{
    std::map<std::string, std::string>::iterator it = config->m_Values.find(key);
    return it != config->m_Values.end() ? atoi(it->second.c_str()) : default_value;
}

float ConfigFileGetFloat(HConfigFile config, const char* key, float default_value)
{
    std::map<std::string, std::string>::iterator it = config->m_Values.find(key);
    return it != config->m_Values.end() ? (float)atof(it->second.c_str()) : default_value;
}

namespace dmScript
{
    std::atomic<int> g_LiveCallbacks(0);
    static std::set<LuaCallbackInfo*> g_Callbacks;
    static int g_SelfRef = LUA_NOREF;

    LuaCallbackInfo* CreateCallback(lua_State* L, int index)
    {
        if (g_SelfRef == LUA_NOREF)
        {
            lua_newtable(L);
            lua_pushstring(L, "self");
            lua_setfield(L, -2, "name");
            g_SelfRef = luaL_ref(L, LUA_REGISTRYINDEX);
        }

        LuaCallbackInfo* callback = new LuaCallbackInfo;
        callback->m_L = L;
        lua_pushvalue(L, index);
        callback->m_FunctionRef = luaL_ref(L, LUA_REGISTRYINDEX);
        callback->m_SelfRef = g_SelfRef;
        callback->m_IsValid = true;

        g_Callbacks.insert(callback);
        ++g_LiveCallbacks;

        return callback;
    }

    bool IsCallbackValid(LuaCallbackInfo* callback)
    {
        return g_Callbacks.count(callback) != 0 && callback->m_IsValid;
    }

    lua_State* GetCallbackLuaContext(LuaCallbackInfo* callback)
    {
        return callback->m_L;
    }

    // The current script instance. main sets it to false, so the key exists and
    // switching it never allocates
    void GetInstance(lua_State* L)
    {
        lua_getfield(L, LUA_REGISTRYINDEX, "test_instance");
    }

    void SetInstance(lua_State* L)
    {
        lua_setfield(L, LUA_REGISTRYINDEX, "test_instance");
    }

    // Like the engine: leaves the old instance and the context (nil here) under
    // the function and self, and makes self the current instance
    bool SetupCallback(LuaCallbackInfo* callback)
    {
        lua_State* L = callback->m_L;
        GetInstance(L);
        lua_pushnil(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, callback->m_FunctionRef);
        lua_rawgeti(L, LUA_REGISTRYINDEX, callback->m_SelfRef);
        lua_pushvalue(L, -1);
        SetInstance(L);
        return true;
    }

    void TeardownCallback(LuaCallbackInfo* callback)
    {
        lua_pop(callback->m_L, 1);
        SetInstance(callback->m_L);
    }

    void DestroyCallback(LuaCallbackInfo* callback)
    {
        assert(g_Callbacks.count(callback) == 1 && "callback destroyed twice or never created");
        g_Callbacks.erase(callback);
        luaL_unref(callback->m_L, LUA_REGISTRYINDEX, callback->m_FunctionRef);
        delete callback;
        --g_LiveCallbacks;
    }

    void PushHash(lua_State* L, dmhash_t hash)
    {
        lua_pushnumber(L, (lua_Number)(hash & 0xffffffff));
    }

    int PCall(lua_State* L, int nargs, int nresult)
    {
        int result = lua_pcall(L, nargs, nresult, 0);

        if (result != 0)
        {
            TestLog("ERROR", "callback failed: %s", lua_tostring(L, -1));
            lua_pop(L, 1);
        }

        return result;
    }

    void InvalidateAll()
    {
        for (std::set<LuaCallbackInfo*>::iterator it = g_Callbacks.begin(); it != g_Callbacks.end(); ++it)
        {
            (*it)->m_IsValid = false;
        }
    }
}

// ---- recording platform

struct RecordedRequest
{
    uint64_t    m_Id;
    std::string m_Url;
    std::string m_Method;
    std::string m_Headers;
    std::string m_Body;
    uint32_t    m_TimeoutMs;
    std::string m_TempPath;
    uint64_t    m_MaxResponseSize;
    bool        m_IsProgress;
};

static std::vector<RecordedRequest> g_Requests;
static bool g_PlatformAvailable = true;
static int  g_PlatformInitCount = 0;
static int  g_CancelAllCount = 0;
static std::vector<bool> g_ActivateEvents;
static std::vector<uint64_t> g_Canceled;
static Http2CancelResult g_CancelResult = HTTP2_CANCEL_SENT;
static bool g_CancelDelivers = false;

bool Http2Platform_Initialize(HConfigFile config, const Http2Settings* settings)
{
    ++g_PlatformInitCount;
    return g_PlatformAvailable;
}

void Http2Platform_Request(const Http2PlatformRequest* request)
{
    RecordedRequest r;
    r.m_Id = request->m_Id;
    r.m_Url.assign(request->m_Url, request->m_UrlLength);
    r.m_Method.assign(request->m_Method, request->m_MethodLength);
    if (request->m_Headers)
        r.m_Headers.assign(request->m_Headers, request->m_HeadersLength);
    if (request->m_Body)
        r.m_Body.assign(request->m_Body, request->m_BodyLength);
    r.m_TimeoutMs = request->m_TimeoutMs;
    r.m_TempPath = request->m_TempPath ? request->m_TempPath : "";
    r.m_MaxResponseSize = request->m_MaxResponseSize;
    r.m_IsProgress = request->m_IsProgress;
    g_Requests.push_back(r);

    // A request the platform cannot build is reported re-entrantly, like
    // Http2.request does on Android
    if (r.m_Url == "bad://reentrant")
    {
        Http2Result result;
        result.m_Error = Http2_StrDup("Invalid url");
        result.m_ErrorKind = Http2_StrDup("invalid_request");
        Http2_DeliverResult(request->m_Id, &result);
    }
}

// test.on_cancel(mode, is_delivering): what the platform answers. A delivering
// platform reports the cancelation itself first, like the OkHttp thread that
// wins the race against the main thread
Http2CancelResult Http2Platform_Cancel(uint64_t id)
{
    g_Canceled.push_back(id);

    if (g_CancelDelivers)
    {
        Http2Result result;
        result.m_Error = Http2_StrDup("Canceled");
        result.m_ErrorKind = Http2_StrDup("canceled");
        result.m_Sent = g_CancelResult != HTTP2_CANCEL_NOT_SENT;
        Http2_DeliverResult(id, &result);
    }

    return g_CancelResult;
}

void Http2Platform_CancelAll()
{
    ++g_CancelAllCount;
}

void Http2Platform_OnActivate(bool is_active)
{
    g_ActivateEvents.push_back(is_active);
}

const char* Http2Platform_Name()
{
    return "test";
}

// ---- lua glue

static lua_State*    g_L = 0;
static ConfigFile    g_Config;
static ExtensionParams g_Params;

#if defined(DM_DECLARE_EXTENSION_3)
static TestExtension g_TestExtension;
#endif

static char* CopyField(lua_State* L, int table, const char* name, uint64_t* length)
{
    lua_getfield(L, table, name);
    char* copy = 0;

    if (lua_isstring(L, -1))
    {
        size_t size = 0;
        const char* text = lua_tolstring(L, -1, &size);
        copy = (char*)malloc(size + 1);
        memcpy(copy, text, size);
        copy[size] = '\0';

        if (length)
            *length = size;
    }

    lua_pop(L, 1);
    return copy;
}

// Builds a result from a lua table: status, body, headers (array of {name, value}),
// url, error, error_kind, sent, protocol
static Http2Result ResultFromTable(lua_State* L, int table)
{
    Http2Result result;

    lua_getfield(L, table, "status");
    result.m_Status = (int32_t)lua_tointeger(L, -1);
    lua_pop(L, 1);

    result.m_Body = CopyField(L, table, "body", &result.m_BodyLength);
    result.m_Url = CopyField(L, table, "url", 0);
    result.m_TempPath = CopyField(L, table, "temp_path", 0);
    result.m_Error = CopyField(L, table, "error", 0);
    result.m_ErrorKind = CopyField(L, table, "error_kind", 0);
    result.m_Protocol = CopyField(L, table, "protocol", 0);

    lua_getfield(L, table, "sent");
    result.m_Sent = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);

    lua_getfield(L, table, "headers");
    if (lua_istable(L, -1))
    {
        std::string blob;
        int count = (int)lua_objlen(L, -1);

        for (int i = 1; i <= count; ++i)
        {
            lua_rawgeti(L, -1, i);
            lua_rawgeti(L, -1, 1);
            lua_rawgeti(L, -2, 2);
            blob += lua_tostring(L, -2);
            blob.push_back('\0');
            blob += lua_tostring(L, -1);
            blob.push_back('\0');
            lua_pop(L, 3);
        }

        result.m_Headers = (char*)malloc(blob.size() + 1);
        memcpy(result.m_Headers, blob.data(), blob.size());
        result.m_HeadersLength = (uint32_t)blob.size();
    }
    lua_pop(L, 1);

    return result;
}

static int Test_Initialize(lua_State* L)
{
    g_PlatformAvailable = lua_toboolean(L, 1) != 0;
    g_Config.m_Values.clear();

    if (lua_istable(L, 2))
    {
        lua_pushnil(L);
        while (lua_next(L, 2))
        {
            lua_pushvalue(L, -2);
            g_Config.m_Values[lua_tostring(L, -1)] = lua_tostring(L, -2);
            lua_pop(L, 2);
        }
    }

#if defined(DM_DECLARE_EXTENSION_3)
    // A starting engine registers the extension first, sys.reboot included
    g_TestExtension = TestExtension();

    if (g_TestExtensionDesc.m_Register(&g_TestExtension) != EXTENSION_RESULT_OK)
        return luaL_error(L, "register failed");

    if (!g_TestExtension.m_Initialize || !g_TestExtension.m_Finalize || !g_TestExtension.m_Update || !g_TestExtension.m_OnEvent)
        return luaL_error(L, "register left a callback unset");
#endif

    g_TestExtension.m_Initialize(&g_Params);
    return 0;
}

static int Test_Finalize(lua_State* L)
{
    g_TestExtension.m_Finalize(&g_Params);

#if defined(DM_DECLARE_EXTENSION_3)
    if (g_TestExtensionDesc.m_Unregister)
        g_TestExtensionDesc.m_Unregister(&g_TestExtension);
#endif
    return 0;
}

static int Test_Update(lua_State* L)
{
    g_TestExtension.m_Update(&g_Params);
    return 0;
}

// Lua allocations that grow a block above the limit fail, like a device out of
// memory. 0 is no limit
static size_t g_AllocLimit = 0;

static void* TestAlloc(void*, void* ptr, size_t old_size, size_t new_size)
{
    if (new_size == 0)
    {
        free(ptr);
        return 0;
    }

    if (g_AllocLimit != 0 && new_size > old_size && new_size > g_AllocLimit)
    {
        return 0;
    }

    return realloc(ptr, new_size);
}

// test.update_limited(limit): update with the Lua memory limited. The call must
// not raise: the engine runs the extension update outside any protected call
static int Test_UpdateLimited(lua_State* L)
{
    size_t limit = (size_t)luaL_checkinteger(L, 1);
    g_AllocLimit = limit;
    g_TestExtension.m_Update(&g_Params);
    g_AllocLimit = 0;
    return 0;
}

static int Test_Advance(lua_State* L)
{
    dmTime::g_Offset += (uint64_t)(luaL_checknumber(L, 1) * 1000.0);
    return 0;
}

static int Test_OnCancel(lua_State* L)
{
    const char* mode = luaL_checkstring(L, 1);
    g_CancelResult = strcmp(mode, "not_sent") == 0 ? HTTP2_CANCEL_NOT_SENT
        : strcmp(mode, "pending") == 0 ? HTTP2_CANCEL_PENDING : HTTP2_CANCEL_SENT;
    g_CancelDelivers = lua_toboolean(L, 2) != 0;
    return 0;
}

// Ids passed to the platform cancel since the last call
static int Test_Canceled(lua_State* L)
{
    lua_newtable(L);
    for (size_t i = 0; i < g_Canceled.size(); ++i)
    {
        lua_pushnumber(L, (lua_Number)g_Canceled[i]);
        lua_rawseti(L, -2, (int)i + 1);
    }
    g_Canceled.clear();
    return 1;
}

static int Test_Instance(lua_State* L)
{
    dmScript::GetInstance(L);
    return 1;
}

// test.event(name): what the engine sends on "activate", "deactivate",
// "minimize", "restore", "resize", "started" and "deleting". Defold 1.14.2 sends
// a generic event; "custom" is an event of another extension with a window
// payload, "truncated" and "empty" a window event of another size and without
// data. 1.12.4-1.14.1 (HTTP2_TEST_LEGACY) sent none of these four
static int Test_Event(lua_State* L)
{
    const char* name = luaL_checkstring(L, 1);

#if defined(DM_DECLARE_EXTENSION_3)
    if (strcmp(name, "started") == 0 || strcmp(name, "deleting") == 0)
    {
        EngineStateEvent state;
        state.m_State = strcmp(name, "started") == 0 ? ENGINE_STATE_INITIALIZED : ENGINE_STATE_DELETE_BEGIN;
        g_TestExtension.m_OnEvent(&g_Params, ENGINE_STATE_EVENT, &state, sizeof(state));
        return 0;
    }

    EngineWindowEvent event = EngineWindowEvent();
    dmhash_t event_id = ENGINE_WINDOW_EVENT;
    const void* data = &event;
    uint32_t data_size = sizeof(event);

    if (strcmp(name, "activate") == 0)
        event.m_Type = ENGINE_WINDOW_EVENT_FOCUS_GAINED;
    else if (strcmp(name, "deactivate") == 0)
        event.m_Type = ENGINE_WINDOW_EVENT_FOCUS_LOST;
    else if (strcmp(name, "minimize") == 0)
        event.m_Type = ENGINE_WINDOW_EVENT_MINIMIZED;
    else if (strcmp(name, "restore") == 0)
        event.m_Type = ENGINE_WINDOW_EVENT_RESTORED;
    else if (strcmp(name, "resize") == 0)
    {
        event.m_Type = ENGINE_WINDOW_EVENT_RESIZED;
        event.m_Data.m_Resized.m_Width = 1080;
        event.m_Data.m_Resized.m_Height = 1920;
    }
    else if (strcmp(name, "custom") == 0)
    {
        event.m_Type = ENGINE_WINDOW_EVENT_FOCUS_LOST;
        event_id = dmHashString64("http2_test_custom");
    }
    else if (strcmp(name, "truncated") == 0)
    {
        event.m_Type = ENGINE_WINDOW_EVENT_FOCUS_LOST;
        data_size = sizeof(event) - 1;
    }
    else if (strcmp(name, "empty") == 0)
    {
        data = 0;
        data_size = 0;
    }
    else
        return luaL_error(L, "unknown event %s", name);

    g_TestExtension.m_OnEvent(&g_Params, event_id, data, data_size);
#else
    ExtensionEvent event;

    if (strcmp(name, "activate") == 0)
        event.m_Event = EXTENSION_EVENT_ID_ACTIVATEAPP;
    else if (strcmp(name, "deactivate") == 0)
        event.m_Event = EXTENSION_EVENT_ID_DEACTIVATEAPP;
    else if (strcmp(name, "minimize") == 0)
        event.m_Event = EXTENSION_EVENT_ID_ICONIFYAPP;
    else if (strcmp(name, "restore") == 0)
        event.m_Event = EXTENSION_EVENT_ID_DEICONIFYAPP;
    else if (strcmp(name, "started") == 0)
        event.m_Event = EXTENSION_EVENT_ID_ENGINE_INITIALIZED;
    else if (strcmp(name, "deleting") == 0)
        event.m_Event = EXTENSION_EVENT_ID_ENGINE_DELETE;
    else if (strcmp(name, "resize") == 0 || strcmp(name, "custom") == 0 || strcmp(name, "truncated") == 0
             || strcmp(name, "empty") == 0)
        return 0;
    else
        return luaL_error(L, "unknown event %s", name);

    g_TestExtension.m_OnEvent(&g_Params, &event);
#endif
    return 0;
}

static int Test_Requests(lua_State* L)
{
    lua_newtable(L);

    for (size_t i = 0; i < g_Requests.size(); ++i)
    {
        const RecordedRequest& r = g_Requests[i];
        lua_newtable(L);
        lua_pushnumber(L, (lua_Number)r.m_Id);
        lua_setfield(L, -2, "id");
        lua_pushlstring(L, r.m_Url.data(), r.m_Url.size());
        lua_setfield(L, -2, "url");
        lua_pushlstring(L, r.m_Method.data(), r.m_Method.size());
        lua_setfield(L, -2, "method");
        lua_pushlstring(L, r.m_Body.data(), r.m_Body.size());
        lua_setfield(L, -2, "body");
        lua_pushnumber(L, r.m_TimeoutMs);
        lua_setfield(L, -2, "timeout_ms");
        lua_pushstring(L, r.m_TempPath.c_str());
        lua_setfield(L, -2, "temp_path");
        lua_pushnumber(L, (lua_Number)r.m_MaxResponseSize);
        lua_setfield(L, -2, "max_response_size");
        lua_pushboolean(L, r.m_IsProgress);
        lua_setfield(L, -2, "is_progress");

        lua_newtable(L);
        size_t offset = 0;
        while (offset < r.m_Headers.size())
        {
            std::string name(r.m_Headers.c_str() + offset);
            offset += name.size() + 1;
            std::string value(r.m_Headers.c_str() + offset);
            offset += value.size() + 1;
            lua_pushstring(L, value.c_str());
            lua_setfield(L, -2, name.c_str());
        }
        lua_setfield(L, -2, "headers");

        lua_rawseti(L, -2, (int)i + 1);
    }

    g_Requests.clear();
    return 1;
}

static int Test_Deliver(lua_State* L)
{
    uint64_t id = (uint64_t)luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    Http2Result result = ResultFromTable(L, 2);

    if (lua_toboolean(L, 3))
    {
        std::thread thread([id, result]() mutable { Http2_DeliverResult(id, &result); });
        thread.join();
    }
    else
    {
        Http2_DeliverResult(id, &result);
    }

    return 0;
}

// test.progress(id, sent, received, total), from another thread
static int Test_Progress(lua_State* L)
{
    uint64_t id = (uint64_t)luaL_checknumber(L, 1);
    Http2Progress progress;
    progress.m_Sent = (int64_t)luaL_checknumber(L, 2);
    progress.m_Received = (int64_t)luaL_checknumber(L, 3);
    progress.m_Total = (int64_t)luaL_checknumber(L, 4);

    std::thread thread([id, progress]() { Http2_ReportProgress(id, &progress); });
    thread.join();

    return 0;
}

// Delivers a result for every id from several threads at once
static int Test_Stress(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    int thread_count = (int)luaL_checkinteger(L, 2);
    std::vector<uint64_t> ids;

    for (int i = 1; i <= (int)lua_objlen(L, 1); ++i)
    {
        lua_rawgeti(L, 1, i);
        ids.push_back((uint64_t)lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    std::atomic<int> finished(0);
    std::vector<std::thread> threads;

    for (int t = 0; t < thread_count; ++t)
    {
        threads.push_back(std::thread([t, thread_count, &ids, &finished]() {
            for (size_t i = t; i < ids.size(); i += thread_count)
            {
                Http2Progress progress = { 0, 1, 2 };
                Http2_ReportProgress(ids[i], &progress);
                Http2Result result;
                result.m_Status = 200;
                result.m_Body = Http2_StrDup("ok");
                result.m_BodyLength = 2;
                result.m_Sent = true;
                Http2_DeliverResult(ids[i], &result);
                // Every id twice: the second delivery must be dropped
                Http2Result duplicate;
                duplicate.m_Status = 500;
                Http2_DeliverResult(ids[i], &duplicate);
            }
            ++finished;
        }));
    }

    // The main thread keeps flushing while the network threads deliver
    while (finished < thread_count)
    {
        g_TestExtension.m_Update(&g_Params);
    }

    for (size_t i = 0; i < threads.size(); ++i)
    {
        threads[i].join();
    }

    g_TestExtension.m_Update(&g_Params);
    return 0;
}

static int Test_LiveCallbacks(lua_State* L)
{
    lua_pushinteger(L, dmScript::g_LiveCallbacks);
    return 1;
}

static int Test_InvalidateAll(lua_State* L)
{
    dmScript::InvalidateAll();
    return 0;
}

static int Test_Counters(lua_State* L)
{
    lua_newtable(L);
    lua_pushinteger(L, g_CancelAllCount);
    lua_setfield(L, -2, "cancel_all");
    lua_pushinteger(L, g_PlatformInitCount);
    lua_setfield(L, -2, "platform_init");
    lua_newtable(L);
    for (size_t i = 0; i < g_ActivateEvents.size(); ++i)
    {
        lua_pushboolean(L, g_ActivateEvents[i]);
        lua_rawseti(L, -2, (int)i + 1);
    }
    lua_setfield(L, -2, "activate");
    return 1;
}

static int Test_Logs(lua_State* L)
{
    std::lock_guard<std::mutex> lock(g_LogMutex);
    lua_pushstring(L, g_Logs.c_str());
    g_Logs.clear();
    return 1;
}

static const luaL_Reg TEST_FUNCTIONS[] = {
    {"initialize", Test_Initialize},
    {"finalize", Test_Finalize},
    {"update", Test_Update},
    {"update_limited", Test_UpdateLimited},
    {"instance", Test_Instance},
    {"advance", Test_Advance},
    {"on_cancel", Test_OnCancel},
    {"canceled", Test_Canceled},
    {"event", Test_Event},
    {"requests", Test_Requests},
    {"deliver", Test_Deliver},
    {"progress", Test_Progress},
    {"stress", Test_Stress},
    {"live_callbacks", Test_LiveCallbacks},
    {"invalidate_all", Test_InvalidateAll},
    {"counters", Test_Counters},
    {"logs", Test_Logs},
    {0, 0}
};

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "usage: %s test.lua\n", argv[0]);
        return 2;
    }

    g_L = lua_newstate(TestAlloc, 0);
    luaL_openlibs(g_L);
    lua_pushboolean(g_L, 0);
    dmScript::SetInstance(g_L);
    luaL_register(g_L, "test", TEST_FUNCTIONS);
    lua_pop(g_L, 1);

    g_Params.m_ConfigFile = &g_Config;
    g_Params.m_ResourceFactory = 0;
    g_Params.m_L = g_L;

    int result = luaL_dofile(g_L, argv[1]);

    if (result != 0)
    {
        fprintf(stderr, "%s\n", lua_tostring(g_L, -1));
        fprintf(stderr, "--- extension log\n%s", g_Logs.c_str());
    }

    lua_close(g_L);

    return result == 0 ? 0 : 1;
}
