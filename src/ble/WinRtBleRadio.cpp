// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "WinRtBleRadio.h"

#include <QMetaObject>
#include <QtGlobal>
#include <QPointer>

#include "cpb1_pc.h"
#include "winrt/WinRtBle.h"

namespace MwBle {

namespace wb = winrt_ble;

namespace {

wb::Uuid uuid(const char *s)
{
    wb::Uuid u{};
    wb::parseUuid(s, &u);
    return u;
}

QString hrText(long hr)
{
    return QStringLiteral("0x%1").arg(quint32(hr), 8, 16, QLatin1Char('0'));
}

QString errText(wb::Err e, long hr)
{
    switch (e) {
    case wb::Err::NoWinRt:
        return WinRtBleRadio::tr("Bluetooth LE needs Windows 10 or newer (%1)").arg(hrText(hr));
    case wb::Err::ScanStart:
        return WinRtBleRadio::tr("cannot start the Bluetooth search (%1)").arg(hrText(hr));
    case wb::Err::NotFound:
        return WinRtBleRadio::tr("the device is no longer visible, search again");
    case wb::Err::Unreachable:
        return WinRtBleRadio::tr("could not connect: is ColdPunk nearby and waiting for Bluetooth?");
    case wb::Err::AccessDenied:
        return WinRtBleRadio::tr("Windows denied access to the device (Settings → Privacy → Bluetooth)");
    case wb::Err::NoService:
        return WinRtBleRadio::tr("this is not a ColdPunk (no CPB1 service)");
    case wb::Err::NoCharacteristics:
        return WinRtBleRadio::tr("this is not a ColdPunk (CPB1 characteristics missing)");
    case wb::Err::Gatt:
        return WinRtBleRadio::tr("Bluetooth (GATT) error %1").arg(hrText(hr));
    case wb::Err::Lost:
        return WinRtBleRadio::tr("the Bluetooth connection was lost");
    case wb::Err::None:
        break;
    }
    return WinRtBleRadio::tr("Bluetooth error %1").arg(hrText(hr));
}

QString scanStopText(int btError)
{
    switch (btError) {
    case 1:   // RadioNotAvailable
    case 7:   // DisabledByUser
        return WinRtBleRadio::tr("Turn on Bluetooth on the computer");
    case 5:
        return WinRtBleRadio::tr("Bluetooth is disabled by a system policy");
    case 6:
    case 9:
        return WinRtBleRadio::tr("This Bluetooth adapter does not support Bluetooth LE");
    case 8:
        return WinRtBleRadio::tr("Allow Bluetooth access in Windows privacy settings");
    default:
        return WinRtBleRadio::tr("The Bluetooth search stopped (error %1)").arg(btError);
    }
}

// Поставить f в очередь UI-потока объекта o. Если o уже удалён — Qt отбросит.
template<class F>
void post(QObject *o, F &&f)
{
    QMetaObject::invokeMethod(o, std::forward<F>(f), Qt::QueuedConnection);
}

} // namespace

WinRtBleRadio::WinRtBleRadio(bool writeWithoutResponse, QObject *parent)
    : BleRadio(parent)
    , m_wwrWanted(writeWithoutResponse)
    , m_scanner(std::make_unique<wb::Scanner>())
{
    wb::Link::Callbacks cb;
    // Эти вызовы идут из пула потоков. Ядро гарантирует, что после close()
    // ядра вызовов старого соединения нет; m_linkGen (атомарный) увеличивается
    // ПОСЛЕ close() ядра, поэтому событие, поставленное в очередь до close(),
    // несёт старое поколение и отбрасывается в UI-потоке.
    cb.opened = [this](int mtu, std::vector<uint8_t> info) {
        const QByteArray v(reinterpret_cast<const char *>(info.data()), int(info.size()));
        post(this, [this, mtu, v, gen = m_linkGen.load()] {
            if (gen != m_linkGen)
                return;
            m_open = true;
            m_inFlight = 0;
            m_mtu = qMax(23, mtu);
            m_wwr = m_link->writeWithoutResponse();
            emit opened(m_mtu, v);
        });
    };
    cb.notified = [this](std::vector<uint8_t> frame) {
        const QByteArray v(reinterpret_cast<const char *>(frame.data()), int(frame.size()));
        post(this, [this, v, gen = m_linkGen.load()] {
            if (gen == m_linkGen && m_open)
                emit notified(v);
        });
    };
    cb.written = [this] {
        post(this, [this, gen = m_linkGen.load()] {
            if (gen != m_linkGen || !m_open)
                return;
            m_inFlight = qMax(0, m_inFlight - 1);
            emit writable();
        });
    };
    cb.mtuChanged = [this](int mtu) {
        post(this, [this, mtu, gen = m_linkGen.load()] {
            if (gen != m_linkGen)
                return;
            m_mtu = qMax(23, mtu);
            emit mtuChanged(m_mtu);
        });
    };
    cb.closed = [this](wb::Err e, long hr) {
        post(this, [this, e, hr, gen = m_linkGen.load()] {
            if (gen != m_linkGen)
                return;
            ++m_linkGen;
            m_open = false;
            m_inFlight = 0;
            emit closed(errText(e, hr));
        });
    };
    // Шаги соединения — в журнал программы (видно, где оборвалось).
    cb.trace = [](std::string step) { qInfo("ColdPunk Bluetooth: %s", step.c_str()); };
    m_link = std::make_unique<wb::Link>(std::move(cb));
}

WinRtBleRadio::~WinRtBleRadio()
{
    m_scanner.reset();   // после этого обратных вызовов нет
    m_link.reset();
}

QString WinRtBleRadio::name() const
{
    return QStringLiteral("Windows Bluetooth");
}

bool WinRtBleRadio::startScan(QString *error)
{
    stopScan();
    const unsigned g = ++m_scanGen;
    QPointer<WinRtBleRadio> self(this);
    wb::Err e = wb::Err::None;
    long hr = 0;
    const bool ok = m_scanner->start(
        uuid(CPB1_PC_UUID_SVC),
        [this, g](const wb::Advert &a) {
            const QString name = QString::fromUtf8(a.name.data(), int(a.name.size()));
            const bool ours = a.hasService || (!a.name.empty() && cpb1_pc_name_valid(a.name.c_str()));
            if (!ours)
                return;
            const QString handle = QString::fromStdString(wb::addressToString(a.address));
            const int rssi = a.rssi;
            post(this, [this, g, name, handle, rssi] {
                    if (g == m_scanGen)
                    emit deviceSeen(name.isEmpty() ? handle : name, handle, rssi);
            });
        },
        [this, g](int btError) {
            post(this, [this, g, btError] {
                if (g == m_scanGen)
                    emit scanError(scanStopText(btError));
            });
        },
        &e, &hr);
    if (!ok && error)
        *error = errText(e, hr);
    return ok;
}

void WinRtBleRadio::stopScan()
{
    ++m_scanGen;
    m_scanner->stop();
}

void WinRtBleRadio::open(const QString &handle)
{
    close();
    stopScan();   // ble_client.md §5: соединение во время поиска хуже
    uint64_t addr = 0;
    if (!wb::addressFromString(handle.toStdString(), &addr)) {
        const unsigned gen = m_linkGen.load();
        post(this, [this, gen] {
            if (gen == m_linkGen)
                emit closed(tr("the device is no longer visible, search again"));
        });
        return;
    }
    m_mtu = 23;
    m_link->open(addr, uuid(CPB1_PC_UUID_SVC), uuid(CPB1_PC_UUID_RX), uuid(CPB1_PC_UUID_TX),
                 uuid(CPB1_PC_UUID_INFO), m_wwrWanted);
}

bool WinRtBleRadio::canWrite() const
{
    return m_open && m_inFlight < (m_wwr ? kMaxInFlightWwr : 1);
}

void WinRtBleRadio::write(const QByteArray &frame)
{
    if (!m_open)
        return;
    ++m_inFlight;
    // Ошибку записи ядро сообщит через closed().
    m_link->write(reinterpret_cast<const uint8_t *>(frame.constData()), size_t(frame.size()));
}

void WinRtBleRadio::close()
{
    // Наш разрыв: closed() не шлём. Сначала ядро (дождётся текущего
    // обратного вызова), потом поколение — см. конструктор.
    m_link->close();
    ++m_linkGen;
    m_open = false;
    m_inFlight = 0;
}

} // namespace MwBle
