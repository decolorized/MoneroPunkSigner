// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Сквозной тест звукового транспорта без звуковой карты:
//   HidOperation -> MwLink::Wallet -> AudioTransport -> AudioLink (поток §7.2)
//   -> cpa1_pc -> SimBackend: канал (затухание, шум, задержка) -> устройство
//   из прошивки ColdPunk (src/cpa1/transfer/cpa1_link.c) с игрушечным
//   приложением протокола 3 -> обратно.
// Проверяет: подключение с кодом один раз, две операции подряд в одной
// сессии (INFO + PUT outputs -> waitForResult key images -> GET -> CLEAR),
// прогресс, «Отключить» (CLOSE доходит до устройства).

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QTimer>

#include <atomic>
#include <cmath>
#include <functional>
#include <cstring>
#include <memory>
#include <mutex>

#include "AudioLink.h"
#include "AudioTransport.h"
#include "HidOperation.h"
#include "AudioPrefs.h"
#include <QJsonDocument>
#include <QJsonObject>
#include "MwWallet.h"
#include "cpa1_pc.h"

extern "C" void mw_random_bytes(void *out, size_t len) { cpa1_os_random(out, len); }

static int g_fail = 0;
static std::atomic_int g_devState{0}, g_confirms{0};   // переживают SimBackend
#define CHECK(c) do { if (!(c)) { ++g_fail; qWarning("FAIL %s:%d: %s", __FILE__, __LINE__, #c); } } while (0)

// ---------------------------------------------------------------- device app (protocol 3)
static QByteArray s_inbox[5], s_outbox[5];
static std::mutex s_appMx;

static size_t p3(uint8_t cmd, uint8_t arg, const QByteArray &pl, uint8_t *out, size_t cap)
{
    const QByteArray m = MwLink::buildMsg(cmd, arg, pl);
    if (size_t(m.size()) > cap) return 0;
    std::memcpy(out, m.constData(), size_t(m.size()));
    return size_t(m.size());
}

static size_t devHandle(const uint8_t *m, size_t n, uint8_t *out, size_t cap)
{
    std::lock_guard<std::mutex> lk(s_appMx);
    quint8 cmd = 0, arg = 0;
    QByteArray pl;
    if (!MwLink::parseMsg(QByteArray(reinterpret_cast<const char *>(m), int(n)), &cmd, &arg, &pl))
        return p3(0xFF, 6, "crc", out, cap);
    switch (cmd) {
    case MwLink::CmdPing: return p3(MwLink::RspPong, arg, pl, out, cap);
    case MwLink::CmdInfo: {
        QByteArray info(128, 0);
        info[0] = 3; info[1] = char(MwLink::CapReq | MwLink::CapAudio | MwLink::CapReqPubKeys);
        info[2] = MwLink::StateWallet; info[9] = 1; info[11] = 5;
        info[4] = 0; info[5] = 0; info[6] = 4; info[7] = 0;              // 262144
        std::memcpy(info.data() + 12, "0.4.0", 5);
        std::memcpy(info.data() + 28, "SIM", 3);
        std::memcpy(info.data() + 60, "test", 4);
        return p3(MwLink::RspInfo, 0, info, out, cap);
    }
    case MwLink::CmdPut: {
        // outputs -> «подписано» сразу: key images в outbox 1
        s_inbox[0].clear();
        QByteArray ki = "Monero key image export\x02" + pl.left(100).toHex();
        s_outbox[MwLink::KKeyImages] = ki.repeated(30);
        return p3(MwLink::RspAck, MwLink::KOutputs, {}, out, cap);
    }
    case MwLink::CmdGet:
        if (arg >= 5 || s_outbox[arg].isEmpty()) return p3(0xFF, 4, "not ready", out, cap);
        return p3(MwLink::RspFile, arg, s_outbox[arg], out, cap);
    case MwLink::CmdStatus: {
        QByteArray st(48, 0);
        for (int k = 0; k < 5; ++k) {
            const quint32 a = quint32(s_inbox[k].size()), b = quint32(s_outbox[k].size());
            std::memcpy(st.data() + 4 * k, &a, 4);
            std::memcpy(st.data() + 20 + 4 * k, &b, 4);
        }
        st[40] = MwLink::StateWallet;
        return p3(MwLink::RspStatus, 0, st, out, cap);
    }
    case MwLink::CmdClear:
        if (arg == 0xFF) for (auto &o : s_outbox) o.clear();
        else if (arg < 5) s_outbox[arg].clear();
        return p3(MwLink::RspAck, arg, {}, out, cap);
    case MwLink::CmdReq:
        // REQ 3 (§11.3): «Да» на устройстве сразу, ответ JSON в outbox 4.
        if (arg != MwLink::ReqPubKeys) return p3(0xFF, 1, "bad command", out, cap);
        s_outbox[MwLink::KExport] =
            "{\"version\": 1, \"wallet\": \"test\", \"network\": \"mainnet\", "
            "\"address\": \"4SIMADDRESS\", \"restore_height\": 3100000, "
            "\"public_spend_key\": \"" + QByteArray(64, 'a') + "\", "
            "\"public_view_key\": \"" + QByteArray(64, 'b') + "\"}";
        return p3(MwLink::RspAck, arg, {}, out, cap);
    default:
        return p3(0xFF, 1, "bad command", out, cap);
    }
}

// ---------------------------------------------------------------- simulated audio
class SimBackend : public MwAudio::AudioBackend
{
public:
    SimBackend()
    {
        cpa1_dev_port_t port{};
        port.handle = devHandle;
        m_dev = cpa1_dev_create(&port, 70);
        m_work = std::malloc(cpa1_rx_work_size());
        m_blk = static_cast<uint8_t(*)[CPA1_DATA_PAYLOAD]>(std::malloc(CPA1_MAX_BLOCKS * CPA1_DATA_PAYLOAD));
        m_reply.resize(cpa1_dev_max_burst());
    }
    ~SimBackend() override { cpa1_dev_destroy(m_dev); std::free(m_work); std::free(m_blk); }

    bool start(QString *) override { return true; }
    void stop() override {}
    QString describe() const override { return QStringLiteral("simulated channel"); }
    quint64 captured() const override { std::lock_guard<std::mutex> lk(m_mx); return m_cap.size(); }
    quint64 read(quint64 from, std::vector<int16_t> &out) const override
    {
        std::lock_guard<std::mutex> lk(m_mx);
        out.assign(m_cap.begin() + qint64(std::min<quint64>(from, m_cap.size())), m_cap.end());
        return from;
    }
    quint64 play(const int16_t *x, size_t n, const std::atomic_bool &) override
    {
        std::vector<int16_t> y;
        channel(x, n, 2000, 3000, y);
        bool reply = false;
        size_t pos, next;
        if (cpa1_find_burst(y.data(), y.size(), 0, 0.25f, &pos, &next)) {
            static cpa1_rx_t rx;
            rx.blk_data = m_blk;
            cpa1_receive(y.data(), y.size(), pos, cpa1_dev_rx_masks(m_dev), m_work, &rx);
            reply = cpa1_dev_on_burst(m_dev, &rx, m_now += 2000);
        }
        cpa1_status_t ds;
        cpa1_dev_status(m_dev, &ds);
        g_devState = ds.state;
        if (ds.state == CPA1_S_SAS) {
            { std::lock_guard<std::mutex> lk2(m_mx); m_devCode = QString::fromLatin1(ds.sas); }
            if (++m_sasTurns >= 2) { cpa1_dev_user_answer(m_dev, true); ++g_confirms; }
        }
        std::lock_guard<std::mutex> lk(m_mx);
        const quint64 from = m_cap.size();
        if (reply) {
            const size_t k = cpa1_dev_build(m_dev, m_reply.data(), m_reply.size());
            std::vector<int16_t> z;
            channel(m_reply.data(), k, 7200, 4000, z);
            m_cap.insert(m_cap.end(), z.begin(), z.end());
        }
        return from;
    }

    QString devCode() const { std::lock_guard<std::mutex> lk(m_mx); return m_devCode; }

private:
    QString m_devCode;
    void channel(const int16_t *x, size_t n, size_t lead, size_t tail, std::vector<int16_t> &y)
    {
        const float g = std::pow(10.0f, -14.0f / 20.0f), sd = 32768.0f * std::pow(10.0f, -66.0f / 20.0f);
        y.resize(lead + n + tail);
        for (size_t i = 0; i < y.size(); ++i) {
            float v = (i >= lead && i < lead + n) ? x[i - lead] * g : 0.0f;
            m_rng = m_rng * 1664525u + 1013904223u;
            const float u1 = float((m_rng >> 8) + 1) / 16777217.0f;
            m_rng = m_rng * 1664525u + 1013904223u;
            const float u2 = float(m_rng >> 8) / 16777216.0f;
            v += sd * std::sqrt(-2.0f * std::log(u1)) * std::cos(6.2831853f * u2);
            y[i] = int16_t(std::lround(std::max(-32768.0f, std::min(32767.0f, v))));
        }
    }

    cpa1_dev_t *m_dev;
    void *m_work;
    uint8_t (*m_blk)[CPA1_DATA_PAYLOAD];
    std::vector<int16_t> m_reply;
    mutable std::mutex m_mx;
    std::vector<int16_t> m_cap;
    uint32_t m_now = 1000, m_rng = 99;
    int m_sasTurns = 0;
};

static bool waitFor(std::function<bool()> cond, int ms)
{
    QElapsedTimer t;
    t.start();
    while (!cond() && t.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    return cond();
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    MwAudio::AudioLink *link = MwAudio::AudioLink::instance();
    auto sim = std::make_unique<SimBackend>();
    SimBackend *simp = sim.get();
    QString codeShown;
    bool codeAsked = false;
    QObject::connect(link, &MwAudio::AudioLink::codeRequested, [&] { codeAsked = true; });
    QObject::connect(link, &MwAudio::AudioLink::codeAccepted, [&](const QString &c) { codeShown = c; });
    QObject::connect(link, &MwAudio::AudioLink::hint, [](const QString &h) { qInfo() << "hint:" << h; });
    QElapsedTimer clock;
    clock.start();

    QString err;
    CHECK(link->connectLink(std::move(sim), 70, QStringLiteral("MoneroPunkSigner"), &err));
    // v4.4: the user types the code from the device screen; the PC shows nothing before
    CHECK(waitFor([&] { return link->state() == MwAudio::AudioLink::Code && !simp->devCode().isEmpty(); }, 60000));
    CHECK(codeAsked && link->code().isEmpty() && link->stats().code.isEmpty());
    {
        QString bad = simp->devCode();
        bad[0] = QChar('0' + (bad[0].digitValue() + 3) % 10);
        int left = -1;
        CHECK(link->enterCode(bad, &left) == MwAudio::AudioLink::CodeWrong && left == 2);
        CHECK(link->enterCode(QStringLiteral("12")) == MwAudio::AudioLink::CodeFormat);
        CHECK(link->code().isEmpty());
        const QString spaced = simp->devCode().left(3) + ' ' + simp->devCode().mid(3);
        CHECK(link->enterCode(spaced, &left) == MwAudio::AudioLink::CodeOk);
    }
    CHECK(waitFor([&] { return link->isReady(); }, 60000));
    CHECK(!codeShown.isEmpty() && codeShown.remove(' ') == simp->devCode());
    qInfo("connected in %.1f s, code %s", clock.elapsed() / 1000.0, qPrintable(link->code()));

    // Операция 1: INFO через Wallet поверх звука.
    {
        MwAudio::AudioTransport tr;
        MwLink::Wallet w;
        CHECK(w.open(&tr));
        MwLink::Info info;
        CHECK(w.info(&info));
        CHECK(info.board == QStringLiteral("SIM") && info.hasCap(MwLink::CapAudio));
        int rtt = 0;
        CHECK(w.ping(&rtt));
        qInfo("INFO + PING ok, PING %d ms", rtt);
        w.close();
    }

    // Операция 2: как визард «Export outputs» по звуку, та же сессия.
    QByteArray outputs = "Monero output export\x04";
    for (int i = 0; outputs.size() < 30000; ++i) outputs.append(char(i * 31 + 7));
    auto ki = std::make_shared<QByteArray>();
    int maxTx = 0;
    QObject::connect(link, &MwAudio::AudioLink::statsChanged, [&] {
        const auto s = link->stats();
        if (s.txProgress) maxTx = std::max(maxTx, int(s.txDone));
    });
    MwLink::HidOperation op;
    op.setPayloadSize(quint32(outputs.size()));
    op.addStep("clear", [](MwLink::Wallet &d) { return d.clear(MwLink::KKeyImages); });
    op.addStep("put", [outputs](MwLink::Wallet &d) { MwLink::Kind k; return d.put(MwLink::KOutputs, outputs, &k); });
    op.addStep("wait", [ki](MwLink::Wallet &d) {
        return d.waitForResult(MwLink::KKeyImages, MwLink::KOutputs, ki.get(), 600000); });
    op.addCleanup("clear", [](MwLink::Wallet &d) { return d.clear(MwLink::KKeyImages); });
    bool done = false, ok = false;
    QString opErr;
    QObject::connect(&op, &MwLink::HidOperation::finished, [&](bool o, const QString &e) { done = true; ok = o; opErr = e; });
    const qint64 t0 = clock.elapsed();
    CHECK(op.start([] { return std::unique_ptr<MwLink::ITransport>(new MwAudio::AudioTransport()); }));
    CHECK(waitFor([&] { return done; }, 300000));
    CHECK(ok);
    if (!ok) qWarning() << "operation failed:" << opErr;
    CHECK(ki->startsWith("Monero key image export") && ki->size() > 5000);
    CHECK(maxTx > 0);                  // прогресс «X KB of Y KB» был виден
    CHECK(g_confirms == 1);        // код сверялся один раз
    const auto st = link->stats();
    qInfo("PUT %d B + result %d B in %.1f s; A%d/C%d, SNR %.1f dB, %u bursts, %u timeouts",
          int(outputs.size()), int(ki->size()), (clock.elapsed() - t0) / 1000.0, st.profTx, st.ctrlTx,
          double(st.snrDb), st.bursts, st.timeouts);

    // Операция 3: REQ 3 «Verify wallet on ColdPunk» по звуку, та же сессия.
    {
        auto res = std::make_shared<QByteArray>();
        MwLink::HidOperation op3;
        op3.addStep("clear", [](MwLink::Wallet &d) { return d.clear(MwLink::KExport); }, true);
        op3.addStep("req", [](MwLink::Wallet &d) { return d.request(MwLink::ReqPubKeys); });
        op3.addStep("wait", [res](MwLink::Wallet &d) { return d.waitForRequest(res.get(), 300000); });
        op3.addCleanup("clear", [](MwLink::Wallet &d) { return d.clear(MwLink::KExport); });
        bool done3 = false, ok3 = false;
        QString err3;
        QObject::connect(&op3, &MwLink::HidOperation::finished,
                         [&](bool o, const QString &e) { done3 = true; ok3 = o; err3 = e; });
        CHECK(op3.start([] { return std::unique_ptr<MwLink::ITransport>(new MwAudio::AudioTransport()); }));
        CHECK(waitFor([&] { return done3; }, 300000));
        CHECK(ok3);
        if (!ok3) qWarning() << "REQ 3 failed:" << err3;
        const QJsonObject o = QJsonDocument::fromJson(*res).object();
        CHECK(o.value("public_spend_key").toString() == QString(64, 'a'));
        CHECK(o.value("address").toString() == "4SIMADDRESS");
        CHECK(s_outbox[MwLink::KExport].isEmpty());   // cleanup CLEAR дошёл
        CHECK(g_confirms == 1);
        qInfo("REQ 3 ok: %d B", int(res->size()));
    }

    // Настройки звука: хранилище и ограничение громкости.
    {
        MwAudio::AudioPrefs saved;
        MwAudio::setAudioPrefsStore([] { MwAudio::AudioPrefs p; p.maxVolumePct = 140; return p; },
                                    [&](const MwAudio::AudioPrefs &p) { saved = p; });
        CHECK(MwAudio::audioPrefs().maxVolumePct == 100);
        MwAudio::AudioPrefs p; p.inputId = "mic"; p.maxVolumePct = 44;
        MwAudio::setAudioPrefs(p);
        CHECK(saved.inputId == "mic" && saved.maxVolumePct == 40);
        CHECK(MwAudio::audioFormatKb(5120) == "5.0 KB" && MwAudio::audioFormatKb(30720) == "30 KB");
    }

    // Без подключения операция по звуку сразу даёт понятную ошибку.
    link->disconnectLink();
    CHECK(g_devState == CPA1_S_CLOSED);    // CLOSE дошёл до устройства
    CHECK(link->state() == MwAudio::AudioLink::Idle);
    {
        MwAudio::AudioTransport tr;
        MwLink::Wallet w;
        CHECK(!w.open(&tr));
        qInfo() << "not connected:" << w.lastError();
    }
    // v4.4: 3 wrong codes -> ABORT(2), the link is lost with a clear text
    {
        auto sim2 = std::make_unique<SimBackend>();
        SimBackend *s2 = sim2.get();
        CHECK(link->connectLink(std::move(sim2), 70, QStringLiteral("MoneroPunkSigner"), &err));
        CHECK(waitFor([&] { return link->state() == MwAudio::AudioLink::Code && !s2->devCode().isEmpty(); }, 60000));
        QString bad = s2->devCode();
        bad[5] = QChar('0' + (bad[5].digitValue() + 1) % 10);
        CHECK(link->enterCode(bad) == MwAudio::AudioLink::CodeWrong);
        CHECK(link->enterCode(bad) == MwAudio::AudioLink::CodeWrong);
        CHECK(link->enterCode(bad) == MwAudio::AudioLink::CodeFailed);
        CHECK(waitFor([&] { return link->state() == MwAudio::AudioLink::Lost; }, 60000));
        CHECK(link->lastError().contains(QStringLiteral("3 times")));
        CHECK(g_devState == CPA1_S_ABORTED || g_devState == CPA1_S_CLOSED);
        qInfo() << "3 wrong codes:" << link->lastError();
        link->disconnectLink();
    }
    // «Отмена» while the code is asked: the device gets ABORT(2) / CLOSE(2)
    {
        auto sim3 = std::make_unique<SimBackend>();
        SimBackend *s3 = sim3.get();
        CHECK(link->connectLink(std::move(sim3), 70, QStringLiteral("MoneroPunkSigner"), &err));
        CHECK(waitFor([&] { return link->state() == MwAudio::AudioLink::Code && !s3->devCode().isEmpty(); }, 60000));
        link->disconnectLink();
        CHECK(g_devState == CPA1_S_ABORTED || g_devState == CPA1_S_CLOSED);
        CHECK(link->state() == MwAudio::AudioLink::Idle);
    }

    qInfo("%s", g_fail ? "FAILED" : "all ok");
    return g_fail ? 1 : 0;
}
