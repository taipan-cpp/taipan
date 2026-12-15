# Архитектурные намерения и инварианты (`cpp26_stream_framework`)

## 1. Главная цель (Core Intent)
Создать модульный, высокопроизводительный микрофреймворк на C++26, объединяющий:
- **Потоковый разбор на C++20 корутинах** без построения промежуточного DOM-дерева.
- **Статическую рефлексию C++26 (P2996)** и **пользовательские аннотации (P3394)** для декларативного маппинга и Fail-Fast валидации DTO.
- **Независимость от транспорта (Ports & Adapters):** единый код маршрутов и бизнес-логики должен работать поверх `HTTP/1.1`, `HTTP/2 (nghttp2)` и кастомного бинарного `h2c`.

## 2. Ограниченные контексты (Bounded Contexts) и правила зависимостей
1. **`libs/stream_codec` (`cpp26_stream::codec`) — Core Domain:**
   - Отвечает исключительно за корутинный лексер JSON, `parse_into<T>`, `to_json<T>` и извлечение правил из `[[=openapi::...]]`.
   - **Инвариант:** Запрещено включать сетевые заголовки (`<sys/socket.h>`, `<netinet/in.h>`, `<nghttp2/...>`) и знать о HTTP-методах или статусах.
2. **`libs/web_core` (`cpp26_stream::web_core`) — Generic Subdomain:**
   - Отвечает за `Router`, `Middleware`, связывание маршрутов с `cpp26_stream::codec`, генерацию OpenAPI-спецификации (`GET /openapi.json`) и контракты портов (`ByteStream`, `AbortSignal`).
   - **Инвариант:** Зависит только от `cpp26_stream::codec`. Не зависит от сокетов и конкретной версии HTTP.
3. **`libs/transports/*` (`cpp26_stream::http1`, `cpp26_stream::http2_nghttp2`, `cpp26_stream::http2_raw`) — Inbound Adapters:**
   - Адаптируют сетевой ввод-вывод к портам `web_core`.
   - **Инвариант:** При получении `AbortSignal::ValidationFailed` адаптер `http1` закрывает TCP-сокет, а `http2` отправляет `RST_STREAM` для конкретного потока, не разрывая соединение.
4. **`examples/realworld` — Sample Application Domain:**
   - Реализует спецификацию RealWorld (Conduit) по правилам DDD (`domain` + `application` + `persistence`).
   - **Инвариант:** Доменный и прикладной слои не зависят от `web_core` и сетевых адаптеров; ручной парсинг/сериализация JSON в приложении запрещены.

## 3. Стратегия разработки (Волновой TDD)
Разработка ведётся строго по волнам через цикл **Red (пишем GTest) → Green (реализуем минимум кода) → Refactor**:
- **Волна 1:** `libs/stream_codec` (поддержка вложенных структур, `std::optional`, `std::vector`, склейка чанков).
- **Волна 2:** `libs/web_core` + ядро `examples/realworld` (тестирование маршрутов и Use Cases в памяти без сокетов).
- **Волна 3:** `libs/transports/http1` + E2E-тесты RealWorld через TCP.
- **Волна 4:** `libs/transports/http2_nghttp2` (мультиплексирование + `RST_STREAM`) и `libs/transports/http2_raw`.
