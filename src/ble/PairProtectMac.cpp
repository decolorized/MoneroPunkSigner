// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Защита «keyring» на macOS (ble_client.md §7.6): ключ файла fk (base64) —
// общий пароль в связке ключей пользователя (kSecClassGenericPassword,
// служба «ColdPunk pairing», учётная запись keyring_user). Так же его хранит
// пакет Python keyring (macOS backend), поэтому файл общий с mwlink. При
// чтении записи, созданной mwlink, macOS может спросить разрешение.

#include "PairProtect.h"

#include <QRandomGenerator>

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

namespace MwBle {

namespace {

const char kService[] = "ColdPunk pairing";

struct CfRelease {
    CFTypeRef r;
    explicit CfRelease(CFTypeRef x) : r(x) {}
    ~CfRelease() { if (r) CFRelease(r); }
};

CFStringRef cfstr(const QString &s)
{
    const QByteArray u = s.toUtf8();
    return CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(u.constData()), u.size(),
                                   kCFStringEncodingUTF8, false);
}

CFMutableDictionaryRef query(const QString &user)
{
    CFMutableDictionaryRef q = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                                         &kCFTypeDictionaryValueCallBacks);
    CFStringRef svc = cfstr(QString::fromLatin1(kService));
    CFStringRef acc = cfstr(user);
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(q, kSecAttrService, svc);
    CFDictionarySetValue(q, kSecAttrAccount, acc);
    CFRelease(svc);
    CFRelease(acc);
    return q;
}

QString osErr(OSStatus st)
{
    QString text;
    if (CFStringRef m = SecCopyErrorMessageString(st, nullptr)) {
        char buf[256];
        if (CFStringGetCString(m, buf, sizeof buf, kCFStringEncodingUTF8))
            text = QString::fromUtf8(buf);
        CFRelease(m);
    }
    return QStringLiteral("%1 (%2)").arg(text).arg(int(st));
}

bool kcGet(const QString &user, QByteArray *value, bool *found, QString *error)
{
    *found = false;
    CFMutableDictionaryRef q = query(user);
    CfRelease rq(q);
    CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    CFTypeRef out = nullptr;
    const OSStatus st = SecItemCopyMatching(q, &out);
    if (st == errSecItemNotFound)
        return true;
    if (st != errSecSuccess) {
        if (error) *error = QStringLiteral("Keychain: %1").arg(osErr(st));
        return false;
    }
    CfRelease ro(out);
    CFDataRef d = static_cast<CFDataRef>(out);
    *value = QByteArray(reinterpret_cast<const char *>(CFDataGetBytePtr(d)), int(CFDataGetLength(d)));
    *found = true;
    return true;
}

bool kcSet(const QString &user, const QByteArray &value, QString *error)
{
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(value.constData()), value.size());
    CfRelease rd(data);
    CFMutableDictionaryRef q = query(user);
    CfRelease rq(q);
    CFMutableDictionaryRef upd = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                                           &kCFTypeDictionaryValueCallBacks);
    CfRelease ru(upd);
    CFDictionarySetValue(upd, kSecValueData, data);
    OSStatus st = SecItemUpdate(q, upd);
    if (st == errSecItemNotFound) {
        CFDictionarySetValue(q, kSecValueData, data);
        st = SecItemAdd(q, nullptr);
    }
    if (st != errSecSuccess) {
        if (error) *error = QStringLiteral("Keychain: %1").arg(osErr(st));
        return false;
    }
    return true;
}

class Keychain : public PairProtect
{
public:
    QString name() const override { return QStringLiteral("keyring"); }

    // Как keyring: на macOS связка пользователя есть всегда (заблокирована —
    // система спросит пароль при первой записи).
    bool available() override { return true; }

    bool wrap(const QByteArray &fk, QJsonObject &meta, QString *error) override
    {
        QString user = meta.value(QStringLiteral("keyring_user")).toString();
        if (user.isEmpty()) {
            quint32 r[2];
            QRandomGenerator::system()->fillRange(r, 2);
            user = QStringLiteral("pairing-%1%2").arg(r[0], 8, 16, QLatin1Char('0')).arg(r[1], 8, 16, QLatin1Char('0'));
        }
        const QByteArray v = fk.toBase64();
        QByteArray back;
        bool found = false;
        if (!kcSet(user, v, error) || !kcGet(user, &back, &found, error))
            return false;
        if (!found || back != v) {
            if (error) *error = QStringLiteral("the keyring did not keep the key");
            return false;
        }
        meta.insert(QStringLiteral("keyring_user"), user);
        return true;
    }

    bool unwrap(const QJsonObject &meta, QByteArray *fk, QString *error) override
    {
        QByteArray v;
        bool found = false;
        QString e;
        if (!kcGet(meta.value(QStringLiteral("keyring_user")).toString(), &v, &found, &e)) {
            if (error) *error = QStringLiteral("the OS keyring is not available (%1)").arg(e);
            return false;
        }
        const auto d = found ? QByteArray::fromBase64Encoding(v, QByteArray::AbortOnBase64DecodingErrors)
                             : QByteArray::FromBase64Result{};
        if (!found || !d || d.decoded.size() != 32) {
            if (error) *error = QStringLiteral("the pairing key is not in this user's keyring (file copied from another "
                                               "PC or user, or the keyring entry was removed)");
            return false;
        }
        *fk = d.decoded;
        return true;
    }

    void destroy(const QJsonObject &meta) override
    {
        const QString user = meta.value(QStringLiteral("keyring_user")).toString();
        if (user.isEmpty())
            return;
        CFMutableDictionaryRef q = query(user);
        SecItemDelete(q);
        CFRelease(q);
    }
};

} // namespace

namespace detail {
std::shared_ptr<PairProtect> makeKeyring() { return std::make_shared<Keychain>(); }
}

} // namespace MwBle
