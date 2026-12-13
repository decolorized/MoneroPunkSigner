// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// WinRtBleRadio (Windows) + BleLink + BleTransport против устройства из
// прошивки за подделкой ядра winrt_ble (fake_winrt.cpp, события из чужого
// потока, как из пула Windows): фильтр рекламы, полный сеанс с PING /
// PUT 100 КБ / GET 200 КБ, 3 неверных кода, «Не совпадает», отмена, «не
// ColdPunk», обрыв посреди передачи. Собирается и на Linux (без Windows).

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
#include "WinRtBleRadio.h"
#include "crypto/hash.h"
#include "fake_winrt.h"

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

static bool scanAndConnect(const QString &sasFile, bool reject, bool pickNoName, int expectDevices)
{
    fakeWinRtConfigure(sasFile.toLocal8Bit().constData(), reject);
    QFile::remove(sasFile);
    QString err;
    BleLink *link = BleLink::instance();
    CHECK(link->startScan(std::make_unique<WinRtBleRadio>(false), &err));
    CHECK(waitFor([&] { return link->devices().size() >= expectDevices; }, 5000));
    QThread::msleep(50);
    QCoreApplication::processEvents();
    const QList<BleLink::Device> devs = link->devices();
    CHECK(devs.size() == expectDevices);           // «Headphones» не показан
    if (devs.size() != expectDevices)
        return false;
    CHECK(devs.first().name == QLatin1String("ColdPunk 1A2B-3C4D") && !devs.first().duplicate);
    CHECK(devs.first().handle == QLatin1String("AA:BB:CC:DD:EE:01"));
    CHECK(devs.last().name == QLatin1String("AA:BB:CC:DD:EE:02"));   // без имени — адрес
    const BleLink::Device d = pickNoName ? devs.last() : devs.first();
    CHECK(link->connectTo(d, QStringLiteral("Signer test"), &err));
    return waitFor([&] { return link->state() == BleLink::Code || link->state() == BleLink::Lost; }, 5000)
           && link->state() == BleLink::Code;
}

static bool connectUntilCode(const QString &, const QString &sasFile, const QString &extra)
{
    return scanAndConnect(sasFile, extra == QLatin1String("reject"), false, 2);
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
    const QString helper;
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

    // 5. Устройство без службы CPB1
    CHECK(!scanAndConnect(sasFile, false, true, 2));
    CHECK(link->state() == BleLink::Lost);
    CHECK(link->lastError().contains(QLatin1String("no CPB1 service")));
    std::printf("  not a ColdPunk: %s\n", qPrintable(link->lastError()));

    // 6. Обрыв посреди PUT
    CHECK(connectUntilCode(helper, sasFile, QString()));
    const QString sas6 = readSas(sasFile);
    CHECK(waitFor([&] { return link->stats().devConfirmed; }, 5000));
    CHECK(link->enterCode(sas6) == BleLink::CodeOk);
    CHECK(waitFor([&] { return link->isReady(); }, 5000));
    fakeWinRtDropAfterWrites(40);
    std::atomic_bool done6{false};
    bool put6 = true;
    std::thread w6([&] {
        BleTransport t;
        QByteArray r;
        put6 = t.send(p3(0x03, 1, QByteArray(100000, 'x'))) && t.recv(&r, 5000) == MwLink::RecvStatus::Ok;
        done6 = true;
    });
    CHECK(waitFor([&] { return done6.load(); }, 20000));
    w6.join();
    CHECK(!put6);
    CHECK(waitFor([&] { return link->state() == BleLink::Lost; }, 3000));
    CHECK(link->lastError().contains(QLatin1String("Connection lost")));
    std::printf("  dropped: %s\n", qPrintable(link->lastError()));

    // 7. Радио: close() не шлёт closed(), события после close() отброшены
    {
        WinRtBleRadio r;
        int closedCount = 0, openedCount = 0;
        QObject::connect(&r, &BleRadio::closed, [&](const QString &) { ++closedCount; });
        QObject::connect(&r, &BleRadio::opened, [&](int, const QByteArray &) { ++openedCount; });
        r.open(QStringLiteral("AA:BB:CC:DD:EE:01"));
        QThread::msleep(100);          // opened уже в очереди UI-потока
        r.close();
        QCoreApplication::processEvents();
        QThread::msleep(50);
        QCoreApplication::processEvents();
        CHECK(openedCount == 0 && closedCount == 0 && !r.canWrite());
        r.open(QStringLiteral("not-an-address"));
        CHECK(waitFor([&] { return closedCount == 1; }, 2000));
        r.open(QStringLiteral("AA:BB:CC:DD:EE:01"));
        CHECK(waitFor([&] { return openedCount == 1; }, 2000));
        CHECK(r.mtu() == 185 && r.canWrite());
    }

    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
