# USBCam — iPhone как веб-камера для Windows по USB

Превращает iPhone в обычную веб-камеру Windows для Zoom, Discord, Chrome, OBS и любых других программ. Видео идёт по кабелю через службу Apple Mobile Device Service (usbmuxd), без Wi‑Fi, Python, `pymobiledevice3` и OBS Virtual Cam.

## Состав

- **iPhone-приложение `USBCam`** (Objective-C, iOS 15+, arm64). Захватывает камеру, кодирует H.264 аппаратным энкодером VideoToolbox и отдаёт HTTP/MJPEG на `127.0.0.1:7777`. Управление: качество/битрейт, FPS до 240, передняя/задняя камера, зум, ISO, выдержка, автофокус, разрешение до 4K с выбором из списка. Поток автоматически поворачивается под ориентацию iPhone (портрет, перевёрнутый портрет, оба ландшафта). Если телефон лежит горизонтально (FaceUp/FaceDown), ориентация неизвестна: используется последний поворот или ручной выбор 0/90/180/270° кнопкой в приложении и в веб-панели. Настройки сохраняются в `NSUserDefaults`.
- **PC-программа `USBCamPC.exe`** (C++17, без сторонних библиотек). Сама общается с usbmuxd, забирает H.264-поток, декодирует через Media Foundation, конвертирует NV12 → RGB24 и пишет кадры в общую память. Локальный HTTP-прокси `http://127.0.0.1:17777/control` открывает панель управления камерой.
- **DirectShow-фильтр `USBCamVirtualCam.dll`**. Регистрируется в профиле пользователя (`HKCU\Software\Classes`) при запуске `USBCamPC.exe`, без прав администратора. Камера видна как **«USB Cam (iPhone)»**.

Для старых сборок iPhone-приложения, которые отдают только MJPEG, PC-программа автоматически переключается на MJPEG-декодирование через GDI+.

## Скачать

Готовые файлы лежат в разделе [Releases](../../releases) одним архивом `USBCam-vX.Y.Z.zip`:

- `USBCamPC.exe` и `USBCamVirtualCam.dll` — положить в одну папку и запустить `USBCamPC.exe`.
- `USBCam.ipa` — неподписанный пакет. Установите его через Sideloadly (нужна своя подпись/Apple ID; проект не запрашивает и не хранит учётные данные).
- `README.txt` — краткая инструкция.

## Использование

1. Подключите iPhone по USB.
2. Откройте `USBCam` на iPhone. Приложение должно оставаться на экране: iOS приостанавливает камеру при блокировке или уходе в фон.
3. Запустите `USBCamPC.exe`.
4. Выберите камеру **«USB Cam (iPhone)»** в нужной программе.
5. Кнопка **Open settings** в окне `USBCamPC.exe` или адрес `http://127.0.0.1:17777/control` открывает панель управления.

Требования к ПК: Windows 10/11 x64, установленная служба Apple Mobile Device Service (ставится с iTunes / Apple Devices). Права администратора не нужны.

## Как это устроено

- iPhone-приложение слушает `127.0.0.1:7777` внутри устройства. Через usbmuxd порт устройства доступен только по USB.
- `USBCamPC.exe` подключается к `127.0.0.1:27015` (usbmuxd), получает `DeviceID` и порт `7777`.
- `GET /h264` — поток кадров H.264 Annex B в простых пакетах: 20-байтный заголовок (`magic "USH1"`, длина, ширина, высота, флаг ключевого кадра) + access unit. Каждый ключевой кадр содержит SPS/PPS.
- `GET /stream` — MJPEG (используется веб-панелью и старыми версиями PC-программы).
- `GET /params`, `GET /set?...`, `GET /control` — параметры, управление и HTML-панель.
- PC-декодер Media Foundation MFT работает в low-latency режиме. Портретный кадр масштабируется и вписывается в landscape-выход фильтра (640×480, 1280×720, 1920×1080, RGB32, 60 fps).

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
  -lws2_32 -lgdiplus -lshlwapi -lole32 -luser32 -lgdi32 -ladvapi32 -lshell32 `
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
# на вход подаётся Annex B H.264 с AUD (например, x264 -x264-params aud=1)
.\test_h264dec.exe stream.264 frame.ppm
```

## Ограничения

- iPhone-приложение должно быть открыто на экране; при блокировке/фоне iOS останавливает захват.
- Только 64-битные программы Windows: поставляемый DirectShow-фильтр собран под x64.
- iPhone 11 подключается по Lightning USB 2.0; пропускная способность ограничена кабелем. H.264 сильно снижает нагрузку на CPU телефона по сравнению с MJPEG, но предел зависит от разрешения, FPS и качества.
- Неподписанный IPA требует подписи при установке (Sideloadly). Срок жизни подписи зависит от вашего Apple ID.
- Видео передаётся только по USB через локальный порт устройства; Wi‑Fi и Bluetooth не используются.

## Лицензия

MIT, см. [LICENSE](LICENSE).
