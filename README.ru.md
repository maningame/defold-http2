<p align="center">
  <img alt="HTTP/2 for Defold" src=".github/media/banner.png" width="100%">
</p>

<p align="center">
  <a href="https://github.com/maningame/defold-http2/releases"><img alt="Release" src="https://img.shields.io/github/v/release/maningame/defold-http2?style=flat-square&label=release&color=FFD100"></a>
  <img alt="Defold 1.12.4+" src="https://img.shields.io/badge/Defold-1.12.4%2B-111314?style=flat-square">
  <img alt="Android, iOS" src="https://img.shields.io/badge/platform-Android%20%7C%20iOS-111314?style=flat-square">
  <img alt="MIT" src="https://img.shields.io/badge/license-MIT-111314?style=flat-square">
</p>

<p align="center"><a href="README.md">English</a> · <b>Русский</b></p>

`http.request` с HTTP/2: те же аргументы и тот же ответ, а запрос идёт через [OkHttp](https://square.github.io/okhttp/) 5
на Android и `NSURLSession` на iOS. Это даёт HTTP/2, gzip, переиспользование соединений, быстрый откат с IPv6 на IPv4,
срок на весь запрос и никаких тихих повторов POST — у движкового клиента HTTP/1.1 ничего этого нет. На остальных
платформах `http2.request` вызывает `http.request`, поэтому проверки платформы в коде игры не нужны.

| | |
|---|---|
| Транспорт | OkHttp 5.5.1 на Android, NSURLSession на iOS |
| Defold | 1.12.4 и новее |
| Платформы | Android 5.0+, iOS · на остальных вызов уходит в `http.request` |
| Зависимости | нет |

## Подключение

В `game.project` → **Project → Dependencies**, затем **Project → Fetch Libraries**:

```ini
https://github.com/maningame/defold-http2/archive/refs/tags/2.1.0.zip
```

## Быстрый старт

```lua
http2.request("https://example.com/api", "POST", function(self, id, response)
  if response.status == 0 then
    print("сбой:", response.error_kind, response.error, "можно повторить:", response.sent == false)
    return
  end

  print(response.status, response.protocol, response.headers["content-type"])
end, { ["Content-Type"] = "application/json" }, json.encode({ a = 1 }), { timeout = 10 })
```

## Настройка

Необязательная, секция `[http2]` в `game.project`:

| Ключ | По умолчанию | |
|---|---|---|
| `connect_timeout` | 10 | секунд на открытие соединения (Android) |
| `read_timeout` | 10 | самая долгая тишина в ожидании данных |
| `write_timeout` | 10 | самая долгая остановка при отправке (Android) |
| `max_requests_per_host` | 16 | запросов к одному хосту одновременно, остальные ждут |
| `max_idle_connections` | 5 | простаивающих соединений в пуле (Android) |
| `keep_alive_duration` | 5 | минут живёт простаивающее соединение (Android) |
| `ping_interval` | 30 | секунд между пингами HTTP/2: мёртвое соединение закрывается, а не вешает следующий запрос (Android) |
| `log` | 0 | строка в лог на запрос: метод, адрес без query, статус, протокол, время, размер |

- Android нужен `android.minimum_sdk_version` не ниже 21. С Defold 1.12.4 это значение по умолчанию; старые проекты, где
  осталось 19, не соберутся.
- На Android простаивающие соединения сбрасываются, когда приложение возвращается после 10 секунд и больше в фоне.

## API

| Вызов | Что делает |
|---|---|
| `http2.request(url, method, callback, [headers], [post_data], [options])` | То же, что [`http.request`](https://defold.com/ref/stable/http/); вызывает `callback(self, id, response)` один раз |
| `http2.cancel(id)` | Отменяет запрос по числу, которое вернул `http2.request`. `true`, если запрос ещё шёл |
| `http2.backend` | Транспорт: `"okhttp"`, `"nsurlsession"` или `"http"` |

В ответе поля `http.request` и ещё три:

| Поле | |
|---|---|
| `status` | код HTTP, `0`, если ответа нет |
| `response` | тело, бинарные данные целы; нет, если задан `options.path` |
| `path` | `options.path`; тело пишется туда только при статусе 200 |
| `headers` | имена в нижнем регистре, повторы склеены через `", "` |
| `url` | конечный адрес после редиректов |
| `range_start`, `range_end`, `document_size` | из `Content-Range`, иначе всё тело |
| `error` | текст ошибки, только при сбое |
| `error_kind` | только при сбое: `dns`, `connect`, `timeout`, `ssl`, `io`, `canceled`, `invalid_request`, `file`, `memory`, `too_large` |
| `sent` | `false`, только если не ушла ни одна попытка и ни один редирект запроса: повторять безопасно. Если уверенности нет, тоже `true` |
| `protocol` | `h2`, `http/1.1`, `h3` (iOS) |

`error_kind`, `sent` и `protocol` дают только нативные транспорты; когда вызов ушёл в `http.request`, их нет.

| Опция | |
|---|---|
| `timeout` | срок **всего** запроса в секундах с момента вызова: очередь, DNS, соединение, отправка и чтение. По умолчанию `network.http_timeout` (0 — без срока) |
| `path` | писать тело сразу в файл, только при статусе 200 |
| `max_response_size` | предел тела в байтах **после распаковки**, больше — сбой `too_large`. По умолчанию предела нет |
| `report_progress` | звать коллбэк и с прогрессом |
| `proxy` | запрос уходит в `http.request`, который это умеет |
| `ignore_cache`, `chunked_transfer` | не действуют: HTTP-кеша нет, кодировку выбирает транспорт |

Отмена, файлы и прогресс вместе:

```lua
local id = http2.request(url, "GET", function(self, _, response)
  if response.bytes_total then
    -- Прогресс: bytes_sent, bytes_received, bytes_total; -1, если длина неизвестна
    if response.bytes_total > 0 then
      set_bar(response.bytes_received / response.bytes_total)
    end
    return
  end

  print(response.status, response.error_kind, response.path)
end, nil, nil, { path = path, report_progress = true, timeout = 0, max_response_size = 100 * 1024 * 1024 })

http2.cancel(id)
```

- **Отмена.** Коллбэк приходит один раз, в одном из следующих кадров, а не из `cancel`: `status = 0`,
  `error_kind = "canceled"`. Неизвестный, завершённый и уже отменённый запрос дают `false`; если ответ уже пришёл, но ещё
  не доставлен, коллбэк получит ответ. Отмена не отзывает запрос с сервера: дошёл ли он, говорит `sent`. Когда вызов ушёл
  в `http.request`, `http2.request` номера не возвращает, а `http2.cancel(nil)` ничего не делает.
- **Файл.** Тело пишется вне главного потока во временный файл рядом с целевым и в памяти не держится. Целевой файл
  заменяется целиком и только в случае успеха; при сбое, отмене и таймауте прежний остаётся. Временный файл удаляется, а
  если приложение убили посреди загрузки — при следующей загрузке в тот же путь. Если записать не удалось, приходит
  `error_kind = "file"`, а `status` остаётся ответом сервера.
- **Прогресс** приходит не чаще раза в кадр, последний — перед ответом. При сжатом ответе длина неизвестна.
- **Большая загрузка** не уложится в `network.http_timeout`: задайте ей свой `timeout` или 0. Молчащее соединение всё
  равно оборвёт `read_timeout`.

Подсказки редактора: `http2/api/http2.script_api`. Все вызовы на одном экране: `example/`.

## Чем отличается от http.request

- **POST сам не повторяется.** OkHttp повторяет запрос, если соединение из пула оборвалось после отправки или пришёл 503
  с `Retry-After: 0`. Здесь это осталось только у GET: в остальных случаях сервер мог уже выполнить первую попытку.
  Обрыв приходит как `status = 0` с `sent = true`, 503 — как есть, и повторять ли, решает игра. На iOS система всё же
  может повторить методы, которые HTTP считает идемпотентными, в том числе PUT и DELETE
  ([Apple QA1941](https://developer.apple.com/library/archive/qa/qa1941/_index.html)). Что сервер выполнит действие
  ровно один раз, не обещает ни один клиент: для покупок и подобного нужен ключ идемпотентности.
- **Редиректы выполняются**, в отличие от движкового `http.request`. 301, 302 и 303 превращают POST в GET; 307 и 308 отправляют его
  вместе с телом по новому адресу: об этом просит сам сервер.
- **Заголовки уходят и по редиректу на чужой хост.** На Android при этом убирается только `Authorization`, а токен в
  своём заголовке дойдёт до нового хоста. Перенаправляйте только туда, чему доверяете.
- **Таймаут приходит из обновления расширения**, то есть с точностью до кадра. Пока приложение в фоне, ничего не
  доставляется; на Android запрос, просроченный к этому времени, не отправляется.
- **Content-Type — тот, что задала игра.** Без заголовка тело на Android уходит без типа, как у `http.request`; iOS сам
  ставит `application/x-www-form-urlencoded`.
- **Сжатие включено само.** Не ставьте `Accept-Encoding` руками: тогда OkHttp оставит тело сжатым.
- **Открытый `http://` подчиняется политике платформы**: cleartext на Android 9+ и App Transport Security на iOS.
  Движковый клиент их не замечает.
- **Коллбэк принадлежит скрипту.** Если экземпляр скрипта удалён до ответа, коллбэк не вызывается, как у `http.request`.
- После `sys.reboot` запросы прежнего Lua-состояния отменяются, их результаты отбрасываются; пул соединений живёт дальше.
- **Тело, которому не хватило памяти, — сбой, а не падение.** Движок зовёт обновление расширения вне защищённого
  вызова, поэтому ответ передаётся в Lua внутри `lua_cpcall`. Если Lua не хватило памяти на тело, коллбэк получает
  `status = 0`, `error_kind = "memory"` и размер тела в `error`, как при обрыве связи; движковый клиент здесь закрыл бы
  приложение.

## Переход с 1.x

- Коллбэк `function(self, id, response)` вместо `function(self, response)`.
- `response.error` при успехе `nil`, а не `""`; имена заголовков всегда в нижнем регистре.
- Шестой аргумент `options` работает (`timeout`, `path`).
- Тело уходит как есть: Content-Type `application/x-www-form-urlencoded` сам больше не ставится.
- `http2` есть на всех платформах, проверки `if http2 and is_android()` можно убрать.

## Тесты

- `test/run-java-tests.sh`: Java-часть на JVM против MockWebServer, 31 случай (POST не повторяется, редиректы,
  сроки, отмена на каждом этапе, виды ошибок, бинарные тела; HTTP/1.1 и HTTP/2) и сверка имён и сигнатур JNI из C++ со скомпилированными классами.
- `test/run-native-tests.sh`: общий C++-слой на Lua 5.1 под ASan и UBSan, 29 случаев (доставка, таймауты, отмена, прогресс, владение коллбэками
  через `sys.reboot`, 2000 ответов из 4 потоков, `options.path`, передача в `http.request`, фокус приложения, тело сверх памяти Lua), дважды и ещё раз под ThreadSanitizer:
  на объявлении расширения и событиях движка из Defold 1.14.2 и на тех, что были в 1.12.4–1.14.1.
- `test/run-jni-tests.sh`: слой JNI и OkHttp на обычной Java под `-Xcheck:jni`, 11 случаев против локального сервера.
- `test/run-apple-tests.sh`: те же случаи для транспорта iOS, запускаются вручную на Mac, где `NSURLSession` тот же.
  Ещё не запускались: транспорт iOS собирается к каждому выпуску, но ни на macOS, ни на устройстве не проверен.
- В движке: запустите проект с `--config=test.exit=1`, код выхода 0 значит, что все запросы `example/` прошли, на Linux
  без окна — на Defold 1.14.1 и 1.14.2. Сборка проверена на Defold 1.12.4, 1.13.0, 1.14.1 и 1.14.2 для Android и iOS.

## Лицензия

MIT © Maningame. Сделано [Maningame](https://github.com/maningame) ·
[все наши расширения Defold](https://defold.com/authors/maningame/)

<sub>Робот Android на шапке воспроизведён по работе Google, CC BY 3.0.</sub>
