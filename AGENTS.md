# Правила разработки для агента (`taipan`)

## Стиль вывода (жёстко)
- Никаких пояснений перед вызовами инструментов и никакого пересказа вывода команд: вызвал инструмент — обработай результат молча.
- Финальный отчёт строго до 5 строк (3–4 строки при обычном завершении).

## Тестирование (жёстко)
- Единственный допустимый прогон тестов: `ctest --test-dir build --output-on-failure --timeout 10`.
- Запрещено перенаправлять вывод тестов в файлы на диске (`> build/_*.log`, `> file` и любые аналоги). Логи только в stdout/stderr.
- Перед коммитом сборка и `ctest --test-dir build --output-on-failure --timeout 10` обязаны быть зелёными (70/70).

## Редактирование (жёстко)
- При множественных изменениях в одном файле — перезапись целиком (`Write`), НЕ серия мелких `Edit`.
- Множественные замены по дереву делай одним проходом `sed` по файлам, затем точечная проверка `grep` остатков.

## Архитектурные инварианты (жёстко)
- Стерильность `taipan::codec` и `taipan::core`: в `libs/stream_codec` и `libs/web_core` (и их `include/taipan/...`) запрещены `<sys/socket.h>`, `<sys/epoll.h>`, любые POSIX-сетевые и внешние зависимости (`<nghttp2/...>`, PkgConfig-цели). Сетевые заголовки живут ТОЛЬКО в `libs/transports/*`.
- Обязательная сборка с `-freflection` и санитайзерами `ASan + UBSan`: конфигурация `cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=g++-16 -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS="-freflection -fsanitize=address,undefined"`, затем `cmake --build build`.
- Флаг `-freflection` остаётся и на INTERFACE-цели `taipan::codec` (потребители получают его через `target_link_libraries`).

## Окружение и компиляция
- ОС: Ubuntu 26.04 LTS, компилятор `g++-16`, CMake + Ninja.
- Стандарт: C++26 (`CMAKE_CXX_STANDARD 26`, `CMAKE_CXX_STANDARD_REQUIRED ON`, `CMAKE_CXX_EXTENSIONS OFF`).
- Сборка строго out-of-source в `build/`; `deps/` не трогать (нужна CMake для `libnghttp2` до Волны 5).
- Пространства имён CMake: `taipan::codec`, `taipan::core`, `taipan::http1`, `taipan::http2_nghttp2` (ALIAS-таргеты, готовность к выносу в отдельный репозиторий).

## Архитектурные границы (DDD / IDD)
- Соблюдай правила зависимостей из `INTENTS.md`. Никогда не подключай `<sys/socket.h>`, `<netinet/in.h>` или `<nghttp2/...>` внутри `libs/stream_codec`, `libs/web_core` и `examples/realworld/core`.
- C++ неймспейсы: `taipan::codec`, `taipan::core`, `taipan::http1`, `taipan::http2`. Include-пути: `taipan/codec/...`, `taipan/core/...` (каталог `taipan/web` сохранён как внутренний путь `taipan/web`, неймспейс — `taipan::core`), `taipan/http1/...`, `taipan/http2_nghttp2/...`.

## TDD и проверка
- Для каждой новой фичи сначала unit/интеграционные тесты на GoogleTest (`find_package(GTest REQUIRED)`, `gtest_discover_tests`), проверка через `ctest --test-dir build --output-on-failure --timeout 10`.
- Не выполняй `git commit`/`git push` автоматически — показывай `git diff`, кроме случаев, когда человек явно попросил коммит.

## Проверенные паттерны рефлексии C++26 (P2996 / P3394) в g++-16
- Не итерируй `std::meta::nonstatic_data_members_of` или `annotations_of_with_type` напрямую (возвращают `std::vector<info>` с аллокатором). Продвигай их через `static constexpr auto arr = std::meta::reflect_constant_array(...);` на namespace scope и итерируй `template for (constexpr auto m : [: arr :])`.
- В `std::meta::nonstatic_data_members_of` обязательно передавай вторым параметром `std::meta::access_context::current()`.
- `std::string_view` не является structural type для `reflect_constant_array` в этой версии `libstdc++` — передавай имена полей в рантайм через `std::meta::identifier_of(m).data()` как `const char*`.
- При передаче сплайса типа в аргумент шаблона явно пиши `typename [: info :]`.
- Перед вызовом `std::meta::template_arguments_of(r)` обязательно проверяй `std::meta::has_template_arguments(r)`.
- Пользовательские аннотации `[[=Attr{...}]]` читай через `std::meta::annotations_of_with_type` + `std::meta::extract<T>()` (учитывая, что `type_of(annotation)` возвращает `const T`).
