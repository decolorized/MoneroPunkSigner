// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// AudioLink: ход §7.2 поверх C-ядра cpa1_pc. См. AudioLink.h.

#include "AudioLink.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QSysInfo>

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
    case 10: return QStringLiteral("the device does not know this PC (pairing)");
    default: return QStringLiteral("reason %1").arg(reason);
    }
}

constexpr int kLogKeep = 3000;              // строк журнала в памяти
constexpr qint64 kLogFileMax = 4 << 20;     // файл журнала: больше — в .old

const char *stateName(int s)
{
    switch (s) {
    case CPA1_PC_HELLO: return "HELLO";
    case CPA1_PC_SAS: return "SAS(v1)";
    case CPA1_PC_READY: return "READY";
    case CPA1_PC_ABORTED: return "ABORTED";
    case CPA1_PC_CLOSED: return "CLOSED";
    case CPA1_PC_LOST: return "LOST";
    case CPA1_PC_NEED_CODE: return "NEED_CODE";
    case CPA1_PC_CALLING: return "CALLING";
    default: return "?";
    }
}

QString dbs(float v) { return QString::number(double(v), 'f', 1); }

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
    {
        const QString dir = debugDir();
        QDir().mkpath(dir);
        const QString path = debugLogPath();
        QFileInfo fi(path);
        if (fi.exists() && fi.size() > kLogFileMax) {
            QFile::remove(path + QStringLiteral(".old"));
            QFile::rename(path, path + QStringLiteral(".old"));
        }
        QString rec;
        if (m_record.load()) {
            rec = QDir(dir).filePath(QStringLiteral("coldpunk_audio_%1")
                                         .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss"))));
            if (!QDir().mkpath(rec))
                rec.clear();
        }
        std::lock_guard<std::mutex> lk(m_mx);
        m_recDir = rec;
        m_log.clear();
        m_turnNo = 0;
    }
    log(QStringLiteral("==== connect: %1, max volume %2 %, Qt %3, %4")
            .arg(programName).arg(maxVolumePct).arg(QString::fromLatin1(qVersion()), QSysInfo::prettyProductName()));
    log(QStringLiteral("audio: %1").arg(m_backend->describe()));
    if (!recordingDir().isEmpty())
        log(QStringLiteral("recording WAV files to %1").arg(recordingDir()));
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

void AudioLink::setDebugDir(const QString &dir) { std::lock_guard<std::mutex> lk(m_mx); m_debugDir = dir; }

QString AudioLink::debugDir() const
{
    std::lock_guard<std::mutex> lk(m_mx);
    if (!m_debugDir.isEmpty())
        return m_debugDir;
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
}

QString AudioLink::recordingDir() const { std::lock_guard<std::mutex> lk(m_mx); return m_recDir; }
QStringList AudioLink::debugLog() const { std::lock_guard<std::mutex> lk(m_mx); return m_log; }
QString AudioLink::debugLogPath() const { return QDir(debugDir()).filePath(QStringLiteral("coldpunk_audio.log")); }

void AudioLink::log(const QString &text)
{
    const QString line = QStringLiteral("%1 %2").arg(QDateTime::currentDateTime().toString(QStringLiteral("hh:mm:ss.zzz")), text);
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_log.append(line);
        while (m_log.size() > kLogKeep)
            m_log.removeFirst();
    }
    const QString path = debugLogPath();
    if (!path.isEmpty()) {
        QFile f(path);
        if (f.open(QIODevice::Append | QIODevice::Text))
            f.write((line + QLatin1Char('\n')).toUtf8());
    }
    emit debugLine(line);
}

// 48 кГц моно 16 бит, PCM WAV.
void AudioLink::saveWav(const QString &name, const int16_t *x, size_t n)
{
    QString dir;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        dir = m_recDir;
    }
    if (dir.isEmpty() || !x)
        return;
    QFile f(QDir(dir).filePath(name));
    if (!f.open(QIODevice::WriteOnly))
        return;
    auto u32 = [&](quint32 v) { char b[4] = {char(v), char(v >> 8), char(v >> 16), char(v >> 24)}; f.write(b, 4); };
    auto u16 = [&](quint16 v) { char b[2] = {char(v), char(v >> 8)}; f.write(b, 2); };
    const quint32 bytes = quint32(n * 2);
    f.write("RIFF", 4); u32(36 + bytes); f.write("WAVE", 4);
    f.write("fmt ", 4); u32(16); u16(1); u16(1); u32(kSampleRate); u32(kSampleRate * 2); u16(2); u16(16);
    f.write("data", 4); u32(bytes);
    for (size_t i = 0; i < n; ++i)
        u16(quint16(x[i]));
}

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
    static const char *res[] = {"ok", "wrong", "failed (3 wrong)", "not 6 digits", "not asked now", "checking"};
    log(QStringLiteral("code typed: %1").arg(QLatin1String(unsigned(r) < 6 ? res[r] : "?")));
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
    log(QStringLiteral("==== link lost: %1").arg(why));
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
    log(QStringLiteral("hint: %1").arg(text));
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
    cpa1_pc_status_t bs;
    pcl.lock();
    cpa1_pc_status(pc, &bs);
    const bool call = bs.state == CPA1_PC_CALLING;
    const size_t n = cpa1_pc_build(pc, burst.data(), burst.size());
    cpa1_pc_status(pc, &bs);
    pcl.unlock();
    if (!n)
        return INT_MIN;
    const int no = ++m_turnNo;
    const QString tag = QStringLiteral("%1").arg(no, 3, 10, QLatin1Char('0'));
    if (call)
        log(QStringLiteral("#%1 -> CALL %2 of %3 at %4 dBFS, %5 s, link %6")
                .arg(no).arg(bs.call_try).arg(CPA1_PC_R_TRIES).arg(dbs(bs.level_dbfs))
                .arg(double(n) / kSampleRate, 0, 'f', 2).arg(bs.link_id, 8, 16, QLatin1Char('0')));
    else
        log(QStringLiteral("#%1 -> burst A%2/C%3 at %4 dBFS, %5 s, %6, hs %7, link %8")
                .arg(no).arg(bs.prof_tx).arg(bs.ctrl_tx).arg(dbs(bs.level_dbfs))
                .arg(double(n) / kSampleRate, 0, 'f', 2).arg(QLatin1String(stateName(bs.state))).arg(bs.hs)
                .arg(bs.link_id, 8, 16, QLatin1Char('0')));
    if (m_record.load())
        saveWav(tag + QStringLiteral("_tx.wav"), burst.data(), n);
    QElapsedTimer pt;
    pt.start();
    const quint64 capAtPlay = m_backend->captured();
    const quint64 from = m_backend->play(burst.data(), n, stop);
    const qint64 playMs = pt.elapsed();
    if (stop.load())
        return INT_MIN;
    {
        // Our ABORT/CLOSE went out: the device does not answer it.
        cpa1_pc_status_t fs;
        pcl.lock();
        cpa1_pc_status(pc, &fs);
        pcl.unlock();
        if (fs.last_burst) {
            log(QStringLiteral("   (last burst: our ABORT / CLOSE, no answer expected)"));
            *lastBurst = true;
            return -1;
        }
    }
    // Ответ: ищем начало чирпа в течение T_REPLY, потом ждём всю пачку.
    cpa1_scan_t sc;
    cpa1_pc_scan_begin(&sc);
    const cpa1_rx_t *rx = nullptr;
    bool hdrFail = false, gotAnswer = false, overflow = false;
    QElapsedTimer t;
    t.start();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kScanStepMs));
        if (stop.load())
            return INT_MIN;
        const quint64 base = m_backend->read(from, cap);
        if (base != from) {         // кольцо переполнено (не должно случаться)
            overflow = true;
            hdrFail = true;
            break;
        }
        pcl.lock();
        const cpa1_scan_res_t r = cpa1_pc_scan(pc, &sc, cap.data(), cap.size(), &rx);
        pcl.unlock();
        if (r == CPA1_SCAN_ANSWER) { rx = nullptr; gotAnswer = true; break; }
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
    const qint64 waitMs = t.elapsed();
    if (!gotAnswer && !(rx && rx->ok) && sc.bad > 0)
        hdrFail = true;              // a chirp was there, nothing decoded
    *answered = gotAnswer || (rx && rx->ok);
    *hdrFailOut = hdrFail || (rx && !rx->ok);

    // ---- журнал отладки этого хода
    const double winS = double(cap.size()) / kSampleRate;
    const QString win = QStringLiteral("play %1 ms, listen from +%2 samples, window %3 s, peak %4 dBFS, input %5 dBFS")
                            .arg(playMs).arg(qint64(from - capAtPlay)).arg(winS, 0, 'f', 2)
                            .arg(dbs(sc.peak_dbfs)).arg(dbs(m_backend->inputLevelDbfs()));
    if (gotAnswer) {
        log(QStringLiteral("   <- ANSWER after %1 ms (%2)").arg(waitMs).arg(win));
    } else if (rx && rx->ok) {
        log(QStringLiteral("   <- device burst after %1 ms: A%2/C%3, %4, SNR %5 dB, level %6 dBFS, peak %7 dBFS, "
                           "clip %8, blocks %9 ok / %10 bad, drift %11 ppm, seq %12%13 (%14)")
                .arg(waitMs).arg(rx->data_prof).arg(rx->ctrl_prof)
                .arg(rx->ctrl_ok ? QStringLiteral("ACK ok") : QStringLiteral("ACK NOT decoded"))
                .arg(dbs(rx->snr_da)).arg(dbs(rx->sig_dbfs)).arg(dbs(rx->peak_dbfs)).arg(rx->clip)
                .arg(rx->nblocks_ok).arg(rx->blocks_bad).arg(dbs(rx->eps_ppm)).arg(rx->seq)
                .arg((rx->flags & CPA1_F_DEV) ? QString() : QStringLiteral(", NOT from the device"))
                .arg(win));
        if (rx->link_id != bs.link_id)
            log(QStringLiteral("   !! burst of another link %1 (ours %2): another PC / old session")
                    .arg(rx->link_id, 8, 16, QLatin1Char('0')).arg(bs.link_id, 8, 16, QLatin1Char('0')));
    } else {
        const float match = cap.empty() ? 0.0f : cpa1_pc_chirp_peak(cap.data(), cap.size());
        QString what = match >= 0.25f ? QStringLiteral(">= 0.25 (a chirp is there)")
                     : match > 0.0f   ? QStringLiteral("~%1 (needs 0.25: too weak, distorted or noise suppression)").arg(double(match), 0, 'f', 2)
                                      : QStringLiteral("< 0.05 (no chirp at all)");
        log(QStringLiteral("   <- nothing decoded after %1 ms: chirps %2 (own echo %3, undecodable %4)%5, "
                           "best chirp match %6; %7%8")
                .arg(waitMs).arg(sc.chirps).arg(sc.echoes).arg(sc.bad)
                .arg(call && sc.bad ? QStringLiteral(", last R frame tone SNR %1 dB").arg(dbs(sc.r_snr)) : QString())
                .arg(what, win, overflow ? QStringLiteral(" [capture ring overflow]") : QString()));
        if (sc.peak_dbfs < -70.0f)
            log(QStringLiteral("   !! the microphone gives near silence: wrong input device, muted, or no permission"));
        else if (sc.peak_dbfs > -1.0f)
            log(QStringLiteral("   !! the microphone clips (0 dBFS): lower the input gain / move the device away"));
    }
    if (m_record.load() && !cap.empty())
        saveWav(tag + QStringLiteral("_rx.wav"), cap.data(), cap.size());

    pcl.lock();
    const int wait = cpa1_pc_turn_end(pc, rx, hdrFail);
    cpa1_pc_status_t es;
    cpa1_pc_status(pc, &es);
    pcl.unlock();
    if (gotAnswer)
        log(QStringLiteral("   device ANSWERed CALL %1: it hears us at SNR %2 dB, we hear it at SNR %3 dB, "
                           "start level %4 dBFS, device max profile A%5")
                .arg(es.call_try).arg(dbs(es.call_snr)).arg(dbs(es.answer_snr)).arg(dbs(es.call_level))
                .arg(es.dev_max_prof));
    if (es.state != bs.state || es.call_fallback != bs.call_fallback)
        log(QStringLiteral("   state %1 -> %2%3").arg(QLatin1String(stateName(bs.state)), QLatin1String(stateName(es.state)),
                es.call_fallback && !bs.call_fallback
                    ? QStringLiteral(" (no ANSWER to 7 CALLs: firmware before 0.3.42 or the device does not hear us; "
                                     "probe HELLO v1)")
                    : QString()));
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
        s.callTry = st.call_try;
        s.answered = st.answered;
        s.callFallback = st.call_fallback;
        s.callLevel = st.call_level;
        s.answerSnr = st.answer_snr;
        s.callSnr = st.call_snr;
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
                    log(QStringLiteral("asking the code from the device screen (attempt %1 of 3%2)")
                            .arg(st.code_attempt).arg(st.code_wrong ? QStringLiteral(", the last one was wrong") : QString()));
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
            log(QStringLiteral("==== READY: session confirmed (handshake v%1), A%2/C%3, %4 dBFS")
                    .arg(st.hs).arg(st.prof_tx).arg(st.ctrl_tx).arg(dbs(st.level_dbfs)));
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
            emitHint(tr("The device is heard but not understood: reduce the noise or move it closer. "
                        "Turn off microphone enhancements / noise suppression in the system sound settings"));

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
