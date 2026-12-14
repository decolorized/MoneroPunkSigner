// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleRadio на Qt Bluetooth (QBluetoothDeviceDiscoveryAgent + QLowEnergyController).
// Собирается на Linux/macOS, если найден Qt6::Bluetooth (FEATHER_HAVE_QTBLUETOOTH;
// в depends qtconnectivity собирается для Linux и macOS). Linux: BlueZ через
// D-Bus; macOS: Core Bluetooth, нужно разрешение (запрашивается при поиске).
// Windows: WinRtBleRadio.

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
    // writeWithoutResponse (по умолчанию, ble_link.md §6.6): кадры подряд, в
    // разы быстрее; false — Write With Response, по одной записи за обмен.
    explicit QtBleRadio(bool writeWithoutResponse = true, QObject *parent = nullptr);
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
    bool startScanNow(QString *error);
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
    int  m_bluezMtu = 0;                        // Linux: MTU из BlueZ (Qt его не знает)
    QTimer *m_pace = nullptr;                   // для Write Without Response
    unsigned m_permGen = 0;                     // запрос разрешения Bluetooth (Qt ≥ 6.5)
};

} // namespace MwBle

#endif // FEATHER_MWQTBLERADIO_H
