# Правила разработки для агента (`cpp26_stream_framework`)

## Окружение и компиляция
- ОС: Ubuntu 26.04 LTS, компилятор `g++-16`, CMake + Ninja.
- Стандарт: C++26 (`CMAKE_CXX_STANDARD 26`, `CMAKE_CXX_STANDARD_REQUIRED ON`, `CMAKE_CXX_EXTENSIONS OFF`).
- Флаг `-freflection` подключается точечно через `target_compile_options(... PRIVATE -freflection)` (не изменять глобальный `CMAKE_CXX_FLAGS`).
- Сборка строго out-of-source в поддиректории `build/`:
  `cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=g++-16 -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" && cmake --build build`

## Архитектурные границы (DDD / IDD)
- Соблюдай правила зависимостей из `INTENTS.md`. Никогда не подключай `<sys/socket.h>`, `<netinet/in.h>` или `<nghttp2/...>` внутри `libs/stream_codec`, `libs/web_core` и `examples/realworld/core`.
- При проектировании CMake-таргетов используй пространство имён `cpp26_stream::` (`ALIAS`-таргеты), чтобы каждая библиотека была готова к выносу в отдельный репозиторий.

## Методология TDD и проверка
- Для каждой новой фичи сначала пиши unit/интеграционные тесты на GoogleTest (`find_package(GTest REQUIRED)`, `gtest_discover_tests`), проверяй сборку и запуск через `ctest --test-dir build --output-on-failure`.
- Не выполняй `git commit` и `git push` автоматически — оставляй изменения в рабочем дереве для проверки через `git diff`.
- Не переформатируй существующие файлы целиком — вноси точечные правки.

## Проверенные паттерны рефлексии C++26 (P2996 / P3394) в g++-16
- Не итерируй `std::meta::nonstatic_data_members_of` или `annotations_of_with_type` напрямую (возвращают `std::vector<info>` с аллокатором). Продвигай их через `static constexpr auto arr = std::meta::reflect_constant_array(...);` на namespace scope и итерируй `template for (constexpr auto m : [: arr :])`.
- В `std::meta::nonstatic_data_members_of` обязательно передавай вторым параметром `std::meta::access_context::current()`.
- `std::string_view` не является structural type для `reflect_constant_array` в этой версии `libstdc++` — передавай имена полей в рантайм через `std::meta::identifier_of(m).data()` как `const char*`.
- При передаче сплайса типа в аргумент шаблона явно пиши `typename [: info :]`.
- Перед вызовом `std::meta::template_arguments_of(r)` обязательно проверяй `std::meta::has_template_arguments(r)`.
- Пользовательские аннотации `[[=Attr{...}]]` читай через `std::meta::annotations_of_with_type` + `std::meta::extract<T>()` (учитывая, что `type_of(annotation)` возвращает `const T`).
