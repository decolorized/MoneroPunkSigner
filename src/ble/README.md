# feather_ble — Bluetooth LE с ColdPunk (CPB1) в Signer

- `BleLink` — одна сессия на приложение (UI-поток): поиск, соединение без
  сопряжения, ввод кода с экрана устройства, READY, «Отключить», закрытие
  через 9 мин простоя. Протокол — C-ядро `src/cpb1`.
- `BleTransport` — `MwLink::ITransport`: HidOperation, мастер офлайн-подписи,
  сверка кошелька, восстановление ключей работают по Bluetooth как по USB.
- Радио:
  - `QtBleRadio` — Qt Bluetooth (если найден `Qt6::Bluetooth`). На Windows
    Qt Bluetooth LE работает только в сборке Qt с WinRT (MSVC). В depends
    Guix нет qtconnectivity, поэтому Guix-сборки его не включают.
  - `HelperBleRadio` — процесс-помощник, строки JSON через stdin/stdout
    (ble_client.md §5.6 + расширения hello/wrote/mtu/error, см. заголовок).
    Помощник: `cpb1_helper.py` (bleak, Windows/Linux/macOS).
- Настройки: Settings → ColdPunk → «ColdPunk Bluetooth link»: Automatic /
  Qt Bluetooth / Helper program, команда помощника, быстрая запись.

Тест: `-DCPB1_BUILD_TESTS=ON`, `ctest -R ble_link` (BleLink + HelperBleRadio +
BleTransport против устройства из прошивки за фиктивным помощником
`tests/fake_helper.c`).
