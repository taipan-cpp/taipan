# Roadmap: `taipan`

Дорожная карта развития модульного zero-dependency фреймворка на C++20 корутинах и статической рефлексии C++26 (`P2996` + `P3394`), спроектированного по принципам **DDD (Ports & Adapters)**, **IDD** и **волнового TDD**.

---

## Дерево зависимостей (Architecture & Execution DAG)

~~~~text
taipan (Фундамент)
├── [x] Волна 1: Потоковый кодек (taipan::codec)
├── [x] Волна 2: Веб-ядро и домен RealWorld (taipan::core)
├── [x] Волна 3: Транспорт HTTP/1.1 (taipan::http1)
├── [x] Волна 4: HTTP/2 на базе libnghttp2 (промежуточный мост, 70/70 тестов)
└── [x] Точка синхронизации: Ребрендинг в taipan + экспорт CMake (FetchContent)
    │
    ├── ВЕТВЬ A: Zero-Dependency движок, Клиент и Highload (Этапы 1.5 и 3)
    │   ├── Волна 5.1: IoEngine + EpollEngine (<sys/epoll.h>)
    │   │   └── [x] готово: порт IoEngine + реактор EpollEngine — libs/io/epoll (Волна 5.1, тесты в libs/io/epoll/tests)
    │   │   └── Community (help wanted): IoUringEngine (liburing)
    │   └── Волна 5.2: Бинарный фреймер http2_raw (h2c + статический HPACK)
    │       └── [x] готово: h2c-фреймер + HPACK поверх EpollEngine — libs/transports/http2_raw (Волна 5.2, E2E RealWorld по h2c)
    │       ├── Фаззинг парсеров (fuzz_json_stream, fuzz_http2_frame)
    │       ├── Симметричный клиент: taipan::client (HTTP/1.1, HTTP/2 multiplex, SSE)
    │       └── Продакшен-защита: Graceful Shutdown + таймауты (Slowloris)
    │           └── Архитектура thread-per-core (SO_REUSEPORT + пулы буферов)
    │               └── Бенчмарки: HTTP Arena -> TechEmpower (plaintext, json, libpq + PR)
    │                   └── Этап 5 [Пост-релиз] (Enterprise & Shared-Nothing):
    │                       ├── Ветвь Drogon: Рефлексивный ORM (taipan::sql), WebSockets, JWT/CORS, AWS-LC TLS 1.3
    │                       └── Ветвь Seastar: Shared-Nothing (NUMA, SPSC/MPSC), io_uring Multishot, AF_XDP/DPDK
    │
    ├── ВЕТВЬ B: Open Source, Три масштаба развёртывания и Observability (Этап 2)
    │   ├── [x] examples/quickstart (30 строк) + README.md — готово к v0.1 (examples/quickstart/, README.md)
    │   ├── [ ] статья на Хабре с живыми примерами на g++-16
    │   ├── Три масштаба: CMakePresets.json + examples/scalable_app (local / enterprise / cloud + Wasm domain)
    │   │   └── [x] CMakePresets.json: профили default / release / static-linux (Astra Linux) — готово к v0.1
    │   │   └── Рецепты vcpkg / Conan + Static Linux build (Astra Linux)
    │   ├── Middleware: W3C traceparent + метрики Prometheus (/metrics)
    │   └── Двусторонний OpenAPI: генератор TS/Python клиентов + импорт C++26 DTO из чужого openapi.json
    │
    └── ВЕТВЬ C: C++26 MCP SDK и AI Harness (Этап 4, репо taipan-harness)
        └── Инициализация репо taipan-harness + изоляция libs/taipan_mcp
            └── Ядро MCP (JSON-RPC 2.0, Client + Server) + P2996 Tool Schemas
                └── Транспорты MCP: StdioTransport + Streamable HTTP/SSE (на базе taipan::client)
                    ├── examples/realworld_mcp_server
                    │   └── Вынос taipan-cpp/taipan-mcp в отдельный Open Source репо
                    └── AI Harness: Потоковый LLM SSE-клиент (Fail-Fast) + Sandbox + Loop Watchdog
                        └── Пост-релиз: libclang-индексатор + Multi-Agent режим
~~~~

---

## Детализация по этапам

### Этап 1. Фундаментальное ядро и сетевые транспорты (Волны 1–5)
- [x] **Волна 1 (`libs/stream_codec` / `taipan::codec`):** Потоковый лексер JSON (1–3 байта), рекурсивный `parse_into<T>`, битовая маска обязательных полей, Fail-Fast валидация P3394 и сериализатор `to_json<T>` (25/25 тестов).
- [x] **Волна 2 (`libs/web_core` + `examples/realworld`):** Контракты портов (`RequestHead`, `ByteStream`, `AbortSignal`, `RawResponse`), `Router`, `Middleware`, `/openapi.json` и домен RealWorld (57/57 тестов).
- [x] **Волна 3 (`libs/transports/http1` / `taipan::http1`):** POSIX TCP-сервер с ленивым чтением тела и мгновенным разрывом соединения по `AbortSignal` (65/65 тестов).
- [x] **Волна 4 (`libs/transports/http2_nghttp2`):** Мультиплексированный HTTP/2 (`h2c`), изоляция потоков и промежуточная проверка RealWorld (70/70 активных тестов).
- [x] **Ребрендинг и модульная упаковка (`taipan` / `taipan::*`):** Переименование монорепозитория, неймспейсов и настройка экспорта CMake для `FetchContent` / `CPM.cmake`.
- [x] **Волна 5 (`IoEngine` + `EpollEngine` + `http2_raw`, `taipan::client` — частично):** Реактор `EpollEngine` на `<sys/epoll.h>` (Волна 5.1, `libs/io/epoll`) и собственный бинарный фреймер HTTP/2 без `libnghttp2` (Волна 5.2, `libs/transports/http2_raw`) реализованы и покрыты тестами (89/89). Осталось: фаззинг-таргеты (`fuzz_json_stream`, `fuzz_http2_frame`) и симметричный клиент `taipan::client`.

### Этап 2. Open Source релиз, три масштаба поставки и сообщество
- [x] **Релиз `taipan-cpp/taipan` (quickstart + README готовы; статья — pending):** `examples/quickstart` (30 строк, POST /echo с Fail-Fast и `/openapi.json`), `README.md` (пример кода, таблица Local → Enterprise → Cloud, `cmake --preset default`, FetchContent), `LICENSE` (MIT 2026) и `CMakePresets.json` (default / release / static-linux) готовы к v0.1; статья на Хабре с живыми примерами на `g++-16` — следующий шаг.
- [x] **Единый код для трёх масштабов (`Local → Enterprise → Cloud`) — частично:** `CMakePresets.json` с профилями `default` / `release` / `static-linux` (Astra Linux) готов к v0.1; шаблон `examples/scalable_app` (local / enterprise / cloud + Wasm domain) и рецепты vcpkg/Conan — следующий шаг.
- [ ] **Пакетные менеджеры, Observability и OpenAPI:** Рецепты `vcpkg`/`Conan`, W3C `traceparent`, Prometheus `/metrics`, генератор клиентов TS/Python из P2996 и импорт DTO из стороннего `openapi.json`.
- [ ] **Community (`help wanted`):** GitHub Issue на реализацию `IoUringEngine` (`liburing`) по контракту `IoEngine`.

### Этап 3. Продакшен-устойчивость, масштабирование и Бенчмарки
- [ ] **Надёжность и *thread-per-core*:** Graceful Shutdown (`SIGINT`/`SIGTERM`, `GOAWAY`), таймауты от Slowloris, `SO_REUSEPORT` + отдельный `EpollEngine` на каждое ядро CPU и пул чанков.
- [ ] **Бенчмарки `HTTP Arena` и `TechEmpower` (`examples/techempower`):** Прогон на `HTTP Arena`, затем тесты `plaintext`, `json`, неблокирующий `libpq`, multi-stage `Dockerfile` и PR в TechEmpower.

### Этап 4. Первый C++26 MCP SDK (`taipan-mcp`) и `taipan-harness`
- [ ] **Инкубация `libs/taipan_mcp` внутри `taipan-harness`:** Подключение `taipan` через `FetchContent`, строгая изоляция SDK от логики харнесса.
- [ ] **C++26 MCP SDK (`taipan::mcp`):** JSON-RPC 2.0 (Client + Server), автогенерация `inputSchema` из P2996 + P3394, транспорты `StdioTransport` и `StreamableHttpTransport`, `examples/realworld_mcp_server`.
- [ ] **AI Harness (`taipan-harness`) и релиз SDK:** Потоковый LLM SSE-клиент (Fail-Fast), песочница инструментов (Linux namespaces/seccomp), *Loop Watchdog* и вынос `taipan-cpp/taipan-mcp` через `git subtree split`.

### Этап 5. [Пост-релиз] Enterprise и Shared-Nothing (уровень `Drogon` / `Seastar`)
- [ ] **Лёгкий нативный TLS 1.3 (`ALPN h2`) на базе `AWS-LC` и HTTP/3 (QUIC).**
- [ ] **Ветвь `Drogon`:** Рефлексивный ORM (`taipan::sql` на P3394 для PostgreSQL/SQLite), WebSockets (`RFC 6455`), встроенные JWT/CORS и `sendfile`.
- [ ] **Ветвь `Seastar`:** Модель *Shared-Nothing* с привязкой к ядрам (`pthread_setaffinity_np`), NUMA-аллокаторы, lock-free SPSC/MPSC-очереди, `io_uring` Multishot и опциональный kernel-bypass (`AF_XDP` / `DPDK`).
