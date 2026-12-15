# feather_ble — Bluetooth LE с ColdPunk (CPB1) в Signer

- `BleLink` — одна сессия на приложение (UI-поток): поиск, соединение без
  сопряжения, ввод кода с экрана устройства, READY, «Отключить», закрытие
  через 9 мин простоя. Протокол — C-ядро `src/cpb1`.
- Привязка без кода (прошивка 0.3.41, ble_client.md §7.5): после сессии с
  кодом `BleLink` предлагает устройству запомнить ПК; если на устройстве
  поставили «Запомнить этот ПК», ключ устройства сохраняется, и дальше
  соединение с ним идёт без кода. Устройство забыло ПК — запись удаляется и
  код спрашивается снова; ключ не сошёлся — ошибка, на код не переходим.
- `BlePairing` — файл привязок, общий с mwlink (`pairing.py`):
  `%APPDATA%\ColdPunk\pairing.json` (Windows), `~/.coldpunk/pairing.json`
  (иначе), `COLDPUNK_PAIRING=<путь>|off`. В нём закрытый ключ ПК.
- `PairProtect*` — защита этого файла (ble_client.md §7.6, версия 2):
  содержимое в ChaCha20-Poly1305, ключ файла обёрнут TPM + DPAPI или DPAPI
  (Windows), связкой ключей ОС (Linux: Secret Service / KWallet 5 по D-Bus;
  macOS: Keychain). Без них — открытый файл 0600 (версия 1). Выбор:
  `COLDPUNK_PAIRING_PROTECT=auto|tpm|dpapi|keyring|none`. Старый файл
  переводится при первом чтении. Файл, который на этом ПК не открывается,
  не перезаписывается: привязка выключена до «Forget paired devices».
- `BleTransport` — `MwLink::ITransport`: HidOperation, мастер офлайн-подписи,
  сверка кошелька, восстановление ключей работают по Bluetooth как по USB.
- Радио:
  - `WinRtBleRadio` + `winrt/` — Windows 10+: родной Bluetooth LE через
    Windows Runtime ABI (то же API, что у bleak), без C++/WinRT, Qt Bluetooth
    и Python. Интерфейсы объявлены в `winrt/WinRtAbi.h` (в mingw-w64 их нет
    или они неполные), `combase.dll` грузится при первом вызове — собирается
    MinGW (Guix, MSYS2) и MSVC. Сверка ABI: `python3 winrt/check_abi.py
    <mingw-w64-headers/include> [windows-rs …/Devices/Bluetooth/mod.rs]`.
    Проверка на живом ColdPunk без Signer: `winrt_ble_smoke.exe [адрес]`.
  - `QtBleRadio` — Linux/macOS: Qt Bluetooth (если найден `Qt6::Bluetooth`).
  - `HelperBleRadio` — процесс-помощник, строки JSON через stdin/stdout
    (ble_client.md §5.6 + расширения hello/wrote/mtu/error, см. заголовок).
    Помощник: `cpb1_helper.py` (bleak, Windows/Linux/macOS).
- Настройки: Settings → ColdPunk → «ColdPunk Bluetooth link»: Automatic /
  System Bluetooth / Helper program, команда помощника, быстрая запись,
  «Connect to paired devices without the code» (config `blePairing`) и
  «Forget paired devices» (удаляет файл привязок).
  Automatic на Windows — всегда WinRT; помощник нужен только как запасной путь.

Тест: `-DCPB1_BUILD_TESTS=ON`, `ctest -R ble_link` (BleLink + HelperBleRadio +
BleTransport против устройства из прошивки за фиктивным помощником
`tests/fake_helper.c`, в том числе привязка: предложение, PAIRED,
соединение без кода, устройство забыло ПК); `ctest -R ble_pairing` (файл
привязки версии 2 с поддельной защитой: шифрование, перевод, подмена,
чужой ПК, «Forget»); `ctest -R winrt_radio` (Linux/macOS: WinRtBleRadio +
BleLink против устройства прошивки за подделкой ядра `tests/fake_winrt.cpp`,
события из чужого потока, как из пула Windows).
