// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "HelperBleRadio.h"

#include <QDebug>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTimer>

namespace MwBle {

namespace {
constexpr int kMaxInFlight = 6;
constexpr int kPaceMs = 8;
constexpr int kMaxLine = 64 * 1024;
}

HelperBleRadio::HelperBleRadio(const QString &program, const QStringList &args, QObject *parent)
    : BleRadio(parent)
    , m_program(program)
    , m_args(args)
{
    m_pace = new QTimer(this);
    m_pace->setInterval(kPaceMs);
    connect(m_pace, &QTimer::timeout, this, [this] {
        if (m_inFlight > 0) {
            m_inFlight = qMax(0, m_inFlight - kMaxInFlight / 2);
            emit writable();
        } else {
            m_pace->stop();
        }
    });
}

HelperBleRadio::~HelperBleRadio()
{
    if (m_proc) {
        m_proc->disconnect(this);
        if (m_proc->state() != QProcess::NotRunning) {
            send(QJsonObject{{QStringLiteral("op"), QStringLiteral("close")}});
            m_proc->closeWriteChannel();
            if (!m_proc->waitForFinished(1500))
                m_proc->kill();
        }
    }
}

bool HelperBleRadio::splitCommand(const QString &command, QString *program, QStringList *args)
{
    QStringList parts = QProcess::splitCommand(command.trimmed());
    if (parts.isEmpty())
        return false;
    *program = parts.takeFirst();
    *args = parts;
    return true;
}

QString HelperBleRadio::name() const
{
    // «python3 cpb1_courier.py helper» -> «helper cpb1_courier.py»
    const QString prog = QFileInfo(m_program).fileName();
    const bool interp = prog.startsWith(QLatin1String("python"), Qt::CaseInsensitive)
                        || prog.startsWith(QLatin1String("py"), Qt::CaseInsensitive);
    return QStringLiteral("helper %1").arg(interp && !m_args.isEmpty() ? QFileInfo(m_args.first()).fileName() : prog);
}

bool HelperBleRadio::ensureStarted(QString *error)
{
    if (m_proc && m_proc->state() == QProcess::Running)
        return true;
    if (m_program.isEmpty()) {
        if (error) *error = tr("the Bluetooth helper is not set (Settings → ColdPunk)");
        return false;
    }
    delete m_proc;
    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::SeparateChannels);
    connect(m_proc, &QProcess::readyReadStandardOutput, this, &HelperBleRadio::onReadyRead);
    connect(m_proc, &QProcess::readyReadStandardError, this, [this] {
        const QByteArray e = m_proc->readAllStandardError();
        qDebug().noquote() << "[ble helper]" << QString::fromUtf8(e).trimmed();
    });
    connect(m_proc, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) {
        const bool was = m_open || m_opening;
        m_open = m_opening = false;
        m_inFlight = 0;
        if (was)
            emit closed(tr("the Bluetooth helper exited (%1)").arg(code));
        else
            emit scanError(tr("the Bluetooth helper exited (%1)").arg(code));
    });
    m_buf.clear();
    m_acks = false;
    m_proc->start(m_program, m_args);
    if (!m_proc->waitForStarted(5000)) {
        if (error) *error = tr("cannot start the Bluetooth helper: %1").arg(m_proc->errorString());
        return false;
    }
    return true;
}

void HelperBleRadio::send(const QJsonObject &o)
{
    if (!m_proc || m_proc->state() != QProcess::Running)
        return;
    m_proc->write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
}

bool HelperBleRadio::startScan(QString *error)
{
    if (!ensureStarted(error))
        return false;
    send(QJsonObject{{QStringLiteral("op"), QStringLiteral("scan")}});
    return true;
}

void HelperBleRadio::stopScan()
{
    send(QJsonObject{{QStringLiteral("op"), QStringLiteral("stop")}});
}

void HelperBleRadio::open(const QString &handle)
{
    QString err;
    if (!ensureStarted(&err)) {
        emit closed(err);
        return;
    }
    m_open = false;
    m_opening = true;
    m_inFlight = 0;
    m_mtu = 23;
    send(QJsonObject{{QStringLiteral("op"), QStringLiteral("open")}, {QStringLiteral("handle"), handle}});
}

bool HelperBleRadio::canWrite() const
{
    return m_open && m_inFlight < kMaxInFlight;
}

void HelperBleRadio::write(const QByteArray &frame)
{
    if (!m_open)
        return;
    ++m_inFlight;
    send(QJsonObject{{QStringLiteral("op"), QStringLiteral("write")},
                     {QStringLiteral("frame"), QString::fromLatin1(frame.toHex())}});
    if (!m_acks && !m_pace->isActive())
        m_pace->start();
}

void HelperBleRadio::close()
{
    if (!m_open && !m_opening)
        return;
    m_open = m_opening = false;
    m_inFlight = 0;
    send(QJsonObject{{QStringLiteral("op"), QStringLiteral("close")}});
}

void HelperBleRadio::onReadyRead()
{
    m_buf += m_proc->readAllStandardOutput();
    for (;;) {
        const int nl = m_buf.indexOf('\n');
        if (nl < 0) {
            if (m_buf.size() > kMaxLine)
                m_buf.clear();
            return;
        }
        const QByteArray line = m_buf.left(nl).trimmed();
        m_buf.remove(0, nl + 1);
        if (!line.isEmpty())
            onLine(line);
    }
}

void HelperBleRadio::onLine(const QByteArray &line)
{
    const QJsonObject o = QJsonDocument::fromJson(line).object();
    const QString ev = o.value(QStringLiteral("ev")).toString();
    if (ev == QLatin1String("notify")) {
        if (m_open)
            emit notified(QByteArray::fromHex(o.value(QStringLiteral("frame")).toString().toLatin1()));
    } else if (ev == QLatin1String("wrote")) {
        m_inFlight = qMax(0, m_inFlight - 1);
        emit writable();
    } else if (ev == QLatin1String("dev")) {
        emit deviceSeen(o.value(QStringLiteral("name")).toString(), o.value(QStringLiteral("handle")).toString(),
                        o.value(QStringLiteral("rssi")).toInt(-100));
    } else if (ev == QLatin1String("open")) {
        if (!m_opening)
            return;
        m_opening = false;
        m_open = true;
        m_mtu = qBound(23, o.value(QStringLiteral("mtu")).toInt(23), 517);
        emit opened(m_mtu, QByteArray::fromHex(o.value(QStringLiteral("info")).toString().toLatin1()));
    } else if (ev == QLatin1String("mtu")) {
        m_mtu = qBound(23, o.value(QStringLiteral("mtu")).toInt(23), 517);
        emit mtuChanged(m_mtu);
    } else if (ev == QLatin1String("closed")) {
        const bool was = m_open || m_opening;
        m_open = m_opening = false;
        m_inFlight = 0;
        if (was)
            emit closed(o.value(QStringLiteral("why")).toString());
    } else if (ev == QLatin1String("hello")) {
        m_acks = o.value(QStringLiteral("acks")).toBool();
    } else if (ev == QLatin1String("error")) {
        emit scanError(o.value(QStringLiteral("text")).toString());
    }
}

} // namespace MwBle
