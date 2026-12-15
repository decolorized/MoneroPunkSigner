// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleLink: радио + C-ядро cpb1_pc. См. BleLink.h.

#include "BleLink.h"

#include <QDateTime>
#include <QDebug>
#include <QMetaObject>
#include <QTimer>

#include <cstring>

#include <vector>

#include "BlePairing.h"
#include "BlePrefs.h"
#include "cpb1_pc.h"

namespace MwBle {

namespace {

constexpr int kTimerMs = 200;
constexpr int kCloseFlushMs = 300;       // ble_client.md §7: до 300 мс, чтобы CLOSE ушёл
constexpr size_t kInboxMax = 256;

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }
uint32_t now32() { return uint32_t(nowMs()); }

QString reasonText(int r)
{
    switch (r) {
    case 1: return QStringLiteral("commit mismatch (program error)");
    case 2: return QStringLiteral("«Не совпадает» / cancel");
    case 3: return QStringLiteral("version not supported");
    case 4: return QStringLiteral("Bluetooth off, exchange screen closed or device locked");
    case 5: return QStringLiteral("timeout");
    case 6: return QStringLiteral("cipher check failed");
    case 7: return QStringLiteral("bad record or frame");
    case 8: return QStringLiteral("another device was chosen");
    case 9: return QStringLiteral("wrong code");
    case 10: return QStringLiteral("this PC is not paired with the device");
    default: return QStringLiteral("reason %1").arg(r);
    }
}

} // namespace

BleLink *BleLink::instance()
{
    static BleLink *s = new BleLink();   // живёт до выхода из приложения
    return s;
}

BleLink::BleLink(QObject *parent)
    : QObject(parent)
{
    m_timer = new QTimer(this);
    m_timer->setInterval(kTimerMs);
    connect(m_timer, &QTimer::timeout, this, &BleLink::onTimer);
}

BleLink::~BleLink()
{
    std::lock_guard<std::mutex> pl(m_pcMx);
    if (m_pc)
        cpb1_pc_destroy(m_pc);
    m_pc = nullptr;
}

QString BleLink::code() const { std::lock_guard<std::mutex> lk(m_mx); return m_code; }
QString BleLink::lastError() const { std::lock_guard<std::mutex> lk(m_mx); return m_error; }
BleLink::Stats BleLink::stats() const { std::lock_guard<std::mutex> lk(m_mx); return m_stats; }
QList<BleLink::Device> BleLink::devices() const { return m_devices; }
qint64 BleLink::msSinceActivity() const { return nowMs() - m_lastActivity.load(); }

QString BleLink::describe() const
{
    std::lock_guard<std::mutex> lk(m_mx);
    const QString n = m_stats.deviceName.isEmpty() ? m_chosen.name : m_stats.deviceName;
    return QStringLiteral("%1, MTU %2, %3").arg(n).arg(m_stats.mtu).arg(m_stats.radio);
}

void BleLink::setState(State s)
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

void BleLink::fail(const QString &why)
{
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_error = why;
    }
    setState(Lost);
    emit linkLost(why);
}

// ---------------------------------------------------------------- поиск

bool BleLink::startScan(std::unique_ptr<BleRadio> radio, QString *error)
{
    const State s = state();
    if (s == Connecting || s == Code || s == Ready) {
        if (error) *error = tr("already connected");
        return false;
    }
    if (radio) {
        m_radio = std::move(radio);
        BleRadio *r = m_radio.get();
        connect(r, &BleRadio::deviceSeen, this, &BleLink::onSeen);
        connect(r, &BleRadio::scanError, this, &BleLink::scanProblem);
        connect(r, &BleRadio::opened, this, &BleLink::onOpened);
        connect(r, &BleRadio::notified, this, &BleLink::onFrame);
        connect(r, &BleRadio::writable, this, &BleLink::pump);
        connect(r, &BleRadio::closed, this, &BleLink::onRadioClosed);
        connect(r, &BleRadio::mtuChanged, this, [this](int m) {
            std::lock_guard<std::mutex> pl(m_pcMx);
            if (m_pc)
                cpb1_pc_set_mtu(m_pc, uint16_t(m));
        });
    }
    if (!m_radio) {
        if (error) *error = tr("no Bluetooth backend");
        return false;
    }
    m_devices.clear();
    emit devicesChanged();
    if (!m_radio->startScan(error))
        return false;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_error.clear();
        m_stats = Stats();
        m_stats.radio = m_radio->name();
    }
    setState(Scanning);
    m_timer->start();
    return true;
}

void BleLink::stopScan()
{
    if (m_radio)
        m_radio->stopScan();
    if (state() == Scanning)
        setState(Idle);
}

void BleLink::markDuplicates()
{
    for (Device &d : m_devices) {
        d.duplicate = false;
        for (const Device &o : m_devices)
            if (&o != &d && o.name == d.name && o.handle != d.handle)
                d.duplicate = true;
    }
}

void BleLink::onSeen(const QString &name, const QString &handle, int rssi)
{
    if (state() != Scanning)
        return;
    const qint64 t = nowMs();
    for (Device &d : m_devices) {
        if (d.handle == handle) {
            const bool changed = d.name != name;
            d.name = name;
            d.rssi = rssi;
            d.lastSeenMs = t;
            if (changed)
                markDuplicates();
            emit devicesChanged();
            return;
        }
    }
    Device d;
    d.name = name;
    d.handle = handle;
    d.rssi = rssi;
    d.lastSeenMs = t;
    m_devices.append(d);
    markDuplicates();
    emit devicesChanged();
}

// ---------------------------------------------------------------- соединение

bool BleLink::connectTo(const Device &dev, const QString &programName, QString *error)
{
    if (!m_radio) {
        if (error) *error = tr("search first");
        return false;
    }
    const State s = state();
    if (s == Connecting || s == Code || s == Ready) {
        if (error) *error = tr("already connected");
        return false;
    }
    m_radio->stopScan();
    m_chosen = dev;
    QByteArray prog;
    for (const QChar c : programName)          // рекомендация §8.2: только печатные ASCII
        if (c.unicode() >= 0x20 && c.unicode() < 0x7F)
            prog.append(char(c.unicode()));
    m_program = prog.left(CPB1_PC_PROG_MAX);
    m_connectStart = nowMs();
    m_codeAsked = false;
    m_codeSent = false;
    m_attempt = 1;
    m_retrying = false;
    m_noPairing = false;
    m_pairTry = false;
    m_pairKeys.clear();
    m_closing = false;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        for (auto &m : m_in) m.fill(0);
        m_in.clear();
        m_code.clear();
        m_error.clear();
        const QString radio = m_stats.radio;
        m_stats = Stats();
        m_stats.radio = radio;
        m_stats.deviceName = dev.name;
        m_speed.clear();
    }
    m_outstanding.store(0);
    m_busy.store(false);
    m_lastActivity.store(nowMs());
    m_lastUse = nowMs();
    setState(Connecting);
    m_timer->start();
    m_radio->open(dev.handle);
    return true;
}

void BleLink::onOpened(int mtu, const QByteArray &info)
{
    if (state() != Connecting)
        return;
    char name[CPB1_PC_NAME_MAX + 8] = {0};
    uint8_t hs = 0;
    const int ir = cpb1_pc_info_parse(reinterpret_cast<const uint8_t *>(info.constData()), size_t(info.size()),
                                      name, sizeof name, nullptr, nullptr, nullptr, &hs);
    if (ir == CPB1_INFO_NEWER) {
        m_radio->close();
        fail(tr("Update the program: the device uses a newer version of the exchange"));
        return;
    }
    if (ir != CPB1_INFO_OK) {
        m_radio->close();
        fail(tr("This is not a ColdPunk"));
        return;
    }
    const QByteArray chosen = m_chosen.name.toLatin1();
    cpb1_pc_t *pc = cpb1_pc_create(nullptr, hs, chosen.constData(), m_program.constData(), uint16_t(mtu), now32());
    if (!pc) {
        m_radio->close();
        fail(tr("cannot start the Bluetooth session (no memory or no OS randomness)"));
        return;
    }
    setupPairing(pc, cpb1_pc_info_flags(reinterpret_cast<const uint8_t *>(info.constData()), size_t(info.size())));
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (m_pc)
            cpb1_pc_destroy(m_pc);
        m_pc = pc;
    }
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_stats.mtu = mtu;
        m_stats.hsVersion = hs;
        m_stats.codeAttempt = m_attempt;
        m_stats.pairTrying = m_pairTry;
    }
    pump();   // CREDIT (v1 и HELLO) сразу после подписки на TX; v2 — затем спросить код
}

// 0.3.41, client §7.5: привязанный HELLO, если устройство его понимает и для
// него есть ключи; иначе (сессия с кодом) — предложить устройству запомнить ПК.
void BleLink::setupPairing(::cpb1_pc *pc, uint8_t infoFlags)
{
    m_pairTry = false;
    m_pairKeys.clear();
    cpb1_pc_status_t st;
    cpb1_pc_status(pc, &st);
    BlePairing &store = BlePairing::instance();
    if (st.hs_version != 2 || !(infoFlags & CPB1_PC_INFO_PAIR) || !blePrefs().pairing || !store.usable())
        return;
    if (store.protection() == QLatin1String("locked")) {
        // §7.6: файл не открывается здесь — привязка выключена, файл не трогаем
        qWarning() << "[BlePairing] pairing off for this connection:" << store.lockedReason();
        emit pairingNotice(tr("The pairing file cannot be opened on this computer (it was made on another PC "
                              "or user, or the TPM was cleared). Pairing is off. To start again: «Forget paired "
                              "devices» in Settings → ColdPunk, then remove this PC on the device and pair again"));
        return;
    }
    const QString id = BlePairing::idFromName(m_chosen.name);
    QList<QByteArray> keys = m_noPairing ? QList<QByteArray>() : store.candidates(QStringLiteral("ble"), id);
    while (keys.size() > CPB1_PC_PAIR_DEVS)   // самые новые записи — в конце
        keys.removeFirst();
    QString err;
    QByteArray priv = store.key(!keys.isEmpty() ? false : true, &err);
    if (priv.size() != 32) {
        if (!err.isEmpty())
            qWarning() << "[BleLink] pairing unavailable:" << err;
        return;
    }
    std::vector<uint8_t> devs(size_t(keys.size()) * 32);
    for (int i = 0; i < keys.size(); i++)
        memcpy(devs.data() + 32 * i, keys[i].constData(), 32);
    const QByteArray name = BlePairing::pcName();
    cpb1_pc_pairing_t pr{};
    pr.pc_priv = reinterpret_cast<const uint8_t *>(priv.constData());
    pr.pc_name = name.constData();
    pr.offer = true;
    pr.dev_pubs = keys.isEmpty() ? nullptr : reinterpret_cast<const uint8_t (*)[32]>(devs.data());
    pr.n_devs = keys.size();
    const bool ok = cpb1_pc_use_pairing(pc, &pr);
    priv.fill(0);
    if (!ok) {
        qWarning() << "[BleLink] pairing setup refused by the session core";
        return;
    }
    m_pairTry = !keys.isEmpty();
    m_pairKeys = keys;
    if (m_pairTry) {
        const QByteArray pid = store.pcId();
        qInfo() << "[BleLink] paired connect: pc_id" << pid.left(4).toHex() << "keys" << keys.size();
    }
}

// PAIRED от устройства (client §7.5 п. 3): сохранить его ключ.
void BleLink::checkPaired()
{
    uint8_t key[32];
    cpb1_pc_status_t st;
    bool got;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return;
        got = cpb1_pc_take_paired(m_pc, key);
        cpb1_pc_status(m_pc, &st);
    }
    if (!got)
        return;
    const QByteArray dev(reinterpret_cast<const char *>(key), 32);
    memset(key, 0, sizeof key);
    QString id = QString::fromLatin1(st.device_id);
    if (id.isEmpty())
        id = BlePairing::idFromName(m_chosen.name);
    QString err;
    const bool ok = BlePairing::instance().remember(QStringLiteral("ble"), dev, id, m_chosen.name, &err);
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_stats.pairRemembered = ok;
        m_stats.pairOffered = false;
    }
    if (ok) {
        qInfo() << "[BleLink] the device remembered this PC (id" << id << ")";
        emit pairingNotice(tr("The device remembered this PC: next time no code is needed"));
    } else {
        qWarning() << "[BleLink] cannot save the pairing:" << err;
        emit pairingNotice(tr("The device remembered this PC, but the program could not save the pairing (%1)").arg(err));
    }
    emit statsChanged();
}

void BleLink::onFrame(const QByteArray &frame)
{
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return;
        cpb1_pc_on_frame(m_pc, reinterpret_cast<const uint8_t *>(frame.constData()), size_t(frame.size()), now32());
    }
    m_lastActivity.store(nowMs());
    pump();
}

void BleLink::onRadioClosed(const QString &why)
{
    bool had = false;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (m_pc) {
            cpb1_pc_status_t st;
            cpb1_pc_status(m_pc, &st);
            had = true;
            if (st.state != CPB1_PC_ENDED)
                cpb1_pc_link_lost(m_pc);
        }
    }
    const State s = state();
    if (m_retrying)                     // наш разрыв после неверного кода: новое соединение уже запланировано
        return;
    if (m_closing || s == Idle || s == Lost || s == Scanning) {
        if (had || m_closing)
            endSession(QString(), true);
        return;
    }
    if (had && (retryAfterWrongCode() || retryUnpaired()))
        return;
    QString text = endText();
    if (text.isEmpty())
        text = (!had && s == Connecting)
            ? tr("Could not connect (%1). Move closer or press «Показаться ещё» on the device").arg(why)
            : tr("Connection lost (%1)").arg(why);
    endSession(text, false);
}

QString BleLink::endText() const
{
    cpb1_pc_status_t st;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return {};
        cpb1_pc_status(m_pc, &st);
    }
    if (st.state != CPB1_PC_ENDED)
        return {};
    switch (st.error) {
    case CPB1_PC_OK:
    case CPB1_PC_E_CANCELLED:
        return {};
    case CPB1_PC_E_TRANSPORT:
        return tr("Link error (frame). Connect again");
    case CPB1_PC_E_ABORT:
        return tr("The device ended the exchange: %1").arg(reasonText(st.reason));
    case CPB1_PC_E_WRONG_DEVICE:
        return tr("A different device answered. Pick the name from the device screen again");
    case CPB1_PC_E_REJECTED:
        return tr("«Не совпадает» was pressed on the device. If the codes really differ, a foreign "
                  "device may be nearby. Reconnect and compare the code");
    case CPB1_PC_E_CRYPTO:
        return tr("Check failed: interference or a tampering attempt. Reconnect");
    case CPB1_PC_E_TIMEOUT:
        if (st.hs_version == 2)
            return m_codeAsked && !m_codeSent ? tr("The code was not typed in time")
                                              : tr("The device does not answer");
        return st.code_tries_left < CPB1_PC_CODE_TRIES || st.sas[0] || m_codeAsked
            ? tr("The code was not confirmed in time")
            : tr("The device does not answer");
    case CPB1_PC_E_WRONG_CODE:
        return tr("Wrong code three times. A foreign device may be nearby. Check the name and "
                  "reconnect");
    case CPB1_PC_E_CLOSED:
        if (st.reason == 4)
            return tr("The device closed the exchange (Bluetooth off, screen closed or device locked)");
        if (st.reason == 5)
            return tr("The device closed the exchange on timeout");
        if (st.reason == 0)
            return tr("The device ended the session");
        return tr("The device closed the exchange: %1").arg(reasonText(st.reason));
    case CPB1_PC_E_CODE:
        return tr("Wrong code. A foreign device may be nearby. Reconnect and type the code from "
                  "your own device");
    case CPB1_PC_E_LOST:
        return tr("Connection lost. Type the new code from the device screen after reconnecting");
    case CPB1_PC_E_VERSION:
        return tr("The program and the device use different versions. Update the program or the firmware");
    case CPB1_PC_E_UNPAIRED:
        return tr("The device no longer knows this PC. Connect again and type the code from the device screen");
    case CPB1_PC_E_PAIR_FAIL:
        return tr("The device did not prove the pairing key: this is not the paired device (or it was reset). "
                  "If it was reset, forget the paired devices in Settings → ColdPunk and connect with the code");
    }
    return QString::fromLatin1(cpb1_pc_error_text(st.error));
}

// Сессия кончилась: ключи стереть, радио закрыть.
void BleLink::endSession(const QString &why, bool normal)
{
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (m_pc)
            cpb1_pc_destroy(m_pc);   // стирает ключи и буферы
        m_pc = nullptr;
    }
    m_closing = false;
    if (m_radio)
        m_radio->close();
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_code.clear();
        m_stats.code.clear();
    }
    m_busy.store(false);
    m_outstanding.store(0);
    if (normal)
        setState(Idle);
    else
        fail(why);
}

void BleLink::disconnectLink()
{
    const State s = state();
    if (m_retrying) {                    // «Отмена» во время паузы перед новой попыткой
        m_retrying = false;
        endSession(QString(), true);
        return;
    }
    if (s == Scanning) {
        stopScan();
        return;
    }
    if (s != Connecting && s != Code && s != Ready) {
        if (m_radio)
            m_radio->close();
        return;
    }
    bool havePc = false;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (m_pc) {
            havePc = true;
            cpb1_pc_close(m_pc, s == Ready ? CPB1_PC_R_NORMAL : CPB1_PC_R_USER);
        }
    }
    if (!havePc) {
        endSession(QString(), true);
        return;
    }
    m_closing = true;
    m_closeDeadline = nowMs() + kCloseFlushMs;
    pump();
}

BleLink::CodeResult BleLink::enterCode(const QString &typed, int *triesLeft)
{
    const QByteArray t = typed.toLatin1();
    cpb1_code_res_t r;
    cpb1_pc_status_t st;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return CodeNotNow;
        r = cpb1_pc_enter_code(m_pc, t.constData());
        cpb1_pc_status(m_pc, &st);
    }
    if (triesLeft)
        *triesLeft = st.code_tries_left;
    QString code;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        if (st.code_ok && st.sas[0] && m_code.isEmpty())
            m_code = QStringLiteral("%1 %2").arg(QString::fromLatin1(st.sas, 3), QString::fromLatin1(st.sas + 3, 3));
        m_stats.code = m_code;
        m_stats.codeOk = st.code_ok;
        m_stats.codeTriesLeft = st.code_tries_left;
        code = m_code;
    }
    if (r == CPB1_CODE_OK)
        emit codeAccepted(code);
    if (r == CPB1_CODE_SENT) {
        m_codeSent = true;
        std::lock_guard<std::mutex> lk(m_mx);
        m_stats.codeChecking = true;
    }
    QMetaObject::invokeMethod(this, &BleLink::pump, Qt::QueuedConnection);   // ABORT(2) или очередь сообщений
    emit statsChanged();
    return CodeResult(r);
}

// ---------------------------------------------------------------- протокол 3

bool BleLink::sendMessage(const QByteArray &msg)
{
    const State s = state();
    if (s != Code && s != Ready && s != Connecting)
        return false;
    bool ok;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        ok = m_pc && cpb1_pc_send(m_pc, reinterpret_cast<const uint8_t *>(msg.constData()), size_t(msg.size()));
    }
    if (!ok)
        return false;
    m_outstanding.fetch_add(1);
    m_busy.store(true);
    m_lastUse = nowMs();
    QMetaObject::invokeMethod(this, &BleLink::pump, Qt::QueuedConnection);
    return true;
}

MwLink::RecvStatus BleLink::takeMessage(QByteArray *out, int waitMs)
{
    std::unique_lock<std::mutex> lk(m_mx);
    m_cv.wait_for(lk, std::chrono::milliseconds(std::max(0, waitMs)), [this] {
        const int s = m_state.load();
        return !m_in.empty() || s == Lost || s == Idle;
    });
    if (!m_in.empty()) {
        *out = std::move(m_in.front());
        m_in.pop_front();
        return MwLink::RecvStatus::Ok;
    }
    const int s = m_state.load();
    return (s == Lost || s == Idle) ? MwLink::RecvStatus::Error : MwLink::RecvStatus::Timeout;
}

void BleLink::dropMessages()
{
    std::lock_guard<std::mutex> lk(m_mx);
    for (auto &m : m_in) m.fill(0);
    m_in.clear();
}

// ---------------------------------------------------------------- насос (UI-поток)

void BleLink::pump()
{
    if (!m_radio)
        return;
    std::vector<uint8_t> frame(CPB1_PC_MTU_MAX);
    bool drop = false, gotAny = false;
    cpb1_pc_status_t st;
    {
        std::unique_lock<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return;
        while (m_radio->canWrite()) {
            const size_t cap = size_t(std::max(20, m_radio->mtu() - 3));
            const size_t n = cpb1_pc_next_frame(m_pc, frame.data(), std::min(cap, frame.size()));
            if (!n)
                break;
            const QByteArray f(reinterpret_cast<const char *>(frame.data()), int(n));
            pl.unlock();
            m_radio->write(f);          // может сразу прислать writable(): повторный pump() безопасен
            pl.lock();
            if (!m_pc)
                return;
        }
        for (size_t k; (k = cpb1_pc_peek(m_pc)) > 0;) {
            QByteArray m(int(k), Qt::Uninitialized);
            cpb1_pc_recv(m_pc, reinterpret_cast<uint8_t *>(m.data()), k);
            std::lock_guard<std::mutex> lk(m_mx);
            if (m_in.size() >= kInboxMax)
                m_in.pop_front();
            m_in.push_back(std::move(m));
            gotAny = true;
        }
        cpb1_pc_status(m_pc, &st);
        drop = cpb1_pc_drop_wanted(m_pc);
    }
    if (gotAny) {
        m_lastActivity.store(nowMs());
        m_cv.notify_all();
    }
    m_outstanding.store(int(st.outstanding));
    m_busy.store(st.outstanding > 0 || st.tx_prog || st.rx_prog || st.waiting_credit);
    updateStats();

    if (st.state == CPB1_PC_CODE && !m_codeAsked) {
        m_codeAsked = true;
        m_codeStart = nowMs();
        setState(Code);
        emit codeRequested();
    }
    if (st.state == CPB1_PC_READY && state() != Ready && !m_closing) {
        m_lastUse = nowMs();
        setState(Ready);
    }
    if (st.pair_new)
        checkPaired();
    if (st.state == CPB1_PC_ENDED && drop) {
        if (retryAfterWrongCode() || retryUnpaired())
            return;
        const QString text = endText();
        endSession(text, text.isEmpty());
    }
}

// v2, client §7.2: неверный код — новое соединение с тем же устройством и новый
// код с его экрана, всего kCodeAttempts. True: повтор запущен.
bool BleLink::retryAfterWrongCode()
{
    cpb1_pc_status_t st;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return false;
        cpb1_pc_status(m_pc, &st);
    }
    if (st.state != CPB1_PC_ENDED || st.error != CPB1_PC_E_WRONG_CODE || m_closing
        || m_attempt >= kCodeAttempts || !m_radio)
        return false;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        cpb1_pc_destroy(m_pc);       // стирает ключи
        m_pc = nullptr;
    }
    ++m_attempt;
    m_retrying = true;
    m_codeAsked = false;
    m_codeSent = false;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_stats.codeChecking = false;
        m_stats.codeOk = false;
        m_stats.codeAttempt = m_attempt;
        m_stats.codeTriesLeft = kCodeAttempts - m_attempt + 1;
        m_stats.codeSecondsLeft = 0;
    }
    qInfo() << "[BleLink] wrong code: reconnecting, attempt" << m_attempt << "of" << kCodeAttempts;
    emit codeWrong(m_attempt);
    scheduleReopen();
    return true;
}

// 0.3.41, client §7.5 п. 4: устройство не знает этот ПК (ABORT 10/3 на
// привязанный HELLO) — забыть запись этого ID и подключиться заново с кодом.
bool BleLink::retryUnpaired()
{
    cpb1_pc_status_t st;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return false;
        cpb1_pc_status(m_pc, &st);
    }
    if (st.state != CPB1_PC_ENDED || st.error != CPB1_PC_E_UNPAIRED || m_closing || m_noPairing || !m_radio)
        return false;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        cpb1_pc_destroy(m_pc);
        m_pc = nullptr;
    }
    const QString id = BlePairing::idFromName(m_chosen.name);
    int n = 0;
    if (!id.isEmpty())   // имя без ID: чья это запись, неизвестно — ничего не трогаем
        n = BlePairing::instance().forget(QStringLiteral("ble"), QByteArray(), id);
    qInfo() << "[BleLink] the device does not know this PC (reason" << st.reason << "): forgot" << n
            << "record(s), reconnecting with the code";
    m_noPairing = true;
    m_pairTry = false;
    m_pairKeys.clear();
    m_codeAsked = false;
    m_codeSent = false;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        m_stats.pairTrying = false;
        m_stats.paired = false;
    }
    emit pairingNotice(tr("The device no longer knows this PC. Type the code from the device screen"));
    scheduleReopen();
    return true;
}

// Разрыв и новое соединение с тем же устройством через kRetryDelayMs.
void BleLink::scheduleReopen()
{
    m_retrying = true;
    m_radio->close();
    setState(Connecting);
    emit statsChanged();
    QTimer::singleShot(kRetryDelayMs, this, &BleLink::reopen);
}

void BleLink::reopen()
{
    if (!m_retrying)
        return;
    m_retrying = false;
    if (state() != Connecting || !m_radio)
        return;
    m_connectStart = nowMs();
    m_lastActivity.store(nowMs());
    m_radio->open(m_chosen.handle);
}

void BleLink::updateStats()
{
    cpb1_pc_status_t st;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        if (!m_pc)
            return;
        cpb1_pc_status(m_pc, &st);
    }
    const qint64 t = nowMs();
    bool announceOffer = false;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        Stats &s = m_stats;
        const bool offerSeen = s.pairOffered;
        s.codeOk = st.code_ok;
        s.devConfirmed = st.dev_confirmed;
        s.hsVersion = st.hs_version;
        if (st.hs_version == 1)
            s.codeTriesLeft = st.code_tries_left;
        s.codeChecking = st.hs_version == 2 && m_codeSent && st.state != CPB1_PC_READY;
        if (st.device_name[0]) s.deviceName = QString::fromLatin1(st.device_name);
        s.deviceId = QString::fromLatin1(st.device_id);
        s.paired = st.paired && st.state == CPB1_PC_READY;
        s.pairTrying = m_pairTry && st.state != CPB1_PC_READY && st.state != CPB1_PC_ENDED;
        if (st.pair_offered && !s.pairRemembered && !offerSeen) {
            s.pairOffered = true;
            announceOffer = true;
        }
        s.mtu = st.mtu;
        s.rxProgress = st.rx_prog; s.rxDone = st.rx_done; s.rxTotal = st.rx_total;
        s.txProgress = st.tx_prog; s.txDone = st.tx_done; s.txTotal = st.tx_total;
        s.bytesTx = st.bytes_tx; s.bytesRx = st.bytes_rx;
        s.framesTx = st.frames_tx; s.framesRx = st.frames_rx;
        if (m_codeAsked && st.state == CPB1_PC_CODE) {
            const qint64 lim = st.hs_version == 2 ? CPB1_PC_T_CODE_MS : CPB1_PC_T_CODE1_MS;
            s.codeSecondsLeft = int(std::max<qint64>(0, lim - (t - m_codeStart)) / 1000);
        }
        const quint64 total = st.bytes_tx + st.bytes_rx;
        if (m_speed.empty() || t - m_speed.back().ms >= 250)
            m_speed.push_back({t, total});
        while (m_speed.size() > 2 && t - m_speed.front().ms > 2000)
            m_speed.pop_front();
        s.kBps = (m_speed.size() >= 2 && m_speed.back().ms > m_speed.front().ms)
            ? double(m_speed.back().bytes - m_speed.front().bytes) / 1.024 / double(m_speed.back().ms - m_speed.front().ms)
            : 0.0;
    }
    if (announceOffer)
        emit pairingNotice(tr("To connect without the code next time, tick «Запомнить этот ПК» on the device"));
    emit statsChanged();
}

void BleLink::onTimer()
{
    const qint64 t = nowMs();
    const State s = state();
    if (s == Scanning) {
        const int before = m_devices.size();
        for (int i = m_devices.size() - 1; i >= 0; --i)
            if (t - m_devices[i].lastSeenMs > kDeviceGoneMs)
                m_devices.removeAt(i);
        if (m_devices.size() != before) {
            markDuplicates();
            emit devicesChanged();
        }
        return;
    }
    if (s == Idle || s == Lost) {
        m_timer->stop();
        return;
    }
    bool havePc;
    {
        std::lock_guard<std::mutex> pl(m_pcMx);
        havePc = m_pc != nullptr;
        if (m_pc)
            cpb1_pc_tick(m_pc, now32());
    }
    if (s == Connecting && !havePc && t - m_connectStart > kConnectTimeoutMs) {
        endSession(tr("Could not connect. Move closer or press «Показаться ещё» on the device"), false);
        return;
    }
    if (m_closing && t > m_closeDeadline) {
        endSession(QString(), true);
        return;
    }
    if (s == Ready && !m_closing && t - m_lastUse > kIdleCloseMs && m_outstanding.load() == 0) {
        qInfo() << "[BleLink] idle for 9 min: closing the session (T_IDLE_CLOSE)";
        disconnectLink();
        return;
    }
    pump();
}

} // namespace MwBle
