// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleLink + HelperBleRadio + BleTransport против устройства из прошивки за
// фиктивным помощником (fake_helper.c): поиск, соединение, код вводится на
// ПК после «Совпадает» (CONFIRMED держится), PING / PUT 100 КБ / GET 200 КБ
// из потока операции через ITransport, прогресс, «Disconnect»; затем
// 3 неверных кода и «Не совпадает»; привязка без кода (0.3.41): предложение
// и PAIRED, подключение без кода, устройство забыло ПК -> снова с кодом.
//
// test_ble_link <путь к cpb1_fake_helper>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>

#include <atomic>
#include <cstdio>
#include <functional>
#include <thread>

#include "BleLink.h"
#include "BlePairing.h"
#include "BlePrefs.h"
#include "BleRadio.h"
#include "BleTransport.h"
#include "crypto/hash.h"

using namespace MwBle;

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool waitFor(const std::function<bool()> &cond, int ms)
{
    QElapsedTimer t;
    t.start();
    while (!cond()) {
        if (t.elapsed() > ms)
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(1);
    }
    return true;
}

static void put32(QByteArray &b, int off, quint32 v)
{
    for (int i = 0; i < 4; ++i) b[off + i] = char(v >> (8 * i));
}

static QByteArray p3(quint8 cmd, quint8 arg, const QByteArray &payload)
{
    QByteArray m(20, 0);
    const char magic[8] = {0x4D, 0x57, 0x50, 0x4B, char(0xC7), 0x3A, 0x5E, char(0x91)};
    memcpy(m.data(), magic, 8);
    m[8] = 3; m[9] = char(cmd); m[10] = char(arg); m[11] = 0;
    put32(m, 12, quint32(payload.size()));
    put32(m, 16, mw_crc32(reinterpret_cast<const uint8_t *>(m.constData()), 16));
    m += payload;
    QByteArray c(4, 0);
    put32(c, 0, mw_crc32(reinterpret_cast<const uint8_t *>(m.constData()), size_t(m.size())));
    return m + c;
}

static bool connectStart(const QString &helper, const QString &sasFile, const QString &extra)
{
    BlePrefs p;
    p.backend = Backend::Helper;
    p.helperCommand = QStringLiteral("\"%1\" \"%2\" %3").arg(helper, sasFile, extra);
    setBlePrefs(p);
    QFile::remove(sasFile);
    QString err;
    auto radio = makeRadio(blePrefs(), &err);
    CHECK(radio != nullptr);
    BleLink *link = BleLink::instance();
    CHECK(link->startScan(std::move(radio), &err));
    CHECK(waitFor([&] { return !link->devices().isEmpty(); }, 5000));
    if (link->devices().isEmpty())
        return false;
    const BleLink::Device d = link->devices().first();
    CHECK(d.name == QLatin1String("ColdPunk 1A2B-3C4D") && !d.duplicate);
    CHECK(link->connectTo(d, QStringLiteral("Signer test"), &err));
    return true;
}

static bool connectUntilCode(const QString &helper, const QString &sasFile, const QString &extra)
{
    if (!connectStart(helper, sasFile, extra))
        return false;
    BleLink *link = BleLink::instance();
    return waitFor([&] { return link->state() == BleLink::Code || link->state() == BleLink::Lost; }, 5000)
           && link->state() == BleLink::Code;
}

static QString readSas(const QString &f)
{
    QString s;
    waitFor([&] {
        QFile file(f);
        if (file.open(QIODevice::ReadOnly))
            s = QString::fromLatin1(file.readAll()).trimmed();
        return s.size() == 6;
    }, 5000);
    return s;
}

int main(int argc, char **argv)
{
    QTemporaryDir ptmp;
    // привязки теста — во временном файле, не в ~/.coldpunk пользователя
    qputenv("COLDPUNK_PAIRING", ptmp.filePath(QStringLiteral("pairing.json")).toLocal8Bit());
    qputenv("COLDPUNK_PAIRING_PROTECT", "none");   // без TPM / связки ключей пользователя (их проверяет test_ble_pairing)
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::printf("usage: test_ble_link <cpb1_fake_helper>\n");
        return 2;
    }
    const QString helper = QString::fromLocal8Bit(argv[1]);
    QTemporaryDir tmp;
    const QString sasFile = tmp.filePath(QStringLiteral("sas.txt"));
    BleLink *link = BleLink::instance();

    // 1. Полный сеанс (версия 2: код вводится до HELLO, проверяет устройство)
    CHECK(connectUntilCode(helper, sasFile, QString()));
    const QString sas = readSas(sasFile);
    CHECK(sas.size() == 6);
    CHECK(link->stats().hsVersion == 2);
    CHECK(link->enterCode(QStringLiteral("12345")) == BleLink::CodeFormat);
    CHECK(link->state() == BleLink::Code);
    CHECK(link->enterCode(sas.left(3) + QLatin1Char(' ') + sas.mid(3)) == BleLink::CodeSent);
    CHECK(waitFor([&] { return link->isReady(); }, 5000));
    CHECK(link->stats().deviceId == QLatin1String("1A2B-3C4D"));
    CHECK(link->code().isEmpty());

    std::atomic_bool done{false};
    bool okPing = false, okPut = false, okGet = false;
    std::thread worker([&] {
        BleTransport t;
        QByteArray r;
        // LOG-события (0x90) пропускаем, как MwLink::Wallet
        auto reply = [&t](QByteArray *out, int ms) {
            for (;;) {
                const MwLink::RecvStatus st = t.recv(out, ms);
                if (st != MwLink::RecvStatus::Ok || out->size() < 24 || quint8((*out)[9]) != 0x90)
                    return st;
            }
        };
        okPing = t.send(p3(0x01, 7, "ping")) && reply(&r, 5000) == MwLink::RecvStatus::Ok
                 && quint8(r[9]) == 0x81 && r.mid(20, 4) == "ping";
        QByteArray big(100000, 0);
        for (int i = 0; i < big.size(); ++i) big[i] = char(i * 7);
        okPut = t.send(p3(0x03, 1, big)) && reply(&r, 10000) == MwLink::RecvStatus::Ok && quint8(r[9]) == 0x83;
        okGet = t.send(p3(0x04, 3, QByteArray())) && reply(&r, 10000) == MwLink::RecvStatus::Ok
                && quint8(r[9]) == 0x84 && r.size() == 200000 + 24;
        if (okGet)
            for (int i = 0; i < 200000; ++i)
                if (quint8(r[20 + i]) != quint8(i * 31)) { okGet = false; break; }
        done = true;
    });
    quint32 maxTx = 0, maxRx = 0;
    CHECK(waitFor([&] {
        const BleLink::Stats s = link->stats();
        maxTx = std::max(maxTx, s.txDone);
        maxRx = std::max(maxRx, s.rxDone);
        return done.load();
    }, 60000));
    worker.join();
    CHECK(okPing);
    CHECK(okPut);
    CHECK(okGet);
    CHECK(maxTx == 100000);
    CHECK(maxRx == 200000);
    const BleLink::Stats s = link->stats();
    std::printf("  session ok: %s, %llu B out, %llu B in, %u/%u frames\n", qPrintable(link->describe()),
                (unsigned long long)s.bytesTx, (unsigned long long)s.bytesRx, s.framesTx, s.framesRx);
    link->disconnectLink();
    CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));

    // 2. Неверный код: новое соединение, новый код, попытка 2 — верный
    int wrongSeen = 0;
    QObject::connect(link, &BleLink::codeWrong, [&](int attempt) { wrongSeen = attempt; });
    CHECK(connectUntilCode(helper, sasFile, QString()));
    QString c1 = readSas(sasFile);
    QFile::remove(sasFile);
    QString bad = c1 == QLatin1String("111111") ? QStringLiteral("222222") : QStringLiteral("111111");
    CHECK(link->enterCode(bad) == BleLink::CodeSent);
    CHECK(waitFor([&] { return wrongSeen == 2; }, 5000));
    CHECK(waitFor([&] { return link->state() == BleLink::Code; }, 8000));
    CHECK(link->stats().codeAttempt == 2 && !link->stats().codeChecking);
    const QString c2 = readSas(sasFile);
    CHECK(c2.size() == 6);
    CHECK(link->enterCode(c2) == BleLink::CodeSent);
    CHECK(waitFor([&] { return link->isReady(); }, 5000));
    std::printf("  wrong code, then right on try 2: ok\n");
    link->disconnectLink();
    CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));

    // 3. Три неверных кода (три соединения) -> Lost
    wrongSeen = 0;
    CHECK(connectUntilCode(helper, sasFile, QString()));
    for (int i = 1; i <= 3; ++i) {
        const QString c = readSas(sasFile);
        QFile::remove(sasFile);
        bad = c == QLatin1String("111111") ? QStringLiteral("222222") : QStringLiteral("111111");
        CHECK(link->enterCode(bad) == BleLink::CodeSent);
        if (i < 3) {
            CHECK(waitFor([&] { return wrongSeen == i + 1; }, 5000));
            CHECK(waitFor([&] { return link->state() == BleLink::Code; }, 8000));
        }
    }
    CHECK(waitFor([&] { return link->state() == BleLink::Lost; }, 5000));
    CHECK(link->lastError().contains(QLatin1String("three times")));
    std::printf("  3 wrong codes: %s\n", qPrintable(link->lastError()));

    // 4. Отмена во время ввода кода
    CHECK(connectUntilCode(helper, sasFile, QString()));
    link->disconnectLink();
    CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));

    // 5. Привязка (0.3.41): сессия с кодом -> PAIR_OFFER -> галочка -> PAIRED
    BlePairing &store = BlePairing::instance();
    CHECK(store.path() == ptmp.filePath(QStringLiteral("pairing.json")));
    store.forgetAll();
    const QString devFile = tmp.filePath(QStringLiteral("device_pairs.bin"));
    const QString pairArg = QStringLiteral("\"pair=%1\"").arg(devFile);
    QStringList notices;
    QObject::connect(link, &BleLink::pairingNotice, [&](const QString &t) { notices << t; });
    CHECK(connectUntilCode(helper, sasFile, pairArg));
    CHECK(link->enterCode(readSas(sasFile)) == BleLink::CodeSent);
    CHECK(waitFor([&] { return link->isReady(); }, 5000));
    CHECK(!link->stats().paired);
    CHECK(waitFor([&] { return link->stats().pairRemembered; }, 5000));
    QList<BlePairing::Record> recs = store.devices(QStringLiteral("ble"));
    CHECK(recs.size() == 1 && recs[0].deviceId == QLatin1String("1A2B-3C4D")
          && recs[0].name == QLatin1String("ColdPunk 1A2B-3C4D") && recs[0].devPub.size() == 32);
    CHECK(notices.size() == 2 && notices.last().contains(QLatin1String("remembered")));
    CHECK(store.key(false).size() == 32 && store.pcId().size() == 8);
#ifndef Q_OS_WIN
    CHECK((QFile::permissions(store.path()) & (QFileDevice::ReadGroup | QFileDevice::ReadOther)) == 0);
#endif
    link->disconnectLink();
    CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));

    // 6. следующее соединение — без кода
    notices.clear();
    QFile::remove(sasFile);
    bool askedCode = false;
    auto codeConn = QObject::connect(link, &BleLink::codeRequested, [&] { askedCode = true; });
    CHECK(connectStart(helper, sasFile, pairArg));
    CHECK(waitFor([&] { return link->isReady() || link->state() == BleLink::Lost; }, 5000));
    CHECK(link->isReady() && link->stats().paired && !askedCode);
    {
        std::atomic_bool fin{false};
        bool okPing = false;
        std::thread w([&] {
            BleTransport t;
            QByteArray r;
            okPing = t.send(p3(0x01, 7, "paired")) && t.recv(&r, 5000) == MwLink::RecvStatus::Ok
                     && quint8(r[9]) == 0x81 && r.mid(20, 6) == "paired";
            fin = true;
        });
        CHECK(waitFor([&] { return fin.load(); }, 10000));
        w.join();
        CHECK(okPing);
    }
    std::printf("  paired connect without the code: ok (%s)\n", qPrintable(link->describe()));
    link->disconnectLink();
    CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));

    // 7. на устройстве ПК удалили: ABORT 10 -> запись забыта -> новое соединение с кодом
    QFile marker(devFile + QStringLiteral(".forget"));
    CHECK(marker.open(QIODevice::WriteOnly));
    marker.close();
    askedCode = false;
    CHECK(connectStart(helper, sasFile, pairArg));
    CHECK(waitFor([&] { return link->state() == BleLink::Code || link->state() == BleLink::Lost; }, 8000));
    CHECK(link->state() == BleLink::Code && askedCode);
    CHECK(!notices.isEmpty() && notices.first().contains(QLatin1String("no longer knows")));
    CHECK(store.devices(QStringLiteral("ble")).isEmpty());
    // код второго соединения: помощник перезаписал файл при новом open до кода
    const QString c3 = readSas(sasFile);
    CHECK(link->enterCode(c3) == BleLink::CodeSent);
    CHECK(waitFor([&] { return link->isReady(); }, 5000));
    CHECK(waitFor([&] { return store.devices(QStringLiteral("ble")).size() == 1; }, 5000));   // снова привязан
    std::printf("  device forgot the PC: code again, paired again: ok\n");
    link->disconnectLink();
    CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));
    QObject::disconnect(codeConn);

    // 8. привязка выключена в настройках: код, предложения нет
    {
        BlePrefs bp = blePrefs();
        notices.clear();
        CHECK(connectStart(helper, sasFile, pairArg));
        // connectStart записал prefs заново (pairing = true); выключаем до INFO
        bp = blePrefs(); bp.pairing = false; setBlePrefs(bp);
        CHECK(waitFor([&] { return link->state() == BleLink::Code; }, 5000));
        CHECK(link->enterCode(readSas(sasFile)) == BleLink::CodeSent);
        CHECK(waitFor([&] { return link->isReady(); }, 5000));
        QThread::msleep(200);
        QCoreApplication::processEvents();
        CHECK(!link->stats().paired && !link->stats().pairOffered && notices.isEmpty());
        link->disconnectLink();
        CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));
    }
    store.forgetAll();
    CHECK(!QFile::exists(store.path()));

    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
