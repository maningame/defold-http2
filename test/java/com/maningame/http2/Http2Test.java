package com.maningame.http2;

import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.UnknownHostException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

import mockwebserver3.MockResponse;
import mockwebserver3.MockWebServer;
import mockwebserver3.RecordedRequest;
import mockwebserver3.SocketEffect;
import okhttp3.Dns;
import okhttp3.OkHttpClient;
import okhttp3.Protocol;
import okio.Buffer;

/**
 * JVM tests of the Java side. No JUnit: run with test/run-java-tests.sh,
 * exit code 1 on the first failed check.
 */
public final class Http2Test {
    static final class Result {
        long id;
        int status;
        byte[] body;
        Map<String, String> headers = new HashMap<>();
        String url;
        String error;
        String errorKind;
        boolean sent;
        String protocol;
    }

    static final class CollectingSink implements Http2.Sink {
        final LinkedBlockingQueue<Result> results = new LinkedBlockingQueue<>();

        @Override
        public void onResult(long id, int status, byte[] body, byte[] headers, byte[] url,
                             byte[] error, String errorKind, boolean sent, String protocol) {
            Result r = new Result();
            r.id = id;
            r.status = status;
            r.body = body;
            r.url = (url != null) ? new String(url, StandardCharsets.UTF_8) : null;
            r.error = (error != null) ? new String(error, StandardCharsets.UTF_8) : null;
            r.errorKind = errorKind;
            r.sent = sent;
            r.protocol = protocol;

            if (headers != null) {
                String[] parts = new String(headers, StandardCharsets.UTF_8).split("\0", -1);

                for (int i = 0; i + 1 < parts.length; i += 2) {
                    r.headers.put(parts[i], parts[i + 1]);
                }
            }

            results.add(r);
        }

        Result take() throws InterruptedException {
            Result r = results.poll(20, TimeUnit.SECONDS);
            check(r != null, "no result within 20 s");
            return r;
        }
    }

    static int passed = 0;

    static void check(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    static void checkEq(Object expected, Object actual, String message) {
        boolean equal = (expected == null) ? actual == null : expected.equals(actual);
        check(equal, message + ": expected <" + expected + ">, got <" + actual + ">");
    }

    static byte[] utf8(String s) {
        return (s != null) ? s.getBytes(StandardCharsets.UTF_8) : null;
    }

    static byte[] headers(String... pairs) {
        StringBuilder sb = new StringBuilder();

        for (String p : pairs) {
            sb.append(p).append('\0');
        }

        return utf8(sb.toString());
    }

    static Http2.Config fastConfig() {
        Http2.Config config = new Http2.Config();
        config.connectTimeoutMs = 3000;
        config.readTimeoutMs = 3000;
        config.writeTimeoutMs = 3000;
        config.pingIntervalMs = 0;
        return config;
    }

    static MockWebServer server() throws Exception {
        MockWebServer server = new MockWebServer();
        server.start(InetAddress.getByName("127.0.0.1"), 0);
        return server;
    }

    static MockWebServer server(Protocol protocol) throws Exception {
        MockWebServer server = new MockWebServer();
        server.setProtocols(Arrays.asList(protocol));
        server.start(InetAddress.getByName("127.0.0.1"), 0);
        return server;
    }

    static Http2 client(Protocol protocol, int maxRequestsPerHost, CollectingSink sink) {
        Http2.Config config = fastConfig();
        config.maxRequestsPerHost = maxRequestsPerHost;
        return new Http2(config, sink, new OkHttpClient.Builder().protocols(Arrays.asList(protocol)));
    }

    // "METHOD /path" of everything the server got
    static List<String> received(MockWebServer s) throws Exception {
        List<String> list = new ArrayList<>();

        for (int i = 0, n = s.getRequestCount(); i < n; i++) {
            RecordedRequest r = s.takeRequest();
            list.add(r.getMethod() + " " + r.getUrl().encodedPath());
        }

        return list;
    }

    static final Protocol[] PROTOCOLS = { Protocol.HTTP_1_1, Protocol.H2_PRIOR_KNOWLEDGE };

    static MockResponse ok(String body) {
        return new MockResponse.Builder().body(body).build();
    }

    interface Case {
        void run() throws Exception;
    }

    static void test(String name, Case body) throws Exception {
        long start = System.nanoTime();
        body.run();
        passed++;
        System.out.printf("ok  %-58s %5.2f s%n", name, (System.nanoTime() - start) / 1e9);
    }

    public static void main(String[] args) throws Exception {
        // Canceled calls are part of the tests, the mock server logs each as a warning
        java.util.logging.Logger.getLogger("").setLevel(java.util.logging.Level.OFF);

        test("GET: status, body, url, protocol, sent", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("hello"));
                CollectingSink sink = new CollectingSink();
                new Http2(fastConfig(), sink).request(7, utf8(s.url("/a?b=1").toString()), utf8("GET"), null, null, 0);
                Result r = sink.take();

                checkEq(7L, r.id, "id");
                checkEq(200, r.status, "status");
                checkEq("hello", new String(r.body, StandardCharsets.UTF_8), "body");
                checkEq(s.url("/a?b=1").toString(), r.url, "url");
                checkEq("http/1.1", r.protocol, "protocol");
                checkEq(null, r.error, "error");
                checkEq(null, r.errorKind, "error kind");
                check(r.sent, "sent");
            }
        });

        test("headers: lower case names, repeated headers joined", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(new MockResponse.Builder().body("ok")
                    .addHeader("X-Track", "1")
                    .addHeader("Set-Cookie", "a=1")
                    .addHeader("Set-Cookie", "b=2")
                    .build());
                CollectingSink sink = new CollectingSink();
                new Http2(fastConfig(), sink).request(1, utf8(s.url("/").toString()), utf8("GET"), null, null, 0);
                Result r = sink.take();

                checkEq("1", r.headers.get("x-track"), "x-track");
                checkEq("a=1, b=2", r.headers.get("set-cookie"), "set-cookie");
                check(!r.headers.containsKey("X-Track"), "no mixed case names");
            }
        });

        test("binary bodies both ways, NUL and invalid UTF-8 intact", () -> {
            byte[] payload = new byte[256];

            for (int i = 0; i < payload.length; i++) {
                payload[i] = (byte) i;
            }

            try (MockWebServer s = server()) {
                s.enqueue(new MockResponse.Builder().body(new Buffer().write(payload)).build());
                CollectingSink sink = new CollectingSink();
                new Http2(fastConfig(), sink).request(1, utf8(s.url("/").toString()), utf8("POST"),
                                                      headers("Content-Type", "application/octet-stream"), payload, 0);
                Result r = sink.take();
                RecordedRequest request = s.takeRequest();

                check(Arrays.equals(payload, request.getBody().toByteArray()), "request body bytes");
                check(Arrays.equals(payload, r.body), "response body bytes");
            }
        });

        test("Content-Type of the game is kept, none is added without it", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("1"));
                s.enqueue(ok("2"));
                CollectingSink sink = new CollectingSink();
                Http2 http = new Http2(fastConfig(), sink);

                http.request(1, utf8(s.url("/").toString()), utf8("POST"),
                             headers("Content-Type", "application/json"), utf8("{\"a\":1}"), 0);
                sink.take();
                checkEq("application/json", s.takeRequest().getHeaders().get("Content-Type"), "json type");

                http.request(2, utf8(s.url("/").toString()), utf8("POST"), null, utf8("a=1"), 0);
                sink.take();
                checkEq(null, s.takeRequest().getHeaders().get("Content-Type"), "no type");
            }
        });

        test("HEAD and DELETE without body, POST without body", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(new MockResponse.Builder().addHeader("Content-Length", "5").build());
                s.enqueue(ok(""));
                s.enqueue(ok(""));
                CollectingSink sink = new CollectingSink();
                Http2 http = new Http2(fastConfig(), sink);

                http.request(1, utf8(s.url("/").toString()), utf8("HEAD"), null, null, 0);
                checkEq(200, sink.take().status, "HEAD status");
                checkEq("HEAD", s.takeRequest().getMethod(), "HEAD method");

                http.request(2, utf8(s.url("/").toString()), utf8("DELETE"), null, null, 0);
                checkEq(200, sink.take().status, "DELETE status");
                checkEq("DELETE", s.takeRequest().getMethod(), "DELETE method");

                http.request(3, utf8(s.url("/").toString()), utf8("POST"), null, null, 0);
                checkEq(200, sink.take().status, "POST status");
                checkEq(0L, s.takeRequest().getBodySize(), "POST empty body");
            }
        });

        test("invalid requests are reported, not thrown", () -> {
            CollectingSink sink = new CollectingSink();
            Http2 http = new Http2(fastConfig(), sink);

            http.request(1, utf8("not a url"), utf8("GET"), null, null, 0);
            Result r = sink.take();
            checkEq(0, r.status, "bad url status");
            checkEq(Http2.ERROR_INVALID_REQUEST, r.errorKind, "bad url kind");
            check(!r.sent, "bad url not sent");
            check(r.error != null && !r.error.isEmpty(), "bad url error text");

            http.request(2, utf8("http://127.0.0.1/"), utf8("GET"), null, utf8("body"), 0);
            checkEq(Http2.ERROR_INVALID_REQUEST, sink.take().errorKind, "GET with body kind");

            http.request(3, utf8("http://127.0.0.1/"), utf8("GET"), headers("Bad Name", "x"), null, 0);
            checkEq(Http2.ERROR_INVALID_REQUEST, sink.take().errorKind, "bad header name kind");
        });

        test("non ASCII header values are sent as UTF-8", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("ok"));
                CollectingSink sink = new CollectingSink();
                new Http2(fastConfig(), sink).request(1, utf8(s.url("/").toString()), utf8("GET"),
                                                      headers("X-Name", "Ёжик"), null, 0);
                checkEq(200, sink.take().status, "status");
                checkEq("Ёжик", s.takeRequest().getHeaders().get("X-Name"), "header value");
            }
        });

        test("POST is not repeated after a broken pooled connection", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("warmup"));
                s.enqueue(new MockResponse.Builder().body("lost")
                    .onResponseStart(new SocketEffect.CloseSocket()).build());
                s.enqueue(ok("second"));
                CollectingSink sink = new CollectingSink();
                Http2 http = new Http2(fastConfig(), sink);

                http.request(1, utf8(s.url("/warmup").toString()), utf8("GET"), null, null, 0);
                checkEq(200, sink.take().status, "warmup");

                http.request(2, utf8(s.url("/purchase").toString()), utf8("POST"), null, utf8("price=1"), 0);
                Result r = sink.take();
                Thread.sleep(300);

                checkEq(0, r.status, "status");
                checkEq(Http2.ERROR_IO, r.errorKind, "kind");
                check(r.sent, "sent");
                checkEq(2, s.getRequestCount(), "server got the POST once");
            }
        });

        test("GET is still retried after a broken pooled connection", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("warmup"));
                s.enqueue(new MockResponse.Builder().body("lost")
                    .onResponseStart(new SocketEffect.CloseSocket()).build());
                s.enqueue(ok("second"));
                CollectingSink sink = new CollectingSink();
                Http2 http = new Http2(fastConfig(), sink);

                http.request(1, utf8(s.url("/warmup").toString()), utf8("GET"), null, null, 0);
                sink.take();

                http.request(2, utf8(s.url("/section").toString()), utf8("GET"), null, null, 0);
                Result r = sink.take();

                checkEq(200, r.status, "status");
                checkEq("second", new String(r.body, StandardCharsets.UTF_8), "body");
                checkEq(3, s.getRequestCount(), "retried once");
            }
        });

        test("timeout limits the whole call, not socket silence", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(new MockResponse.Builder().body("0123456789")
                    .throttleBody(1, 1, TimeUnit.SECONDS).build());
                CollectingSink sink = new CollectingSink();
                long start = System.nanoTime();
                new Http2(fastConfig(), sink).request(1, utf8(s.url("/").toString()), utf8("GET"), null, null, 2000);
                Result r = sink.take();
                double elapsed = (System.nanoTime() - start) / 1e9;

                checkEq(0, r.status, "status");
                checkEq(Http2.ERROR_TIMEOUT, r.errorKind, "kind");
                check(r.sent, "sent");
                check(elapsed > 1.5 && elapsed < 3.5, "elapsed " + elapsed);
            }
        });

        test("DNS failure: kind dns, not sent", () -> {
            CollectingSink sink = new CollectingSink();
            new Http2(fastConfig(), sink).request(1, utf8("https://no-such-host.invalid/"), utf8("POST"), null, utf8("x"), 0);
            Result r = sink.take();

            checkEq(0, r.status, "status");
            checkEq(Http2.ERROR_DNS, r.errorKind, "kind");
            check(!r.sent, "not sent");
        });

        test("refused connection: kind connect, not sent", () -> {
            int port;

            try (ServerSocket socket = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"))) {
                port = socket.getLocalPort();
            }

            CollectingSink sink = new CollectingSink();
            new Http2(fastConfig(), sink).request(1, utf8("http://127.0.0.1:" + port + "/"), utf8("POST"), null, utf8("x"), 0);
            Result r = sink.take();

            checkEq(Http2.ERROR_CONNECT, r.errorKind, "kind");
            check(!r.sent, "not sent");
        });

        test("POST without retries still falls back to the next address", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("reached"));
                final int port = s.getPort();
                Dns dns = hostname -> {
                    if (!"multi.test".equals(hostname)) {
                        throw new UnknownHostException(hostname);
                    }

                    List<InetAddress> addresses = new ArrayList<>();
                    // Nothing listens on 127.0.0.2, the server is bound to 127.0.0.1
                    addresses.add(InetAddress.getByAddress("multi.test", new byte[] {127, 0, 0, 2}));
                    addresses.add(InetAddress.getByAddress("multi.test", new byte[] {127, 0, 0, 1}));
                    return addresses;
                };

                CollectingSink sink = new CollectingSink();
                new Http2(fastConfig(), sink, new OkHttpClient.Builder().dns(dns))
                    .request(1, utf8("http://multi.test:" + port + "/"), utf8("POST"), null, utf8("x"), 0);
                Result r = sink.take();

                checkEq(200, r.status, "status");
                checkEq(1, s.getRequestCount(), "one request");
            }
        });

        test("cancelAll: kind canceled", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(new MockResponse.Builder().body("late").headersDelay(5, TimeUnit.SECONDS).build());
                CollectingSink sink = new CollectingSink();
                Http2 http = new Http2(fastConfig(), sink);

                http.request(1, utf8(s.url("/").toString()), utf8("GET"), null, null, 0);
                Thread.sleep(300);
                http.cancelAll();
                Result r = sink.take();

                checkEq(0, r.status, "status");
                checkEq(Http2.ERROR_CANCELED, r.errorKind, "kind");
            }
        });

        test("redirect: url is the final address", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(new MockResponse.Builder().code(302).addHeader("Location", "/final").build());
                s.enqueue(ok("final"));
                CollectingSink sink = new CollectingSink();
                new Http2(fastConfig(), sink).request(1, utf8(s.url("/start").toString()), utf8("GET"), null, null, 0);
                Result r = sink.take();

                checkEq(200, r.status, "status");
                checkEq(s.url("/final").toString(), r.url, "url");
            }
        });

        test("HTTP/2: protocol reported, names lower case", () -> {
            try (MockWebServer s = new MockWebServer()) {
                s.setProtocols(Arrays.asList(Protocol.H2_PRIOR_KNOWLEDGE));
                s.start(InetAddress.getByName("127.0.0.1"), 0);
                s.enqueue(new MockResponse.Builder().body("h2").addHeader("X-Track", "0").build());
                CollectingSink sink = new CollectingSink();
                new Http2(fastConfig(), sink, new OkHttpClient.Builder().protocols(Arrays.asList(Protocol.H2_PRIOR_KNOWLEDGE)))
                    .request(1, utf8(s.url("/").toString()), utf8("POST"), null, utf8("x"), 0);
                Result r = sink.take();

                checkEq(200, r.status, "status");
                checkEq("h2_prior_knowledge", r.protocol, "protocol");
                checkEq("0", r.headers.get("x-track"), "x-track");
            }
        });

        test("evictIdle drops pooled connections", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("1"));
                s.enqueue(ok("2"));
                CollectingSink sink = new CollectingSink();
                Http2 http = new Http2(fastConfig(), sink);

                http.request(1, utf8(s.url("/").toString()), utf8("GET"), null, null, 0);
                sink.take();
                http.evictIdle();
                http.request(2, utf8(s.url("/").toString()), utf8("GET"), null, null, 0);
                sink.take();

                s.takeRequest();
                checkEq(1, s.takeRequest().getConnectionIndex(), "second request on a new connection");
            }
        });

        test("503 with Retry-After: 0 is repeated for GET only", () -> {
            for (Protocol p : PROTOCOLS) {
                for (String method : new String[] { "POST", "PUT", "PATCH", "DELETE", "HEAD", "GET" }) {
                    try (MockWebServer s = server(p)) {
                        s.enqueue(new MockResponse.Builder().code(503).addHeader("Retry-After", "0").build());
                        s.enqueue(ok(""));
                        CollectingSink sink = new CollectingSink();
                        byte[] body = Http2.requiresBody(method) ? utf8("x") : null;
                        client(p, 16, sink).request(1, utf8(s.url("/a").toString()), utf8(method), null, body, 0);
                        Result r = sink.take();
                        boolean isGet = "GET".equals(method);

                        checkEq(isGet ? 200 : 503, r.status, p + " " + method + " status");
                        checkEq(isGet ? 2 : 1, s.getRequestCount(), p + " " + method + " requests");

                        if (!isGet) {
                            checkEq("0", r.headers.get("retry-after"), "the game sees Retry-After");
                            check(!r.headers.toString().contains("hidden"), "no helper header");
                        }
                    }
                }
            }
        });

        test("408, 421, 429 with Retry-After: 0: POST is not repeated", () -> {
            for (Protocol p : PROTOCOLS) {
                for (int code : new int[] { 408, 421, 429 }) {
                    try (MockWebServer s = server(p)) {
                        s.enqueue(new MockResponse.Builder().code(code).addHeader("Retry-After", "0").build());
                        s.enqueue(ok(""));
                        CollectingSink sink = new CollectingSink();
                        client(p, 16, sink).request(1, utf8(s.url("/a").toString()), utf8("POST"), null, utf8("x"), 0);

                        checkEq(code, sink.take().status, p + " status");
                        checkEq(1, s.getRequestCount(), p + " " + code + " requests");
                    }
                }
            }
        });

        test("redirects: 301-303 turn POST into GET, 307 and 308 keep it", () -> {
            for (Protocol p : PROTOCOLS) {
                for (int code : new int[] { 301, 302, 303, 307, 308 }) {
                    try (MockWebServer s = server(p)) {
                        s.enqueue(new MockResponse.Builder().code(code).addHeader("Location", "/b").build());
                        s.enqueue(new MockResponse.Builder().code(503).addHeader("Retry-After", "0").build());
                        s.enqueue(ok("third"));
                        CollectingSink sink = new CollectingSink();
                        client(p, 16, sink).request(1, utf8(s.url("/a").toString()), utf8("POST"), null, utf8("x"), 0);

                        checkEq(503, sink.take().status, p + " " + code + " status");
                        checkEq(Arrays.asList("POST /a", (code < 307 ? "GET" : "POST") + " /b"), received(s),
                                p + " " + code);
                    }
                }
            }
        });

        test("redirect to a dead address: the POST was sent", () -> {
            int port;

            try (ServerSocket socket = new ServerSocket(0)) {
                port = socket.getLocalPort();
            }

            for (String target : new String[] { "http://127.0.0.1:" + port + "/", "http://no-such-host.invalid/" }) {
                try (MockWebServer s = server()) {
                    s.enqueue(new MockResponse.Builder().code(307).addHeader("Location", target).build());
                    CollectingSink sink = new CollectingSink();
                    new Http2(fastConfig(), sink).request(1, utf8(s.url("/").toString()), utf8("POST"), null, utf8("x"), 0);
                    Result r = sink.take();

                    checkEq(target.contains("invalid") ? Http2.ERROR_DNS : Http2.ERROR_CONNECT, r.errorKind, "kind");
                    check(r.sent, "sent before the redirect");
                }
            }
        });

        test("a queued call past its deadline is never sent", () -> {
            for (Protocol p : PROTOCOLS) {
                try (MockWebServer s = server(p)) {
                    s.enqueue(new MockResponse.Builder().body("first").headersDelay(400, TimeUnit.MILLISECONDS).build());
                    s.enqueue(ok("second"));
                    CollectingSink sink = new CollectingSink();
                    Http2 http = client(p, 1, sink);
                    http.request(1, utf8(s.url("/first").toString()), utf8("GET"), null, null, 0);
                    http.request(2, utf8(s.url("/second").toString()), utf8("POST"), null, utf8("x"), 100);

                    checkEq(200, sink.take().status, "first");
                    Result r = sink.take();
                    checkEq(Http2.ERROR_TIMEOUT, r.errorKind, "kind");
                    check(!r.sent, "not sent");
                    checkEq(1, s.getRequestCount(), "requests");
                }
            }
        });

        test("cancel of a queued call: at once, not sent", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(new MockResponse.Builder().body("first").headersDelay(400, TimeUnit.MILLISECONDS).build());
                s.enqueue(ok("second"));
                CollectingSink sink = new CollectingSink();
                Http2 http = client(Protocol.HTTP_1_1, 1, sink);
                http.request(1, utf8(s.url("/first").toString()), utf8("GET"), null, null, 0);
                http.request(2, utf8(s.url("/second").toString()), utf8("POST"), null, utf8("x"), 0);

                checkEq(false, http.cancel(2), "sent");
                checkEq(false, http.cancel(2), "sent, canceled again");
                checkEq(200, sink.take().status, "first");
                checkEq(Http2.ERROR_CANCELED, sink.take().errorKind, "kind");
                checkEq(1, s.getRequestCount(), "requests");
                checkEq(true, http.cancel(2), "unknown id: may have been sent");
            }
        });

        test("cancel in a slow DNS lookup: at once, not sent", () -> {
            try (MockWebServer s = server()) {
                s.enqueue(ok("x"));
                CollectingSink sink = new CollectingSink();
                Dns dns = host -> {
                    try {
                        Thread.sleep(400);
                    } catch (InterruptedException e) {
                        throw new UnknownHostException("interrupted");
                    }
                    return Arrays.asList(InetAddress.getByName("127.0.0.1"));
                };
                Http2 http = new Http2(fastConfig(), sink, new OkHttpClient.Builder().dns(dns));
                http.request(1, utf8("http://slow.test:" + s.getPort() + "/"), utf8("POST"), null, utf8("x"), 0);
                Thread.sleep(100);
                long start = System.nanoTime();
                checkEq(false, http.cancel(1), "sent");
                check(System.nanoTime() - start < 100_000_000L, "cancel does not wait for DNS");
                checkEq(false, sink.take().sent, "sent in the result");
                checkEq(0, s.getRequestCount(), "requests");
            }
        });

        test("cancel while sending and while reading: sent", () -> {
            try (ServerSocket silent = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"));
                 MockWebServer s = server()) {
                CollectingSink sink = new CollectingSink();
                Http2 http = new Http2(fastConfig(), sink);
                http.request(1, utf8("http://127.0.0.1:" + silent.getLocalPort() + "/"), utf8("POST"), null,
                             new byte[16 << 20], 0);
                s.enqueue(new MockResponse.Builder().body("0123456789").throttleBody(1, 1, TimeUnit.SECONDS).build());
                http.request(2, utf8(s.url("/").toString()), utf8("GET"), null, null, 0);
                Thread.sleep(300);

                for (int id = 1; id <= 2; id++) {
                    checkEq(true, http.cancel(id), "sent " + id);
                    Result r = sink.take();
                    checkEq((long) id, r.id, "id");
                    checkEq(Http2.ERROR_CANCELED, r.errorKind, "kind " + id);
                    check(r.sent, "sent in the result " + id);
                }
            }
        });

        test("cancel race: a call reported as not sent never arrives", () -> {
            for (Protocol p : PROTOCOLS) {
                try (MockWebServer s = server(p)) {
                    s.setDispatcher(new mockwebserver3.Dispatcher() {
                        @Override
                        public MockResponse dispatch(RecordedRequest request) {
                            return ok("x");
                        }
                    });
                    CollectingSink sink = new CollectingSink();
                    Http2 http = client(p, 8, sink);
                    java.util.Set<String> notSent = new java.util.HashSet<>();
                    java.util.Random random = new java.util.Random(1);
                    int count = 1500;

                    for (int id = 1; id <= count; id++) {
                        http.request(id, utf8(s.url("/" + id).toString()), utf8("POST"), null, utf8("x"), 0);
                        int victim = Math.max(1, id - random.nextInt(12));

                        if (!http.cancel(victim)) {
                            notSent.add("POST /" + victim);
                        }
                    }

                    java.util.Set<Long> ids = new java.util.HashSet<>();

                    for (int i = 0; i < count; i++) {
                        check(ids.add(sink.take().id), "one result per call");
                    }

                    Thread.sleep(100);
                    check(sink.results.isEmpty(), "no extra results");
                    check(notSent.size() > 50 && notSent.size() < count, "both outcomes seen: " + notSent.size());

                    for (String line : received(s)) {
                        check(!notSent.contains(line), p + ": reported as not sent, but arrived: " + line);
                    }
                }
            }
        });

        test("an exception inside OkHttp is a failure, not a crash", () -> {
            List<Throwable> uncaught = java.util.Collections.synchronizedList(new ArrayList<>());
            Thread.setDefaultUncaughtExceptionHandler((t, e) -> uncaught.add(e));
            CollectingSink sink = new CollectingSink();
            Error[] memory = { null };
            Dns dns = host -> {
                if (memory[0] != null) {
                    throw memory[0];
                }
                throw new SecurityException("missing INTERNET permission");
            };
            Http2 http = new Http2(fastConfig(), sink, new OkHttpClient.Builder().dns(dns));
            http.request(1, utf8("http://a.test/"), utf8("GET"), null, null, 0);
            Result r = sink.take();
            checkEq(Http2.ERROR_IO, r.errorKind, "kind");
            check(r.error.contains("INTERNET"), r.error);
            check(!r.sent, "not sent");

            memory[0] = new OutOfMemoryError("Java heap space");
            http.request(2, utf8("http://a.test/"), utf8("GET"), null, null, 0);
            checkEq(Http2.ERROR_MEMORY, sink.take().errorKind, "out of memory kind");
            Thread.sleep(100);
            checkEq(0, uncaught.size(), "uncaught exceptions");
            Thread.setDefaultUncaughtExceptionHandler(null);
        });

        System.out.println(passed + " tests passed");
        System.exit(0);
    }
}
