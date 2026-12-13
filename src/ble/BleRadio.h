// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Радио для линка CPB1 (ColdPunk tools/docs/ble_link.md §4–§5,
// ble_client.md §4–§5): поиск, соединение без сопряжения, INFO, подписка на
// TX, запись кадров в RX. Сессия, код, шифрование и протокол 3 — НЕ здесь
// (C-ядро src/cpb1, BleLink): радио видит только кадры.
//
// Реализации:
//   WinRtBleRadio   — Windows 10+: Windows Runtime напрямую (winrt/), любая
//                     сборка (MinGW, MSVC);
//   QtBleRadio      — Linux/macOS: Qt Bluetooth (QLowEnergyController);
//   HelperBleRadio  — дочерний процесс-помощник, строки JSON через
//                     stdin/stdout (ble_client.md §5.6); например
//                     «python cpb1_courier.py helper» на bleak.
//
// Все методы и сигналы — в UI-потоке (нужен цикл событий Qt).

#ifndef FEATHER_MWBLERADIO_H
#define FEATHER_MWBLERADIO_H

#include <QByteArray>
#include <QObject>
#include <QString>

namespace MwBle {

class BleRadio : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;
    ~BleRadio() override = default;

    virtual QString name() const = 0;          // «Qt Bluetooth», «helper: …»
    // Поиск активный, пока не stopScan(). Результаты — deviceSeen().
    virtual bool startScan(QString *error) = 0;
    virtual void stopScan() = 0;
    // Соединение с устройством из deviceSeen() (handle — непрозрачная строка).
    // Без сопряжения. Успех — opened(), неудача — closed().
    virtual void open(const QString &handle) = 0;
    // Один кадр в RX. Можно звать, только пока canWrite(); после записи
    // радио пришлёт writable(), когда можно ещё.
    virtual void write(const QByteArray &frame) = 0;
    virtual bool canWrite() const = 0;
    // Наш разрыв: closed() после него НЕ приходит.
    virtual void close() = 0;
    virtual int  mtu() const = 0;

signals:
    void deviceSeen(const QString &name, const QString &handle, int rssi);
    void scanError(const QString &text);
    // Соединение готово: TX подписан, INFO прочитан (ble_link.md §5.3).
    void opened(int mtu, const QByteArray &info);
    void mtuChanged(int mtu);
    void notified(const QByteArray &frame);     // одно уведомление TX = один кадр
    void writable();                            // можно писать ещё
    void closed(const QString &why);            // обрыв / не удалось соединиться
};

} // namespace MwBle

#endif // FEATHER_MWBLERADIO_H
