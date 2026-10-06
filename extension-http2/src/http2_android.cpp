#if defined(DM_PLATFORM_ANDROID)

#define LIB_NAME "Http2"
#define MODULE_NAME "http2"

#include <dmsdk/sdk.h>
#include <dmsdk/dlib/android.h>

#include "http2_private.h"

struct Http2
{
    Http2()
    : m_Http2(0)
    , m_HttpRequest(0)
    {
    }

    jobject m_Http2;

    jmethodID m_HttpRequest;

    Http2CommandQueue m_CommandQueue;
};

static Http2 g_Http2;

// Returns true if a java exception was pending. It is always cleared: any
// following jni call with a pending exception aborts the process
static bool CheckJavaException(JNIEnv* env)
{
    if (!env->ExceptionCheck())
    {
        return false;
    }

    env->ExceptionDescribe();
    env->ExceptionClear();

    return true;
}

static jobject LuaTableToHashMap(JNIEnv* env, lua_State* L, int index)
{
    jclass hashMapClass = env->FindClass("java/util/HashMap");
    jmethodID hashMapInit = env->GetMethodID(hashMapClass, "<init>", "()V");
    jobject hashMap = env->NewObject(hashMapClass, hashMapInit);

    jmethodID putMethod = env->GetMethodID(hashMapClass, "put",
        "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");

    env->DeleteLocalRef(hashMapClass);

    lua_pushnil(L);

    while (lua_next(L, index) != 0) {
        // lua_tostring must never be called on the key: converting a number key in
        // place breaks the lua_next traversal. Non string keys are skipped.
        // lua_tostring returns NULL for non-string/non-number values
        if (lua_type(L, -2) == LUA_TSTRING) {
            const char* key = lua_tostring(L, -2);
            const char* value = lua_tostring(L, -1);

            if (value != NULL) {
                jstring jkey = env->NewStringUTF(key);
                jstring jvalue = env->NewStringUTF(value);

                env->CallObjectMethod(hashMap, putMethod, jkey, jvalue);

                if (jkey) env->DeleteLocalRef(jkey);
                if (jvalue) env->DeleteLocalRef(jvalue);
            }
        }

        lua_pop(L, 1);
    }

    return hashMap;
}

static const char* SafeString(void* str)
{
    return str != 0 ? (const char*)str : "";
}

static char* CopyJavaString(JNIEnv* env, jstring str)
{
    if (str == 0)
    {
        return strdup("");
    }

    const char* c_str = env->GetStringUTFChars(str, 0);

    if (c_str == 0)
    {
        CheckJavaException(env);
        return strdup("");
    }

    char* result = strdup(c_str);
    env->ReleaseStringUTFChars(str, c_str);

    return result;
}

static void FreeCommandData(Http2Command* cmd)
{
    if (cmd->m_Data) {
        free(cmd->m_Data);
    }

    if (cmd->m_Url) {
        free(cmd->m_Url);
    }

    if (cmd->m_Headers) {
        free(cmd->m_Headers);
    }

    if (cmd->m_Response) {
        free(cmd->m_Response);
    }

    if (cmd->m_Error) {
        free(cmd->m_Error);
    }
}

static void DeleteRequestRefs(JNIEnv* env, jstring jurl, jstring jmethod, jobject jheaders, jstring jbody)
{
    if (jurl) env->DeleteLocalRef(jurl);
    if (jmethod) env->DeleteLocalRef(jmethod);
    if (jheaders) env->DeleteLocalRef(jheaders);
    if (jbody) env->DeleteLocalRef(jbody);
}

// Reports a failure the same way a connection failure does (status 0 + error), so
// the lua side gets its callback instead of waiting for a result that never comes
static void PushErrorResult(uint64_t request_id, const char* url, const char* error)
{
    Http2Command cmd;

    cmd.m_Command = HTTP2_REQUEST_RESULT;
    cmd.m_Url = strdup(url);
    cmd.m_Headers = strdup("");
    cmd.m_Response = strdup("");
    cmd.m_Error = strdup(error);

    if (!Http2_Queue_PushResult(&g_Http2.m_CommandQueue, request_id, &cmd))
    {
        FreeCommandData(&cmd);
    }
}

static int Http2_Request(lua_State* L)
{
    DM_LUA_STACK_CHECK(L, 0);

    int top = lua_gettop(L);

    if (top < 3) {
        luaL_error(L, "request(url, method, callback, [headers], [body]) expected 3-5 arguments");
        return 0;
    }

    // URL
    if (lua_type(L, 1) != LUA_TSTRING) {
        return luaL_error(L, "Expected string for url, got %s", luaL_typename(L, 1));
    }

    // Method
    if (lua_type(L, 2) != LUA_TSTRING) {
        return luaL_error(L, "Expected string for method, got %s", luaL_typename(L, 2));
    }

    // Callback
    if (lua_type(L, 3) != LUA_TFUNCTION) {
        return luaL_error(L, "Expected function for callback, got %s", luaL_typename(L, 3));
    }

    if (g_Http2.m_Http2 == 0)
    {
        return luaL_error(L, "The http2 extension is not initialized");
    }

    dmAndroid::ThreadAttacher threadAttacher;
    JNIEnv* env = threadAttacher.GetEnv();

    const char* url = luaL_checkstring(L, 1);
    const char* method = luaL_checkstring(L, 2);

    jstring jurl = env->NewStringUTF(url);
    jstring jmethod = env->NewStringUTF(method);

    // Headers (optional)
    jobject jheaders = NULL;

    if (top >= 4 && !lua_isnil(L, 4) && lua_istable(L, 4)) {
        jheaders = LuaTableToHashMap(env, L, 4);
    }

    // Body (optional)
    jstring jbody = NULL;

    if (top >= 5 && !lua_isnil(L, 5) && lua_isstring(L, 5)) {
        jbody = env->NewStringUTF(luaL_checkstring(L, 5));
    }

    // The arguments are converted before the callback is created, so a failure
    // here needs no cleanup besides the local refs
    if (CheckJavaException(env) || jurl == 0 || jmethod == 0)
    {
        DeleteRequestRefs(env, jurl, jmethod, jheaders, jbody);

        return luaL_error(L, "Failed to convert the request arguments");
    }

    // Callback. The queue owns it and java only gets an id, so a duplicated or a
    // late result can never reach a freed callback
    dmScript::LuaCallbackInfo* callback = dmScript::CreateCallback(L, 3);
    uint64_t request_id = Http2_Queue_AddRequest(&g_Http2.m_CommandQueue, callback);

    if (request_id == 0)
    {
        dmScript::DestroyCallback(callback);
        DeleteRequestRefs(env, jurl, jmethod, jheaders, jbody);

        dmLogWarning("The http2 queue is closed, the request was not sent: %s", url);

        return 0;
    }

    // Call native request
    env->CallVoidMethod(g_Http2.m_Http2, g_Http2.m_HttpRequest, jurl, jmethod, jheaders, jbody, (jlong)request_id);

    if (CheckJavaException(env))
    {
        dmLogError("Failed to send the request: %s", url);
        PushErrorResult(request_id, url, "Failed to send the request");
    }

    DeleteRequestRefs(env, jurl, jmethod, jheaders, jbody);

    return 0;
}

#ifdef __cplusplus
extern "C" {
#endif

JNIEXPORT void JNICALL Java_com_maningame_http2_Http2_RequestCallback(JNIEnv* env, jclass, jstring url, jstring headers, jstring body, jint code, jstring error, jlong requestId)
{
    Http2Command cmd;

    cmd.m_Command = HTTP2_REQUEST_RESULT;
    cmd.m_ResponseCode = code;
    cmd.m_Url = CopyJavaString(env, url);
    cmd.m_Headers = CopyJavaString(env, headers);
    cmd.m_Response = CopyJavaString(env, body);
    cmd.m_Error = CopyJavaString(env, error);

    // The queue resolves the id into the stored callback. An unknown id means the
    // result was already delivered, or the lua state that owned the callback is
    // gone (sys.reboot, shutdown), so the result is dropped
    if (!Http2_Queue_PushResult(&g_Http2.m_CommandQueue, (uint64_t)requestId, &cmd))
    {
        dmLogWarning("Dropped a result of an unknown request: %s", SafeString(cmd.m_Url));
        FreeCommandData(&cmd);
    }
}

#ifdef __cplusplus
}
#endif

static void HandleRequestResult(const Http2Command* cmd)
{
    if (cmd->m_Callback == 0)
    {
        dmLogWarning("Received request result but no listener was set!");
        return;
    }

    if (!dmScript::IsCallbackValid(cmd->m_Callback))
    {
        dmLogWarning("Received request result but the callback is no longer valid");
        dmScript::DestroyCallback(cmd->m_Callback);
        return;
    }

    lua_State* L = dmScript::GetCallbackLuaContext(cmd->m_Callback);
    int top = lua_gettop(L);

    if (!dmScript::SetupCallback(cmd->m_Callback))
    {
        dmLogWarning("Setup failed, stack now: %d", lua_gettop(L));
        dmScript::DestroyCallback(cmd->m_Callback);
        assert(top == lua_gettop(L));
        return;
    }

    lua_newtable(L);

    lua_pushstring(L, "url");
    lua_pushstring(L, SafeString(cmd->m_Url));
    lua_rawset(L, -3);

    lua_pushstring(L, "headers");

    const char* headers_json = SafeString(cmd->m_Headers);
    if (strlen(headers_json) > 0) {
        dmScript::JsonToLua(L, headers_json, strlen(headers_json));
    } else {
        lua_newtable(L);
    }

    lua_rawset(L, -3);

    lua_pushstring(L, "response");
    lua_pushstring(L, SafeString(cmd->m_Response));
    lua_rawset(L, -3);

    lua_pushstring(L, "error");
    lua_pushstring(L, SafeString(cmd->m_Error));
    lua_rawset(L, -3);

    lua_pushstring(L, "status");
    lua_pushnumber(L, cmd->m_ResponseCode);
    lua_rawset(L, -3);

    dmScript::PCall(L, 2, 0);

    dmScript::TeardownCallback(cmd->m_Callback);
    dmScript::DestroyCallback(cmd->m_Callback);

    assert(top == lua_gettop(L));
}

static const luaL_reg Module_methods[] =
{
    {"request", Http2_Request},
    {0, 0}
};

static void LuaInit(lua_State* L)
{
    int top = lua_gettop(L);

    luaL_register(L, MODULE_NAME, Module_methods);

    lua_pop(L, 1);
    assert(top == lua_gettop(L));
}

static void Http2_OnCommand(Http2Command* cmd, void*)
{
    switch (cmd->m_Command)
    {
    case HTTP2_REQUEST_RESULT:
        HandleRequestResult(cmd);
        break;

    default:
        assert(false);
    }

    FreeCommandData(cmd);
}

// Used while the lua state is still alive (extension finalize)
static void Http2_OnDiscard(Http2Command* cmd, void*)
{
    if (cmd->m_Callback)
    {
        dmScript::DestroyCallback(cmd->m_Callback);
    }

    FreeCommandData(cmd);
}

// Used when the owning lua state is already gone (extension initialize after a
// previous instance died): the callback cannot be unregistered anymore, only the
// payload is released
static void Http2_OnDiscardStale(Http2Command* cmd, void*)
{
    FreeCommandData(cmd);
}

static dmExtension::Result AppInitializeHttp2Ext(dmExtension::AppParams* params)
{
    return dmExtension::RESULT_OK;
}

// Every jni result is checked: a null jmethodID or a pending exception would abort
// the process on the next jni call
static bool InitializeJava(dmExtension::Params* params, JNIEnv* env)
{
    jclass http2_class = dmAndroid::LoadClass(env, "com.maningame.http2.Http2");

    if (CheckJavaException(env) || http2_class == 0)
    {
        dmLogError("Failed to load the com.maningame.http2.Http2 class");

        return false;
    }

    jmethodID http_request = env->GetMethodID(http2_class, "HttpRequest", "(Ljava/lang/String;Ljava/lang/String;Ljava/util/Map;Ljava/lang/String;J)V");
    jmethodID jni_constructor = env->GetMethodID(http2_class, "<init>", "(JJIJZ)V");

    if (CheckJavaException(env) || http_request == 0 || jni_constructor == 0)
    {
        dmLogError("Failed to find the com.maningame.http2.Http2 methods");
        env->DeleteLocalRef(http2_class);

        return false;
    }

    jint maxIdleConnections = dmConfigFile::GetInt(params->m_ConfigFile, "http2.max_idle_connections", 5);
    jlong keepAliveDuration = dmConfigFile::GetInt(params->m_ConfigFile, "http2.keep_alive_duration", 5);
    jlong connectTimeout = dmConfigFile::GetInt(params->m_ConfigFile, "http2.connect_timeout", 10);
    jlong readTimeout = dmConfigFile::GetInt(params->m_ConfigFile, "http2.read_timeout", 10);
    jboolean isLog = dmConfigFile::GetInt(params->m_ConfigFile, "http2.log", 1) == 1;

    jobject http2 = env->NewObject(http2_class, jni_constructor,
        readTimeout,
        connectTimeout,
        maxIdleConnections,
        keepAliveDuration,
        isLog
    );

    bool is_failed = CheckJavaException(env) || http2 == 0;

    env->DeleteLocalRef(http2_class);

    if (is_failed)
    {
        dmLogError("Failed to create the com.maningame.http2.Http2 instance");

        return false;
    }

    g_Http2.m_HttpRequest = http_request;
    g_Http2.m_Http2 = env->NewGlobalRef(http2);

    env->DeleteLocalRef(http2);

    return g_Http2.m_Http2 != 0;
}

static dmExtension::Result InitializeHttp2Ext(dmExtension::Params* params)
{
    // The queue lives for the whole process, so anything left over from a previous
    // lua state (sys.reboot, engine restart) is dropped before it can be flushed
    // into the new one
    Http2_Queue_Destroy(&g_Http2.m_CommandQueue, Http2_OnDiscardStale, 0);
    Http2_Queue_Create(&g_Http2.m_CommandQueue);

    // Registered even when the java side is unavailable: http2.request then raises
    // a proper lua error instead of indexing a nil global
    LuaInit(params->m_L);

    dmAndroid::ThreadAttacher threadAttacher;
    JNIEnv* env = threadAttacher.GetEnv();

    if (!InitializeJava(params, env))
    {
        g_Http2.m_Http2 = NULL;
        g_Http2.m_HttpRequest = NULL;

        dmLogError("The %s extension is registered but not available", MODULE_NAME);

        return dmExtension::RESULT_OK;
    }

    dmLogInfo("Registered %s Extension", MODULE_NAME);

    return dmExtension::RESULT_OK;
}

static dmExtension::Result AppFinalizeHttp2Ext(dmExtension::AppParams* params)
{
    return dmExtension::RESULT_OK;
}

static dmExtension::Result FinalizeHttp2Ext(dmExtension::Params* params)
{
    // Closes the queue and releases every callback that will never be delivered,
    // while the lua state they belong to is still alive
    Http2_Queue_Destroy(&g_Http2.m_CommandQueue, Http2_OnDiscard, 0);

    dmAndroid::ThreadAttacher threadAttacher;
    JNIEnv* env = threadAttacher.GetEnv();

    if (g_Http2.m_Http2)
    {
        env->DeleteGlobalRef(g_Http2.m_Http2);
    }

    g_Http2.m_Http2 = NULL;
    g_Http2.m_HttpRequest = NULL;

    return dmExtension::RESULT_OK;
}

static dmExtension::Result OnUpdateHttp2Ext(dmExtension::Params* params)
{
    Http2_Queue_Flush(&g_Http2.m_CommandQueue, Http2_OnCommand, 0);
    return dmExtension::RESULT_OK;
}

DM_DECLARE_EXTENSION(Http2Ext, LIB_NAME, AppInitializeHttp2Ext, AppFinalizeHttp2Ext, InitializeHttp2Ext, OnUpdateHttp2Ext, NULL, FinalizeHttp2Ext)

#endif //DM_PLATFORM_ANDROID
