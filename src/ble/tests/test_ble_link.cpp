// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleLink + HelperBleRadio + BleTransport против устройства из прошивки за
// фиктивным помощником (fake_helper.c): поиск, соединение, код вводится на
// ПК после «Совпадает» (CONFIRMED держится), PING / PUT 100 КБ / GET 200 КБ
// из потока операции через ITransport, прогресс, «Disconnect»; затем
// 3 неверных кода и «Не совпадает».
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

static bool connectUntilCode(const QString &helper, const QString &sasFile, const QString &extra)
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
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::printf("usage: test_ble_link <cpb1_fake_helper>\n");
        return 2;
    }
    const QString helper = QString::fromLocal8Bit(argv[1]);
    QTemporaryDir tmp;
    const QString sasFile = tmp.filePath(QStringLiteral("sas.txt"));
    BleLink *link = BleLink::instance();

    // 1. Полный сеанс
    CHECK(connectUntilCode(helper, sasFile, QString()));
    const QString sas = readSas(sasFile);
    CHECK(sas.size() == 6);
    // «Совпадает» уже нажато: READY только после ввода кода
    CHECK(waitFor([&] { return link->stats().devConfirmed; }, 5000));
    CHECK(link->state() == BleLink::Code);
    CHECK(link->code().isEmpty());                         // свой код не показан до ввода
    int left = 0;
    CHECK(link->enterCode(QStringLiteral("000000") == sas ? QStringLiteral("000001") : QStringLiteral("000000"), &left)
          == BleLink::CodeWrong && left == 2);
    CHECK(link->enterCode(sas.left(3) + QLatin1Char(' ') + sas.mid(3)) == BleLink::CodeOk);
    CHECK(waitFor([&] { return link->isReady(); }, 5000));
    CHECK(link->stats().deviceId == QLatin1String("1A2B-3C4D"));
    CHECK(link->code().remove(QLatin1Char(' ')) == sas);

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

    // 2. Три неверных кода -> ABORT(2), Lost
    CHECK(connectUntilCode(helper, sasFile, QString()));
    const QString sas2 = readSas(sasFile);
    const QString bad = sas2 == QLatin1String("111111") ? QStringLiteral("222222") : QStringLiteral("111111");
    CHECK(link->enterCode(bad) == BleLink::CodeWrong);
    CHECK(link->enterCode(bad) == BleLink::CodeWrong);
    CHECK(link->enterCode(bad) == BleLink::CodeFailed);
    CHECK(waitFor([&] { return link->state() == BleLink::Lost; }, 3000));
    CHECK(link->lastError().contains(QLatin1String("Wrong code")));
    std::printf("  3 wrong codes: %s\n", qPrintable(link->lastError()));

    // 3. «Не совпадает» на устройстве
    CHECK(connectUntilCode(helper, sasFile, QStringLiteral("reject")));
    CHECK(waitFor([&] { return link->state() == BleLink::Lost; }, 5000));
    CHECK(link->lastError().contains(QString::fromUtf8("Не совпадает")));
    std::printf("  rejected: %s\n", qPrintable(link->lastError()));

    // 4. Отмена во время ввода кода
    CHECK(connectUntilCode(helper, sasFile, QString()));
    link->disconnectLink();
    CHECK(waitFor([&] { return link->state() == BleLink::Idle; }, 3000));

    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
