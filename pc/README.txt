USBCam PC

1. Подключите iPhone по USB.
2. Установите USBCam.ipa через Sideloadly и откройте USBCam на iPhone (приложение должно оставаться на экране).
3. Запустите USBCamPC.exe.
4. В любой программе выберите камеру "USB Cam (iPhone)".
5. Кнопка "Open settings" открывает настройки камеры (http://127.0.0.1:17777/control).
6. Кнопка "Autostart" включает запуск с Windows, "Diagnostics" копирует диагностику в буфер обмена.
   При сворачивании окно уходит в трей; Exit в меню трея закрывает программу.
   В веб-панели качество JPEG и битрейт H.264 настраиваются отдельно.

Python, pymobiledevice3 и OBS не нужны. Оба файла USBCamPC.exe и USBCamVirtualCam.dll должны лежать в одной папке.
Нужна служба Apple Mobile Device Service (ставится вместе с iTunes / Apple Devices).
Видео идёт по USB: H.264 через аппаратный энкодер iPhone (VideoToolbox), декодирование на ПК через Media Foundation.
