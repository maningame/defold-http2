// iOS transport: NSURLSession. HTTP/2 (and HTTP/3 where the server offers it),
// gzip/deflate/br decompression and network changes are handled by the system.

#if defined(DM_PLATFORM_IOS)

#import <Foundation/Foundation.h>

#include <dmsdk/sdk.h>

#include <stdlib.h>
#include <string.h>

#include "http2_platform.h"

// Defold builds Objective-C without ARC; the macros keep the file valid with it too
#if __has_feature(objc_arc)
    #define HTTP2_RETAIN(x) (x)
    #define HTTP2_RELEASE(x)
#else
    #define HTTP2_RETAIN(x) [(x) retain]
    #define HTTP2_RELEASE(x) [(x) release]
#endif

// State of one request. Created on the main thread, then touched only on the
// session's serial delegate queue
@interface Http2Task : NSObject
{
@public
    uint64_t              m_Id;
    NSURLSessionDataTask* m_Task;
    NSMutableData*        m_Data;
    NSHTTPURLResponse*    m_Response;
    NSString*             m_Protocol;
    NSError*              m_Error;
    // An attempt or a redirect before the last one went out
    BOOL                  m_IsSentBefore;
    BOOL                  m_IsLastSent;
    // The result goes out once both didCompleteWithError and
    // didFinishCollectingMetrics have run: Apple does not fix their order
    BOOL                  m_IsCompleted;
    BOOL                  m_HasMetrics;
}
@end

@implementation Http2Task

#if !__has_feature(objc_arc)
- (void)dealloc
{
    [m_Task release];
    [m_Data release];
    [m_Response release];
    [m_Protocol release];
    [m_Error release];
    [super dealloc];
}
#endif

@end

@interface Http2Delegate : NSObject <NSURLSessionDataDelegate>
{
@public
    // taskIdentifier -> Http2Task, guarded by @synchronized(self)
    NSMutableDictionary* m_Tasks;
}
- (void)finishTask:(NSUInteger)task_id;
@end

static NSURLSession*  g_Session = nil;
static Http2Delegate* g_Delegate = nil;
static NSTimeInterval g_IdleTimeout = 60.0;

static const char* ErrorKind(NSError* error)
{
    if (![error.domain isEqualToString:NSURLErrorDomain])
    {
        return "io";
    }

    switch (error.code)
    {
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed:
        return "dns";

    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNotConnectedToInternet:
    case NSURLErrorInternationalRoamingOff:
    case NSURLErrorDataNotAllowed:
    case NSURLErrorCallIsActive:
    case NSURLErrorAppTransportSecurityRequiresSecureConnection:
        return "connect";

    case NSURLErrorTimedOut:
        return "timeout";

    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateHasBadDate:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasUnknownRoot:
    case NSURLErrorServerCertificateNotYetValid:
    case NSURLErrorClientCertificateRejected:
    case NSURLErrorClientCertificateRequired:
        return "ssl";

    case NSURLErrorCancelled:
        return "canceled";

    case NSURLErrorBadURL:
    case NSURLErrorUnsupportedURL:
        return "invalid_request";

    default:
        return "io";
    }
}

static char* CopyNSString(NSString* text)
{
    if (text == nil)
    {
        return 0;
    }

    const char* utf8 = [text UTF8String];

    return utf8 != 0 ? strdup(utf8) : 0;
}

static NSString* NewString(const char* bytes, uint32_t length)
{
    NSString* text = [[NSString alloc] initWithBytes:bytes length:length encoding:NSUTF8StringEncoding];

    // Header values are raw bytes in the engine, invalid UTF-8 is kept as Latin-1
    if (text == nil)
    {
        text = [[NSString alloc] initWithBytes:bytes length:length encoding:NSISOLatin1StringEncoding];
    }

#if __has_feature(objc_arc)
    return text;
#else
    return [text autorelease];
#endif
}

// "name\0value\0" pairs, names in lower case. NSHTTPURLResponse already joins
// repeated headers with ", "
static char* EncodeHeaders(NSHTTPURLResponse* response, uint32_t* out_length)
{
    *out_length = 0;

    if (response == nil)
    {
        return 0;
    }

    NSMutableData* data = [NSMutableData data];
    NSDictionary* fields = [response allHeaderFields];
    const char zero = '\0';

    for (id key in fields)
    {
        id value = [fields objectForKey:key];

        if (![key isKindOfClass:[NSString class]] || ![value isKindOfClass:[NSString class]])
        {
            continue;
        }

        const char* name = [[(NSString*)key lowercaseString] UTF8String];
        const char* text = [(NSString*)value UTF8String];

        if (name == 0 || text == 0)
        {
            continue;
        }

        [data appendBytes:name length:strlen(name)];
        [data appendBytes:&zero length:1];
        [data appendBytes:text length:strlen(text)];
        [data appendBytes:&zero length:1];
    }

    if ([data length] == 0)
    {
        return 0;
    }

    char* buffer = (char*)malloc([data length]);

    if (buffer == 0)
    {
        return 0;
    }

    memcpy(buffer, [data bytes], [data length]);
    *out_length = (uint32_t)[data length];

    return buffer;
}

static void DeliverError(uint64_t id, const char* error, const char* kind, bool is_sent)
{
    Http2Result result;
    result.m_Error = Http2_StrDup(error);
    result.m_ErrorKind = Http2_StrDup(kind);
    result.m_Sent = is_sent;

    Http2_DeliverResult(id, &result);
}

@implementation Http2Delegate

- (id)init
{
    self = [super init];

    if (self != nil)
    {
        m_Tasks = [[NSMutableDictionary alloc] init];
    }

    return self;
}

#if !__has_feature(objc_arc)
- (void)dealloc
{
    [m_Tasks release];
    [super dealloc];
}
#endif

- (void)addTask:(Http2Task*)task
{
    @synchronized(self)
    {
        [m_Tasks setObject:task forKey:[NSNumber numberWithUnsignedInteger:task->m_Task.taskIdentifier]];
    }
}

// The returned task stays in the dictionary until finishTask:, which runs on
// the same serial queue as every other delegate method
- (Http2Task*)taskFor:(NSURLSessionTask*)task
{
    @synchronized(self)
    {
        return [m_Tasks objectForKey:[NSNumber numberWithUnsignedInteger:task.taskIdentifier]];
    }
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler
{
    Http2Task* task = [self taskFor:dataTask];

    if (task != nil && [response isKindOfClass:[NSHTTPURLResponse class]])
    {
        HTTP2_RELEASE(task->m_Response);
        task->m_Response = HTTP2_RETAIN((NSHTTPURLResponse*)response);
        [task->m_Data setLength:0];
    }

    completionHandler(NSURLSessionResponseAllow);
}

// Redirects are followed as the system proposes. The server has answered the
// request by now, whatever happens at the next address
- (void)URLSession:(NSURLSession*)session
              task:(NSURLSessionTask*)sessionTask
willPerformHTTPRedirection:(NSHTTPURLResponse*)response
        newRequest:(NSURLRequest*)request
 completionHandler:(void (^)(NSURLRequest*))completionHandler
{
    Http2Task* task = [self taskFor:sessionTask];

    if (task != nil)
    {
        task->m_IsSentBefore = YES;
    }

    completionHandler(request);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data
{
    Http2Task* task = [self taskFor:dataTask];

    if (task != nil)
    {
        [task->m_Data appendData:data];
    }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)sessionTask didFinishCollectingMetrics:(NSURLSessionTaskMetrics*)metrics
{
    Http2Task* task = [self taskFor:sessionTask];

    if (task == nil)
    {
        return;
    }

    for (NSURLSessionTaskTransactionMetrics* transaction in metrics.transactionMetrics)
    {
        task->m_IsSentBefore = task->m_IsSentBefore || task->m_IsLastSent;
        task->m_IsLastSent = transaction.requestStartDate != nil;

        if (transaction.networkProtocolName != nil)
        {
            HTTP2_RELEASE(task->m_Protocol);
            task->m_Protocol = HTTP2_RETAIN(transaction.networkProtocolName);
        }
    }

    task->m_HasMetrics = YES;

    if (task->m_IsCompleted)
    {
        [self finishTask:sessionTask.taskIdentifier];
    }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)sessionTask didCompleteWithError:(NSError*)error
{
    Http2Task* task = [self taskFor:sessionTask];

    if (task == nil)
    {
        return;
    }

    task->m_Error = HTTP2_RETAIN(error);
    task->m_IsCompleted = YES;

    if (task->m_HasMetrics)
    {
        [self finishTask:sessionTask.taskIdentifier];
        return;
    }

    // Metrics normally follow right away; if they never come, the result goes
    // out without them
    NSUInteger task_id = sessionTask.taskIdentifier;
    NSOperationQueue* queue = session.delegateQueue;

    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        [queue addOperationWithBlock:^{
            [g_Delegate finishTask:task_id];
        }];
    });
}

// Builds and delivers the result. Runs on the delegate queue; the first call
// for a task takes it out of the dictionary, later calls find nothing
- (void)finishTask:(NSUInteger)task_id
{
    Http2Task* task = nil;

    @synchronized(self)
    {
        NSNumber* key = [NSNumber numberWithUnsignedInteger:task_id];
        task = HTTP2_RETAIN([m_Tasks objectForKey:key]);
        [m_Tasks removeObjectForKey:key];
    }

    if (task == nil)
    {
        return;
    }

    Http2Result result;
    NSError* error = task->m_Error;
    NSHTTPURLResponse* response = task->m_Response;
    NSURL* url = response.URL != nil ? response.URL : task->m_Task.currentRequest.URL;

    result.m_Url = CopyNSString(url.absoluteString);

    if (error != nil)
    {
        const char* kind = ErrorKind(error);
        // The last attempt died before there was a connection to send over
        bool is_unconnected = strcmp(kind, "dns") == 0 || strcmp(kind, "connect") == 0 || strcmp(kind, "invalid_request") == 0;

        result.m_Error = CopyNSString(error.localizedDescription);
        result.m_ErrorKind = Http2_StrDup(kind);
        // "Not sent" needs evidence for the whole history of the request:
        // without the metrics earlier attempts are unknown
        result.m_Sent = !task->m_HasMetrics
            || task->m_IsSentBefore
            || response != nil
            || task->m_Task.countOfBytesSent > 0
            || (task->m_IsLastSent && !is_unconnected);
    }
    else if (response == nil)
    {
        result.m_Error = Http2_StrDup("Not an HTTP response");
        result.m_ErrorKind = Http2_StrDup("invalid_request");
        result.m_Sent = true;
    }
    else
    {
        uint32_t length = (uint32_t)[task->m_Data length];

        result.m_Body = (char*)malloc((size_t)length + 1);

        if (result.m_Body == 0)
        {
            result.m_Error = Http2_StrDup("Out of memory");
            result.m_ErrorKind = Http2_StrDup("memory");
        }
        else
        {
            memcpy(result.m_Body, [task->m_Data bytes], length);
            result.m_Body[length] = '\0';
            result.m_BodyLength = length;
            result.m_Status = (int32_t)response.statusCode;
            result.m_Headers = EncodeHeaders(response, &result.m_HeadersLength);
            result.m_Protocol = CopyNSString(task->m_Protocol);
        }

        result.m_Sent = true;
    }

    Http2_DeliverResult(task->m_Id, &result);

    HTTP2_RELEASE(task);
}

@end

bool Http2Platform_Initialize(HConfigFile config, const Http2Settings* settings)
{
    // One session per process: its connections stay warm across sys.reboot
    if (g_Session != nil)
    {
        return true;
    }

    @autoreleasepool
    {
        int32_t idle = settings->m_ReadTimeout > settings->m_ConnectTimeout ? settings->m_ReadTimeout : settings->m_ConnectTimeout;
        g_IdleTimeout = idle > 0 ? (NSTimeInterval)idle : 60.0;

        NSURLSessionConfiguration* configuration = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        // Silence limit, like read_timeout on Android. The limit of the whole
        // call is options.timeout, applied per request
        configuration.timeoutIntervalForRequest = g_IdleTimeout;
        configuration.HTTPMaximumConnectionsPerHost = settings->m_MaxRequestsPerHost > 0 ? settings->m_MaxRequestsPerHost : 6;
        // No cache and no cookies, like the engine's http.request
        configuration.URLCache = nil;
        configuration.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        configuration.HTTPCookieStorage = nil;
        configuration.HTTPShouldSetCookies = NO;
        configuration.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;

        NSOperationQueue* queue = [[NSOperationQueue alloc] init];
        queue.maxConcurrentOperationCount = 1;
        queue.name = @"com.maningame.http2";

        g_Delegate = [[Http2Delegate alloc] init];
        g_Session = HTTP2_RETAIN([NSURLSession sessionWithConfiguration:configuration delegate:g_Delegate delegateQueue:queue]);

        HTTP2_RELEASE(queue);
    }

    return g_Session != nil;
}

void Http2Platform_Request(const Http2PlatformRequest* request)
{
    @autoreleasepool
    {
        NSString* url_text = NewString(request->m_Url, request->m_UrlLength);
        NSURL* url = url_text != nil ? [NSURL URLWithString:url_text] : nil;

        if (url == nil || url.scheme == nil || url.host == nil)
        {
            DeliverError(request->m_Id, "Invalid url", "invalid_request", false);
            return;
        }

        NSString* method = NewString(request->m_Method, request->m_MethodLength);

        if (method == nil || [method length] == 0)
        {
            DeliverError(request->m_Id, "Invalid method", "invalid_request", false);
            return;
        }

        if (request->m_BodyLength > 0 && ([method isEqualToString:@"GET"] || [method isEqualToString:@"HEAD"]))
        {
            DeliverError(request->m_Id, "method must not have a request body", "invalid_request", false);
            return;
        }

        NSMutableURLRequest* url_request = [NSMutableURLRequest requestWithURL:url];
        url_request.HTTPMethod = method;
        url_request.timeoutInterval = g_IdleTimeout;

        const char* headers = request->m_Headers;
        uint32_t offset = 0;

        while (headers != 0 && offset < request->m_HeadersLength)
        {
            const char* name = headers + offset;
            size_t name_length = strnlen(name, request->m_HeadersLength - offset);
            uint32_t value_offset = offset + (uint32_t)name_length + 1;

            if (value_offset >= request->m_HeadersLength)
            {
                break;
            }

            const char* value = headers + value_offset;
            size_t value_length = strnlen(value, request->m_HeadersLength - value_offset);

            NSString* header_name = NewString(name, (uint32_t)name_length);
            NSString* header_value = NewString(value, (uint32_t)value_length);

            if (header_name != nil && header_value != nil)
            {
                [url_request addValue:header_value forHTTPHeaderField:header_name];
            }

            offset = value_offset + (uint32_t)value_length + 1;
        }

        if (request->m_BodyLength > 0)
        {
            url_request.HTTPBody = [NSData dataWithBytes:request->m_Body length:request->m_BodyLength];
        }

        NSURLSessionDataTask* data_task = [g_Session dataTaskWithRequest:url_request];

        if (data_task == nil)
        {
            DeliverError(request->m_Id, "Failed to start the request", "invalid_request", false);
            return;
        }

        Http2Task* task = [[Http2Task alloc] init];
        task->m_Id = request->m_Id;
        task->m_Task = HTTP2_RETAIN(data_task);
        task->m_Data = [[NSMutableData alloc] init];

        [g_Delegate addTask:task];
        HTTP2_RELEASE(task);

        [data_task resume];
    }
}

// The metrics tell whether the request was sent, and they come to the delegate
// together with the cancelation, so the delegate delivers the result
Http2CancelResult Http2Platform_Cancel(uint64_t id)
{
    if (g_Delegate == nil)
    {
        return HTTP2_CANCEL_SENT;
    }

    @autoreleasepool
    {
        NSURLSessionTask* found = nil;

        @synchronized(g_Delegate)
        {
            for (Http2Task* task in [g_Delegate->m_Tasks allValues])
            {
                if (task->m_Id == id)
                {
                    found = HTTP2_RETAIN(task->m_Task);
                    break;
                }
            }
        }

        [found cancel];
        HTTP2_RELEASE(found);
    }

    // A task that is gone has its result on the way as well
    return HTTP2_CANCEL_PENDING;
}

void Http2Platform_CancelAll()
{
    if (g_Delegate == nil)
    {
        return;
    }

    @autoreleasepool
    {
        NSArray* tasks = nil;

        @synchronized(g_Delegate)
        {
            tasks = [g_Delegate->m_Tasks allValues];
        }

        for (Http2Task* task in tasks)
        {
            [task->m_Task cancel];
        }
    }
}

void Http2Platform_OnActivate(bool is_active)
{
    // NSURLSession tracks network changes and dead connections itself
}

const char* Http2Platform_Name()
{
    return "nsurlsession";
}

#endif // DM_PLATFORM_IOS
