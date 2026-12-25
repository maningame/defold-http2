package com.maningame.http2;

/**
 * JNI entry point. The native side registers the native methods with RegisterNatives
 * and creates the client once per process through create().
 */
public final class Http2Bridge {
    private Http2Bridge() {
    }

    static native void nativeResult(long id, int status, byte[] body, long bodyLength, byte[] headers, byte[] url,
                                    byte[] error, String errorKind, boolean sent, String protocol, byte[] tempPath);

    static native void nativeProgress(long id, long sent, long received, long total);

    private static final Http2.Sink NATIVE_SINK = new Http2.Sink() {
        @Override
        public void onResult(long id, int status, byte[] body, long bodyLength, byte[] headers, byte[] url,
                             byte[] error, String errorKind, boolean sent, String protocol, byte[] tempPath) {
            nativeResult(id, status, body, bodyLength, headers, url, error, errorKind, sent, protocol, tempPath);
        }

        @Override
        public void onProgress(long id, long sent, long received, long total) {
            nativeProgress(id, sent, received, total);
        }
    };

    public static Http2 create(long connectTimeoutMs,
                               long readTimeoutMs,
                               long writeTimeoutMs,
                               int maxIdleConnections,
                               long keepAliveMs,
                               int maxRequestsPerHost,
                               long pingIntervalMs) {
        Http2.Config config = new Http2.Config();
        config.connectTimeoutMs = connectTimeoutMs;
        config.readTimeoutMs = readTimeoutMs;
        config.writeTimeoutMs = writeTimeoutMs;
        config.maxIdleConnections = maxIdleConnections;
        config.keepAliveMs = keepAliveMs;
        config.maxRequestsPerHost = maxRequestsPerHost;
        config.pingIntervalMs = pingIntervalMs;

        return new Http2(config, NATIVE_SINK);
    }
}
