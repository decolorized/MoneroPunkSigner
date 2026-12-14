// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BlePairing: файл привязок, общий с mwlink (pairing.py). См. BlePairing.h.

#include "BlePairing.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QSysInfo>

#include "cpb1_pc.h"

namespace MwBle {

namespace {

constexpr int kVersion = 1;

QByteArray fromHex32(const QJsonValue &v)
{
    if (!v.isString())
        return {};
    const QString s = v.toString();
    if (s.size() != 64)
        return {};
    for (const QChar c : s)
        if (!c.isDigit() && !(c.toLower() >= QLatin1Char('a') && c.toLower() <= QLatin1Char('f')))
            return {};
    return QByteArray::fromHex(s.toLatin1());
}

void wipe(QByteArray &b)
{
    b.fill(0);
    b.clear();
}

} // namespace

BlePairing &BlePairing::instance()
{
    static BlePairing s(defaultPath());
    return s;
}

BlePairing::BlePairing(const QString &path)
    : m_path(path)
{
}

QString BlePairing::defaultPath()
{
    const QString env = qEnvironmentVariable("COLDPUNK_PAIRING");
    if (!env.isEmpty()) {
        const QString l = env.toLower();
        if (l == QLatin1String("off") || l == QLatin1String("0") || l == QLatin1String("no")
            || l == QLatin1String("none"))
            return {};
        return env;
    }
#ifdef Q_OS_WIN
    const QString appdata = qEnvironmentVariable("APPDATA");
    if (!appdata.isEmpty())
        return QDir::toNativeSeparators(appdata + QStringLiteral("/ColdPunk/pairing.json"));
#endif
    return QDir::homePath() + QStringLiteral("/.coldpunk/pairing.json");
}

QByteArray BlePairing::pcName()
{
    QString n = QSysInfo::machineHostName();
    if (n.isEmpty())
        n = QStringLiteral("PC");
    QByteArray out;
    for (const QChar c : n)
        out.append((c.unicode() >= 0x20 && c.unicode() < 0x7F) ? char(c.unicode()) : '?');
    out = out.left(CPB1_PC_PC_NAME_MAX);
    return out.isEmpty() ? QByteArray("PC") : out;
}

QString BlePairing::idFromName(const QString &advertised)
{
    const QString pre = QStringLiteral("ColdPunk ");
    if (!advertised.startsWith(pre))
        return {};
    return advertised.mid(pre.size()).trimmed();
}

// Файл читается при каждом обращении: его может менять mwlink.
bool BlePairing::load()
{
    wipe(m_priv);
    m_devs.clear();
    m_ok = false;
    m_loaded = true;
    if (m_path.isEmpty())
        return false;
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QByteArray raw = f.readAll();
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    raw.fill(0);
    if (pe.error != QJsonParseError::NoError || !doc.isObject())
        return false;
    const QJsonObject o = doc.object();
    if (o.value(QStringLiteral("version")).toInt(-1) != kVersion || !o.value(QStringLiteral("devices")).isArray())
        return false;
    QByteArray priv = fromHex32(o.value(QStringLiteral("pc_priv")));
    if (priv.size() != 32)
        return false;
    for (const QJsonValue &v : o.value(QStringLiteral("devices")).toArray()) {
        if (!v.isObject())
            continue;   // pairing.py такие записи не пишет; при сохранении они пропадут
        const QJsonObject r = v.toObject();
        Record rec;
        rec.kind = r.value(QStringLiteral("kind")).toString();
        rec.devPub = fromHex32(r.value(QStringLiteral("dev_pub")));
        if (rec.devPub.isEmpty() && r.value(QStringLiteral("dev_pub")).isString())
            rec.devPub = QByteArray::fromHex(r.value(QStringLiteral("dev_pub")).toString().toLatin1());
        rec.deviceId = r.value(QStringLiteral("device_id")).toString();
        rec.name = r.value(QStringLiteral("name")).toString();
        rec.added = qint64(r.value(QStringLiteral("added")).toDouble());
        m_devs.append(rec);
    }
    m_priv = priv;
    priv.fill(0);
    m_ok = true;
    return true;
}

bool BlePairing::save(QString *error)
{
    const QFileInfo fi(m_path);
    QDir dir = fi.absoluteDir();
    if (!dir.exists() && !QDir().mkpath(dir.absolutePath())) {
        if (error) *error = QStringLiteral("cannot create %1").arg(dir.absolutePath());
        return false;
    }
    QFile::setPermissions(dir.absolutePath(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

    QJsonArray arr;
    for (const Record &r : m_devs) {
        QJsonObject o;
        o.insert(QStringLiteral("kind"), r.kind);
        o.insert(QStringLiteral("dev_pub"), QString::fromLatin1(r.devPub.toHex()));
        o.insert(QStringLiteral("device_id"), r.deviceId.isEmpty() ? QJsonValue() : QJsonValue(r.deviceId));
        o.insert(QStringLiteral("name"), r.name.isEmpty() ? QJsonValue() : QJsonValue(r.name));
        o.insert(QStringLiteral("added"), double(r.added));
        arr.append(o);
    }
    QJsonObject root;
    root.insert(QStringLiteral("version"), kVersion);
    QString privHex = QString::fromLatin1(m_priv.toHex());
    root.insert(QStringLiteral("pc_priv"), privHex);
    root.insert(QStringLiteral("devices"), arr);
    QByteArray text = QJsonDocument(root).toJson(QJsonDocument::Indented);
    privHex.fill(QLatin1Char('0'));

    QSaveFile f(m_path);
    bool ok = f.open(QIODevice::WriteOnly);
    if (ok) {
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);   // 0600 до записи ключа
        ok = f.write(text) == text.size() && f.commit();
    }
    text.fill(0);
    if (!ok) {
        if (error) *error = QStringLiteral("cannot write %1: %2").arg(m_path, f.errorString());
        return false;
    }
    QFile::setPermissions(m_path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

QByteArray BlePairing::key(bool create, QString *error)
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    if (m_path.isEmpty()) {
        if (error) *error = QStringLiteral("pairing is off (COLDPUNK_PAIRING=off)");
        return {};
    }
    if (load())
        return m_priv;
    if (!create)
        return {};
    // Нет файла (или он испорчен): новый ключ ПК, записей нет (как pairing.py).
    QByteArray priv(32, 0);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(priv.data()), 8);
    m_priv = priv;
    priv.fill(0);
    m_devs.clear();
    if (!save(error)) {
        wipe(m_priv);
        return {};
    }
    m_ok = true;
    return m_priv;
}

QByteArray BlePairing::pcId()
{
    QByteArray priv = key(false);
    if (priv.size() != 32)
        return {};
    uint8_t pub[32], id[8];
    cpb1_pc_pair_pub(reinterpret_cast<const uint8_t *>(priv.constData()), pub, id);
    priv.fill(0);
    return QByteArray(reinterpret_cast<const char *>(id), 8);
}

QList<BlePairing::Record> BlePairing::devices(const QString &kind)
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    QList<Record> out;
    if (!load())
        return out;
    for (const Record &r : m_devs)
        if (kind.isEmpty() || r.kind == kind)
            out.append(r);
    return out;
}

QList<QByteArray> BlePairing::candidates(const QString &kind, const QString &deviceId)
{
    QList<Record> recs = devices(kind);
    if (!deviceId.isEmpty()) {
        QList<Record> hit, noId;
        for (const Record &r : recs) {
            if (r.deviceId == deviceId)
                hit.append(r);
            else if (r.deviceId.isEmpty())
                noId.append(r);
        }
        recs = hit.isEmpty() ? noId : hit;
    }
    QList<QByteArray> out;
    for (const Record &r : recs)
        if (r.devPub.size() == 32 && !out.contains(r.devPub))
            out.append(r.devPub);
    return out;
}

bool BlePairing::remember(const QString &kind, const QByteArray &devPub, const QString &deviceId,
                          const QString &name, QString *error)
{
    if (devPub.size() != 32 || devPub == QByteArray(32, 0)) {
        if (error) *error = QStringLiteral("bad device key");
        return false;
    }
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    if (key(true, error).isEmpty())
        return false;
    QList<Record> keep;
    for (const Record &r : m_devs) {
        const bool same = r.kind == kind
            && (r.devPub == devPub || (!deviceId.isEmpty() && r.deviceId == deviceId));
        if (!same)
            keep.append(r);
    }
    Record rec;
    rec.kind = kind;
    rec.devPub = devPub;
    rec.deviceId = deviceId;
    rec.name = name;
    rec.added = QDateTime::currentSecsSinceEpoch();
    keep.append(rec);
    while (keep.size() > kMaxDevices)
        keep.removeFirst();
    m_devs = keep;
    return save(error);
}

int BlePairing::forget(const QString &kind, const QByteArray &devPub, const QString &deviceId)
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    if (!load())
        return 0;
    QList<Record> keep;
    int n = 0;
    for (const Record &r : m_devs) {
        const bool hit = (kind.isEmpty() || r.kind == kind) && (devPub.isEmpty() || r.devPub == devPub)
            && (deviceId.isEmpty() || r.deviceId == deviceId);
        if (hit)
            ++n;
        else
            keep.append(r);
    }
    if (n) {
        m_devs = keep;
        save(nullptr);
    }
    return n;
}

bool BlePairing::forgetAll()
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    wipe(m_priv);
    m_devs.clear();
    m_ok = false;
    if (m_path.isEmpty())
        return false;
    return QFile::remove(m_path);
}

} // namespace MwBle
