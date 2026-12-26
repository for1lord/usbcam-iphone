# USBCam — iPhone как веб-камера для Windows по USB

[English version](README.en.md)

[![Release](https://img.shields.io/github/v/release/for1lord/usbcam-iphone?label=release&color=blue)](../../releases)
[![License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64%20%7C%20iOS%2015%2B-blue)](#требования)
[![Stars](https://img.shields.io/github/stars/for1lord/usbcam-iphone?style=social)](https://github.com/for1lord/usbcam-iphone/stargazers)

Превращает iPhone в обычную веб-камеру Windows для Zoom, Discord, Chrome, OBS и любых других программ. Видео идёт по кабелю через службу Apple Mobile Device Service (usbmuxd), без Wi‑Fi, Python, `pymobiledevice3` и OBS Virtual Cam.

## Содержание

- [Возможности](#возможности)
- [Состав](#состав)
- [Требования](#требования)
- [Скачать](#скачать)
- [Использование](#использование)
- [Управление и HTTP API](#управление-и-http-api)
- [Как это устроено](#как-это-устроено)
- [Сборка](#сборка)
- [Структура репозитория](#структура-репозитория)
- [Решение проблем](#решение-проблем)
- [Ограничения](#ограничения)
- [Участие и безопасность](#участие-и-безопасность)
- [Лицензия](#лицензия)

## Возможности

- Камера **«USB Cam (iPhone)»** видна в Zoom, Discord, Chrome, OBS и других x64-программах Windows.
- Аппаратный H.264-энкодер на iPhone (VideoToolbox) и декодер Media Foundation на ПК.
- FPS до 240 (зависит от формата камеры), реальный FPS в интерфейсе и веб-панели.
- Разрешение до 4K, выбор из списка на iPhone и в веб-панели.
- Передняя и задняя камера, зум, ISO, выдержка, автофокус. Качество JPEG и битрейт H.264 настраиваются отдельно.
- Превью в веб-панели идёт отдельным потоком `/preview` (640×360, 10 fps) и не нагружает энкодер.
- Автоповорот потока под ориентацию iPhone и ручной поворот `0/90/180/270°` для горизонтального положения (по умолчанию `90°`).
- Настройки сохраняются в `NSUserDefaults` на iPhone.
- PC-бинарники без сторонних DLL: только системные библиотеки Windows.
- Трей, автозапуск, диагностика и защита от второго экземпляра в `USBCamPC.exe`.
- Защита локального веб-API: проверка `Host`/`Origin` и сессионная cookie.
- Резервный MJPEG-режим для старых сборок iPhone-приложения.

## Состав

- **iPhone-приложение `USBCam`** (Objective-C, iOS 15+, arm64). Захватывает камеру, кодирует H.264 и отдаёт HTTP/MJPEG на `127.0.0.1:7777`. Поток автоматически поворачивается под ориентацию iPhone (портрет, перевёрнутый портрет, оба ландшафта). Если телефон лежит горизонтально (`FaceUp`/`FaceDown`), используется последний поворот или ручной выбор `0/90/180/270°` кнопкой в приложении и в веб-панели.
- **PC-программа `USBCamPC.exe`** (C++17, без сторонних библиотек). Общается с usbmuxd, забирает H.264-поток, декодирует через Media Foundation, конвертирует NV12 → RGB24 и пишет кадры в общую память. Локальный HTTP-прокси `http://127.0.0.1:17777/control` открывает панель управления камерой.
- **DirectShow-фильтр `USBCamVirtualCam.dll`**. Регистрируется в профиле пользователя (`HKCU\Software\Classes`) при запуске `USBCamPC.exe`, без прав администратора. Отдаёт RGB32 640×480, 1280×720, 1920×1080, а также вертикальные 720×1280 и 1080×1920 при 60 fps.

## Требования

- Windows 10/11 x64.
- Установленная служба Apple Mobile Device Service (ставится с iTunes / Apple Devices).
- iPhone с iOS 15+ и кабель USB.
- Права администратора не нужны.
- iPhone приложение должно быть открыто на экране: iOS приостанавливает камеру при блокировке или уходе в фон.

Проверено на iPhone 11 (`iPhone12,1`, iOS 18.7.1) и Windows 10 22H2 x64.

## Скачать

Готовые файлы лежат в разделе [Releases](../../releases) одним архивом `USBCam-vX.Y.Z.zip`:

- `USBCamPC.exe` и `USBCamVirtualCam.dll` — положить в одну папку и запустить `USBCamPC.exe`.
- `USBCam.ipa` — неподписанный пакет. Установите его через Sideloadly (нужна своя подпись/Apple ID; проект не запрашивает и не хранит учётные данные).
- `README.txt` — краткая инструкция.

## Использование

1. Подключите iPhone по USB.
2. Откройте `USBCam` на iPhone. Приложение должно оставаться на экране.
3. Запустите `USBCamPC.exe` и при необходимости установите `USBCam.ipa` через Sideloadly.
4. Выберите камеру **«USB Cam (iPhone)»** в нужной программе.
5. Кнопка **Open settings** в окне `USBCamPC.exe` или адрес `http://127.0.0.1:17777/control` открывает панель управления.
6. Кнопки **Autostart** и **Diagnostics** включают автозапуск с Windows и копируют диагностику в буфер обмена. При сворачивании окно уходит в трей.

## Управление и HTTP API

Приложение iPhone слушает `127.0.0.1:7777` внутри устройства; через usbmuxd порт доступен только по USB. PC-программа проксирует панель на `127.0.0.1:17777`.

Прокси принимает только `GET`, проверяет `Host` (`127.0.0.1:17777` или `localhost:17777`), отклоняет cross-site запросы и требует сессионную cookie `usbcam_session`. Она выдаётся автоматически при открытии `/control`. Сторонние скрипты должны сначала получить cookie на `/control`.

| Запрос | Назначение |
| --- | --- |
| `GET /params` | Текущие параметры: `q`, `bitrate`, `fps`, `maxFps`, `zoom`, `maxZoom`, `cam`, `manual`, `iso`, `ms`, `kbps`, `fpsActual`, `outW`, `outH`, `res`, `rot`. `bitrate` — целевой битрейт H.264 в kbps, `kbps` — измеренный. |
| `GET /set?q=&bitrate=&fps=&zoom=&res=&cam=&manual=&iso=&ms=&focus=&rot=` | Изменение параметров. `bitrate` — 500..30000 kbps; пока значение не сохранено, берётся из старой формулы по `q` (1..30 Mbps). `rot` — ручное смещение поворота относительно авто-ориентации: `0`, `90`, `180`, `270` (по умолчанию `90`). |
| `GET /control` | HTML-панель управления и предпросмотр через `/preview`. |
| `GET /preview` | Облегчённый MJPEG-поток для панели: до 640×360, 10 fps. |
| `GET /stream` | Полный MJPEG-поток (резервный режим и внешние клиенты). |
| `GET /h264` | H.264 Annex B: 20-байтный заголовок (`magic "USH1"`, длина, ширина, высота, флаг ключевого кадра) + access unit. Каждый ключевой кадр содержит SPS/PPS. |

Индексы разрешения: `0 Auto`, `1 360p`, `2 480p`, `3 720p`, `4 1080p`, `5 4K`.

## Как это устроено

- iPhone-приложение слушает `127.0.0.1:7777`; через usbmuxd порт устройства доступен только по USB.
- `USBCamPC.exe` подключается к `127.0.0.1:27015` (usbmuxd), получает `DeviceID` и порт `7777`.
- H.264-энкодер VideoToolbox работает в real-time режиме; PC-декодер Media Foundation MFT — в low-latency режиме.
- Выходы декодера складываются в очередь (не более 12 кадров) и отдаются по одному на вход: при сбросе на IDR декодер отдаёт пачку кадров, очередь сглаживает её до стабильных 60 fps.
- Отправка клиентам идёт через очередь на клиента и отдельный GCD-поток: callback VideoToolbox и захват кадра не блокируются на сокете. MJPEG-клиент всегда получает свежий кадр, H.264-клиент при переполнении очереди отключается и переподключается с новым IDR.
- Портретный кадр кодируется в портретном размере (720p → 720×1280, 1080p → 1080×1920, 4K → 2160×3840) и масштабируется в выбранный выход фильтра (640×480, 1280×720, 1920×1080, 720×1280, 1080×1920, RGB32, 60 fps). Фильтр рендерит сразу в буфер `IMediaSample`.

## Сборка

Нужен [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) с `clang++`/`clang`. Проверено на clang 23 (llvm-mingw, UCRT x86_64).

### PC (Windows)

```powershell
cd pc
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clang "C:\path\to\llvm-mingw\bin\clang++.exe"
```

Результат: `dist\USBCamPC.exe`, `dist\USBCamVirtualCam.dll`.

Ручные команды:

```powershell
clang++ --target=x86_64-w64-windows-gnu -std=c++17 -O2 -mwindows -static -o USBCamPC.exe USBCamPC.cpp `
  -lws2_32 -lgdiplus -lshlwapi -lole32 -luser32 -lgdi32 -ladvapi32 -lshell32 -lbcrypt `
  -lmfplat -lmfuuid -lwmcodecdspuuid -lstrmiids -lmf
clang++ --target=x86_64-w64-windows-gnu -std=c++17 -O2 -shared -static -o USBCamVirtualCam.dll virtualcam.cpp `
  -lstrmiids -lole32 -loleaut32 -luuid -ladvapi32
```

### iPhone

Нужен iOS SDK (например, из Theos / Xcode; в репозиторий SDK не входит). Положите SDK в `sdk\iPhoneOS16.5.sdk` или укажите путь через `-Sdk`.

```powershell
cd iphone
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Clang "C:\path\to\llvm-mingw\bin\clang.exe" -Sdk "C:\path\to\iPhoneOS16.5.sdk"
```

Результат: `dist\USBCam.ipa` (arm64, неподписанный). Установка — через Sideloadly.

### Тест H.264-декодера ПК

```powershell
clang++ --target=x86_64-w64-windows-gnu -std=c++17 -O2 -o test_h264dec.exe test_h264dec.cpp `
  -lmfplat -lmfuuid -lwmcodecdspuuid -lstrmiids -lole32
# на вход подаётся Annex B H.264 с AUD и без B-кадров (например, x264 -bf 0 -x264-params aud=1)
.\test_h264dec.exe stream.264 frame.ppm 608 1080
```

Проверка версий и сборка архива релиза:

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\check-version.ps1
powershell -ExecutionPolicy Bypass -File .\tools\package.ps1 -Clang "C:\path\to\clang++.exe" -IosClang "C:\path\to\clang.exe" -Sdk "C:\path\to\iPhoneOS16.5.sdk"
```

`package.ps1` собирает exe, DLL и IPA, кладёт их в `dist\USBCam-vX.Y.Z.zip` и пишет рядом `.sha256`. CI в `.github/workflows/ci.yml` собирает PC-бинарники и прогоняет тест декодера.

## Структура репозитория

```text
iphone/
  main.m          приложение iPhone: захват, поворот, VideoToolbox, HTTP-сервер
  Info.plist      бандл и версия приложения
  build.ps1       сборка unsigned IPA
pc/
  USBCamPC.cpp    usbmux-клиент, декодер, общая память, GUI, прокси, регистрация фильтра
  h264dec.h       обёртка Media Foundation H.264 → NV12 → RGB24
  virtualcam.cpp  DirectShow-фильтр виртуальной камеры
  shared.h        общий заголовок разделяемой памяти
  test_h264dec.cpp стенд проверки декодера
  build.ps1       статическая сборка exe и dll
  README.txt      краткая инструкция для архива релиза
tools/
  check-version.ps1  сверка версий Info.plist и CHANGELOG.md
  package.ps1        сборка zip-архива релиза и SHA256
.github/workflows/
  ci.yml          сборка PC и тест H.264-декодера
```

## Решение проблем

- **Камера не видна в OBS или другом приложении.** Запустите `USBCamPC.exe`, затем перезапустите приложение или заново откройте свойства источника. Фильтр x64; 32-битные программы не поддерживаются. Импорты PC-файлов должны быть только системными DLL Windows.
- **OBS падал при выборе камеры.** Исправлено в v1.2.4: фильтр отдаёт только RGB32/BGRX, без RGB24.
- **Изображение повёрнуто.** Переустановите `USBCam.ipa` из последнего релиза. Если телефон лежит горизонтально, выберите угол кнопкой **Rotate** в приложении или в веб-панели.
- **Низкий FPS или подлагивания.** Используйте последнюю версию PC-файлов: в v1.2.6 исправлена потеря 5 кадров на каждом ключевом кадре. Проверьте `fpsActual` в `/params` и статус окна `USBCamPC.exe`.
- **Чёрный экран или обрыв.** Убедитесь, что приложение на iPhone открыто и не заблокировано; `USBCamPC.exe` переподключится автоматически.
- **Windows не видит iPhone.** Проверьте кабель и службу Apple Mobile Device Service (iTunes / Apple Devices).
- **`/params` или `/set` отвечают 403.** Откройте `http://127.0.0.1:17777/control` в браузере, чтобы получить сессионную cookie. Запросы с чужим `Host` или с чужого сайта отклоняются намеренно.

## Ограничения

- iPhone-приложение должно быть открыто на экране; при блокировке/фоне iOS останавливает захват.
- Только 64-битные программы Windows: поставляемый DirectShow-фильтр собран под x64.
- iPhone 11 подключается по Lightning USB 2.0; пропускная способность ограничена кабелем. H.264 сильно снижает нагрузку на CPU телефона по сравнению с MJPEG, но предел зависит от разрешения, FPS и качества.
- Неподписанный IPA требует подписи при установке (Sideloadly). Срок жизни подписи зависит от вашего Apple ID.
- Видео передаётся только по USB через локальный порт устройства; Wi‑Fi и Bluetooth не используются.
- Очередь декодера ограничена 12 кадрами (до ~200 мс при 60 fps) и в норме держит около 5 кадров. При переполнении старые кадры отбрасываются.
- Сессионная cookie живёт до закрытия браузера; после перезапуска `USBCamPC.exe` откройте `/control` заново.

## Участие и безопасность

- [CONTRIBUTING.md](CONTRIBUTING.md) — как сообщать об ошибках и присылать изменения.
- [SECURITY.md](SECURITY.md) — как сообщить об уязвимости.
- [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) — правила общения.
- [CHANGELOG.md](CHANGELOG.md) — история версий.

## Лицензия

MIT, см. [LICENSE](LICENSE).
