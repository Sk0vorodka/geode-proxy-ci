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
- **Tunnel Globed through the proxy** — независимо от **Enable proxy**: TCP-соединения Globed к публичным адресам идут через HTTP- или SOCKS5-proxy из настроек выше, а UDP-датаграммы (игровой транспорт официального Globed, пинги серверов) — через SOCKS5 UDP ASSOCIATE. Пока включено, резервного перехода на прямое соединение нет: либо через proxy, либо ошибка. Для UDP нужен тип proxy SOCKS5 или SOCKS5H; через HTTP-proxy UDP не идёт. Выключено по умолчанию.

Настройки читаются на каждый запрос, перезапуск игры не нужен. Изменение туннеля Globed подхватывается при возврате в главное меню.

Мод загружается вместе с ранними модами Geode (`early-load`) и экспортирует proxy только в переменные окружения процесса GD. Постоянные пользовательские `HTTP_PROXY`/`HTTPS_PROXY` в Windows и отдельный launcher не нужны.

## Globed

У Globed свой транспорт на голых сокетах (TCP, UDP, QUIC, WebSocket), а не `WebRequest`, поэтому обычные настройки proxy из этого мода на него не действуют.

Что мод умеет:

- **Туннель TCP и UDP.** При включённой настройке **Tunnel Globed through the proxy** соединения Globed к публичным адресам идут через proxy из настроек выше: TCP — через HTTP (CONNECT) или SOCKS5, UDP — через SOCKS5 UDP ASSOCIATE. Это отдельный выключатель: он работает и при выключенном **Enable proxy**. Логин и пароль берутся из настроек мода. Подменяются только записи Globed в таблице импорта (Windows) или GOT (Android): `connect`, `send`/`recv`/`sendto`/`recvfrom`, `closesocket`/`close`. Код игры не патчится, остальные сокеты игры и других модов не затрагиваются. Если proxy отказал, соединение не устанавливается, а причина пишется в лог; напрямую мод не переключается.
- **Preferred Protocol.** Мод переключает настройку Globed (`setting.core.dev.net-prefer-proto`), чтобы не лазить в его меню: правит JSON-слоты Globed (`save-slots-v2`) и рядом кладёт бэкап `*.proxy-backup`. Изменение подхватывается после перезапуска игры.

Для туннеля выбирайте **TCP** (или оставьте официальный `udp://`, тогда нужен тип proxy SOCKS5/SOCKS5H). QUIC и WebSocket этот мод не перехватывает.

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

- Мод не патчит код игры и не меняет системные настройки. На Windows меняется один указатель в таблице импорта Globed, на Android — одна запись GOT в загруженной библиотеке Globed.
- Проксируются `WebRequest` Geode, процессы, читающие переменные окружения (`HTTP_PROXY`, `HTTPS_PROXY`, `ALL_PROXY`), и — при включённом туннеле — TCP-соединения Globed. WinHTTP и прямые сокеты других модов — мимо.
- Переменные окружения не трогают `NO_PROXY` и при выключении удаляются, а не затираются пустой строкой.
