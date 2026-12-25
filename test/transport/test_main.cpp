// Tests of the native transports against test/transport/server.py, without the
// engine. The shared C++ layer is replaced by a map of results; it has its own
// tests in test/native. The same cases run
//  - on http2_ios.mm on macOS, where NSURLSession is the same as on iOS;
//  - on http2_android.cpp with OkHttp on a desktop java machine under -Xcheck:jni.

#include <dmsdk/sdk.h>

#if defined(DM_PLATFORM_ANDROID)
#include <dmsdk/dlib/android.h>
#endif

#include <unistd.h>

#include <condition_variable>
#include <cstdarg>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "http2_platform.h"

void TestLog(const char* level, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    fprintf(stderr, "%s: ", level);
    vfprintf(stderr, format, args);
    fprintf(stderr, "\n");
    va_end(args);
}

namespace dmTime { std::atomic<uint64_t> g_Offset(0); }

struct Result
{
    int         m_Status;
    std::string m_Body;
    std::string m_Headers;
    std::string m_Url;
    std::string m_Error;
    std::string m_Kind;
    bool        m_Sent;
    uint64_t    m_Length;
    std::string m_TempPath;
};

static std::mutex                 g_Mutex;
static std::condition_variable    g_Condition;
static std::map<uint64_t, Result> g_Results;
static std::set<uint64_t>         g_Seen;
static int                        g_Duplicates = 0;
static std::vector<Http2Progress> g_Progress;

static std::string Text(const char* text)
{
    return text != 0 ? text : "";
}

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

void Http2_ReportProgress(uint64_t id, const Http2Progress* progress)
{
    std::lock_guard<std::mutex> lock(g_Mutex);
    g_Progress.push_back(*progress);
}

void Http2_DeliverResult(uint64_t id, Http2Result* result)
{
    Result r;
    r.m_Status = result->m_Status;
    r.m_Body.assign(result->m_Body != 0 ? result->m_Body : "", result->m_Body != 0 ? result->m_BodyLength : 0);
    r.m_Headers.assign(result->m_Headers != 0 ? result->m_Headers : "", result->m_HeadersLength);
    r.m_Url = Text(result->m_Url);
    r.m_Error = Text(result->m_Error);
    r.m_Kind = Text(result->m_ErrorKind);
    r.m_Sent = result->m_Sent;
    r.m_Length = result->m_BodyLength;
    // The test takes the file over
    r.m_TempPath = Text(result->m_TempPath);
    free(result->m_TempPath);
    result->m_TempPath = 0;
    Http2_FreeResult(result);

    std::lock_guard<std::mutex> lock(g_Mutex);
    g_Duplicates += g_Seen.insert(id).second ? 0 : 1;
    g_Results[id] = r;
    g_Condition.notify_all();
}

// ---- helpers

static std::string g_Base;
static uint64_t    g_NextId = 0;
static int         g_Passed = 0;

#define CHECK(_cond_, _message_) do { if (!(_cond_)) { \
    fprintf(stderr, "FAIL %s:%d %s\n", __func__, __LINE__, std::string(_message_).c_str()); exit(1); } } while (0)

static uint64_t Send(const std::string& url, const char* method, const std::string& body = "", const std::string& headers = "",
                     const char* temp_path = 0, uint64_t max_response_size = 0, bool is_progress = false)
{
    Http2PlatformRequest request;
    memset(&request, 0, sizeof(request));
    request.m_Id = ++g_NextId;
    request.m_Url = url.data();
    request.m_UrlLength = (uint32_t)url.size();
    request.m_Method = method;
    request.m_MethodLength = (uint32_t)strlen(method);
    request.m_Headers = headers.empty() ? 0 : headers.data();
    request.m_HeadersLength = (uint32_t)headers.size();
    request.m_Body = body.empty() ? 0 : body.data();
    request.m_BodyLength = (uint32_t)body.size();
    request.m_TempPath = temp_path;
    request.m_MaxResponseSize = max_response_size;
    request.m_IsProgress = is_progress;
    Http2Platform_Request(&request);

    return request.m_Id;
}

static Result Wait(uint64_t id)
{
    std::unique_lock<std::mutex> lock(g_Mutex);
    bool is_done = g_Condition.wait_for(lock, std::chrono::seconds(20), [id] { return g_Results.count(id) != 0; });
    CHECK(is_done, "no result within 20 s");

    return g_Results[id];
}

static int Count(const char* path)
{
    return atoi(Wait(Send(g_Base + "/count?path=" + path, "GET")).m_Body.c_str());
}

static void Sleep(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

static void Test(const char* name, void (*fn)())
{
    fn();

    ++g_Passed;
    printf("ok  %s\n", name);
    fflush(stdout);
}

// ---- cases

static void TestEcho()
{
    std::string body("a\0b\xff", 4);
    Result r = Wait(Send(g_Base + "/echo", "POST", body, std::string("Content-Type\0application/x-test\0", 32)));
    CHECK(r.m_Status == 200, r.m_Error);
    CHECK(r.m_Body == body, "binary body");
    CHECK(r.m_Headers.find(std::string("x-type\0application/x-test", 25)) != std::string::npos, "content type");
    CHECK(r.m_Kind.empty() && r.m_Sent, "success");
}

static void TestInvalid()
{
    CHECK(Wait(Send("not a url", "GET")).m_Kind == "invalid_request", "bad url");
    CHECK(Wait(Send(g_Base + "/echo", "GET", "body")).m_Kind == "invalid_request", "GET with a body");
}

static void TestNoRepeats()
{
    Result r = Wait(Send(g_Base + "/status/503?code=503", "POST", "x"));
    CHECK(r.m_Status == 503, "status");
    CHECK(Count("/status/503") == 1, "503 with Retry-After: 0 is not repeated");

    // On a warm connection, where a transport is tempted to repeat
    r = Wait(Send(g_Base + "/drop/post", "POST", "x"));
    CHECK(r.m_Status == 0 && r.m_Kind == "io", "dropped: " + r.m_Kind);
    CHECK(r.m_Sent, "dropped: sent");
    CHECK(Count("/drop/post") == 1, "POST is not repeated");
}

static void TestRedirects()
{
    const char* codes[] = { "301", "302", "303", "307", "308" };

    for (int i = 0; i < 5; ++i)
    {
        Result r = Wait(Send(g_Base + "/redirect?code=" + codes[i] + "&to=/echo", "POST", "x"));
        CHECK(r.m_Status == 200, codes[i]);
        CHECK(r.m_Url == g_Base + "/echo", "final url");
        CHECK(r.m_Body == (i < 3 ? "" : "x"), std::string("body after ") + codes[i]);
    }
}

static void TestSent()
{
    Result r = Wait(Send("http://no-such-host.invalid/", "POST", "x"));
    CHECK(r.m_Kind == "dns", "kind " + r.m_Kind);
    CHECK(!r.m_Sent, "dns failure: not sent");

    r = Wait(Send("http://127.0.0.1:1/", "POST", "x"));
    CHECK(r.m_Kind == "connect", "kind " + r.m_Kind);
    CHECK(!r.m_Sent, "refused connection: not sent");

    r = Wait(Send(g_Base + "/redirect?code=307&to=http://127.0.0.1:1/", "POST", "x"));
    CHECK(r.m_Kind == "connect", "kind " + r.m_Kind);
    CHECK(r.m_Sent, "redirect to a dead port: the first request was sent");

    r = Wait(Send(g_Base + "/redirect?code=307&to=http://no-such-host.invalid/", "POST", "x"));
    CHECK(r.m_Kind == "dns", "kind " + r.m_Kind);
    CHECK(r.m_Sent, "redirect to an unknown host: the first request was sent");

    r = Wait(Send(g_Base + "/cut", "GET"));
    CHECK(r.m_Status == 0 && r.m_Sent, "body cut halfway");
}

static void TestCancel()
{
    uint64_t waiting = Send(g_Base + "/slow?delay=5", "POST", "x");
    uint64_t reading = Send(g_Base + "/drip", "GET");
    Sleep(500);

    CHECK(Http2Platform_Cancel(waiting) != HTTP2_CANCEL_NOT_SENT, "it was sent");
    Http2Platform_Cancel(waiting);
    Http2Platform_Cancel(reading);
    Http2Platform_Cancel(123456);

    Result r = Wait(waiting);
    CHECK(r.m_Kind == "canceled" && r.m_Sent, "waiting: " + r.m_Kind);
    r = Wait(reading);
    CHECK(r.m_Kind == "canceled" && r.m_Sent, "reading: " + r.m_Kind);

    waiting = Send(g_Base + "/slow?delay=5", "GET");
    Http2Platform_CancelAll();
    CHECK(Wait(waiting).m_Kind == "canceled", "cancel all");
}

static std::string TempDir()
{
    const char* dir = getenv("TMPDIR");

    return dir != 0 ? dir : "/tmp";
}

static int64_t FileSize(const std::string& path)
{
    FILE* file = fopen(path.c_str(), "rb");

    if (file == 0)
    {
        return -1;
    }

    fseek(file, 0, SEEK_END);
    int64_t size = ftell(file);
    fclose(file);

    return size;
}

static bool Exists(const std::string& path)
{
    return FileSize(path) >= 0;
}

static void TestBodies()
{
    Result r = Wait(Send(g_Base + "/bytes?size=3000000", "GET"));
    CHECK(r.m_Body == std::string(3000000, 'a'), "known length");
    r = Wait(Send(g_Base + "/bytes?size=3000000&chunked=1", "GET"));
    CHECK(r.m_Body == std::string(3000000, 'a'), "chunked");
    r = Wait(Send(g_Base + "/bytes?size=0", "GET"));
    CHECK(r.m_Status == 200 && r.m_Length == 0, "empty");
    r = Wait(Send(g_Base + "/bytes?size=3000000", "HEAD", "", "", 0, 1000));
    CHECK(r.m_Status == 200 && r.m_Length == 0, "HEAD: the length of the header is not a body");
}

static void TestPath()
{
    std::string dir = TempDir();
    std::string temp = dir + "/http2-test.bin._http2tmp-b-1";
    std::string stale = dir + "/http2-test.bin._http2tmp-a-9";
    fclose(fopen(stale.c_str(), "wb"));

    Result r = Wait(Send(g_Base + "/bytes?size=3000000", "GET", "", "", temp.c_str()));
    CHECK(r.m_Status == 200 && r.m_Kind.empty(), "status " + r.m_Error);
    CHECK(r.m_Body.empty() && r.m_Length == 3000000 && r.m_TempPath == temp, "body is in the file");
    CHECK(FileSize(temp) == 3000000, "file size");
    CHECK(!Exists(stale), "stale file deleted");
    remove(temp.c_str());

    r = Wait(Send(g_Base + "/bytes?size=0", "GET", "", "", temp.c_str()));
    CHECK(r.m_TempPath == temp && Exists(temp), "empty file");
    remove(temp.c_str());

    r = Wait(Send(g_Base + "/nothing", "GET", "", "", temp.c_str()));
    CHECK(r.m_Status == 404 && r.m_TempPath.empty() && !Exists(temp), "404");

    r = Wait(Send(g_Base + "/cut", "GET", "", "", temp.c_str()));
    CHECK(r.m_Status == 0 && !Exists(temp), "cut halfway: no file left");

    uint64_t id = Send(g_Base + "/drip", "GET", "", "", temp.c_str());
    Sleep(500);
    Http2Platform_Cancel(id);
    CHECK(Wait(id).m_Kind == "canceled" && !Exists(temp), "canceled: no file left");

    r = Wait(Send(g_Base + "/bytes?size=10", "GET", "", "", "/no/such/dir/x"));
    CHECK(r.m_Kind == "file" && r.m_Status == 200, "write error: " + r.m_Kind);
}

static void TestMaxSize()
{
    std::string temp = TempDir() + "/http2-test-max.bin";
    const char* urls[] = { "/bytes?size=100000", "/bytes?size=100000&chunked=1" };

    for (int i = 0; i < 4; ++i)
    {
        const char* path = i < 2 ? 0 : temp.c_str();
        Result r = Wait(Send(g_Base + urls[i % 2], "GET", "", "", path, 99999));
        CHECK(r.m_Kind == "too_large" && r.m_Status == 0 && r.m_Sent, "over the limit: " + r.m_Kind);
        CHECK(!Exists(temp), "no file left");
        r = Wait(Send(g_Base + urls[i % 2], "GET", "", "", path, 100000));
        CHECK(r.m_Status == 200 && r.m_Length == 100000, "at the limit");
        remove(temp.c_str());
    }
}

static void TestProgress()
{
    for (int kind = 0; kind < 3; ++kind)
    {
        const int64_t size = 5000000;
        g_Progress.clear();
        Result r = kind == 2
            ? Wait(Send(g_Base + "/status/200?code=200", "POST", std::string((size_t)size, 'x'), "", 0, 0, true))
            : Wait(Send(g_Base + "/bytes?size=5000000" + (kind == 1 ? "&chunked=1" : ""), "GET", "", "", 0, 0, true));
        CHECK(r.m_Status == 200, r.m_Error);

        std::lock_guard<std::mutex> lock(g_Mutex);
        int64_t last = 0;

        for (size_t i = 0; i < g_Progress.size(); ++i)
        {
            const Http2Progress& p = g_Progress[i];
            int64_t bytes = kind == 2 ? p.m_Sent : p.m_Received;

            if (kind == 2 && p.m_Sent == 0)
            {
                CHECK(p.m_Received == 6, "the answer to the upload");
                continue;
            }

            CHECK(bytes >= last, "grows");
            CHECK(p.m_Total == (kind == 1 ? -1 : size), "total");
            last = bytes;
        }

        CHECK(last == size, "the last report is complete");
    }
}

#if defined(DM_PLATFORM_ANDROID)
JavaVM* g_Jvm = 0;

// Repeats the paths with local references: a leak shows up in -Xcheck:jni
static void TestManyRequests()
{
    std::vector<uint64_t> ids;

    for (int i = 0; i < 500; ++i)
    {
        ids.push_back(Send(g_Base + "/echo", "POST", "x", std::string("A\0b\0", 4), 0, 0, true));
    }

    for (size_t i = 0; i < ids.size(); ++i)
    {
        CHECK(Wait(ids[i]).m_Status == 200, "status");
    }
}

static void StartJava(const char* class_path)
{
    std::string path = std::string("-Djava.class.path=") + class_path;
    JavaVMOption options[3];
    memset(options, 0, sizeof(options));
    options[0].optionString = (char*)path.c_str();
    options[1].optionString = (char*)"-Xcheck:jni";
    options[2].optionString = (char*)"-Xmx256m";

    JavaVMInitArgs args;
    args.version = JNI_VERSION_1_6;
    args.nOptions = 3;
    args.options = options;
    args.ignoreUnrecognized = JNI_FALSE;

    JNIEnv* env = 0;
    CHECK(JNI_CreateJavaVM(&g_Jvm, (void**)&env, &args) == JNI_OK, "java machine");
}
#endif

int main(int argc, char** argv)
{
    CHECK(argc >= 2, "usage: test <port> [class path]");
    g_Base = std::string("http://127.0.0.1:") + argv[1];

#if defined(DM_PLATFORM_ANDROID)
    CHECK(argc == 3, "class path expected");
    StartJava(argv[2]);
#endif

    Http2Settings settings;
    memset(&settings, 0, sizeof(settings));
    settings.m_ConnectTimeout = 10;
    settings.m_ReadTimeout = 10;
    settings.m_WriteTimeout = 10;
    settings.m_MaxIdleConnections = 5;
    settings.m_KeepAliveDuration = 5;
    settings.m_MaxRequestsPerHost = 16;
    CHECK(Http2Platform_Initialize(0, &settings), "initialize");

    Test("echo: binary body, headers", TestEcho);
    Test("invalid requests are reported", TestInvalid);
    Test("POST is not repeated: 503 with Retry-After: 0, dropped connection", TestNoRepeats);
    Test("redirects: 301-303 turn POST into GET, 307 and 308 keep it", TestRedirects);
    Test("sent covers redirects, false for DNS and refused connections", TestSent);
    Test("cancel: result delivered with sent", TestCancel);
    Test("bodies: known length, chunked, empty, HEAD", TestBodies);
    Test("path: streamed to the temp file, nothing left after a failure", TestPath);
    Test("max_response_size", TestMaxSize);
    Test("progress: download, unknown length, upload", TestProgress);
#if defined(DM_PLATFORM_ANDROID)
    Test("500 requests: no references leaked", TestManyRequests);
#endif

    CHECK(g_Duplicates == 0, "one result per request");
    printf("%d tests passed\n", g_Passed);
    fflush(stdout);

    // The network threads are still there, static destructors must not run
    _exit(0);
}
