// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Защиты файла привязки на Windows (ble_client.md §7.6): dpapi и tpm.
// Те же вызовы и параметры, что у mwlink pairing.py (_Dpapi, _Tpm).

#include "PairProtect.h"

#include <QRandomGenerator>

#include <windows.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <ncrypt.h>
#include <wincrypt.h>

#include <vector>

namespace MwBle {

namespace {

const char kEntropy[] = "ColdPunk pairing v2";
const wchar_t kTpmProvider[] = L"Microsoft Platform Crypto Provider";   // MS_PLATFORM_CRYPTO_PROVIDER
constexpr SECURITY_STATUS kBadKeyset = SECURITY_STATUS(0x80090016);     // NTE_BAD_KEYSET

QString hr(long st) { return QStringLiteral("0x%1").arg(quint32(st), 8, 16, QLatin1Char('0')); }

QByteArray unb64(const QJsonValue &v, bool *ok)
{
    const auto r = QByteArray::fromBase64Encoding(v.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    *ok = v.isString() && bool(r);
    return r.decoded;
}

class Dpapi : public PairProtect
{
public:
    QString name() const override { return QStringLiteral("dpapi"); }

    bool call(bool protect, const QByteArray &in, QByteArray *out, QString *error)
    {
        DATA_BLOB bin{DWORD(in.size()), reinterpret_cast<BYTE *>(const_cast<char *>(in.constData()))};
        DATA_BLOB ent{DWORD(sizeof kEntropy - 1), reinterpret_cast<BYTE *>(const_cast<char *>(kEntropy))};
        DATA_BLOB res{0, nullptr};
        const BOOL ok = protect
            ? CryptProtectData(&bin, L"ColdPunk pairing", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &res)
            : CryptUnprotectData(&bin, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &res);
        if (!ok) {
            if (error) *error = QStringLiteral("DPAPI error %1").arg(GetLastError());
            return false;
        }
        *out = QByteArray(reinterpret_cast<const char *>(res.pbData), int(res.cbData));
        SecureZeroMemory(res.pbData, res.cbData);
        LocalFree(res.pbData);
        return true;
    }

    bool available() override
    {
        if (m_ok < 0) {
            QByteArray a, b;
            m_ok = call(true, "probe", &a, nullptr) && call(false, a, &b, nullptr) && b == "probe";
        }
        return m_ok > 0;
    }

    bool wrap(const QByteArray &fk, QJsonObject &meta, QString *error) override
    {
        QByteArray sealed;
        if (!call(true, fk, &sealed, error))
            return false;
        meta.insert(QStringLiteral("dpapi"), QString::fromLatin1(sealed.toBase64()));
        return true;
    }

    bool unwrap(const QJsonObject &meta, QByteArray *fk, QString *error) override
    {
        bool ok;
        const QByteArray sealed = unb64(meta.value(QStringLiteral("dpapi")), &ok);
        QString e;
        if (!ok || !call(false, sealed, fk, &e)) {
            if (error) *error = QStringLiteral("the pairing file is sealed for another Windows user or PC (DPAPI: %1)")
                                    .arg(ok ? e : QStringLiteral("bad field"));
            return false;
        }
        return true;
    }

    void destroy(const QJsonObject &) override {}

private:
    int m_ok = -1;
};

class Tpm : public PairProtect
{
public:
    explicit Tpm(std::shared_ptr<PairProtect> dpapi) : m_dpapi(std::static_pointer_cast<Dpapi>(dpapi)) {}
    QString name() const override { return QStringLiteral("tpm"); }

    bool available() override
    {
        if (m_ok < 0) {
            m_ok = 0;
            NCRYPT_PROV_HANDLE prov = 0;
            if (m_dpapi->available() && NCryptOpenStorageProvider(&prov, kTpmProvider, 0) == ERROR_SUCCESS) {
                NCryptFreeObject(prov);
                m_ok = 1;
            }
        }
        return m_ok > 0;
    }
    void markUnavailable() override { m_ok = 0; }

    bool wrap(const QByteArray &fk, QJsonObject &meta, QString *error) override
    {
        QString keyName = meta.value(QStringLiteral("tpm_key")).toString();
        if (keyName.isEmpty()) {
            quint32 r[2];
            QRandomGenerator::system()->fillRange(r, 2);
            keyName = QStringLiteral("ColdPunk pairing %1%2").arg(r[0], 8, 16, QLatin1Char('0')).arg(r[1], 8, 16, QLatin1Char('0'));
        }
        QString last = QStringLiteral("TPM");
        for (const QString alg : {QStringLiteral("SHA256"), QStringLiteral("SHA1")}) {   // некоторые TPM умеют OAEP только с SHA-1
            QByteArray ct, back;
            if (!crypt(keyName, fk, true, alg, true, &ct, &last))
                continue;
            if (!crypt(keyName, ct, false, alg, false, &back, &last))
                continue;
            if (back != fk) {
                last = QStringLiteral("TPM round trip mismatch");
                continue;
            }
            QByteArray sealed;
            if (!m_dpapi->call(true, ct, &sealed, &last))
                continue;
            meta.insert(QStringLiteral("tpm_key"), keyName);
            meta.insert(QStringLiteral("oaep"), alg);
            meta.insert(QStringLiteral("tpm"), QString::fromLatin1(sealed.toBase64()));
            return true;
        }
        QJsonObject m;
        m.insert(QStringLiteral("tpm_key"), keyName);
        destroy(m);
        if (error) *error = last;
        return false;
    }

    bool unwrap(const QJsonObject &meta, QByteArray *fk, QString *error) override
    {
        bool ok;
        const QByteArray sealed = unb64(meta.value(QStringLiteral("tpm")), &ok);
        QByteArray ct;
        QString e;
        if (!ok || !m_dpapi->call(false, sealed, &ct, &e)) {
            if (error) *error = QStringLiteral("the pairing file is sealed for another Windows user or PC (DPAPI: %1)")
                                    .arg(ok ? e : QStringLiteral("bad field"));
            return false;
        }
        const QString alg = meta.value(QStringLiteral("oaep")).toString(QStringLiteral("SHA256"));
        if (!crypt(meta.value(QStringLiteral("tpm_key")).toString(), ct, false, alg, false, fk, &e)) {
            if (error) *error = QStringLiteral("the pairing file is bound to the TPM of another PC, or this PC's "
                                               "TPM was cleared (%1)").arg(e);
            return false;
        }
        return true;
    }

    void destroy(const QJsonObject &meta) override
    {
        const QString name = meta.value(QStringLiteral("tpm_key")).toString();
        if (name.isEmpty())
            return;
        NCRYPT_PROV_HANDLE prov = 0;
        NCRYPT_KEY_HANDLE key = 0;
        if (NCryptOpenStorageProvider(&prov, kTpmProvider, 0) != ERROR_SUCCESS)
            return;
        const std::wstring w = name.toStdWString();
        if (NCryptOpenKey(prov, &key, w.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS)
            NCryptDeleteKey(key, NCRYPT_SILENT_FLAG);   // освобождает и ключ
        NCryptFreeObject(prov);
    }

private:
    bool crypt(const QString &keyName, const QByteArray &in, bool encrypt, const QString &alg, bool create,
               QByteArray *out, QString *error)
    {
        NCRYPT_PROV_HANDLE prov = 0;
        NCRYPT_KEY_HANDLE key = 0;
        SECURITY_STATUS st = NCryptOpenStorageProvider(&prov, kTpmProvider, 0);
        if (st != ERROR_SUCCESS) {
            if (error) *error = QStringLiteral("TPM provider: %1").arg(hr(st));
            return false;
        }
        const std::wstring wname = keyName.toStdWString();
        bool ok = false;
        st = NCryptOpenKey(prov, &key, wname.c_str(), 0, NCRYPT_SILENT_FLAG);
        if (st != ERROR_SUCCESS) {
            key = 0;
            if (!create || st != kBadKeyset) {
                if (error) *error = QStringLiteral("TPM key: %1").arg(hr(st));
                NCryptFreeObject(prov);
                return false;
            }
            st = NCryptCreatePersistedKey(prov, &key, BCRYPT_RSA_ALGORITHM, wname.c_str(), 0, 0);
            DWORD len = 2048;
            if (st == ERROR_SUCCESS)
                st = NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, reinterpret_cast<PBYTE>(&len), sizeof len, 0);
            if (st == ERROR_SUCCESS)
                st = NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG);
            if (st != ERROR_SUCCESS) {
                if (error) *error = QStringLiteral("TPM create key: %1").arg(hr(st));
                if (key) NCryptFreeObject(key);
                NCryptFreeObject(prov);
                return false;
            }
        }
        const std::wstring walg = alg.toStdWString();
        BCRYPT_OAEP_PADDING_INFO pad{walg.c_str(), nullptr, 0};
        std::vector<BYTE> buf(512);
        DWORD n = 0;
        QByteArray src = in;
        st = encrypt
            ? NCryptEncrypt(key, reinterpret_cast<PBYTE>(src.data()), DWORD(src.size()), &pad, buf.data(),
                            DWORD(buf.size()), &n, NCRYPT_PAD_OAEP_FLAG | NCRYPT_SILENT_FLAG)
            : NCryptDecrypt(key, reinterpret_cast<PBYTE>(src.data()), DWORD(src.size()), &pad, buf.data(),
                            DWORD(buf.size()), &n, NCRYPT_PAD_OAEP_FLAG | NCRYPT_SILENT_FLAG);
        if (st == ERROR_SUCCESS) {
            *out = QByteArray(reinterpret_cast<const char *>(buf.data()), int(n));
            ok = true;
        } else if (error) {
            *error = QStringLiteral("TPM %1: %2").arg(encrypt ? QStringLiteral("encrypt") : QStringLiteral("decrypt"), hr(st));
        }
        SecureZeroMemory(buf.data(), buf.size());
        NCryptFreeObject(key);
        NCryptFreeObject(prov);
        return ok;
    }

    std::shared_ptr<Dpapi> m_dpapi;
    int m_ok = -1;
};

} // namespace

namespace detail {
std::shared_ptr<PairProtect> makeDpapi() { return std::make_shared<Dpapi>(); }
std::shared_ptr<PairProtect> makeTpm(std::shared_ptr<PairProtect> dpapi) { return std::make_shared<Tpm>(dpapi); }
}

} // namespace MwBle
