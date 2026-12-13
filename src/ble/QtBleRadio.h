// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleRadio на Qt Bluetooth (QBluetoothDeviceDiscoveryAgent + QLowEnergyController).
// Собирается, только если найден Qt6::Bluetooth (FEATHER_HAVE_QTBLUETOOTH).
// Windows: Qt Bluetooth LE работает только в сборке Qt с WinRT (MSVC);
// в Guix/mingw — HelperBleRadio (ble_client.md §5.6).

#ifndef FEATHER_MWQTBLERADIO_H
#define FEATHER_MWQTBLERADIO_H

#include "BleRadio.h"

#include <QBluetoothDeviceInfo>
#include <QHash>
#include <QLowEnergyCharacteristic>
#include <QLowEnergyController>
#include <QLowEnergyService>
#include <QPointer>

class QBluetoothDeviceDiscoveryAgent;
class QTimer;

namespace MwBle {

class QtBleRadio : public BleRadio
{
    Q_OBJECT

public:
    // writeWithoutResponse: быстрее (кадры подряд), но без подтверждения от
    // стека; по умолчанию Write With Response — надёжнее на любых драйверах.
    explicit QtBleRadio(bool writeWithoutResponse = false, QObject *parent = nullptr);
    ~QtBleRadio() override;

    static bool available();                    // есть ли адаптер

    QString name() const override { return QStringLiteral("Qt Bluetooth"); }
    bool startScan(QString *error) override;
    void stopScan() override;
    void open(const QString &handle) override;
    void write(const QByteArray &frame) override;
    bool canWrite() const override;
    void close() override;
    int  mtu() const override;

private:
    void onDevice(const QBluetoothDeviceInfo &info);
    void onServiceState(QLowEnergyService::ServiceState s);
    void fail(const QString &why);
    void finishClose(const QString &why);
    static QString handleOf(const QBluetoothDeviceInfo &info);

    bool m_wwr;
    QBluetoothDeviceDiscoveryAgent *m_agent = nullptr;
    QHash<QString, QBluetoothDeviceInfo> m_seen;
    QPointer<QLowEnergyController> m_ctl;
    QPointer<QLowEnergyService> m_svc;
    QLowEnergyCharacteristic m_rx, m_tx, m_info;
    QByteArray m_infoValue;
    bool m_open = false;
    bool m_closing = false;
    int  m_inFlight = 0;
    QTimer *m_pace = nullptr;                   // для Write Without Response
};

} // namespace MwBle

#endif // FEATHER_MWQTBLERADIO_H
