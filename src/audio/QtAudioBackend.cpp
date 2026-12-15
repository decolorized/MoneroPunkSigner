// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// AudioBackend на Qt Multimedia. См. QtAudioBackend.h.

#include "QtAudioBackend.h"

#include <QAudioFormat>
#include <QAudioSink>
#include <QAudioSource>
#include <QElapsedTimer>
#include <QIODevice>
#include <QMediaDevices>
#include <QMetaObject>
#include <QObject>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

namespace MwAudio {

namespace {

constexpr int    kRingSeconds = 60;
constexpr int    kMuteTailMs  = 50;          // §7.3
constexpr int    kBufferMs    = 80;          // запрошенный буфер устройства

double besselI0(double x)
{
    double s = 1.0, t = 1.0;
    for (int k = 1; k < 40; ++k) {
        t *= (x / (2.0 * k)) * (x / (2.0 * k));
        s += t;
        if (t < 1e-12 * s)
            break;
    }
    return s;
}

// Отсчёт устройства -> float [-1, 1).
float sampleToFloat(const char *p, QAudioFormat::SampleFormat f)
{
    switch (f) {
    case QAudioFormat::UInt8: return (float(quint8(*p)) - 128.0f) / 128.0f;
    case QAudioFormat::Int16: { qint16 v; std::memcpy(&v, p, 2); return float(v) / 32768.0f; }
    case QAudioFormat::Int32: { qint32 v; std::memcpy(&v, p, 4); return float(double(v) / 2147483648.0); }
    case QAudioFormat::Float: { float v; std::memcpy(&v, p, 4); return v; }
    default: return 0.0f;
    }
}

void floatToSample(float v, char *p, QAudioFormat::SampleFormat f)
{
    v = std::max(-1.0f, std::min(v, 32767.0f / 32768.0f));
    switch (f) {
    case QAudioFormat::UInt8: *p = char(quint8(std::lround(v * 127.0f) + 128)); break;
    case QAudioFormat::Int16: { qint16 s = qint16(std::lround(v * 32768.0f)); std::memcpy(p, &s, 2); break; }
    case QAudioFormat::Int32: { qint32 s = qint32(std::llround(double(v) * 2147483647.0)); std::memcpy(p, &s, 4); break; }
    case QAudioFormat::Float: std::memcpy(p, &v, 4); break;
    default: break;
    }
}

// Формат: сначала 48 кГц моно int16, потом 48 кГц в других видах, иначе родной.
QAudioFormat pickFormat(const QAudioDevice &dev)
{
    const QAudioFormat::SampleFormat kinds[] = {QAudioFormat::Int16, QAudioFormat::Float, QAudioFormat::Int32};
    for (int ch : {1, 2}) {
        for (auto k : kinds) {
            QAudioFormat f;
            f.setSampleRate(kSampleRate);
            f.setChannelCount(ch);
            f.setSampleFormat(k);
            if (dev.isFormatSupported(f))
                return f;
        }
    }
    QAudioFormat f = dev.preferredFormat();
    if (f.sampleFormat() == QAudioFormat::Unknown)
        f.setSampleFormat(QAudioFormat::Int16);
    if (f.channelCount() < 1)
        f.setChannelCount(1);
    if (f.sampleRate() <= 0)
        f.setSampleRate(kSampleRate);
    return f;
}

QString fmtName(const QAudioFormat &f)
{
    static const char *names[] = {"?", "u8", "s16", "s32", "f32"};
    const int k = int(f.sampleFormat());
    return QStringLiteral("%1 Hz %2 ch %3").arg(f.sampleRate()).arg(f.channelCount())
        .arg(QString::fromLatin1(k >= 0 && k < 5 ? names[k] : "?"));
}

} // namespace

// ---------------------------------------------------------------------------
// Resampler
// ---------------------------------------------------------------------------

void Resampler::setup(double rateIn, double rateOut)
{
    if (!(rateIn >= 1000.0 && rateOut >= 1000.0))   // нет формата: не пересэмплируем
        rateIn = rateOut = kSampleRate;
    m_bypass = std::fabs(rateIn - rateOut) < 0.5;
    m_step = rateIn / rateOut;
    reset();
    if (m_bypass)
        return;
    // Срез ниже меньшей из двух частот Найквиста (с запасом 8 %), окно Кайзера beta = 8.
    const double fc = 0.92 * std::min(1.0, rateOut / rateIn);
    const double beta = 8.0, i0b = besselI0(beta);
    m_table.assign(size_t(kHalf * kPhases + 1), 0.0f);
    for (int i = 0; i <= kHalf * kPhases; ++i) {
        const double x = double(i) / kPhases;
        const double sinc = x == 0.0 ? 1.0 : std::sin(M_PI * fc * x) / (M_PI * fc * x);
        const double r = x / kHalf;
        const double w = r >= 1.0 ? 0.0 : besselI0(beta * std::sqrt(1.0 - r * r)) / i0b;
        m_table[size_t(i)] = float(fc * sinc * w);
    }
}

void Resampler::reset()
{
    m_buf.assign(size_t(2 * kHalf), 0.0f);
    m_t = kHalf - 1;
}

void Resampler::process(const float *in, size_t n, std::vector<float> &out)
{
    if (m_bypass) {
        out.insert(out.end(), in, in + n);
        return;
    }
    m_buf.insert(m_buf.end(), in, in + n);
    const long len = long(m_buf.size());
    auto kern = [this](double x) {
        x = std::fabs(x) * kPhases;
        const long i = long(x);
        if (i >= long(kHalf) * kPhases)
            return 0.0f;
        const float a = float(x - double(i));
        return m_table[size_t(i)] * (1.0f - a) + m_table[size_t(i + 1)] * a;
    };
    while (long(m_t) + kHalf < len) {
        const long i = long(m_t);
        const double frac = m_t - double(i);
        float acc = 0.0f;
        for (int k = -kHalf + 1; k <= kHalf; ++k)
            acc += m_buf[size_t(i + k)] * kern(double(k) - frac);
        out.push_back(acc);
        m_t += m_step;
    }
    // Оставляем хвост для следующего куска.
    const long keep = 2 * kHalf;
    const long drop = std::max(0L, std::min(long(m_t) - kHalf + 1, len - keep));
    if (drop > 0) {
        m_buf.erase(m_buf.begin(), m_buf.begin() + drop);
        m_t -= double(drop);
    }
}

// ---------------------------------------------------------------------------
// Источник для QAudioSink (pull): пачка, затем тишина (поток не простаивает,
// чтобы не терять начало следующей пачки на «просыпании» устройства).
// ---------------------------------------------------------------------------

class PlaySource : public QIODevice
{
public:
    explicit PlaySource(int bytesPerFrame) : m_frame(bytesPerFrame) {}

    void load(QByteArray data)
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_data = std::move(data);
        m_pos = 0;
        m_done = m_data.isEmpty();
    }
    bool done() const
    {
        std::lock_guard<std::mutex> lk(m_mx);
        return m_done;
    }
    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override { return 1 << 20; }

protected:
    qint64 readData(char *out, qint64 maxlen) override
    {
        maxlen -= maxlen % m_frame;
        if (maxlen <= 0)
            return 0;
        std::lock_guard<std::mutex> lk(m_mx);
        qint64 n = 0;
        if (m_pos < m_data.size()) {
            n = std::min<qint64>(maxlen, m_data.size() - m_pos);
            std::memcpy(out, m_data.constData() + m_pos, size_t(n));
            m_pos += n;
            if (m_pos >= m_data.size()) {
                m_done = true;
                m_data.fill(0);
            }
        }
        if (n < maxlen)
            std::memset(out + n, 0, size_t(maxlen - n));   // тишина (для u8 — почти, неважно)
        return maxlen;
    }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    const int m_frame;
    mutable std::mutex m_mx;
    QByteArray m_data;
    qint64 m_pos = 0;
    bool m_done = true;
};

// ---------------------------------------------------------------------------
// Движок: объекты Qt Multimedia в своём потоке
// ---------------------------------------------------------------------------

class QtAudioEngine : public QObject
{
public:
    QtAudioEngine(const QAudioDevice &in, const QAudioDevice &out)
        : m_inDev(in.isNull() ? QMediaDevices::defaultAudioInput() : in)
        , m_outDev(out.isNull() ? QMediaDevices::defaultAudioOutput() : out)
        , m_ring(size_t(kRingSeconds) * kSampleRate, 0)
    {
    }

    ~QtAudioEngine() override { stop(); }

    bool start(QString *error)
    {
        if (m_inDev.isNull() || m_outDev.isNull()) {
            if (error)
                *error = QStringLiteral("no microphone or speaker in the system");
            return false;
        }
        m_owner = QThread::currentThread();
        m_thread.setObjectName(QStringLiteral("cpa1-audio"));
        m_thread.start(QThread::TimeCriticalPriority);
        moveToThread(&m_thread);
        bool ok = false;
        QString err;
        QMetaObject::invokeMethod(this, [this, &ok, &err] { ok = doStart(&err); },
                                  Qt::BlockingQueuedConnection);
        if (!ok) {
            stop();
            if (error)
                *error = err;
        }
        return ok;
    }

    void stop()
    {
        if (m_thread.isRunning()) {
            QMetaObject::invokeMethod(this, [this] { doStop(); }, Qt::BlockingQueuedConnection);
            m_thread.quit();
            m_thread.wait();
        }
    }

    QString describe() const
    {
        return QStringLiteral("in: %1 (%2, buffer %5 ms), out: %3 (%4, buffer %6 ms)")
            .arg(m_inDev.description(), fmtName(m_inFmt), m_outDev.description(), fmtName(m_outFmt))
            .arg(m_srcBufMs).arg(m_sinkLatencyMs);
    }

    quint64 captured() const
    {
        std::lock_guard<std::mutex> lk(m_ringMx);
        return m_w;
    }

    quint64 read(quint64 from, std::vector<int16_t> &out) const
    {
        std::lock_guard<std::mutex> lk(m_ringMx);
        const quint64 size = m_ring.size();
        const quint64 oldest = m_w > size ? m_w - size : 0;
        if (from < oldest)
            from = oldest;
        out.clear();
        if (from >= m_w)
            return from;
        out.resize(size_t(m_w - from));
        quint64 i = from % size;
        size_t done = 0;
        while (done < out.size()) {
            const size_t k = std::min<size_t>(out.size() - done, size_t(size - i));
            std::memcpy(out.data() + done, m_ring.data() + i, k * sizeof(int16_t));
            done += k;
            i = 0;
        }
        return from;
    }

    quint64 play(const int16_t *x, size_t n, const std::atomic_bool &stopFlag)
    {
        if (!m_play || m_outFmt.sampleRate() <= 0)
            return captured();               // не запущено
        // Ответ устройства не может начаться раньше конца нашей пачки: слушаем
        // с этого отсчёта. Вход не глушим (раньше писали нули, пока звучит пачка,
        // + буфер вывода + 50 мс: если драйвер на деле отдаёт звук быстрее, чем
        // говорит bufferSize(), нули съедали начало ответа). Своё эхо в окне
        // узнаёт приёмник (флаг направления / CALL) и пропускает.
        const quint64 listenFrom = captured() + n;
        // 48 кГц int16 -> формат устройства
        std::vector<float> f(n), r;
        for (size_t i = 0; i < n; ++i)
            f[i] = float(x[i]) / 32768.0f;
        {
            Resampler rs;
            rs.setup(kSampleRate, m_outFmt.sampleRate());
            r.reserve(size_t(double(n) * m_outFmt.sampleRate() / kSampleRate) + 64);
            rs.process(f.data(), f.size(), r);
            std::vector<float> pad(64, 0.0f);       // вытолкнуть хвост фильтра
            rs.process(pad.data(), pad.size(), r);
        }
        const int ch = m_outFmt.channelCount(), bps = m_outFmt.bytesPerSample();
        QByteArray bytes(qsizetype(r.size()) * ch * bps, Qt::Uninitialized);
        char *p = bytes.data();
        for (float v : r)
            for (int c = 0; c < ch; ++c, p += bps)
                floatToSample(v, p, m_outFmt.sampleFormat());

        m_play->load(std::move(bytes));
        while (!m_play->done() && !stopFlag.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        // Пачка отдана драйверу: ждём, пока она отзвучит (буфер устройства), + 50 мс:
        // отсюда AudioLink считает T_REPLY.
        const int tail = m_sinkLatencyMs + kMuteTailMs;
        for (int t = 0; t < tail && !stopFlag.load(); t += 5)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return listenFrom;
    }

    float inputLevel() const { return m_level.load(); }

private:
    bool doStart(QString *err)
    {
        m_inFmt = pickFormat(m_inDev);
        m_outFmt = pickFormat(m_outDev);
        m_inRs.setup(m_inFmt.sampleRate(), kSampleRate);

        m_source = new QAudioSource(m_inDev, m_inFmt, this);
        m_source->setBufferSize(m_inFmt.bytesForDuration(kBufferMs * 1000));
        m_srcIo = m_source->start();
        m_srcBufMs = int(m_inFmt.durationForBytes(m_source->bufferSize()) / 1000);
        if (!m_srcIo || m_source->error() != QAudio::NoError) {
            *err = QStringLiteral("cannot open the microphone '%1' (%2)")
                       .arg(m_inDev.description(), fmtName(m_inFmt));
            return false;
        }
        QObject::connect(m_srcIo, &QIODevice::readyRead, this, [this] { onCapture(); });

        m_play = new PlaySource(m_outFmt.bytesPerFrame());
        m_play->open(QIODevice::ReadOnly);
        m_sink = new QAudioSink(m_outDev, m_outFmt, this);
        m_sink->setBufferSize(m_outFmt.bytesForDuration(kBufferMs * 1000));
        m_sink->setVolume(1.0);           // громкостью управляет протокол (§8.3), не Qt
        m_sink->start(m_play);
        if (m_sink->error() != QAudio::NoError) {
            *err = QStringLiteral("cannot open the speaker '%1' (%2)")
                       .arg(m_outDev.description(), fmtName(m_outFmt));
            return false;
        }
        m_sinkLatencyMs = int(m_outFmt.durationForBytes(m_sink->bufferSize()) / 1000);
        if (m_sinkLatencyMs < 20)
            m_sinkLatencyMs = 20;
        return true;
    }

    void doStop()
    {
        if (m_source) {
            m_source->stop();
            delete m_source;
            m_source = nullptr;
            m_srcIo = nullptr;
        }
        if (m_sink) {
            m_sink->stop();
            delete m_sink;
            m_sink = nullptr;
        }
        delete m_play;
        m_play = nullptr;
        moveToThread(m_owner);            // обратно: объект удаляет владелец
    }

    void onCapture()
    {
        if (!m_srcIo)
            return;
        const QByteArray b = m_srcIo->readAll();
        const int ch = m_inFmt.channelCount(), bps = m_inFmt.bytesPerSample();
        const int frame = ch * bps;
        if (frame <= 0 || b.size() < frame)
            return;
        const int frames = int(b.size() / frame);
        m_tmpIn.resize(size_t(frames));
        const char *p = b.constData();
        float peak = 0.0f;
        for (int i = 0; i < frames; ++i, p += frame) {
            float s = 0.0f;
            for (int c = 0; c < ch; ++c)
                s += sampleToFloat(p + c * bps, m_inFmt.sampleFormat());
            s /= float(ch);
            m_tmpIn[size_t(i)] = s;
            peak = std::max(peak, std::fabs(s));
        }
        m_level.store(20.0f * std::log10(std::max(peak, 1e-5f)));
        m_tmpOut.clear();
        m_inRs.process(m_tmpIn.data(), m_tmpIn.size(), m_tmpOut);
        std::lock_guard<std::mutex> lk(m_ringMx);
        const size_t size = m_ring.size();
        for (float v : m_tmpOut) {
            // Треугольный дизеринг +-1 МЗР: в записи не бывает серий точных нулей
            // (шумодав ОС, тишина виртуального входа). Поиск чирпа прошивки 0.3.42
            // (cpa1_find_burst) принимает окно из одних нулей рядом со звуком за чирп.
            m_dither = m_dither * 1664525u + 1013904223u;
            const float d = float(int((m_dither >> 16) & 0xFF) - int((m_dither >> 24) & 0xFF)) / 255.0f;
            int s = int(std::lround(v * 32768.0f + d));
            s = std::max(-32768, std::min(s, 32767));
            m_ring[size_t(m_w % size)] = int16_t(s);
            ++m_w;
        }
    }

    QThread m_thread;
    QThread *m_owner = nullptr;
    QAudioDevice m_inDev, m_outDev;
    QAudioFormat m_inFmt, m_outFmt;
    QAudioSource *m_source = nullptr;
    QIODevice *m_srcIo = nullptr;
    QAudioSink *m_sink = nullptr;
    PlaySource *m_play = nullptr;
    int m_sinkLatencyMs = 80;
    Resampler m_inRs;
    std::vector<float> m_tmpIn, m_tmpOut;

    mutable std::mutex m_ringMx;
    std::vector<int16_t> m_ring;
    quint64 m_w = 0;
    quint32 m_dither = 12345;
    int m_srcBufMs = 0;
    std::atomic<float> m_level{-100.0f};
};

// ---------------------------------------------------------------------------
// QtAudioBackend
// ---------------------------------------------------------------------------

QtAudioBackend::QtAudioBackend(const QAudioDevice &input, const QAudioDevice &output)
    : m_engine(new QtAudioEngine(input, output))
{
}

QtAudioBackend::~QtAudioBackend()
{
    stop();
}

bool QtAudioBackend::start(QString *error) { return m_engine->start(error); }
void QtAudioBackend::stop() { if (m_engine) m_engine->stop(); }
QString QtAudioBackend::describe() const { return m_engine->describe(); }
quint64 QtAudioBackend::captured() const { return m_engine->captured(); }
quint64 QtAudioBackend::read(quint64 from, std::vector<int16_t> &out) const { return m_engine->read(from, out); }
quint64 QtAudioBackend::play(const int16_t *x, size_t n, const std::atomic_bool &stop) { return m_engine->play(x, n, stop); }
float QtAudioBackend::inputLevelDbfs() const { return m_engine->inputLevel(); }

QList<QAudioDevice> QtAudioBackend::inputs() { return QMediaDevices::audioInputs(); }
QList<QAudioDevice> QtAudioBackend::outputs() { return QMediaDevices::audioOutputs(); }

bool QtAudioBackend::looksBluetooth(const QString &name)
{
    const QString n = QStringLiteral(" %1 ").arg(name.toLower());
    static const char *hints[] = {"bluetooth", "hands-free", "handsfree", "headset", "airpods",
                                  "buds", " bt ", "(bt", "a2dp"};
    for (const char *h : hints)
        if (n.contains(QLatin1String(h)))
            return true;
    return false;
}

} // namespace MwAudio
