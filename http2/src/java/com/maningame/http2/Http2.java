package com.maningame.http2;

import java.io.IOException;
import java.io.InterruptedIOException;
import java.net.ConnectException;
import java.net.NoRouteToHostException;
import java.net.PortUnreachableException;
import java.net.SocketTimeoutException;
import java.net.UnknownHostException;
import java.net.UnknownServiceException;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

import javax.net.ssl.SSLException;

import okhttp3.Call;
import okhttp3.Callback;
import okhttp3.ConnectionPool;
import okhttp3.Dispatcher;
import okhttp3.EventListener;
import okhttp3.Headers;
import okhttp3.MediaType;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.RequestBody;
import okhttp3.Response;
import okhttp3.ResponseBody;

/**
 * HTTP client of the extension. Plain Java on top of OkHttp, with no Android
 * or JNI dependencies, so the whole request logic runs in JVM tests.
 *
 * Every request ends with exactly one Sink.onResult call, including requests
 * that could not be built: request() never throws for bad input.
 */
public final class Http2 {
    public interface Sink {
        /**
         * @param status    HTTP status, 0 if there is no response
         * @param body      response body, null if there is no response
         * @param headers   "name\0value\0" pairs in UTF-8, names in lower case,
         *                  repeated headers joined with ", "
         * @param url       final url after redirects (UTF-8)
         * @param error     error text (UTF-8), null on success
         * @param errorKind one of the ERROR_* constants, null on success
         * @param sent      the request started going out to the server
         * @param protocol  "h2", "http/1.1" etc., null if there is no response
         */
        void onResult(long id, int status, byte[] body, byte[] headers, byte[] url,
                      byte[] error, String errorKind, boolean sent, String protocol);
    }

    public static final String ERROR_DNS = "dns";
    public static final String ERROR_CONNECT = "connect";
    public static final String ERROR_TIMEOUT = "timeout";
    public static final String ERROR_SSL = "ssl";
    public static final String ERROR_IO = "io";
    public static final String ERROR_CANCELED = "canceled";
    public static final String ERROR_INVALID_REQUEST = "invalid_request";

    public static final class Config {
        public long connectTimeoutMs = 10_000;
        public long readTimeoutMs = 10_000;
        public long writeTimeoutMs = 10_000;
        public int maxIdleConnections = 5;
        public long keepAliveMs = 5 * 60_000;
        public int maxRequestsPerHost = 16;
        public long pingIntervalMs = 30_000;
    }

    // Per call state, reachable from the shared EventListener through the request tag
    private static final class CallState {
        final AtomicBoolean isSent = new AtomicBoolean(false);
    }

    private static final EventListener EVENTS = new EventListener() {
        @Override
        public void requestHeadersStart(Call call) {
            CallState state = call.request().tag(CallState.class);

            if (state != null) {
                state.isSent.set(true);
            }
        }
    };

    private final Sink sink;
    // GET requests keep OkHttp's silent retry on a broken connection. Every
    // other method goes through a client without it: the server may already
    // have executed the first attempt, and only the game knows whether a
    // repeat is safe. Both clients share one pool and one dispatcher
    private final OkHttpClient retryClient;
    private final OkHttpClient noRetryClient;
    private final Map<Long, Call> calls = new ConcurrentHashMap<>();

    public Http2(Config config, Sink sink) {
        this(config, sink, null);
    }

    // The builder hook lets tests swap the DNS
    Http2(Config config, Sink sink, OkHttpClient.Builder base) {
        this.sink = sink;

        Dispatcher dispatcher = new Dispatcher();
        dispatcher.setMaxRequests(Math.max(64, config.maxRequestsPerHost));
        dispatcher.setMaxRequestsPerHost(Math.max(1, config.maxRequestsPerHost));

        OkHttpClient.Builder builder = (base != null) ? base : new OkHttpClient.Builder();

        this.retryClient = builder
            .dispatcher(dispatcher)
            .connectionPool(new ConnectionPool(Math.max(0, config.maxIdleConnections),
                                               Math.max(1, config.keepAliveMs),
                                               TimeUnit.MILLISECONDS))
            .connectTimeout(config.connectTimeoutMs, TimeUnit.MILLISECONDS)
            .readTimeout(config.readTimeoutMs, TimeUnit.MILLISECONDS)
            .writeTimeout(config.writeTimeoutMs, TimeUnit.MILLISECONDS)
            .pingInterval(config.pingIntervalMs, TimeUnit.MILLISECONDS)
            .eventListener(EVENTS)
            .retryOnConnectionFailure(true)
            .build();

        this.noRetryClient = retryClient.newBuilder()
            .retryOnConnectionFailure(false)
            .build();
    }

    private static String utf8(byte[] bytes) {
        return (bytes != null) ? new String(bytes, StandardCharsets.UTF_8) : "";
    }

    private static byte[] utf8(String text) {
        return (text != null) ? text.getBytes(StandardCharsets.UTF_8) : null;
    }

    private static String errorMessage(Throwable e) {
        String message = e.getMessage();

        return (message != null) ? message : e.getClass().getName();
    }

    static String errorKind(Throwable e, boolean isCanceled) {
        if (e instanceof UnknownHostException) {
            return ERROR_DNS;
        }

        // Call timeout is an InterruptedIOException("timeout"), socket timeouts
        // are SocketTimeoutException, both are timeouts for the game
        if (e instanceof SocketTimeoutException) {
            return ERROR_TIMEOUT;
        }

        if (isCanceled) {
            return (e instanceof InterruptedIOException) ? ERROR_TIMEOUT : ERROR_CANCELED;
        }

        if (e instanceof InterruptedIOException) {
            return ERROR_TIMEOUT;
        }

        if (e instanceof SSLException) {
            return ERROR_SSL;
        }

        // UnknownServiceException: cleartext traffic forbidden by the network
        // security policy, the connection is never opened
        if (e instanceof ConnectException
            || e instanceof NoRouteToHostException
            || e instanceof PortUnreachableException
            || e instanceof UnknownServiceException) {
            return ERROR_CONNECT;
        }

        return ERROR_IO;
    }

    static boolean permitsBody(String method) {
        return !("GET".equals(method) || "HEAD".equals(method));
    }

    static boolean requiresBody(String method) {
        return "POST".equals(method)
            || "PUT".equals(method)
            || "PATCH".equals(method)
            || "PROPPATCH".equals(method)
            || "REPORT".equals(method);
    }

    // "name\0value\0" pairs. Names are lower cased like the engine's
    // http.request does, repeated headers are joined (RFC 9110, 5.3)
    static byte[] encodeHeaders(Headers headers) {
        Map<String, StringBuilder> joined = new LinkedHashMap<>();

        for (int i = 0; i < headers.size(); i++) {
            String name = headers.name(i).toLowerCase(Locale.ROOT);
            StringBuilder value = joined.get(name);

            if (value == null) {
                joined.put(name, new StringBuilder(headers.value(i)));
            } else {
                value.append(", ").append(headers.value(i));
            }
        }

        StringBuilder out = new StringBuilder();

        for (Map.Entry<String, StringBuilder> entry : joined.entrySet()) {
            out.append(entry.getKey()).append('\0').append(entry.getValue()).append('\0');
        }

        return utf8(out.toString());
    }

    private void fail(long id, String url, Throwable e, String kind, boolean isSent) {
        sink.onResult(id, 0, null, null, utf8(url), utf8(errorMessage(e)), kind, isSent, null);
    }

    /**
     * Starts a request. Called on the engine main thread.
     *
     * @param headers   "name\0value\0" pairs in UTF-8, may be null
     * @param body      request body, null or empty for none
     * @param timeoutMs time limit of the whole call, 0 for none
     */
    public void request(final long id, byte[] url, byte[] method, byte[] headers, byte[] body, long timeoutMs) {
        final String urlText = utf8(url);
        final String methodText = utf8(method);
        final CallState state = new CallState();
        Request request;

        try {
            Headers.Builder headersBuilder = new Headers.Builder();
            MediaType contentType = null;

            if (headers != null && headers.length > 0) {
                String[] parts = utf8(headers).split("\0", -1);

                for (int i = 0; i + 1 < parts.length; i += 2) {
                    String name = parts[i];
                    String value = parts[i + 1];

                    // The engine sends header values as raw bytes, so non ASCII
                    // values are allowed here too
                    headersBuilder.addUnsafeNonAscii(name, value);

                    if ("content-type".equalsIgnoreCase(name)) {
                        contentType = MediaType.parse(value);
                    }
                }
            }

            RequestBody requestBody = null;
            boolean hasBody = body != null && body.length > 0;

            // The body keeps the game's Content-Type: OkHttp replaces the header
            // with the body's type, so the type is taken from the header itself.
            // Without a Content-Type header the body goes untyped, like the
            // engine's http.request sends it
            if (hasBody) {
                if (!permitsBody(methodText)) {
                    throw new IllegalArgumentException("method " + methodText + " must not have a request body");
                }

                requestBody = RequestBody.create(body, contentType);
            } else if (requiresBody(methodText)) {
                requestBody = RequestBody.create(new byte[0], contentType);
            }

            request = new Request.Builder()
                .url(urlText)
                .headers(headersBuilder.build())
                .method(methodText, requestBody)
                .tag(CallState.class, state)
                .build();
        } catch (Exception e) {
            fail(id, urlText, e, ERROR_INVALID_REQUEST, false);
            return;
        }

        OkHttpClient client = "GET".equals(methodText) ? retryClient : noRetryClient;
        final Call call = client.newCall(request);

        if (timeoutMs > 0) {
            call.timeout().timeout(timeoutMs, TimeUnit.MILLISECONDS);
        }

        calls.put(id, call);

        call.enqueue(new Callback() {
            @Override
            public void onFailure(Call call, IOException e) {
                calls.remove(id);
                fail(id, urlText, e, errorKind(e, call.isCanceled()), state.isSent.get());
            }

            @Override
            public void onResponse(Call call, Response response) {
                byte[] bytes;

                // A body that breaks off halfway is a failed request, not a
                // short success: status 0 and the error, like a connection failure
                // Throwable, not only IOException: an OutOfMemoryError on a huge
                // body would otherwise skip the result and kill the OkHttp thread
                try (ResponseBody responseBody = response.body()) {
                    bytes = responseBody.bytes();
                } catch (Throwable e) {
                    calls.remove(id);
                    fail(id, urlText, e, errorKind(e, call.isCanceled()), true);
                    return;
                }

                calls.remove(id);
                sink.onResult(id,
                              response.code(),
                              bytes,
                              encodeHeaders(response.headers()),
                              utf8(response.request().url().toString()),
                              null,
                              null,
                              true,
                              response.protocol().toString());
            }
        });
    }

    /** Cancels every call in flight (extension finalize). Their results still arrive, as canceled */
    public void cancelAll() {
        for (Call call : calls.values()) {
            call.cancel();
        }
    }

    /**
     * Drops idle connections. Called when the app comes back from the background:
     * a pooled connection may have died with a NAT timeout or a network switch,
     * and the first request on it would hang until the read timeout
     */
    public void evictIdle() {
        retryClient.connectionPool().evictAll();
    }
}
