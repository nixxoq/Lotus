# W0: переход проекта на Lotus

W0 выполнен и проверен 2026-11-30. Этот документ сохраняет карту переименования, порядок работ и результаты. Windows-порт начинается с W1; сервер остаётся Linux-only. Существующие пользовательские vault автоматически не мигрировались.

## Уже согласовано

- Полный переход на Lotus без старых aliases и автоматической миграции настроек, входов или приглашений.
- Markdown, вложения, история и старые служебные данные не удаляются автоматически.
- После W0 должны работать переименованные Linux-клиент, Linux-сервер и Rust FFI. Windows-клиент позже получит установщик и ZIP.

## Выполненная карта имён

Имена ниже применены согласованно к производителям и потребителям.

| Поверхность | До W0 | После W0 | Основные места |
|---|---|---|---|
| Продукт и приложение | LocalFirstKB, Local-First Knowledge Base | Lotus | `CMakeLists.txt`, `client/src/main.cpp`, заголовки окон, About, документация |
| Клиент | `vault_slice` | target/launcher `lotus`; Windows output `Lotus.exe` в W1 | `client/CMakeLists.txt`, `tools/build.sh`, demo launchers, desktop file |
| Сервер Linux | Cargo package/bin `kb_server` | package/bin `lotus-server` | `server/Cargo.toml`, Rust imports, тесты, пути процесса в CMake и Python |
| Rust FFI | `core_engine`, `libcore_engine.a` | `lotus_core`, `liblotus_core.a`; Windows `.lib` в W1 | `shared/ffi/Cargo.toml`, CMake targets/variables, FFI headers and consumers |
| C++ sync namespace | `kb_sync` | `lotus_sync` | sync headers/sources, UI, tests; не возвращаться к конфликтующему POSIX имени `sync` |
| Служебное состояние vault | `.kb` | `.lotus` | index, queue/snapshots, recovery, history, settings, workspace, deleted files, staging |
| Настройки сервера | `KB_*`, `data/kb_server.db` | `LOTUS_*`, `data/lotus-server.db` | `server/src/config.rs`, operator docs, fixtures, scripts |
| Приглашения | `localfirstkb://join` | `lotus://join` | client parser, Linux handler, `server/src/api/pages/join.js` и HTML |
| Secret Service | application/label LocalFirstKB | application/label Lotus | `client/src/sync/credential_store.cpp`; сохранить привязку server/account/vault |
| MIME и внутренние URL | `application/x-localfirstkb-image`, `kb-*` | `application/x-lotus-image`, `lotus-note://`, `lotus-*` | clipboard sender/receiver, renderer resource names, Qt scheme registration and tests |
| GeoGebra assets/profile | `LocalFirstKB/geogebra` и app-data paths | Lotus asset/profile paths | `tools/fetch_geogebra.sh`, `client/src/ui/geogebra_scheme.cpp`, packaging |
| Linux desktop integration | `localfirstkb.desktop` and handler | `lotus.desktop`, Lotus command and scheme | `client/packaging`, install rules and instructions |

Generic filenames such as `index.db`, `workspace.json` and `sync_queue.sqlite` need not change merely because the product changes. Audit FFI public names/macros, owned test prefixes and manifest descriptions as part of the map; update their consumers together. Preserve third-party names, licence/copyright attribution, Git authorship, size units and original `analysis/obsidian/` materials. Renaming does not require rewriting neutral Markdown, CRDT structures or HTTP fields.

## Обнаруженные связи и риски

- `client/src/ui/main_window.cpp` открывает `.kb/index.db` и `.kb/sync_queue.sqlite`, затем запускает recovery. Проверка старого состояния должна произойти до сброса уже открытого vault, открытия новых БД или постановки файлов в очередь.
- `.kb` запрещён в клиентских путях и в `server/src/db/document_path.rs`. После добавления `.lotus` старый каталог также должен оставаться исключённым из индексации, импорта, сканирования вложений и исходящей синхронизации. Это защита приватных данных, а не чтение старого формата.
- Смена имени приложения влияет на app-specific paths. Проверить все вычисляемые пути и Qt WebEngine storage/profile locations, чтобы не получить случайный второй каталог Lotus/Lotus или старый профиль. [QStandardPaths](https://doc.qt.io/qt-6/qstandardpaths.html), [QSettings](https://doc.qt.io/qt-6/qsettings.html).
- CMake и тесты сейчас ожидают конкретные Cargo paths. Cargo package, `[lib] name`, crate imports и имена artifacts нужно менять согласованно; после переименования нельзя подтянуть старую `.a` из предыдущего build. [Cargo targets](https://doc.rust-lang.org/cargo/reference/cargo-targets.html).
- Клиентский парсер, browser join page и desktop registration должны одновременно перейти на `lotus://`. Защиты токена, server origin и loopback/HTTPS не ослаблять. Не добавлять старую схему как fallback.
- Старые серверные БД, attachment storage и signing secrets не удалять и не считать пустыми. Новое имя переменной не даёт права запустить чистый сервер вместо существующего без явного выбора оператора.

## Порядок выполненных работ W0

1. Зафиксировать карту имён, правило открытия legacy vault и baseline на отдельной копии данных. Проверить чистоту рабочей ветки, список tracked/untracked исходников и текущие команды сборки.
2. Добавить регрессии защиты старых данных и согласованности identity. Сначала проверить guards и исключение приватных каталогов, затем менять metadata roots.
3. Одновременно переименовать CMake/Cargo targets, FFI artifacts/consumers и namespace; выполнить чистую Linux-сборку, не используя старые binaries/libraries.
4. Перевести UI, app identity, metadata paths, credentials, browser/client invitations, MIME/resource schemes, WebEngine/GeoGebra paths. Не объединять этот этап с Windows filesystem backend.
5. Обновить Linux server settings, default paths, scripts, desktop integration, fixtures и действующую документацию. Оставшиеся старые строки классифицировать: разрешены только защита legacy data, негативные тесты и явно помеченное историческое описание.
6. Пройти новый Linux сценарий: создать vault, Save/reopen, перезапустить клиент, повторно войти; новым приглашением подключить второй аккаунт. Проверить локальную правку/Undo, изображения и вложения, историю, offline/reconnect и отзыв доступа.
7. Прогнать полный C++ набор (real-server scenarios — группами), Rust server/FFI, fmt/Clippy и относящийся статический анализ. Для затронутого владения/FFI/recovery выполнить санитайзеры. Обновить основной план реальными результатами; W1 начинать после закрытия W0.

## Проверки, которые доказывают готовность

- Сборка из чистого каталога создаёт только новые artifacts; тесты и demo tools запускают именно их. Нет зависимости от установленного старого клиента или остаточного `kb_server`.
- Новые `.lotus` данные сохраняются и восстанавливаются. Хэши Markdown, вложений и старого `.kb` fixture не меняются от отказа/отмены перехода; нет новых данных на сервере после отмены.
- Приватные `.lotus`, `.kb`, `.obsidian` не уходят в поиск/вложения/HTTP sync и не становятся обычными документами. Проверить клиентские и серверные guards, включая вложенные пути.
- Lotus credentials принадлежат правильным server/account/vault; старые записи не подхватываются и не удаляются. Изменение identity само по себе не создаёт Markdown-правку.
- Новые `LOTUS_*`, Lotus browser invite page и `lotus://join` работают вместе. Старые имена не принимаются через скрытые fallback paths.
- GeoGebra, math, clipboard image MIME, копирование между vault и ссылки продолжают работать под новыми внутренними схемами.

## Согласованная политика старых vault

При наличии старого `.kb` Lotus блокирует открытие папки. Проверка выполняется до создания `.lotus`, открытия новых БД, сканирования/отправки файлов, сохранения workspace и сброса текущего vault. Наличие одновременно `.kb` и `.lotus`, симлинка или недоступной записи `.kb` также не разрешает обход проверки. Текущий открытый vault и его несохранённые правки остаются доступны.

Сообщение объясняет необходимость сохранить или экспортировать старые правки прежней версией и подготовить чистую папку. Кнопки продолжения с новой пустой очередью нет. Lotus не удаляет и не переименовывает `.kb`, не читает его как активную БД и не выполняет автоматическую миграцию. Регрессии проверяют отказ, смешанные каталоги, битую ссылку и ошибку доступа, неизменность старых файлов и текущих несохранённых правок, отсутствие новой `.lotus` после отказа.

W0 закрыт; карта имён реализована.

Настройки ZIP-версии и доступ к Windows VM/CI относятся к W4/W5 и не блокируют подготовку Linux-этапа W0.

## Результаты проверок

- Чистая CMake-сборка в `/tmp/lotus-w0-build` и обычный `build/client/lotus`; сборка не требует старых artifacts. Изолированный `cmake --install` и запуск установленного клиента дали `Lotus 0.1.0`. MIME-профиль зарегистрировал `lotus.desktop` для `x-scheme-handler/lotus`.
- Все 20 C++ наборов прошли, включая 37 real-server функций. После финальной проверки папки повторены сценарии приглашения с двумя аккаунтами и синхронизации картинок.
- Сервер: 73 Rust-теста, fmt и Clippy. FFI: 9 тестов, fmt и Clippy. Обе Cargo.lock сохранили версии и checksums зависимостей; изменены имена собственных пакетов.
- ASan/UBSan/LSan: EditorSync, AtomicFile, Credentials и Preview, с `QT_QPA_PLATFORM=offscreen` и базовой platform theme. Clang Analyzer: Vault, AtomicFile и HTTP transport без диагностик. Предупреждение об item в неизменённом attachment tree проверено: конструктор присоединяет item к `QTreeWidget`, который удаляет дочерние элементы при очистке/разрушении. [Qt QTreeWidget](https://doc.qt.io/qt-6/qtreewidget.html#clear).
- Xvfb: название Lotus, внутренние ссылки, картинки, LaTeX и офлайн GeoGebra Geometry из нового `Lotus/geogebra`; отдельно проверен отказ старого vault с сохранением его байтов. В Xvfb есть предупреждение WebGL2 blocklist; этот запуск не подтверждает GPU/3D режимы.

W1–W5 остаются будущими этапами. Существующее ограничение безопасной перезаписи файлов на файловых системах без `RENAME_EXCHANGE` этим переименованием не изменено.
