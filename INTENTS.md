# Архитектурные намерения и инварианты (`taipan`)

## 1. Главная цель (Core Intent)
Создать модульный, zero-dependency микрофреймворк на C++26 для разработки сервисов, клиентов и AI-инфраструктуры (MCP) с возможностью развёртывания в трёх масштабах (**Local → Enterprise → Cloud**) из единой кодовой базы, объединяющий:
- **Потоковый разбор на C++20 корутинах** без построения промежуточного DOM-дерева.
- **Статическую рефлексию C++26 (`P2996`)** и **пользовательские аннотации (`P3394`)** для декларативного маппинга, Fail-Fast валидации DTO, генерации OpenAPI и схем инструментов MCP.
- **Независимость от транспорта и ОС (Ports & Adapters):** единый код маршрутов и бизнес-логики работает поверх `HTTP/1.1`, `HTTP/2 (nghttp2)`, кастомного бинарного `http2_raw`, `Stdio` (MCP) и сменных циклов событий (`EpollEngine` / `IoUringEngine`).

---

## 2. Ограниченные контексты (Bounded Contexts) и правила зависимостей

1. **`libs/stream_codec` (`taipan::codec`) — Core Domain:**
   - Отвечает исключительно за корутинный лексер JSON, `parse_into<T>`, `to_json<T>` и извлечение правил из `[[=openapi::...]]`.
   - **Инвариант:** Запрещено включать сетевые и системные заголовки (`<sys/socket.h>`, `<sys/epoll.h>`, `<netinet/in.h>`, `<nghttp2/...>`) и знать о HTTP-методах или статусах.
2. **`libs/web_core` (`taipan::core`) — Generic Subdomain:**
   - Отвечает за `Router`, `Middleware`, связывание маршрутов с `taipan::codec`, генерацию OpenAPI-спецификации (`GET /openapi.json`) и контракты портов (`ByteStream`, `AbortSignal`, `IoEngine`).
   - **Инвариант:** Зависит только от `taipan::codec` и стандартной библиотеки C++. Не зависит от сокетов, `epoll`/`io_uring` и конкретной версии HTTP.
3. **`libs/io/*` (`taipan::io::epoll`, `taipan::io::uring`) — I/O Adapters:**
   - Реализуют неблокирующий реактор/проактор по контракту порта `taipan::core::IoEngine` на базе корутинных awaitable-операций.
   - **Инвариант:** Инкапсулируют системные вызовы ядра (`<sys/epoll.h>`, `eventfd`, `liburing`), не знают о форматах протоколов (HTTP/1.1, HTTP/2, JSON).
4. **`libs/transports/*` (`taipan::http1`, `taipan::http2_nghttp2`, `taipan::http2_raw`, `taipan::client`) — Transport Adapters:**
   - Адаптируют сетевой ввод-вывод (через `IoEngine` или POSIX-сокеты) к портам `taipan::core`.
   - **Инвариант:** При получении `AbortSignal::ValidationFailed` адаптер `http1` закрывает TCP-сокет, а `http2` отправляет `RST_STREAM (CANCEL)` для конкретного потока, не разрывая TCP-соединение.
5. **`examples/realworld` — Sample Application Domain:**
   - Реализует спецификацию RealWorld (Conduit) по правилам DDD (`domain` + `application` + `persistence`).
   - **Инвариант:** Доменный и прикладной слои не зависят от `taipan::core` и сетевых адаптеров; ручной парсинг и сериализация JSON в приложении запрещены.

---

## 3. Стратегия разработки (Волновой TDD)
Разработка ведётся строго по волнам через цикл **Red (пишем GTest под ASan/UBSan) → Green (реализуем минимум кода) → Refactor**:
- [x] **Волна 1 (`libs/stream_codec`):** потоковый лексер JSON, вложенные структуры, `std::optional`, `std::vector`, склейка чанков.
- [x] **Волна 2 (`libs/web_core` + ядро `examples/realworld`):** тестирование маршрутов, `Middleware`, `/openapi.json` и Use Cases в памяти без сокетов.
- [x] **Волна 3 (`libs/transports/http1`):** POSIX TCP-сервер и E2E-тесты RealWorld с ленивым чтением и мгновенным разрывом по `AbortSignal`.
- [x] **Волна 4 (`libs/transports/http2_nghttp2`):** промежуточный HTTP/2 (`h2c`), мультиплексирование потоков и проверка RealWorld.
- [x] **Волна 5.1–5.2 (`libs/io/epoll` + `libs/transports/http2_raw`):** порт `IoEngine`, реактор `EpollEngine`, собственный бинарный фреймер `http2_raw` + статический HPACK без `libnghttp2` (96/96 тестов).
- [ ] **Волна 5.3–5.5 (`IoUringEngine` + `libtenon` + `taipan::client`):** асинхронный `io_uring`, встраиваемый C-ABI, симметричный клиент, фаззинг парсеров и бенчмарки.
