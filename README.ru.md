<!-- Бейджи: статус CI, язык C++26 (P2996), лицензия MIT (см. LICENSE) -->
[![CI](https://github.com/taipan-cpp/taipan/actions/workflows/ci.yml/badge.svg)](https://github.com/taipan-cpp/taipan/actions/workflows/ci.yml)
[![C++26 (P2996 Reflection)](https://img.shields.io/badge/C%2B%2B26-P2996%20Reflection-blue?logo=cplusplus)](https://github.com/taipan-cpp/taipan)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

# taipan

**Язык / Language:** [English](README.md) | [Русский](README.ru.md)

**`taipan` v0.1** — модульный веб-микрофреймворк для C++26 без внешних зависимостей:
потоковый разбор JSON на корутинах C++20, статическая рефлексия (`P2996`) и
структурные аннотации (`P3394`) для декларативного маппинга DTO, валидация
Fail-Fast и автоматическая генерация `/openapi.json` — построенный вокруг
**DDD (Ports & Adapters)** и **IDD (Intent-Driven & Interface-Driven Development)**,
так что одна кодовая база работает в трёх масштабах: **Local → Enterprise → Cloud**.

```cpp
#include "taipan/codec/annotations.hpp"   // P3394 структурные аннотации — без макросов, без кодогенерации
#include "taipan/web/router.hpp"          // байты тела потоково проходят через лексер — без DOM
#include "taipan/http1/server.hpp"
struct EchoRequest {
    [[=taipan::openapi::min_length{1}]] [[=taipan::openapi::max_length{128}]] std::string message;
};
struct EchoResponse { std::string message; };
int main(int argc, char* argv[]) {
    taipan::core::Router router;
    // parse_into<EchoRequest> вытягивает байты тела лениво — без промежуточного DOM;
    // первое нарушение аннотации отклоняется Fail-Fast с 422 до запуска обработчика.
    router.post<EchoRequest, EchoResponse>("/echo",
        [](const taipan::core::RequestHead&, const EchoRequest& req) -> taipan::core::HandlerResult<EchoResponse> {
            return EchoResponse{std::string{"echo: "} + req.message};
        }, 200);
    taipan::http1::Http1Server server{router};
    server.start(8080);                       // GET /openapi.json генерируется из маршрутов, без макросов
    server.join();
}
```

Базовая линия **v0.1** проходит **102/102 тестов под ASan + UBSan**
(`cmake --preset default`, затем `ctest --test-dir build --output-on-failure --timeout 10`):
`taipan::codec` (Волна 1), `taipan::core` + домен RealWorld (Волна 2),
`taipan::http1` (Волна 3), `http2_nghttp2` (Волна 4), а поверх порта
`IoEngine` — реактор **`EpollEngine`** (Волна 5.1) с фреймером
**`taipan::http2_raw`** без внешних зависимостей и его статической таблицей
**HPACK** (Волна 5.2, h2c E2E RealWorld, per-stream `RST_STREAM` при Fail-Fast),
плюс набор приёмочных тестов **`examples/techempower`** (thread-per-core
TechEmpower, Волна 5.3: 6 тестов с живыми сокетами, 102/102 всего).

Стерильное ядро (`taipan::codec`, `taipan::core`) ничего не знает об
ОС-сокетах, epoll/io_uring или конкретной версии HTTP; конкретные адаптеры
(`EpollEngine`/`IoUringEngine`, `taipan::http1`, `taipan::http2_raw`,
`taipan::client`, `StdioTransport` для MCP) подключаются к его порт-контрактам.
Входящие байты вытягиваются лениво через корутинный лексер — без промежуточного
DOM на горячем пути — а первое нарушение аннотации запускает `AbortSignal`,
поэтому транспорт обрезает поток (`RST_STREAM` в HTTP/2, закрытие сокета в
HTTP/1.1), не дочитывая остаток тела.

Каждый push в `main` и каждый pull request запускает
[.github/workflows/ci.yml](.github/workflows/ci.yml) в контейнере `ubuntu:26.04`
с `g++-16`: **проверка стерильного ядра** (`libs/stream_codec/include`
и `libs/web_core/include` не должны содержать включений `<sys/`, `<netinet/`,
`<unistd.h>`), затем `cmake --preset default && cmake --build build -j 4` и
`ctest --test-dir build --output-on-failure --timeout 10`.
PR также получают автоматический архитектурный ревью от Gemini
([ai-review.yml](.github/workflows/ai-review.yml)) — мягко пропускается, когда
`secrets.GEMINI_API_KEY` отсутствует или endpoint возвращает HTTP 429.

## Быстрый старт (30 строк)

`POST /echo` с типизированным DTO: маршрутизатор сам потоково пропускает тело
через `parse_into<EchoRequest>`, аннотации `min_length`/`max_length`
проверяются Fail-Fast (`""` или сообщение из 200 символов отвечают `422` до
запуска обработчика), а `GET /openapi.json` генерируется из зарегистрированных
маршрутов.

```cpp
#include "taipan/http1/server.hpp"
#include "taipan/web/router.hpp"
#include "taipan/codec/annotations.hpp"

struct EchoRequest {
    [[=taipan::openapi::min_length{1}]] [[=taipan::openapi::max_length{128}]] std::string message;
};
struct EchoResponse { std::string message; };

int main(int argc, char* argv[])
{
    std::uint16_t port = 8080;
    for (int i = 1; i < argc; ++i)
        if (std::string{argv[i]} == "--port" && i + 1 < argc)
            port = static_cast<std::uint16_t>(std::stoi(argv[++i]));

    taipan::core::Router router;
    router.post<EchoRequest, EchoResponse>(
        "/echo",
        [](const taipan::core::RequestHead&, const EchoRequest& req) -> taipan::core::HandlerResult<EchoResponse> {
            return EchoResponse{std::string{"echo: "} + req.message};
        },
        200);

    taipan::http1::Http1Server server{router};
    server.start(port);
    std::cout << "quickstart: слушаю 127.0.0.1:" << server.bound_port() << " (POST /echo, GET /openapi.json)\n";
    server.join();
    return 0;
}
```

```sh
cmake --preset default && cmake --build build --target quickstart_http1_server
./build/examples/quickstart/quickstart_http1_server --port 8080
curl -d '{"message":"hello"}' http://127.0.0.1:8080/echo        # 200 {"message":"echo: hello"}
curl -d '{"message":""}' http://127.0.0.1:8080/echo            # 422 Fail-Fast (min_length 1)
curl http://127.0.0.1:8080/openapi.json                        # сгенерированная спецификация OpenAPI 3.1
```

Тот же маршрут работает без изменений на `taipan::http2_raw` (h2c,
мультиплексированные потоки, per-stream `RST_STREAM` при Fail-Fast, статический
HPACK) — в `main.cpp` меняется только класс сервера.

## Примеры

- **`examples/quickstart`** — описанный выше обход `POST /echo` + `GET /openapi.json`
  в 30 строк (также работает без изменений на `taipan::http2_raw`).
- **`examples/realworld`** — набор тестов домена RealWorld (Волна 2): register/login,
  CRUD статей с генерацией slug, валидация Fail-Fast, round-trip chunked-тела
  и сгенерированный `/openapi.json` — 57/57 тестов.
- **`examples/techempower`** — thread-per-core сервер бенчмарка TechEmpower
  (`SO_REUSEPORT` + один `EpollEngine` на воркер, HTTP/1.1 keep-alive + pipelining,
  динамическое тело `/json` через `to_json` из P2996, литеральный `/plaintext`
  "Hello, World!", обязательные заголовки `Server`/RFC-7231 `Date`, корректное
  завершение по SIGTERM на всех воркерах). Его приёмочный набор запускает бинарник
  на порту, назначенном ядром, и управляет им через сырого loopback-клиента:
  маршруты `/json` и `/plaintext`, проверки заголовков, путь `/nope` → 404,
  два конвейерных GET, вырезанных из одной записи по их значениям
  `Content-Length`, и SIGTERM → exit 0. Локальные замеры на базовой линии v0.1
  (8 воркеров): **~431k RPS (`/plaintext`)**, **~426k RPS (`/json`)**,
  медианная задержка **p50 ~163 µs**, **p99 < 2 ms**. См. [ROADMAP.md](ROADMAP.md), шаг 1.

## Архитектура: одна кодовая база, три масштаба

| Измерение | 1. Local (`Local / Edge`) | 2. Enterprise (`Enterprise / On-Premise`) | 3. Online (`Cloud / Highload`) |
| --- | --- | --- | --- |
| **Точка входа** | `cmd/main_local.cpp` | `cmd/main_enterprise.cpp` | `cmd/main_cloud.cpp` |
| **Транспорт и I/O** | `StdioTransport` (MCP) или `taipan::http1` на `localhost` | `taipan::http2_raw` + `EpollEngine` | thread-per-core (`SO_REUSEPORT` + `io_uring`), нативный TLS 1.3 (`ALPN h2`) |
| **Хранилище** | `InMemoryRepository` (`std::shared_mutex`) или SQLite | PostgreSQL с пулом соединений и транзакциями | неблокирующий шардированный `libpq` + кэширование |
| **Middleware** | минимальный конвейер (логирование) | корпоративные JWT / mTLS, W3C `traceparent`, `/metrics` | ограничитель скорости, таймауты Slowloris, квоты фреймов |
| **Поставка** | один бинарник для CLI / desktop | статическая сборка (`-static-libstdc++ -static-libgcc`) для корпоративных / «консервных» Linux-дистрибутивов | multi-stage Docker (`distroless`, `-O3 -flto -march=x86-64-v3`) |

Полное обоснование, диаграмма инверсии зависимостей и гарантии безопасности
находятся в [ARCHITECTURE.md](ARCHITECTURE.md); инварианты ограниченных
контекстов (и правило стерильного ядра) — в [INTENTS.md](INTENTS.md).

## Сборка

Требуется **g++-16** (рефлексия C++26, `-freflection`) и CMake 3.30+. Три
готовых пресета живут в [CMakePresets.json](CMakePresets.json):

```sh
cmake --preset default     # Debug, g++-16, -std=c++26 -freflection -fsanitize=address,undefined
cmake --preset release     # Release, -std=c++26 -freflection -O3 -flto
cmake --preset static-linux # Release, статические libstdc++/libgcc для «консервных» / корпоративных Linux-дистрибутивов
cmake --build build -j
ctest --test-dir build --output-on-failure --timeout 10   # 102/102 тестов на базовой линии v0.1
```

Каждый набор тестов компилируется и запускается под ASan + UBSan (см.
`CTestCustom.cmake` для политики кодов выхода LSAN); покрытие парсера
расширяется целями `libFuzzer` (`fuzz_json_stream`, `fuzz_http2_frame`),
отслеживаемыми в Волне 5.

## Подключение через FetchContent

```cmake
include(FetchContent)
FetchContent_Declare(
    taipan
    GIT_REPOSITORY https://github.com/taipan-cpp/taipan.git
    GIT_TAG v0.1
)
FetchContent_MakeAvailable(taipan)

target_link_libraries(my_app PRIVATE taipan::http1 taipan::core)   # taipan::codec / taipan::http2_raw / taipan::io::epoll по необходимости
```

`taipan::codec` распространяет `-freflection` как INTERFACE, поэтому
рефлексивные ступени (`parse_into<T>`, `to_json<T>`, фрагменты схемы OpenAPI)
«оживают» ровно в тех единицах трансляции, где регистрируются конкретные DTO, —
сама библиотека остаётся собираемой любым тулчейном.

## Дорожная карта

Волна 5 завершает историю I/O без внешних зависимостей ([ROADMAP.md](ROADMAP.md),
Ветка A). Поставленная часть v0.1 — `libs/io/epoll` (`EpollEngine` за портом
`taipan::core::IoEngine`) и `http2_raw` + статический HPACK (Волна 5.2) поверх
него, плюс thread-per-core сервер TechEmpower `examples/techempower` и его
приёмочный набор из 6 тестов — готова и покрыта набором 102/102. Оставшиеся
шаги Волны 5, все заведены как GitHub issues (`help wanted` приветствуется):

- **Волна 5.3 — `IoUringEngine`** (`liburing`, тот же порт-контракт `IoEngine`, что у `EpollEngine`);
- **Волна 5.4 — встраиваемый C-ABI `libtenon`**, открывающий маршрутизаторы `taipan::core` и рефлексивные DTO хостам на чистом C;
- **Волна 5.5 — симметричный клиент `taipan::client`** (HTTP/1.1, мультиплексированный HTTP/2, потоковый SSE, отсечение Fail-Fast);
- **Фаззинг:** `fuzz_json_stream` и `fuzz_http2_frame` под `libFuzzer` как ночной CI-заг;
- **Бенчмарки:** `HTTP Arena` → `TechEmpower` — приёмочный набор `examples/techempower`
  (`/json`, `/plaintext`, заголовки, путь 404, pipelining одной записью, SIGTERM exit 0) готов;
  неблокирующий `libpq` и PR в TechEmpower — следующие;
- **Кроссплатформенные адаптеры `IoEngine`:** `taipan::io::kqueue` (macOS/BSD) и `taipan::io::iocp` (Windows).

Промежуточный мост `http2_nghttp2` был удалён в Волне 5.2, когда фреймер
`http2_raw` без внешних зависимостей взял на себя h2c E2E путь RealWorld;
временная выписка `deps/` ушла вместе с ним. Статус по пунктам и деревья
Веток B/C/D живут в `ROADMAP.md`.

## Лицензия

[MIT](LICENSE) — Copyright (c) 2026 taipan-cpp.
