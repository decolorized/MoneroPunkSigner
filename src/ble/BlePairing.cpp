// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BlePairing: файл привязок, общий с mwlink (pairing.py). См. BlePairing.h.

#include "BlePairing.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QSysInfo>

#include "PairProtect.h"
#include "cpb1_pc.h"
#include "crypto/aead_chacha.h"

namespace MwBle {

namespace {

constexpr int kVersion = 1;          // содержимое (и весь файл без защиты)
constexpr int kFileVersion = 2;      // зашифрованный конверт (§7.6)
const char kAad[] = "ColdPunk pairing v2|";
QString fixText()
{
    return QStringLiteral("pairing is off. To start again: «Forget paired devices» in Settings → ColdPunk, "
                          "then remove this PC on the device and pair again with the code");
}

QByteArray randomBytes(int n)
{
    QByteArray b(n, 0);
    for (int i = 0; i < n; i += 4) {
        const quint32 v = QRandomGenerator::system()->generate();
        for (int k = 0; k < 4 && i + k < n; ++k)
            b[i + k] = char(v >> (8 * k));
    }
    return b;
}

QByteArray unb64(const QJsonValue &v, bool *ok)
{
    const auto r = QByteArray::fromBase64Encoding(v.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    *ok = v.isString() && bool(r);
    return r.decoded;
}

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

BlePairing::BlePairing(const QString &path, const QString &protect)
    : m_path(path), m_want(protect)
{
}

BlePairing::~BlePairing()
{
    clear();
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

QString BlePairing::wanted() const
{
    return m_want.isEmpty() ? qEnvironmentVariable("COLDPUNK_PAIRING_PROTECT") : m_want;
}

void BlePairing::clear()
{
    wipe(m_priv);
    wipe(m_fk);
    m_devs.clear();
    m_meta = QJsonObject();
    m_prot.clear();
    m_have = false;
}

void BlePairing::lock(const QString &why)
{
    clear();
    m_locked = why;
    qWarning() << "[BlePairing]" << why;
}

// Файл перечитывается, только если изменился на диске (его может менять mwlink).
BlePairing::Load BlePairing::load()
{
    if (m_path.isEmpty())
        return Load::None;
    const QFileInfo fi(m_path);
    if (!fi.exists()) {
        clear();
        m_locked.clear();
        m_stampSize = -1;
        return Load::None;
    }
    if ((m_have || !m_locked.isEmpty()) && fi.lastModified() == m_stampTime && fi.size() == m_stampSize)
        return m_have ? Load::Ok : Load::Locked;
    clear();
    m_locked.clear();
    m_stampTime = fi.lastModified();
    m_stampSize = fi.size();
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) {
        lock(QStringLiteral("the pairing file %1 cannot be read (%2); %3").arg(m_path, f.errorString(), fixText()));
        return Load::Locked;
    }
    QByteArray raw = f.readAll();
    const bool ok = parse(raw);
    raw.fill(0);
    if (!ok)
        return Load::Locked;
    upgrade();
    return Load::Ok;
}

bool BlePairing::parse(const QByteArray &raw)
{
    QJsonParseError pe{};
    QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        lock(QStringLiteral("the pairing file %1 cannot be read (%2); %3").arg(m_path, pe.errorString(), fixText()));
        return false;
    }
    QJsonObject o = doc.object();
    QJsonObject meta;
    QByteArray fk;
    QString prot = QStringLiteral("none");
    if (o.value(QStringLiteral("version")).toInt(-1) == kFileVersion) {
        prot = o.value(QStringLiteral("protect")).toString();
        PairProtect *b = pairProtectRank(prot) >= 1 ? pairProtect(prot) : nullptr;
        if (!b) {
            lock(pairProtectRank(prot) >= 1
                     ? QStringLiteral("the pairing file is protected with %1, which this computer does not have; %2")
                           .arg(pairProtectTitle(prot), fixText())
                     : QStringLiteral("the pairing file uses an unknown protection «%1»; %2").arg(prot, fixText()));
            return false;
        }
        QString why;
        if (!b->unwrap(o, &fk, &why)) {
            lock(QStringLiteral("%1; %2").arg(why, fixText()));
            return false;
        }
        bool okN, okB;
        const QByteArray nonce = unb64(o.value(QStringLiteral("nonce")), &okN);
        const QByteArray box = unb64(o.value(QStringLiteral("box")), &okB);
        const QByteArray aad = QByteArray(kAad) + prot.toLatin1();
        QByteArray pt(qMax(0, int(box.size()) - 16), 0);
        if (fk.size() != MW_AEAD_KEY_LEN || !okN || !okB || nonce.size() != MW_AEAD_NONCE_LEN || box.size() < 16
            || mw_aead_chacha_open(reinterpret_cast<const uint8_t *>(fk.constData()),
                                   reinterpret_cast<const uint8_t *>(nonce.constData()),
                                   reinterpret_cast<const uint8_t *>(aad.constData()), size_t(aad.size()),
                                   reinterpret_cast<const uint8_t *>(box.constData()), size_t(box.size()),
                                   reinterpret_cast<uint8_t *>(pt.data())) != 0) {
            wipe(fk);
            lock(QStringLiteral("the pairing file %1 is damaged or was altered; %2").arg(m_path, fixText()));
            return false;
        }
        doc = QJsonDocument::fromJson(pt, &pe);
        pt.fill(0);
        if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
            wipe(fk);
            lock(QStringLiteral("the pairing file %1 is damaged or was altered; %2").arg(m_path, fixText()));
            return false;
        }
        meta = o;
        meta.remove(QStringLiteral("nonce"));
        meta.remove(QStringLiteral("box"));
        o = doc.object();
    }
    // содержимое версии 1 (pairing.py _check_plain)
    QByteArray priv = fromHex32(o.value(QStringLiteral("pc_priv")));
    if (o.value(QStringLiteral("version")).toInt(-1) != kVersion || priv.size() != 32
        || !o.value(QStringLiteral("devices")).isArray()) {
        wipe(fk);
        lock(QStringLiteral("the pairing file %1 is damaged; %2").arg(m_path, fixText()));
        return false;
    }
    QList<Record> devs;
    for (const QJsonValue &v : o.value(QStringLiteral("devices")).toArray()) {
        if (!v.isObject())
            continue;
        const QJsonObject r = v.toObject();
        Record rec;
        rec.kind = r.value(QStringLiteral("kind")).toString();
        rec.devPub = fromHex32(r.value(QStringLiteral("dev_pub")));
        if (rec.devPub.isEmpty() && r.value(QStringLiteral("dev_pub")).isString())
            rec.devPub = QByteArray::fromHex(r.value(QStringLiteral("dev_pub")).toString().toLatin1());
        rec.deviceId = r.value(QStringLiteral("device_id")).toString();
        rec.name = r.value(QStringLiteral("name")).toString();
        rec.added = qint64(r.value(QStringLiteral("added")).toDouble());
        devs.append(rec);
    }
    m_priv = priv;
    priv.fill(0);
    m_devs = devs;
    m_prot = prot;
    m_meta = meta;
    m_fk = fk;
    wipe(fk);
    m_have = true;
    return true;
}

// Файл версии 1 (или слабее) -> выбранная защита. auto — только вверх; явная
// COLDPUNK_PAIRING_PROTECT может и вниз. Ошибка оставляет файл как есть.
void BlePairing::upgrade()
{
    QString err;
    const QString want = choosePairProtection(wanted(), &err);
    if (want.isEmpty())
        return;
    const QString cur = m_prot.isEmpty() ? QStringLiteral("none") : m_prot;
    const bool isAuto = wanted().trimmed().isEmpty() || wanted().trimmed().toLower() == QLatin1String("auto");
    if (want == cur || (isAuto && pairProtectRank(want) <= pairProtectRank(cur)))
        return;
    if (save(want, &err))
        qInfo() << "[BlePairing] pairing file protection:" << cur << "->" << want;
    else
        qWarning() << "[BlePairing] cannot protect the pairing file with" << want << ":" << err;
}

QJsonObject BlePairing::plainJson() const
{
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
    root.insert(QStringLiteral("pc_priv"), QString::fromLatin1(m_priv.toHex()));
    root.insert(QStringLiteral("devices"), arr);
    return root;
}

bool BlePairing::save(const QString &protectIn, QString *error)
{
    QString protect = protectIn;
    if (protect.isEmpty()) {
        protect = m_prot.isEmpty() ? choosePairProtection(wanted(), error) : m_prot;
        if (protect.isEmpty())
            return false;
    }
    QByteArray plain = QJsonDocument(plainJson()).toJson(QJsonDocument::Compact);
    QJsonObject out, meta;
    QByteArray fk;
    bool newMeta = false;
    if (protect == QLatin1String("none")) {
        out = QJsonDocument::fromJson(plain).object();
    } else {
        PairProtect *b = pairProtect(protect);
        if (!b) {
            plain.fill(0);
            if (error) *error = QStringLiteral("pairing protection %1 is not available on this PC").arg(protect);
            return false;
        }
        if (m_prot == protect && !m_meta.isEmpty() && m_fk.size() == MW_AEAD_KEY_LEN) {
            meta = m_meta;
            fk = m_fk;
        } else {
            fk = randomBytes(MW_AEAD_KEY_LEN);
            meta.insert(QStringLiteral("version"), kFileVersion);
            meta.insert(QStringLiteral("protect"), protect);
            QString werr;
            if (!b->wrap(fk, meta, &werr)) {
                wipe(fk);
                plain.fill(0);
                const QString w = wanted().trimmed().toLower();
                if ((w.isEmpty() || w == QLatin1String("auto")) && protect == QLatin1String("tpm")) {
                    // auto: TPM есть, но ключи не создаёт — следующая по силе
                    qWarning() << "[BlePairing] TPM refused:" << werr;
                    b->markUnavailable();
                    return save(choosePairProtection(wanted(), error), error);
                }
                if (error) *error = werr;
                return false;
            }
            newMeta = true;
        }
        const QByteArray nonce = randomBytes(MW_AEAD_NONCE_LEN);
        const QByteArray aad = QByteArray(kAad) + protect.toLatin1();
        QByteArray box(plain.size() + 16, 0);
        mw_aead_chacha_seal(reinterpret_cast<const uint8_t *>(fk.constData()),
                            reinterpret_cast<const uint8_t *>(nonce.constData()),
                            reinterpret_cast<const uint8_t *>(aad.constData()), size_t(aad.size()),
                            reinterpret_cast<const uint8_t *>(plain.constData()), size_t(plain.size()),
                            reinterpret_cast<uint8_t *>(box.data()));
        out = meta;
        out.insert(QStringLiteral("version"), kFileVersion);
        out.insert(QStringLiteral("protect"), protect);
        out.insert(QStringLiteral("nonce"), QString::fromLatin1(nonce.toBase64()));
        out.insert(QStringLiteral("box"), QString::fromLatin1(box.toBase64()));
    }
    plain.fill(0);

    const QFileInfo fi(m_path);
    QDir dir = fi.absoluteDir();
    bool ok = dir.exists() || QDir().mkpath(dir.absolutePath());
    QString werr = ok ? QString() : QStringLiteral("cannot create %1").arg(dir.absolutePath());
    QByteArray text;
    if (ok) {
        QFile::setPermissions(dir.absolutePath(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        text = QJsonDocument(out).toJson(QJsonDocument::Indented);
        QSaveFile f(m_path);
        ok = f.open(QIODevice::WriteOnly);
        if (ok) {
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);   // 0600 до записи
            ok = f.write(text) == text.size() && f.commit();
        }
        if (!ok)
            werr = QStringLiteral("cannot write %1: %2").arg(m_path, f.errorString());
        text.fill(0);
    }
    if (!ok) {
        if (newMeta)
            pairProtect(protect)->destroy(meta);
        wipe(fk);
        if (error) *error = werr;
        return false;
    }
    QFile::setPermissions(m_path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const QString oldProt = m_prot;
    const QJsonObject oldMeta = m_meta;
    m_prot = protect;
    m_meta = meta;
    wipe(m_fk);
    m_fk = fk;
    wipe(fk);
    const QFileInfo after(m_path);
    m_stampTime = after.lastModified();
    m_stampSize = after.size();
    if (!oldMeta.isEmpty() && !oldProt.isEmpty() && oldProt != protect) {   // защита сменилась
        if (PairProtect *ob = pairProtect(oldProt))
            ob->destroy(oldMeta);
    }
    return true;
}

QString BlePairing::protection()
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    switch (load()) {
    case Load::None: return {};
    case Load::Locked: return QStringLiteral("locked");
    case Load::Ok: return m_prot;
    }
    return {};
}

QString BlePairing::lockedReason()
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    return load() == Load::Locked ? m_locked : QString();
}

QByteArray BlePairing::key(bool create, QString *error)
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    if (m_path.isEmpty()) {
        if (error) *error = QStringLiteral("pairing is off (COLDPUNK_PAIRING=off)");
        return {};
    }
    switch (load()) {
    case Load::Ok:
        return m_priv;
    case Load::Locked:
        if (error) *error = m_locked;
        return {};
    case Load::None:
        break;
    }
    if (!create)
        return {};
    // Нет файла: новый ключ ПК, записей нет (как pairing.py)
    clear();
    m_priv = randomBytes(32);
    m_have = true;
    if (!save(QString(), error)) {
        clear();
        m_stampSize = -1;
        return {};
    }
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
    if (load() != Load::Ok)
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
    const QList<Record> old = m_devs;
    m_devs = keep;
    if (!save(QString(), error)) {
        m_devs = old;
        return false;
    }
    return true;
}

int BlePairing::forget(const QString &kind, const QByteArray &devPub, const QString &deviceId)
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    if (load() != Load::Ok)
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
        const QList<Record> old = m_devs;
        m_devs = keep;
        QString err;
        if (!save(QString(), &err)) {
            m_devs = old;
            qWarning() << "[BlePairing] cannot save:" << err;
            return 0;
        }
    }
    return n;
}

bool BlePairing::forgetAll()
{
    std::lock_guard<std::recursive_mutex> lk(m_mx);
    QJsonObject meta;
    {
        QFile f(m_path);
        if (!m_path.isEmpty() && f.open(QIODevice::ReadOnly)) {
            const QJsonDocument d = QJsonDocument::fromJson(f.readAll());
            if (d.isObject() && d.object().value(QStringLiteral("version")).toInt(-1) == kFileVersion)
                meta = d.object();
        }
    }
    clear();
    m_locked.clear();
    m_stampSize = -1;
    if (m_path.isEmpty())
        return false;
    const bool gone = QFile::remove(m_path);
    if (!meta.isEmpty()) {
        if (PairProtect *b = pairProtect(meta.value(QStringLiteral("protect")).toString()))
            b->destroy(meta);
    }
    return gone;
}

} // namespace MwBle
