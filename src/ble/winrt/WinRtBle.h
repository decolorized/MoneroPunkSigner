// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Bluetooth LE на Windows через Windows Runtime (тот же API, что у bleak и у
// Qt Bluetooth в MSVC-сборке), без C++/WinRT и без Qt: только ABI
// (WinRtAbi.h) и combase.dll, загружаемая при первом вызове. Собирается
// MinGW (Guix, MSYS2) и MSVC. Нужна Windows 10 1703+; без сопряжения.
//
// Обратные вызовы приходят из пула потоков Windows. Гарантия: после close()
// или деструктора ни один обратный вызов уже не выполняется и не начнётся.
// Обратный вызов не должен звать методы того же объекта (только поставить
// событие в очередь — так делает WinRtBleRadio).

#ifndef FEATHER_MWBLE_WINRTBLE_H
#define FEATHER_MWBLE_WINRTBLE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace MwBle {
namespace winrt_ble {

struct Uuid { uint8_t b[16]; };          // в порядке строки «xxxxxxxx-xxxx-…»
bool parseUuid(const char *text, Uuid *out);

std::string addressToString(uint64_t address);            // «AA:BB:CC:DD:EE:FF»
bool addressFromString(const std::string &text, uint64_t *address);

enum class Err {
    None,
    NoWinRt,            // нет Windows Runtime / Bluetooth API (старше Windows 10)
    ScanStart,          // наблюдатель рекламы не запустился
    NotFound,           // устройства с таким адресом нет
    Unreachable,        // не удалось соединиться / ответить по GATT
    AccessDenied,       // Windows запретила доступ к устройству
    NoService,          // нет службы CPB1
    NoCharacteristics,  // нет RX/TX/INFO или у TX нет уведомлений
    Gatt,               // ошибка операции GATT
    Lost,               // соединение пропало
};

struct Advert {
    uint64_t    address = 0;
    std::string name;            // UTF-8; последнее известное имя по адресу
    bool        hasService = false;
    int         rssi = 0;
};

class Scanner
{
public:
    Scanner();
    ~Scanner();
    Scanner(const Scanner &) = delete;
    Scanner &operator=(const Scanner &) = delete;

    // onStopped(btError) — наблюдатель остановился сам (BluetoothError: 1 — радио
    // выключено/нет, 6/9 — адаптер без LE, 5 — политика, 8 — нет согласия).
    bool start(const Uuid &service,
               std::function<void(const Advert &)> onAdvert,
               std::function<void(int btError)> onStopped,
               Err *err, long *hr);
    void stop();

private:
    std::shared_ptr<struct ScanState> m_s;
};

class Link
{
public:
    struct Callbacks {
        std::function<void(int mtu, std::vector<uint8_t> info)> opened;
        std::function<void(std::vector<uint8_t> frame)> notified;
        std::function<void()> written;                  // одна запись завершилась
        std::function<void(int mtu)> mtuChanged;
        std::function<void(Err err, long hr)> closed;   // только обрыв/ошибка, не close()
        std::function<void(std::string step)> trace;    // необязательно: шаги соединения (журнал)
    };

    explicit Link(Callbacks cb);
    ~Link();
    Link(const Link &) = delete;
    Link &operator=(const Link &) = delete;

    // Соединение как у bleak: устройство по адресу, сессия GATT с удержанием
    // соединения, службы (кэш Windows, повторы при Unreachable и при
    // «службы изменились»), характеристики, чтение INFO, подписка TX.
    // Успех — opened(), неудача — closed().
    void open(uint64_t address, const Uuid &service, const Uuid &rx, const Uuid &tx,
              const Uuid &info, bool writeWithoutResponse);
    // Запись кадра в RX (асинхронно; завершение — written()).
    bool write(const uint8_t *data, size_t len);
    void close();
    int  mtu() const;
    bool writeWithoutResponse() const;

private:
    std::shared_ptr<struct LinkState> m_s;
};

} // namespace winrt_ble
} // namespace MwBle

#endif // FEATHER_MWBLE_WINRTBLE_H
