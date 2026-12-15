// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BlePairing: файл привязки версии 2 (ColdPunk ble_client.md §7.6) с
// поддельной защитой «keyring» (ключ файла в памяти теста): шифрование,
// перевод из версии 1, понижение до none, подмена / чужой ПК -> файл
// заблокирован и не перезаписывается, «Forget» удаляет и запись защиты,
// неизвестная защита. Настоящие TPM / DPAPI / связки здесь не трогаются.

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cstdio>
#include <map>

#include "BlePairing.h"
#include "PairProtect.h"

using namespace MwBle;

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

class FakeKeyring : public PairProtect
{
public:
    QString name() const override { return QStringLiteral("keyring"); }
    bool available() override { return true; }
    bool wrap(const QByteArray &fk, QJsonObject &meta, QString *) override
    {
        const QString u = QStringLiteral("pairing-%1").arg(++n, 16, 16, QLatin1Char('0'));
        store[u] = fk;
        meta.insert(QStringLiteral("keyring_user"), u);
        return true;
    }
    bool unwrap(const QJsonObject &meta, QByteArray *fk, QString *error) override
    {
        auto it = store.find(meta.value(QStringLiteral("keyring_user")).toString());
        if (it == store.end()) {
            if (error) *error = QStringLiteral("the pairing key is not in this user's keyring");
            return false;
        }
        *fk = it->second;
        return true;
    }
    void destroy(const QJsonObject &meta) override
    {
        store.erase(meta.value(QStringLiteral("keyring_user")).toString());
        ++destroyed;
    }
    std::map<QString, QByteArray> store;
    int n = 0, destroyed = 0;
};

static QJsonObject readJson(const QString &f)
{
    QFile file(f);
    file.open(QIODevice::ReadOnly);
    return QJsonDocument::fromJson(file.readAll()).object();
}
static QByteArray md5(const QString &f)
{
    QFile file(f);
    file.open(QIODevice::ReadOnly);
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Md5);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir tmp;
    auto fake = std::make_shared<FakeKeyring>();
    setPairProtectOverride(QStringLiteral("keyring"), fake);
    const QString f = tmp.filePath(QStringLiteral("p/pairing.json"));
    const QByteArray dev1(32, '\x11'), dev2(32, '\x22');

    // 1. новый файл под защитой: в нём нет pc_priv открытым текстом
    QByteArray id;
    {
        BlePairing s(f, QStringLiteral("keyring"));
        CHECK(s.protection().isEmpty());
        CHECK(s.remember(QStringLiteral("ble"), dev1, QStringLiteral("1A2B-3C4D"), QStringLiteral("ColdPunk 1A2B-3C4D")));
        CHECK(s.protection() == QLatin1String("keyring"));
        id = s.pcId();
        CHECK(id.size() == 8);
        const QJsonObject o = readJson(f);
        CHECK(o.value(QStringLiteral("version")).toInt() == 2 && o.value(QStringLiteral("protect")).toString() == QLatin1String("keyring"));
        CHECK(!o.contains(QStringLiteral("pc_priv")) && o.contains(QStringLiteral("box")) && o.contains(QStringLiteral("nonce"))
              && o.value(QStringLiteral("keyring_user")).toString().startsWith(QLatin1String("pairing-")));
        QFile raw(f);
        CHECK(raw.open(QIODevice::ReadOnly) && !raw.readAll().contains("1A2B"));
#ifndef Q_OS_WIN
        CHECK((QFile::permissions(f) & (QFileDevice::ReadGroup | QFileDevice::ReadOther)) == 0);
#endif
    }
    // 2. другой экземпляр (другая программа) читает то же
    {
        BlePairing s(f, QStringLiteral("auto"));
        CHECK(s.protection() == QLatin1String("keyring"));
        CHECK(s.pcId() == id);
        CHECK(s.candidates(QStringLiteral("ble"), QStringLiteral("1A2B-3C4D")) == QList<QByteArray>{dev1});
        CHECK(s.remember(QStringLiteral("ble"), dev2, QStringLiteral("5E6F-7A8B"), QString()));
        CHECK(fake->store.size() == 1);   // ключ файла тот же, новой записи в связке нет
    }
    // 3. подмена байта шифртекста: заблокирован, не перезаписывается
    {
        QJsonObject o = readJson(f);
        QByteArray box = QByteArray::fromBase64(o.value(QStringLiteral("box")).toString().toLatin1());
        box[3] = char(box[3] ^ 1);
        o.insert(QStringLiteral("box"), QString::fromLatin1(box.toBase64()));
        const QJsonObject good = readJson(f);
        QFile w(f);
        w.open(QIODevice::WriteOnly);
        w.write(QJsonDocument(o).toJson());
        w.close();
        const QByteArray h = md5(f);
        BlePairing s(f, QStringLiteral("auto"));
        CHECK(s.protection() == QLatin1String("locked") && s.lockedReason().contains(QLatin1String("altered")));
        CHECK(s.key(true).isEmpty() && s.devices().isEmpty());
        CHECK(!s.remember(QStringLiteral("ble"), dev1, QString(), QString()));
        CHECK(s.forget(QStringLiteral("ble")) == 0);
        CHECK(md5(f) == h);
        QFile r(f);
        r.open(QIODevice::WriteOnly);
        r.write(QJsonDocument(good).toJson());
    }
    // 4. «скопирован на другой ПК»: ключа файла в связке нет
    {
        const auto saved = fake->store;
        fake->store.clear();
        const QByteArray h = md5(f);
        BlePairing s(f, QStringLiteral("auto"));
        CHECK(s.protection() == QLatin1String("locked") && s.lockedReason().contains(QLatin1String("keyring")));
        CHECK(!s.remember(QStringLiteral("ble"), dev1, QString(), QString()) && md5(f) == h);
        fake->store = saved;
        // файл снова открывается, когда ключ вернулся (файл не менялся — перечитать)
        BlePairing s2(f, QStringLiteral("auto"));
        CHECK(s2.protection() == QLatin1String("keyring") && s2.devices().size() == 2);
    }
    // 5. явное none: понижение до версии 1, запись связки удалена
    {
        BlePairing s(f, QStringLiteral("none"));
        CHECK(s.protection() == QLatin1String("none"));
        const QJsonObject o = readJson(f);
        CHECK(o.value(QStringLiteral("version")).toInt() == 1 && o.contains(QStringLiteral("pc_priv")));
        CHECK(fake->store.empty() && s.pcId() == id);
    }
    // 6. auto: версия 1 -> keyring при первом чтении
    {
        BlePairing s(f, QStringLiteral("auto"));
        CHECK(s.protection() == QLatin1String("keyring") && s.pcId() == id && s.devices().size() == 2);
        CHECK(readJson(f).value(QStringLiteral("version")).toInt() == 2 && fake->store.size() == 1);
    }
    // 7. «Forget»: файл и запись связки
    {
        BlePairing s(f, QStringLiteral("auto"));
        const int before = fake->destroyed;
        CHECK(s.forgetAll());
        CHECK(!QFile::exists(f) && fake->store.empty() && fake->destroyed == before + 1);
        CHECK(s.protection().isEmpty() && s.candidates(QStringLiteral("ble"), QString()).isEmpty());
    }
    // 8. неизвестная защита и испорченный JSON: заблокирован, Forget удаляет
    {
        QFile w(f);
        w.open(QIODevice::WriteOnly);
        w.write(R"({"version": 2, "protect": "quantum", "nonce": "", "box": ""})");
        w.close();
        BlePairing s(f, QStringLiteral("auto"));
        CHECK(s.protection() == QLatin1String("locked") && s.lockedReason().contains(QLatin1String("unknown")));
        CHECK(s.key(true).isEmpty() && QFile::exists(f));
        QFile w2(f);
        w2.open(QIODevice::WriteOnly);
        w2.write("{not json");
        w2.close();
        CHECK(s.protection() == QLatin1String("locked"));
        CHECK(s.forgetAll() && !QFile::exists(f));
        CHECK(!s.key(true).isEmpty() && s.protection() == QLatin1String("keyring"));   // начать заново
        s.forgetAll();
    }
    // 9. явная защита, которой нет: файл не создаётся
    {
        setPairProtectOverride(QStringLiteral("keyring"), nullptr);
        BlePairing s(f, QStringLiteral("dpapi"));
#ifndef Q_OS_WIN
        QString err;
        CHECK(s.key(true, &err).isEmpty() && !QFile::exists(f) && err.contains(QLatin1String("not available")));
#endif
    }

    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
