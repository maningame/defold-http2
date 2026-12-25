// Android transport: OkHttp through com.maningame.http2.Http2.
//
// Strings and bodies cross JNI as byte[] only: modified UTF-8 of
// NewStringUTF/GetStringUTFChars cannot carry binary data, NUL bytes or
// invalid UTF-8 (CheckJNI aborts the process on the latter).

#if defined(DM_PLATFORM_ANDROID)

#include <dmsdk/sdk.h>
#include <dmsdk/dlib/android.h>

#include <stdlib.h>
#include <string.h>

#include "http2_platform.h"

// Idle connections are dropped after the app has been in the background at
// least this long: a NAT mapping or the whole network may be gone by then
static const uint64_t EVICT_AFTER_BACKGROUND_US = 10 * 1000000ull;

struct Http2Android
{
    Http2Android()
    : m_Http2(0)
    , m_Request(0)
    , m_Cancel(0)
    , m_CancelAll(0)
    , m_EvictIdle(0)
    , m_DeactivatedAt(0)
    {
    }

    jobject   m_Http2;          // global ref, kept for the whole process
    jmethodID m_Request;
    jmethodID m_Cancel;
    jmethodID m_CancelAll;
    jmethodID m_EvictIdle;
    uint64_t  m_DeactivatedAt;
};

static Http2Android g_Android;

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

// Copies a java byte[] into a malloc'ed, zero terminated buffer
static char* CopyBytes(JNIEnv* env, jbyteArray array, uint32_t* out_length)
{
    if (out_length != 0)
    {
        *out_length = 0;
    }

    if (array == 0)
    {
        return 0;
    }

    jsize length = env->GetArrayLength(array);
    char* buffer = (char*)malloc((size_t)length + 1);

    if (buffer == 0)
    {
        return 0;
    }

    env->GetByteArrayRegion(array, 0, length, (jbyte*)buffer);
    buffer[length] = '\0';

    if (out_length != 0)
    {
        *out_length = (uint32_t)length;
    }

    return buffer;
}

// Only for short ASCII strings (error kind, protocol)
static char* CopyAsciiString(JNIEnv* env, jstring text)
{
    if (text == 0)
    {
        return 0;
    }

    const char* chars = env->GetStringUTFChars(text, 0);

    if (chars == 0)
    {
        CheckJavaException(env);
        return 0;
    }

    char* copy = strdup(chars);
    env->ReleaseStringUTFChars(text, chars);

    return copy;
}

static jbyteArray NewBytes(JNIEnv* env, const char* data, uint32_t length)
{
    if (data == 0)
    {
        return 0;
    }

    // A java array is limited to INT32_MAX elements
    if (length > 0x7fffffffu)
    {
        return 0;
    }

    jbyteArray array = env->NewByteArray((jsize)length);

    // Cleared here: the caller goes on with the next jni call
    if (CheckJavaException(env) || array == 0)
    {
        return 0;
    }

    if (length > 0)
    {
        env->SetByteArrayRegion(array, 0, (jsize)length, (const jbyte*)data);
    }

    return array;
}

// Http2Bridge.nativeResult, called on an OkHttp thread (or on the main thread
// for a request that could not be built)
static void JNICALL NativeResult(JNIEnv* env, jclass, jlong id, jint status, jbyteArray body,
                                 jlong body_length, jbyteArray headers, jbyteArray url, jbyteArray error,
                                 jstring error_kind, jboolean sent, jstring protocol, jbyteArray temp_path)
{
    Http2Result result;

    result.m_Status = status;
    // The temporary file is owned by the result from the first line on, so that
    // every way out deletes it
    result.m_TempPath = CopyBytes(env, temp_path, 0);
    result.m_Body = CopyBytes(env, body, 0);
    result.m_BodyLength = (uint64_t)body_length;
    result.m_Headers = CopyBytes(env, headers, &result.m_HeadersLength);
    result.m_Url = CopyBytes(env, url, 0);
    result.m_Error = CopyBytes(env, error, 0);
    result.m_ErrorKind = CopyAsciiString(env, error_kind);
    result.m_Sent = sent == JNI_TRUE;
    result.m_Protocol = CopyAsciiString(env, protocol);

    // A body or headers that could not be copied must not look like an empty success
    if ((body != 0 && result.m_Body == 0) || (headers != 0 && result.m_Headers == 0))
    {
        Http2_FreeResult(&result);
        result.m_Error = Http2_StrDup("Out of memory");
        result.m_ErrorKind = Http2_StrDup("memory");
        result.m_Sent = true;
    }

    Http2_DeliverResult((uint64_t)id, &result);
}

// Http2Bridge.nativeProgress, called on an OkHttp thread
static void JNICALL NativeProgress(JNIEnv* env, jclass, jlong id, jlong sent, jlong received, jlong total)
{
    Http2Progress progress;
    progress.m_Sent = sent;
    progress.m_Received = received;
    progress.m_Total = total;

    Http2_ReportProgress((uint64_t)id, &progress);
}

static void DeliverError(uint64_t id, const char* error, const char* kind, bool is_sent)
{
    Http2Result result;
    result.m_Error = Http2_StrDup(error);
    result.m_ErrorKind = Http2_StrDup(kind);
    result.m_Sent = is_sent;

    Http2_DeliverResult(id, &result);
}

static jmethodID GetMethod(JNIEnv* env, jclass cls, const char* name, const char* signature)
{
    jmethodID method = env->GetMethodID(cls, name, signature);

    return CheckJavaException(env) ? 0 : method;
}

// Every jni result is checked: a null jmethodID or a pending exception would
// abort the process on the next jni call
static bool InitializeJava(JNIEnv* env, const Http2Settings* s)
{
    jclass bridge = dmAndroid::LoadClass(env, "com.maningame.http2.Http2Bridge");

    if (CheckJavaException(env) || bridge == 0)
    {
        dmLogError("http2: failed to load com.maningame.http2.Http2Bridge");
        return false;
    }

    // Registered explicitly instead of by the exported symbol name: works with
    // any symbol visibility and survives class renaming checks
    JNINativeMethod native_methods[2];
    native_methods[0].name = (char*)"nativeResult";
    native_methods[0].signature = (char*)"(JI[BJ[B[B[BLjava/lang/String;ZLjava/lang/String;[B)V";
    native_methods[0].fnPtr = (void*)NativeResult;
    native_methods[1].name = (char*)"nativeProgress";
    native_methods[1].signature = (char*)"(JJJJ)V";
    native_methods[1].fnPtr = (void*)NativeProgress;

    jint registered = env->RegisterNatives(bridge, native_methods, 2);

    if (CheckJavaException(env) || registered != JNI_OK)
    {
        dmLogError("http2: failed to register the native methods of Http2Bridge");
        env->DeleteLocalRef(bridge);
        return false;
    }

    jmethodID create = env->GetStaticMethodID(bridge, "create", "(JJJIJIJ)Lcom/maningame/http2/Http2;");

    if (CheckJavaException(env) || create == 0)
    {
        dmLogError("http2: failed to find Http2Bridge.create");
        env->DeleteLocalRef(bridge);
        return false;
    }

    jobject http2 = env->CallStaticObjectMethod(bridge, create,
        (jlong)s->m_ConnectTimeout * 1000,
        (jlong)s->m_ReadTimeout * 1000,
        (jlong)s->m_WriteTimeout * 1000,
        (jint)s->m_MaxIdleConnections,
        (jlong)s->m_KeepAliveDuration * 60 * 1000,
        (jint)s->m_MaxRequestsPerHost,
        (jlong)s->m_PingInterval * 1000);

    env->DeleteLocalRef(bridge);

    if (CheckJavaException(env) || http2 == 0)
    {
        dmLogError("http2: failed to create the OkHttp client");
        return false;
    }

    // Each lookup clears its exception before the next jni call
    jclass http2_class = env->GetObjectClass(http2);
    jmethodID request = GetMethod(env, http2_class, "request", "(J[B[B[B[BJ[BJZ)V");
    jmethodID cancel = GetMethod(env, http2_class, "cancel", "(J)Z");
    jmethodID cancel_all = GetMethod(env, http2_class, "cancelAll", "()V");
    jmethodID evict_idle = GetMethod(env, http2_class, "evictIdle", "()V");

    env->DeleteLocalRef(http2_class);

    if (request == 0 || cancel == 0 || cancel_all == 0 || evict_idle == 0)
    {
        dmLogError("http2: failed to find the com.maningame.http2.Http2 methods");
        env->DeleteLocalRef(http2);
        return false;
    }

    g_Android.m_Http2 = env->NewGlobalRef(http2);
    g_Android.m_Request = request;
    g_Android.m_Cancel = cancel;
    g_Android.m_CancelAll = cancel_all;
    g_Android.m_EvictIdle = evict_idle;

    env->DeleteLocalRef(http2);

    return g_Android.m_Http2 != 0;
}

bool Http2Platform_Initialize(HConfigFile config, const Http2Settings* settings)
{
    // One client per process: its connection pool stays warm across sys.reboot
    if (g_Android.m_Http2 != 0)
    {
        return true;
    }

    dmAndroid::ThreadAttacher thread_attacher;
    JNIEnv* env = thread_attacher.GetEnv();

    if (env == 0)
    {
        return false;
    }

    if (!InitializeJava(env, settings))
    {
        dmLogError("http2: OkHttp is not available, requests go to http.request");
        return false;
    }

    return true;
}

void Http2Platform_Request(const Http2PlatformRequest* request)
{
    dmAndroid::ThreadAttacher thread_attacher;
    JNIEnv* env = thread_attacher.GetEnv();

    if (env == 0)
    {
        DeliverError(request->m_Id, "Failed to attach the thread to the java machine", "io", false);
        return;
    }

    jbyteArray url = NewBytes(env, request->m_Url, request->m_UrlLength);
    jbyteArray method = NewBytes(env, request->m_Method, request->m_MethodLength);
    jbyteArray headers = NewBytes(env, request->m_Headers, request->m_HeadersLength);
    jbyteArray body = request->m_BodyLength > 0 ? NewBytes(env, request->m_Body, request->m_BodyLength) : 0;

    jbyteArray temp_path = request->m_TempPath != 0
        ? NewBytes(env, request->m_TempPath, (uint32_t)strlen(request->m_TempPath)) : 0;

    bool is_converted = url != 0
        && method != 0
        && (request->m_Headers == 0 || headers != 0)
        && (request->m_BodyLength == 0 || body != 0)
        && (request->m_TempPath == 0 || temp_path != 0);

    if (is_converted)
    {
        // Http2.request reports bad input and failures as a result. An
        // exception here is out of memory; whether the call has started is unknown
        env->CallVoidMethod(g_Android.m_Http2, g_Android.m_Request, (jlong)request->m_Id,
                            url, method, headers, body, (jlong)request->m_TimeoutMs, temp_path,
                            (jlong)request->m_MaxResponseSize, (jboolean)(request->m_IsProgress ? JNI_TRUE : JNI_FALSE));

        if (CheckJavaException(env))
        {
            DeliverError(request->m_Id, "Failed to start the request", "memory", true);
        }
    }
    else
    {
        DeliverError(request->m_Id, "Not enough memory for the request", "memory", false);
    }

    if (url) env->DeleteLocalRef(url);
    if (method) env->DeleteLocalRef(method);
    if (headers) env->DeleteLocalRef(headers);
    if (body) env->DeleteLocalRef(body);
    if (temp_path) env->DeleteLocalRef(temp_path);
}

Http2CancelResult Http2Platform_Cancel(uint64_t id)
{
    dmAndroid::ThreadAttacher thread_attacher;
    JNIEnv* env = thread_attacher.GetEnv();

    if (env == 0 || g_Android.m_Http2 == 0)
    {
        return HTTP2_CANCEL_SENT;
    }

    jboolean is_sent = env->CallBooleanMethod(g_Android.m_Http2, g_Android.m_Cancel, (jlong)id);

    if (CheckJavaException(env) || is_sent == JNI_TRUE)
    {
        return HTTP2_CANCEL_SENT;
    }

    return HTTP2_CANCEL_NOT_SENT;
}

void Http2Platform_CancelAll()
{
    if (g_Android.m_Http2 == 0)
    {
        return;
    }

    dmAndroid::ThreadAttacher thread_attacher;
    JNIEnv* env = thread_attacher.GetEnv();

    if (env == 0)
    {
        return;
    }

    env->CallVoidMethod(g_Android.m_Http2, g_Android.m_CancelAll);
    CheckJavaException(env);
}

void Http2Platform_OnActivate(bool is_active)
{
    if (g_Android.m_Http2 == 0)
    {
        return;
    }

    uint64_t now = dmTime::GetTime();

    if (!is_active)
    {
        g_Android.m_DeactivatedAt = now;
        return;
    }

    uint64_t deactivated_at = g_Android.m_DeactivatedAt;
    g_Android.m_DeactivatedAt = 0;

    if (deactivated_at == 0 || now - deactivated_at < EVICT_AFTER_BACKGROUND_US)
    {
        return;
    }

    dmAndroid::ThreadAttacher thread_attacher;
    JNIEnv* env = thread_attacher.GetEnv();

    if (env == 0)
    {
        return;
    }

    env->CallVoidMethod(g_Android.m_Http2, g_Android.m_EvictIdle);
    CheckJavaException(env);
}

const char* Http2Platform_Name()
{
    return "okhttp";
}

#endif // DM_PLATFORM_ANDROID
