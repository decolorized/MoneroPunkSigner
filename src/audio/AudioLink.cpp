// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// AudioLink: ход §7.2 поверх C-ядра cpa1_pc. См. AudioLink.h.

#include "AudioLink.h"

#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>

#include <climits>
#include <vector>

#include "cpa1_pc.h"

namespace MwAudio {

namespace {

constexpr int kScanStepMs = 30;
constexpr size_t kInboxMax = 256;

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QString abortText(quint8 reason)
{
    switch (reason) {
    case 1: return QStringLiteral("commit mismatch");
    case 2: return QStringLiteral("cancelled («Не совпадает» on a device with old firmware). If the codes "
                                  "really differ, another device may be nearby");
    case 3: return QStringLiteral("CPA1 or protocol version not supported");
    case 4: return QStringLiteral("the sound screen on the device was closed or the device locked");
    case 5: return QStringLiteral("timeout on the device");
    case 6: return QStringLiteral("cipher check failed: noise or tampering, connect again");
    case 7: return QStringLiteral("bad record or order");
    case 9: return QStringLiteral("the code is wrong");
    default: return QStringLiteral("reason %1").arg(reason);
    }
}

} // namespace

AudioLink *AudioLink::instance()
{
    static AudioLink *s = new AudioLink();   // живёт до выхода из приложения
    return s;
}

AudioLink::AudioLink(QObject *parent)
    : QObject(parent)
{
}

AudioLink::~AudioLink()
{
    disconnectLink();
}

bool AudioLink::connectLink(std::unique_ptr<AudioBackend> backend, int maxVolumePct,
                            const QString &programName, QString *error)
{
    disconnectLink();
    if (!backend) {
        if (error) *error = QStringLiteral("no audio backend");
        return false;
    }
    QString err;
    if (!backend->start(&err)) {
        if (error) *error = err;
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_out.clear();
        m_in.clear();
        m_stats = Stats();
        m_stats.state = Calling;
        m_code.clear();
        m_error.clear();
        m_describe = backend->describe();
        m_hintsShown.clear();
    }
    m_backend = std::move(backend);
    m_stop.store(false);
    m_outstanding.store(0);
    m_busy.store(false);
    m_lastActivity.store(nowMs());
    setState(Calling);
    m_thread = std::thread(&AudioLink::run, this, maxVolumePct, programName.toLatin1().left(32));
    return true;
}

void AudioLink::disconnectLink()
{
    if (m_thread.joinable()) {
        m_stop.store(true);
        m_cv.notify_all();
        m_thread.join();
    }
    if (m_backend) {
        m_backend->stop();
        m_backend.reset();
    }
    if (state() != Lost)
        setState(Idle);
    std::lock_guard<std::mutex> lk(m_mx);
    for (auto &m : m_in) m.fill(0);
    m_in.clear();
    m_out.clear();
    m_code.clear();
}

QString AudioLink::code() const { std::lock_guard<std::mutex> lk(m_mx); return m_code; }
QString AudioLink::lastError() const { std::lock_guard<std::mutex> lk(m_mx); return m_error; }
QString AudioLink::describe() const { std::lock_guard<std::mutex> lk(m_mx); return m_describe; }
AudioLink::Stats AudioLink::stats() const { std::lock_guard<std::mutex> lk(m_mx); return m_stats; }
qint64 AudioLink::msSinceActivity() const { return nowMs() - m_lastActivity.load(); }

bool AudioLink::sendMessage(const QByteArray &msg)
{
    const State s = state();
    if (s == Idle || s == Lost)
        return false;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_out.push_back(msg);
    }
    m_outstanding.fetch_add(1);
    m_busy.store(true);
    m_cv.notify_all();
    return true;
}

MwLink::RecvStatus AudioLink::takeMessage(QByteArray *out, int waitMs)
{
    std::unique_lock<std::mutex> lk(m_mx);
    m_cv.wait_for(lk, std::chrono::milliseconds(std::max(0, waitMs)), [this] {
        return !m_in.empty() || m_state.load() == Lost || m_state.load() == Idle;
    });
    if (!m_in.empty()) {
        *out = std::move(m_in.front());
        m_in.pop_front();
        return MwLink::RecvStatus::Ok;
    }
    const int s = m_state.load();
    return (s == Lost || s == Idle) ? MwLink::RecvStatus::Error : MwLink::RecvStatus::Timeout;
}

void AudioLink::dropMessages()
{
    std::lock_guard<std::mutex> lk(m_mx);
    for (auto &m : m_in) m.fill(0);
    m_in.clear();
}

AudioLink::CodeResult AudioLink::enterCode(const QString &typed, int *triesLeft)
{
    const QByteArray t = typed.toLatin1();
    cpa1_code_res_t r;
    cpa1_pc_status_t st;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return CodeNotNow;
        r = cpa1_pc_enter_code(m_pc, t.constData());
        cpa1_pc_status(m_pc, &st);
    }
    if (triesLeft)
        *triesLeft = st.code_tries_left;
    QString code;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_stats.codeOk = st.code_ok;
        m_stats.codeWrong = st.code_wrong;
        m_stats.codeAttempt = st.code_attempt;
        m_stats.codeTriesLeft = st.code_tries_left;
        if (st.code_ok && st.sas[0] && m_code.isEmpty())
            m_code = QStringLiteral("%1 %2").arg(QString::fromLatin1(st.sas, 3),
                                                 QString::fromLatin1(st.sas + 3, 3));
        m_stats.code = m_code;
        code = m_code;
    }
    if (r == CPA1_CODE_CHECKING)
        setState(Checking);
    m_kick.store(true);
    m_cv.notify_all();                       // HELLO v2, очередь команд или ABORT — в ближайшую пачку
    emit statsChanged();
    if (r == CPA1_CODE_OK)
        emit codeAccepted(code);
    return CodeResult(r);
}

void AudioLink::setState(State s)
{
    const int old = m_state.exchange(int(s));
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_stats.state = s;
    }
    m_cv.notify_all();
    if (old != int(s))
        emit stateChanged(int(s));
}

void AudioLink::fail(const QString &why)
{
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_error = why;
    }
    setState(Lost);
    emit linkLost(why);
}

void AudioLink::emitHint(const QString &text)
{
    {
        std::lock_guard<std::mutex> lk(m_mx);
        if (m_hintsShown.contains(text))
            return;
        m_hintsShown.insert(text);
    }
    emit hint(text);
}

// ---------------------------------------------------------------------------
// Поток линка
// ---------------------------------------------------------------------------

namespace {
QString failedText()
{
    return AudioLink::tr("The code was wrong 3 times. Another device may be nearby: check which device "
                       "you are connecting to, then exit and open Menu → Sound exchange on it again");
}
} // namespace

int AudioLink::turn(cpa1_pc_t *pc, std::unique_lock<std::mutex> &pcl, std::vector<int16_t> &burst,
                    std::vector<int16_t> &cap, const std::atomic_bool &stop, bool *answered, bool *hdrFailOut,
                    bool *lastBurst)
{
    *answered = false;
    *hdrFailOut = false;
    *lastBurst = false;
    pcl.lock();
    const size_t n = cpa1_pc_build(pc, burst.data(), burst.size());
    pcl.unlock();
    if (!n)
        return INT_MIN;
    const quint64 from = m_backend->play(burst.data(), n, stop);
    if (stop.load())
        return INT_MIN;
    {
        // Our ABORT/CLOSE went out: the device does not answer it.
        cpa1_pc_status_t fs;
        pcl.lock();
        cpa1_pc_status(pc, &fs);
        pcl.unlock();
        if (fs.last_burst) {
            *lastBurst = true;
            return -1;
        }
    }
    // Ответ: ищем начало чирпа в течение T_REPLY, потом ждём всю пачку.
    cpa1_scan_t sc;
    cpa1_pc_scan_begin(&sc);
    const cpa1_rx_t *rx = nullptr;
    bool hdrFail = false;
    QElapsedTimer t;
    t.start();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kScanStepMs));
        if (stop.load())
            return INT_MIN;
        const quint64 base = m_backend->read(from, cap);
        if (base != from) {         // кольцо переполнено (не должно случаться)
            hdrFail = true;
            break;
        }
        pcl.lock();
        const cpa1_scan_res_t r = cpa1_pc_scan(pc, &sc, cap.data(), cap.size(), &rx);
        pcl.unlock();
        if (r == CPA1_SCAN_BURST)
            break;
        if (r == CPA1_SCAN_HDR_FAIL) { rx = nullptr; hdrFail = true; break; }
        const qint64 el = t.elapsed();
        if (cpa1_pc_scan_waiting(&sc)) {
            if (el > qint64(CPA1_PC_T_REPLY_MS + CPA1_PC_T_REPLY_SLACK)) { rx = nullptr; break; }
        } else if (el > qint64(CPA1_PC_T_BURST_MAX_MS)) {
            rx = nullptr; hdrFail = true; break;
        }
    }
    *answered = rx && rx->ok;
    *hdrFailOut = hdrFail || (rx && !rx->ok);
    pcl.lock();
    const int wait = cpa1_pc_turn_end(pc, rx, hdrFail);
    pcl.unlock();
    return wait;
}

void AudioLink::run(int maxVolumePct, QByteArray name)
{
    cpa1_pc_t *pc = cpa1_pc_create(nullptr, unsigned(maxVolumePct), name.constData());
    if (!pc) {
        fail(QStringLiteral("cannot start the sound link (no memory or no OS randomness)"));
        return;
    }
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        m_pc = pc;
    }
    // Все вызовы ядра — под m_pcMx: enterCode() приходит из UI-потока.
    // Порядок блокировок: m_mx, затем m_pcMx (enterCode их не вкладывает).
    std::unique_lock<std::mutex> pcl(m_pcMx, std::defer_lock);
    QElapsedTimer codeClock;                 // v1: T_CODE от REVEAL
    std::vector<int16_t> burst(cpa1_pc_max_burst());
    std::vector<int16_t> cap;
    std::vector<uint8_t> msg;
    bool codeAsked = false, readyShown = false;
    int askedAttempt = 0;                    // v2: попытка, для которой уже просили код
    int hdrFailRun = 0;
    quint32 lastAcked = 0;
    QElapsedTimer rate;
    rate.start();
    struct Sample { qint64 ms; quint64 bytes; };
    std::deque<Sample> speed;
    quint64 movedBytes = 0;

    auto updateStats = [&](const cpa1_pc_status_t &st) {
        std::lock_guard<std::mutex> lk(m_mx);
        Stats &s = m_stats;
        s.profTx = st.prof_tx; s.ctrlTx = st.ctrl_tx; s.profRx = st.prof_rx;
        s.levelDbfs = st.level_dbfs; s.snrDb = st.snr_db; s.sigDbfs = st.sig_dbfs;
        s.inputDbfs = m_backend->inputLevelDbfs();
        s.rxProgress = st.rx_prog; s.rxDone = st.rx_done; s.rxTotal = st.rx_total;
        s.txProgress = st.tx_prog; s.txDone = st.tx_done; s.txTotal = st.tx_total;
        s.bursts = st.bursts_tx; s.timeouts = st.timeouts;
        s.blocksBad = st.blocks_bad; s.blocksRx = st.blocks_rx;
        s.peerBusy = st.peer_busy;
        s.hs = st.hs;
        s.codeOk = st.code_ok;
        s.codeWrong = st.code_wrong;
        s.codeAttempt = st.code_attempt;
        s.devConfirmed = st.dev_confirmed;
        s.codeTriesLeft = st.code_tries_left;
        if (speed.size() >= 2 && speed.back().ms > speed.front().ms)
            s.kbps = double(speed.back().bytes - speed.front().bytes) * 8.0
                     / double(speed.back().ms - speed.front().ms);
        if (st.sas[0] && m_code.isEmpty())
            m_code = QStringLiteral("%1 %2").arg(QString::fromLatin1(st.sas, 3),
                                                 QString::fromLatin1(st.sas + 3, 3));
        s.code = m_code;
    };

    while (!m_stop.load()) {
        // 0. v2: код ещё не введён — в эфир ничего, ждём enterCode() (§10.4).
        {
            cpa1_pc_status_t st;
            pcl.lock();
            cpa1_pc_status(pc, &st);
            pcl.unlock();
            if (st.state == CPA1_PC_NEED_CODE) {
                updateStats(st);
                if (askedAttempt != st.code_attempt) {
                    askedAttempt = st.code_attempt;
                    setState(Code);
                    emit statsChanged();
                    emit codeRequested();
                }
                std::unique_lock<std::mutex> lk(m_mx);
                m_cv.wait_for(lk, std::chrono::milliseconds(500), [this] {
                    return m_stop.load() || m_kick.load();
                });
                m_kick.store(false);
                continue;
            }
        }

        // 1. Исходящие сообщения -> ядро (до CONFIRMED ядро держит их в очереди).
        {
            std::lock_guard<std::mutex> lk(m_mx);
            while (!m_out.empty()) {
                const QByteArray &m = m_out.front();
                pcl.lock();
                const bool queued = cpa1_pc_send(pc, reinterpret_cast<const uint8_t *>(m.constData()), size_t(m.size()));
                pcl.unlock();
                if (!queued) {
                    m_out.pop_front();
                    m_outstanding.fetch_sub(1);
                    continue;           // слишком длинное: Wallet получит таймаут
                }
                m_out.pop_front();
            }
        }

        // 2-3. Своя пачка и ответ.
        bool answered = false, hdrFail = false, lastBurst = false;
        const int wait = turn(pc, pcl, burst, cap, m_stop, &answered, &hdrFail, &lastBurst);
        if (m_stop.load())
            break;
        if (wait == INT_MIN) {
            fail(QStringLiteral("internal error: no burst"));
            break;
        }
        if (lastBurst) {
            cpa1_pc_status_t fs;
            pcl.lock();
            cpa1_pc_status(pc, &fs);
            pcl.unlock();
            fail(fs.code_failed ? failedText() : tr("Session ended: %1").arg(abortText(fs.abort_reason)));
            break;
        }

        // 4. Входящие сообщения -> очередь транспорта.
        bool gotAny = false;
        for (size_t k;;) {
            pcl.lock();
            k = cpa1_pc_peek(pc);
            if (k) {
                msg.resize(k);
                cpa1_pc_recv(pc, msg.data(), k);
            }
            pcl.unlock();
            if (!k)
                break;
            QByteArray m(reinterpret_cast<const char *>(msg.data()), int(k));
            std::fill(msg.begin(), msg.end(), 0);
            std::lock_guard<std::mutex> lk(m_mx);
            if (m_in.size() >= kInboxMax)
                m_in.pop_front();
            m_in.push_back(std::move(m));
            gotAny = true;
        }
        if (gotAny)
            m_cv.notify_all();

        // 5. Состояние для интерфейса.
        cpa1_pc_status_t st;
        pcl.lock();
        cpa1_pc_status(pc, &st);
        pcl.unlock();
        m_outstanding.store(int(st.outstanding));
        m_busy.store(st.transferring || st.outstanding);
        const quint32 acked = st.blocks_rx;
        if (answered)
            m_lastActivity.store(nowMs());
        movedBytes += quint64(acked - lastAcked) * CPA1_DATA_PAYLOAD;
        lastAcked = acked;
        speed.push_back({rate.elapsed(), movedBytes});
        while (speed.size() > 3) speed.pop_front();
        updateStats(st);
        emit statsChanged();

        // v2: «Проверка кода…» / сообщаем устройству о неверном коде
        if (st.state == CPA1_PC_HELLO && st.hs == 2 && (st.checking || st.code_wrong))
            setState(Checking);
        // v1 (старая прошивка): код вводят после REVEAL, затем «Совпадает»
        if (st.state == CPA1_PC_SAS && !codeAsked) {
            codeAsked = true;
            codeClock.start();
            setState(Code);
            emit codeRequested();
        }
        // T_CODE: код не введён или «Совпадает» не нажато вовремя -> ABORT(5)
        if (st.state == CPA1_PC_SAS && codeAsked && codeClock.elapsed() > kCodeTimeoutMs) {
            pcl.lock();
            cpa1_pc_close(pc, 5);
            const size_t k = cpa1_pc_build(pc, burst.data(), burst.size());
            pcl.unlock();
            std::atomic_bool never{false};
            if (k)
                m_backend->play(burst.data(), k, never);
            fail(tr("The code was not confirmed in time. Connect again"));
            break;
        }
        if (st.state == CPA1_PC_READY && !readyShown) {
            readyShown = true;
            setState(Ready);
            if (st.hs == 2)
                emit codeAccepted(QString());
        }
        // Подсказки §14 п. 9
        if (!st.heard_any && st.timeouts >= 3)
            emitHint(tr("No answer yet: on the device open Menu → Sound exchange, put it 10–30 cm "
                        "from the microphone and turn the system volume up"));
        if (st.hint_quiet)
            emitHint(tr("Too quiet: turn the system volume up"));
        hdrFailRun = hdrFail ? hdrFailRun + 1 : 0;
        if (hdrFailRun >= 3)
            emitHint(tr("The device is heard but not understood: reduce the noise or move it closer"));

        if (wait == CPA1_PC_WAIT_CODE)
            continue;                   // шаг 0 спросит код
        if (wait < 0) {
            QString why;
            switch (st.lost_reason) {
            case CPA1_PC_LOST_NOT_HEARD:
                why = tr("Cannot hear the device: open Menu → Sound exchange on it, move it closer, "
                         "turn the system volume up, then connect again");
                break;
            case CPA1_PC_LOST_NO_PROGRESS:
                why = tr("The sound link is lost (%1 bursts without progress)").arg(CPA1_PC_N_LOST);
                break;
            default:
                why = st.code_failed ? failedText() : tr("Session ended: %1").arg(abortText(st.abort_reason));
                break;
            }
            fail(why);
            break;
        }

        // 6. Пауза опроса (§7.2): прерывается новым исходящим сообщением.
        if (wait > 0) {
            std::unique_lock<std::mutex> lk(m_mx);
            m_cv.wait_for(lk, std::chrono::milliseconds(wait), [this] {
                return m_stop.load() || !m_out.empty() || m_kick.load();
            });
            m_kick.store(false);
        }
    }

    // «Отключить» / «Отмена»: READY — SEALED{CLOSE(0)}; до подтверждения —
    // ABORT(2) (§10.4). Обычно одна пачка без ответа; v2 с CONFIRM в эфире
    // ядро сначала дожидается CONFIRMED и закрывает его SEALED{CLOSE(2)}
    // (status.closing), не дольше CPA1_PC_ABORT_TRIES ходов.
    if (m_stop.load()) {
        cpa1_pc_status_t st;
        pcl.lock();
        cpa1_pc_status(pc, &st);
        const bool live = st.state == CPA1_PC_READY || st.state == CPA1_PC_SAS || st.state == CPA1_PC_HELLO;
        if (live)
            cpa1_pc_close(pc, st.state == CPA1_PC_READY ? 0 : 2);
        cpa1_pc_status(pc, &st);
        pcl.unlock();
        std::atomic_bool never{false};
        for (int i = 0; live && st.closing && i <= CPA1_PC_ABORT_TRIES; ++i) {
            bool answered = false, hdrFail = false, lastBurst = false;
            const int w = turn(pc, pcl, burst, cap, never, &answered, &hdrFail, &lastBurst);
            if (lastBurst || w < 0)
                break;
            pcl.lock();
            cpa1_pc_status(pc, &st);
            pcl.unlock();
        }
    }
    std::fill(cap.begin(), cap.end(), 0);
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        m_pc = nullptr;
    }
    cpa1_pc_destroy(pc);
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_out.clear();
    }
    m_busy.store(false);
    m_outstanding.store(0);
    if (m_stop.load() && state() != Lost)
        setState(Idle);
}

} // namespace MwAudio
