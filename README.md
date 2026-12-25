<p align="center">
  <img alt="HTTP/2 for Defold" src=".github/media/banner.png" width="100%">
</p>

<p align="center">
  <a href="https://github.com/maningame/defold-http2/releases"><img alt="Release" src="https://img.shields.io/github/v/release/maningame/defold-http2?style=flat-square&label=release&color=FFD100"></a>
  <img alt="Defold 1.12.4+" src="https://img.shields.io/badge/Defold-1.12.4%2B-111314?style=flat-square">
  <img alt="Android, iOS" src="https://img.shields.io/badge/platform-Android%20%7C%20iOS-111314?style=flat-square">
  <img alt="MIT" src="https://img.shields.io/badge/license-MIT-111314?style=flat-square">
</p>

<p align="center"><b>English</b> · <a href="README.ru.md">Русский</a></p>

`http.request` with HTTP/2: the same arguments and the same response, sent through
[OkHttp](https://square.github.io/okhttp/) 5 on Android and `NSURLSession` on iOS. You get HTTP/2, gzip, connection
reuse, fast IPv6 to IPv4 fallback, a timeout for the whole request and no silent repeats of POST, none of which the
engine's own HTTP/1.1 client has. On other platforms `http2.request` calls `http.request`, so game code needs no
platform checks.

| | |
|---|---|
| Transport | OkHttp 5.5.1 on Android, NSURLSession on iOS |
| Defold | 1.12.4 and newer |
| Platforms | Android 5.0+, iOS · elsewhere the call goes to `http.request` |
| Requires | nothing |

## Install

Add to `game.project` → **Project → Dependencies**, then **Project → Fetch Libraries**:

```ini
https://github.com/maningame/defold-http2/archive/refs/tags/2.0.3.zip
```

## Quick start

```lua
http2.request("https://example.com/api", "POST", function(self, id, response)
  if response.status == 0 then
    print("failed:", response.error_kind, response.error, "safe to repeat:", response.sent == false)
    return
  end

  print(response.status, response.protocol, response.headers["content-type"])
end, { ["Content-Type"] = "application/json" }, json.encode({ a = 1 }), { timeout = 10 })
```

## Setup

Optional, `game.project` section `[http2]`:

| Key | Default | |
|---|---|---|
| `connect_timeout` | 10 | seconds to open a connection (Android) |
| `read_timeout` | 10 | longest silence while waiting for data |
| `write_timeout` | 10 | longest stall while sending (Android) |
| `max_requests_per_host` | 16 | requests to one host at once, the rest wait |
| `max_idle_connections` | 5 | idle connections in the pool (Android) |
| `keep_alive_duration` | 5 | minutes an idle connection is kept (Android) |
| `ping_interval` | 30 | seconds between HTTP/2 pings, so a dead connection is closed instead of hanging the next request (Android) |
| `log` | 0 | one log line per request: method, url without the query, status, protocol, time, size |

- Android needs `android.minimum_sdk_version` 21 or higher. It is the default since Defold 1.12.4; older projects
  that still have 19 fail to build.
- On Android idle connections are dropped when the app returns from at least 10 seconds in the background.

## API

| Call | What it does |
|---|---|
| `http2.request(url, method, callback, [headers], [post_data], [options])` | Same as [`http.request`](https://defold.com/ref/stable/http/); calls `callback(self, id, response)` once |
| `http2.backend` | Transport in use: `"okhttp"`, `"nsurlsession"` or `"http"` |

The response has the fields of `http.request` and three more:

| Field | |
|---|---|
| `status` | HTTP status, `0` when there is no response |
| `response` | body, binary safe; absent when `options.path` is set |
| `path` | `options.path`; the body is written there for status 200 only |
| `headers` | names in lower case, repeated headers joined with `", "` |
| `url` | final url after redirects |
| `range_start`, `range_end`, `document_size` | from `Content-Range`, otherwise the whole body |
| `error` | error text, only on failure |
| `error_kind` | only on failure: `dns`, `connect`, `timeout`, `ssl`, `io`, `canceled`, `invalid_request`, `file`, `memory` |
| `sent` | `false` only when no attempt and no redirect of the request was sent, so repeating it is safe. `true` also when that is not certain |
| `protocol` | `h2`, `http/1.1`, `h3` (iOS) |

`error_kind`, `sent` and `protocol` come from the native transports only and are absent when the call went to
`http.request`.

| Option | |
|---|---|
| `timeout` | limit of the **whole** request in seconds, from the call on: waiting in the queue, DNS, connecting, sending and reading. Default `network.http_timeout` (0 = none) |
| `path` | save the body to this file, through a temporary file, for status 200 only |
| `report_progress`, `proxy` | the request goes to `http.request`, which implements them |
| `ignore_cache`, `chunked_transfer` | ignored: there is no HTTP cache, the transport picks the encoding |

Editor hints: `http2/api/http2.script_api`. Every call on one screen: `example/`.

## How it differs from http.request

- **POST is not retried silently.** OkHttp repeats a request whose pooled connection broke after sending, or that got
  503 with `Retry-After: 0`. Here only GET keeps that; for other methods the server may already have executed the
  first attempt. A broken connection comes back as `status = 0` with `sent = true`, a 503 as it is, and the game
  decides whether to repeat. On iOS the system may still repeat methods HTTP calls idempotent, PUT and DELETE among
  them ([Apple QA1941](https://developer.apple.com/library/archive/qa/qa1941/_index.html)). No client can promise
  that the server executes an action once: use an idempotency key for purchases and the like.
- **Redirects are followed**, unlike in `http.request`. 301, 302 and 303 turn a POST into a GET; 307 and 308 send it
  again, with its body, to the new address, because the server asked for that.
- **Headers go along with a redirect, to another host too.** On Android only `Authorization` is removed then; a token
  in a header of your own reaches the new host. Redirect only to hosts you trust.
- **A timeout is delivered by the extension update**, so it is as precise as a frame. While the app is in the
  background nothing is delivered; on Android a request that is overdue by then is not sent.
- **Content-Type is whatever the game sets.** Without the header the body goes untyped on Android, like with
  `http.request`; iOS adds `application/x-www-form-urlencoded` itself.
- **Compression is automatic.** Don't set `Accept-Encoding` yourself: OkHttp then leaves the body compressed.
- **Plain `http://` follows the platform policy**: Android 9+ cleartext rules and iOS App Transport Security. The
  engine's client ignores both.
- **The script owns the callback.** If the script instance is deleted before the response, the callback is not
  called, the same as with `http.request`.
- After `sys.reboot` requests of the previous Lua state are canceled and their results dropped; the connection pool
  survives.
- **A body that does not fit into memory is a failure, not a crash.** The engine runs the extension update outside a
  protected call, so the response goes to Lua inside `lua_cpcall`. When Lua runs out of memory for it, the callback
  gets `status = 0`, `error_kind = "memory"` and the body size in `error`, like a broken connection; the engine's
  client would exit the app there.

## Migrating from 1.x

- The callback is `function(self, id, response)` instead of `function(self, response)`.
- `response.error` is `nil` on success instead of `""`; header names are always lower case.
- The 6th argument `options` works (`timeout`, `path`).
- The body is sent as is, with no implicit `application/x-www-form-urlencoded` Content-Type.
- `http2` exists on every platform, `if http2 and is_android()` checks can go.

## Tests

- `test/run-java-tests.sh`: the Java side on the JVM against MockWebServer, 27 cases (no repeat of POST, redirects,
  deadlines, canceling at every stage, error kinds, binary bodies; HTTP/1.1 and HTTP/2), plus a check that the JNI names and signatures in the C++ code match
  the compiled classes.
- `test/run-native-tests.sh`: the shared C++ layer on Lua 5.1 under ASan and UBSan, 26 cases (delivery, timeouts, ownership of
  callbacks across `sys.reboot`, 2000 results from 4 threads, `options.path`, forwarding to `http.request`, app focus
  events, a body over the Lua memory limit), twice: on the extension declaration and engine events of Defold 1.14.2 and on those of 1.12.4–1.14.1.
- The iOS transport is built for every release, but has not been run on a device yet.
- In the engine: run this project with `--config=test.exit=1`, exit code 0 means every request in `example/`
  passed, on headless Linux on Defold 1.14.1 and 1.14.2. Builds checked on Defold 1.12.4, 1.13.0, 1.14.1 and 1.14.2
  for Android and iOS.

## License

MIT © Maningame. Made by [Maningame](https://github.com/maningame) ·
[all our Defold extensions](https://defold.com/authors/maningame/)

<sub>Android robot in the banner is reproduced from work created and shared by Google, CC BY 3.0.</sub>
