# Changelog

## 2.1.0 — 2026-12-25

Existing calls keep working, no changes are needed in a game.

- `http2.request` returns a request id, `http2.cancel(id)` cancels the request: one callback with
  `error_kind = "canceled"`, `sent` tells whether the server may have got it.
- `options.path` streams the body to the disk off the main thread. It used to be held in memory in full, several times
  over, and written by the main thread. Every download has a temporary file of its own; the target is replaced only on
  success. A 50 MB download needs less than 16 MB of Java heap.
- `options.report_progress` is native on Android and iOS, with `bytes_sent`, `bytes_received` and `bytes_total` like in
  `http.request`. It used to send the request through `http.request`, without HTTP/2.
- `options.max_response_size` limits the body after decompression, `error_kind = "too_large"`.
- A body of known length takes half as much memory on Android: 50 MB fit into a 60 MB Java heap, 2.0 needed over 80 MB.
  On iOS the body goes to the shared layer without a copy.
- `range_start`, `range_end` and `document_size` are right for files over 2 GB.
- Tests: the JNI layer under `-Xcheck:jni`, ThreadSanitizer, transport cases shared by Android and iOS.
- The iOS side is built but has not been run yet, neither on macOS nor on a device.

## 2.0.3 — 2026-12-25

- Android: a POST, or any method but GET, is no longer sent again when the server answers 503 with `Retry-After: 0`.
  OkHttp did that by itself, `retryOnConnectionFailure(false)` does not cover it. The game gets the 503.
- `options.timeout` counts from the call of `http2.request`. On Android it started only when the request left the
  OkHttp queue: with every slot taken a POST with a 0.1 s limit was sent 0.9 s later and succeeded. A slow DNS lookup
  held the timeout back as well. A request that timed out in the queue is not sent anymore.
- iOS: `sent` is `true` when the request went out and only the redirect target failed with a DNS or connection error.
  It was `false`, which allowed the game to repeat a POST the server had already seen.
- Android: `error_kind = "memory"`, not `io`, when the Java heap cannot hold the response; iOS likewise.
- Android: an error while the response is being converted, or an unexpected exception inside OkHttp, is a failure of
  that request. The callback was lost and the exception left the OkHttp thread, which ends the app.
- Android: every JNI call that may throw is checked before the next one; a request that got no memory comes as
  `memory`, not `invalid_request`.
- README: how redirects treat the method and the headers, what iOS may repeat by itself.
- Tests: 27 Java and 26 native cases.
- The iOS changes are built but have not been run yet.

## 2.0.2 — 2026-12-22

- A response body that does not fit into the Lua memory no longer exits the app. The engine runs the extension update
  outside a protected call, and a Lua error there, "not enough memory" above all, reached the panic handler: on a
  32-bit Android phone with 2 GB the app closed at a large API response. The response now goes to Lua inside
  `lua_cpcall`; when memory runs out, garbage is collected and the callback gets a failure like a broken connection:
  `status = 0`, `error_kind = "memory"`, the body size in `error`, `sent` as it was. The current script instance is
  restored after such an error.
- Android: a body the native side could not copy comes as `error_kind = "memory"` instead of `io`.

## 2.0.1 — 2026-12-16

- Defold 1.14.2 no longer warns `Extension 'Http2' uses deprecated FExtensionOnEvent and ExtensionEvent`: on 1.14.2
  and newer the extension is declared through a register callback and listens to the generic engine events. Window
  focus lost and gained, the old `DEACTIVATEAPP` and `ACTIVATEAPP`, still time the background on Android and drop idle
  connections after 10 s or more. Defold 1.12.4–1.14.1 keep the old declaration.

## 2.0.0 — 2026-12-08

The API of `http.request`, a native transport on iOS, and the network behaviour fixed. Breaking: see Migrating from
1.x in the README.

- `http2.request(url, method, callback, [headers], [post_data], [options])` takes the arguments of `http.request` and
  calls `callback(self, id, response)` with its fields: `status`, `response` or `path`, `headers`, `url`, `range_start`,
  `range_end`, `document_size`. Extra fields: `error_kind`, `sent` (`false` means the request never reached the
  network), `protocol`. `error` is present only on failure.
- `http2` exists on every platform: without a native transport, and for `report_progress` and `proxy`, the call goes
  to `http.request`. `http2.backend` tells which transport is in use.
- iOS: `NSURLSession`, HTTP/2 and HTTP/3, system gzip/br.
- Android: OkHttp 5.5.1 (was 4.12.0). Fast IPv6/IPv4 fallback, up to 16 requests per host, HTTP/2 pings, idle
  connections dropped after the app spent 10 s or more in the background. One client per process, it survives
  `sys.reboot`; calls of the previous Lua state are canceled.
- Only GET is repeated silently on a broken connection; POST and other methods come back as a failure with
  `sent = true`.
- `options.timeout` limits the whole request; the default is `network.http_timeout`. `options.path` saves the body to
  a file for status 200, through a temporary file.
- Bodies are binary safe both ways: they cross JNI as `byte[]`, not as modified UTF-8 strings.
- The `Content-Type` header of the game is kept (was replaced with `application/x-www-form-urlencoded`), no type is
  added without it. `HEAD` works. Header names are lower case, repeated headers are joined.
- New settings `write_timeout`, `max_requests_per_host`, `ping_interval`. `log` prints one line per request without
  the query, headers and bodies; the OkHttp logging interceptor is gone.
- ProGuard keep rules, `http2/api/http2.script_api`, the library folder renamed to `http2/`.
- Needs `android.minimum_sdk_version` 21, the default since Defold 1.12.4.

## 1.x

Untagged releases of the former `defold-okhttp`: OkHttp 4.12.0 on Android only, own callback
`function(self, response)`, timeouts only in `game.project`.
