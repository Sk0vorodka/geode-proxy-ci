# Geode Internet Proxy

Мод применяет proxy к сетевым запросам Geode и других модов через поддерживаемый `WebRequestInterceptEvent`: загрузки модов, логотипы и другие запросы через `WebRequest`. Одновременно proxy публикуется в переменные окружения процесса игры, чтобы им пользовался и родной libcurl (например, загрузка музыки).

Работает на Windows и Android (arm64-v8a и armeabi-v7a).

## Настройки

- **Enable proxy** — главный выключатель.
- **Proxy address** — `host`, `host:port`, либо полный URL: `http://host:port`, `socks5h://user:pass@host:1080`. Если указана схема, поле **Proxy type** игнорируется. Пустой адрес отключает proxy, остальные настройки сохраняются.
- **Proxy port** — используется, только если в адресе нет порта.
- **Proxy type** — HTTP, HTTPS, HTTPS2, SOCKS4, SOCKS4A, SOCKS5, SOCKS5H.
- **HTTP tunneling (CONNECT)** — туннель для HTTPS через HTTP-proxy.
- **Verify certificates** — проверка сертификатов.
- **Proxy username / password** — если адрес без логина. Хранятся **открытым текстом** в файле настроек мода.
- **Force HTTP/1.1** — принудительный HTTP/1.1, помогает там, где HTTP/2 зависает.

Настройки читаются на каждый запрос, перезапуск игры не нужен.

Мод загружается вместе с ранними модами Geode (`early-load`) и экспортирует proxy только в переменные окружения процесса GD. Постоянные пользовательские `HTTP_PROXY`/`HTTPS_PROXY` в Windows и отдельный launcher не нужны.

## Globed

Globed не ходит через `WebRequest`: у него свой транспорт (TCP, UDP, QUIC, WebSocket) на голых сокетах. Поэтому **HTTP-proxy из этого мода на Globed не распространяется** — ни на UDP, ни на TCP, ни на WebSocket.

Что мод умеет: переключать в Globed его собственную настройку **Preferred Protocol** (`setting.core.dev.net-prefer-proto`), чтобы не лазить в его меню. Мод правит JSON-слоты Globed (`save-slots-v2`) и рядом кладёт бэкап `*.proxy-backup`. Изменение подхватывается после перезапуска игры.

Зачем переключать: UDP и QUIC через обычный proxy не пройдут вообще, TCP и WebSocket — пройдут только через проксирование уровня системы (VPN/TUN). Сам этот мод Globed не проксирует.

## Установка

- **Windows:** закрыть Geometry Dash и положить `artem.geode_proxy.geode` в `geode/mods`.
- **Android:** положить `artem.geode_proxy.geode` в папку `geode/mods` внутри данных игры (или установить через Geode).

## Сборка

CI собирает три пакета: `win`, `android64`, `android32` (AppVeyor, `scripts/ci-build.ps1 -Target ...`). Локально:

```
set GEODE_SDK=C:\path\to\geode-sdk
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

Для Android (нужен NDK r29 — в r27 Clang 18, а Geode 6 требует Clang 19+):

```
cmake -S . -B build-android64 -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_TOOLCHAIN_FILE=%ANDROID_NDK%/build/cmake/android.toolchain.cmake ^
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-23 -DANDROID_STL=c++_shared ^
  -DBUILD_TESTING=OFF
cmake --build build-android64
```

## Ограничения

- Мод не патчит бинарники игры и не меняет системные настройки.
- Проксируются только `WebRequest` Geode и процессы, читающие переменные окружения (`HTTP_PROXY`, `HTTPS_PROXY`, `ALL_PROXY`). WinHTTP, собственный стек игры и любые прямые сокеты — мимо.
- Переменные окружения не трогают `NO_PROXY` и при выключении удаляются, а не затираются пустой строкой.
