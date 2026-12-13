// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "QtBleRadio.h"

#include <QBluetoothDeviceDiscoveryAgent>
#include <QCoreApplication>
#include <QBluetoothLocalDevice>
#include <QBluetoothUuid>
#include <QLowEnergyDescriptor>
#include <QRegularExpression>
#include <QTimer>

#include "cpb1_pc.h"

// macOS (и любая ОС с Qt ≥ 6.5): Bluetooth только после разрешения
// пользователя (Info.plist: NSBluetoothAlwaysUsageDescription).
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
#  if QT_CONFIG(permissions)
#    include <QPermissions>
#    define MWBLE_QT_PERMISSIONS 1
#  endif
#endif

namespace MwBle {

namespace {
const QBluetoothUuid kSvc(QStringLiteral(CPB1_PC_UUID_SVC));
const QBluetoothUuid kRx(QStringLiteral(CPB1_PC_UUID_RX));
const QBluetoothUuid kTx(QStringLiteral(CPB1_PC_UUID_TX));
const QBluetoothUuid kInfo(QStringLiteral(CPB1_PC_UUID_INFO));
constexpr int kMaxInFlightWwr = 6;     // ble_link.md §6.6: 4–8 записей «в полёте»
constexpr int kPaceMs = 8;
}

QtBleRadio::QtBleRadio(bool writeWithoutResponse, QObject *parent)
    : BleRadio(parent)
    , m_wwr(writeWithoutResponse)
{
    m_pace = new QTimer(this);
    m_pace->setInterval(kPaceMs);
    connect(m_pace, &QTimer::timeout, this, [this] {
        // Write Without Response: стек не подтверждает, отпускаем по таймеру.
        if (m_inFlight > 0) {
            m_inFlight = qMax(0, m_inFlight - kMaxInFlightWwr / 2);
            emit writable();
        } else {
            m_pace->stop();
        }
    });
}

QtBleRadio::~QtBleRadio()
{
    m_closing = true;
    stopScan();
    if (m_ctl)
        m_ctl->disconnectFromDevice();
}

bool QtBleRadio::available()
{
    const QList<QBluetoothHostInfo> hosts = QBluetoothLocalDevice::allDevices();
    return !hosts.isEmpty();
}

QString QtBleRadio::handleOf(const QBluetoothDeviceInfo &info)
{
    // macOS не даёт адрес, только UUID от ОС
    if (!info.address().isNull())
        return info.address().toString();
    return info.deviceUuid().toString(QUuid::WithoutBraces);
}

bool QtBleRadio::startScan(QString *error)
{
    stopScan();
#ifdef MWBLE_QT_PERMISSIONS
    QBluetoothPermission perm;
    perm.setCommunicationModes(QBluetoothPermission::Access);
    switch (qApp->checkPermission(perm)) {
    case Qt::PermissionStatus::Granted:
        break;
    case Qt::PermissionStatus::Denied:
        if (error)
            *error = tr("Allow Bluetooth for this program in the system privacy settings "
                        "(macOS: System Settings → Privacy & Security → Bluetooth)");
        return false;
    case Qt::PermissionStatus::Undetermined: {
        // Система спросит пользователя; поиск начнётся после ответа.
        const unsigned g = ++m_permGen;
        qApp->requestPermission(perm, this, [this, g](const QPermission &p) {
            if (g != m_permGen)
                return;
            QString e;
            if (p.status() != Qt::PermissionStatus::Granted)
                emit scanError(tr("Bluetooth access was not allowed: allow it in the system privacy settings"));
            else if (!startScanNow(&e))
                emit scanError(e);
        });
        return true;
    }
    }
#endif
    return startScanNow(error);
}

bool QtBleRadio::startScanNow(QString *error)
{
    QBluetoothLocalDevice local;
    if (!local.isValid()) {
        if (error) *error = tr("Bluetooth adapter not found");
        return false;
    }
    if (local.hostMode() == QBluetoothLocalDevice::HostPoweredOff) {
        if (error) *error = tr("Turn on Bluetooth on the computer");
        return false;
    }
    m_agent = new QBluetoothDeviceDiscoveryAgent(this);
    m_agent->setLowEnergyDiscoveryTimeout(0);   // до stopScan()
    connect(m_agent, &QBluetoothDeviceDiscoveryAgent::deviceDiscovered, this, &QtBleRadio::onDevice);
    connect(m_agent, &QBluetoothDeviceDiscoveryAgent::deviceUpdated, this,
            [this](const QBluetoothDeviceInfo &info, QBluetoothDeviceInfo::Fields) { onDevice(info); });
    connect(m_agent, &QBluetoothDeviceDiscoveryAgent::errorOccurred, this,
            [this](QBluetoothDeviceDiscoveryAgent::Error) {
                emit scanError(m_agent ? m_agent->errorString() : QString());
            });
    m_agent->start(QBluetoothDeviceDiscoveryAgent::LowEnergyMethod);
    return true;
}

void QtBleRadio::stopScan()
{
    ++m_permGen;   // отменить поиск, ждущий разрешения
    if (!m_agent)
        return;
    m_agent->stop();
    m_agent->deleteLater();
    m_agent = nullptr;
}

void QtBleRadio::onDevice(const QBluetoothDeviceInfo &info)
{
    if (!(info.coreConfigurations() & QBluetoothDeviceInfo::LowEnergyCoreConfiguration))
        return;
    const QString n = info.name();
    const bool ours = cpb1_pc_name_valid(n.toLatin1().constData()) || info.serviceUuids().contains(kSvc);
    if (!ours)
        return;
    const QString h = handleOf(info);
    m_seen.insert(h, info);
    emit deviceSeen(n.isEmpty() ? h : n, h, int(info.rssi()));
}

void QtBleRadio::open(const QString &handle)
{
    close();
    m_closing = false;
    stopScan();   // ble_client.md §5: соединение во время поиска хуже
    const auto it = m_seen.constFind(handle);
    if (it == m_seen.constEnd()) {
        emit closed(tr("the device is no longer visible, search again"));
        return;
    }
    m_open = false;
    m_inFlight = 0;
    m_infoValue.clear();
    m_ctl = QLowEnergyController::createCentral(it.value(), this);
    QLowEnergyController *ctl = m_ctl;
    connect(ctl, &QLowEnergyController::connected, ctl, [ctl] { ctl->discoverServices(); });
    connect(ctl, &QLowEnergyController::disconnected, this, [this] { finishClose(tr("the Bluetooth connection was lost")); });
    connect(ctl, &QLowEnergyController::errorOccurred, this, [this, ctl](QLowEnergyController::Error) {
        fail(ctl->errorString());
    });
    connect(ctl, &QLowEnergyController::mtuChanged, this, [this](int m) { emit mtuChanged(m); });
    connect(ctl, &QLowEnergyController::discoveryFinished, this, [this, ctl] {
        if (!ctl->services().contains(kSvc)) {
            fail(tr("this is not a ColdPunk (no CPB1 service)"));
            return;
        }
        m_svc = ctl->createServiceObject(kSvc, this);
        if (!m_svc) {
            fail(tr("cannot open the CPB1 service"));
            return;
        }
        QLowEnergyService *svc = m_svc;
        connect(svc, &QLowEnergyService::stateChanged, this, &QtBleRadio::onServiceState);
        connect(svc, &QLowEnergyService::errorOccurred, this, [this](QLowEnergyService::ServiceError e) {
            if (e == QLowEnergyService::NoError)
                return;
            fail(tr("GATT error %1").arg(int(e)));
        });
        connect(svc, &QLowEnergyService::characteristicRead, this,
                [this, svc](const QLowEnergyCharacteristic &c, const QByteArray &v) {
                    if (c.uuid() != kInfo)
                        return;
                    m_infoValue = v;
                    // уведомления TX (ble_link.md §5.2)
                    const QLowEnergyDescriptor cccd =
                        m_tx.descriptor(QBluetoothUuid::DescriptorType::ClientCharacteristicConfiguration);
                    if (!cccd.isValid()) {
                        fail(tr("TX has no notification descriptor"));
                        return;
                    }
                    svc->writeDescriptor(cccd, QLowEnergyCharacteristic::CCCDEnableNotification);
                });
        connect(svc, &QLowEnergyService::descriptorWritten, this,
                [this](const QLowEnergyDescriptor &, const QByteArray &) {
                    if (m_open)
                        return;
                    m_open = true;
                    emit opened(mtu(), m_infoValue);
                });
        connect(svc, &QLowEnergyService::characteristicChanged, this,
                [this](const QLowEnergyCharacteristic &c, const QByteArray &v) {
                    if (c.uuid() == kTx)
                        emit notified(v);
                });
        connect(svc, &QLowEnergyService::characteristicWritten, this,
                [this](const QLowEnergyCharacteristic &c, const QByteArray &) {
                    if (c.uuid() != kRx || m_wwr)
                        return;
                    m_inFlight = qMax(0, m_inFlight - 1);
                    emit writable();
                });
        svc->discoverDetails(QLowEnergyService::SkipValueDiscovery);
    });
    ctl->connectToDevice();   // без сопряжения: CPB1 никогда не сопрягается (ble_link.md §5.4)
}

void QtBleRadio::onServiceState(QLowEnergyService::ServiceState s)
{
    if (s != QLowEnergyService::RemoteServiceDiscovered || !m_svc)
        return;
    m_rx = m_svc->characteristic(kRx);
    m_tx = m_svc->characteristic(kTx);
    m_info = m_svc->characteristic(kInfo);
    if (!m_rx.isValid() || !m_tx.isValid() || !m_info.isValid()) {
        fail(tr("this is not a ColdPunk (CPB1 characteristics missing)"));
        return;
    }
    if (m_wwr && !(m_rx.properties() & QLowEnergyCharacteristic::WriteNoResponse))
        m_wwr = false;
    m_svc->readCharacteristic(m_info);
}

bool QtBleRadio::canWrite() const
{
    return m_open && m_svc && m_inFlight < (m_wwr ? kMaxInFlightWwr : 1);
}

void QtBleRadio::write(const QByteArray &frame)
{
    if (!m_open || !m_svc)
        return;
    ++m_inFlight;
    m_svc->writeCharacteristic(m_rx, frame,
                               m_wwr ? QLowEnergyService::WriteWithoutResponse : QLowEnergyService::WriteWithResponse);
    if (m_wwr && !m_pace->isActive())
        m_pace->start();
}

int QtBleRadio::mtu() const
{
    return m_ctl ? qMax(23, m_ctl->mtu()) : 23;
}

void QtBleRadio::fail(const QString &why)
{
    finishClose(why);
}

void QtBleRadio::finishClose(const QString &why)
{
    // close() (наш разрыв) сигнал closed() не шлёт: только обрыв и ошибки.
    const bool wasActive = m_ctl != nullptr;
    m_open = false;
    m_inFlight = 0;
    m_pace->stop();
    if (m_svc) {
        m_svc->disconnect(this);
        m_svc->deleteLater();
    }
    m_svc = nullptr;
    if (m_ctl) {
        m_ctl->disconnect(this);
        m_ctl->disconnectFromDevice();
        m_ctl->deleteLater();
    }
    m_ctl = nullptr;
    if (wasActive && !m_closing)
        emit closed(why);
}

void QtBleRadio::close()
{
    if (!m_ctl)
        return;
    m_closing = true;
    finishClose(tr("closed"));
    m_closing = false;
}

} // namespace MwBle
