// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleLink — линк CPB1 по Bluetooth LE с ColdPunk (ColdPunk
// tools/docs/ble_link.md v2.1, ble_client.md v2.1).
//
// Один на всё приложение (instance()), живёт в UI-потоке: радио (BleRadio)
// требует цикла событий Qt. Поиск -> выбор имени -> соединение без
// сопряжения -> INFO (версия рукопожатия) ->
//   версия 2 (0.3.40+): пользователь ВВОДИТ 6 цифр с экрана устройства ->
//     HELLO/HELLO_R/CONFIRM (PAKE, код проверяет устройство) -> READY.
//     Неверный код рвёт соединение; BleLink сам переподключается к тому же
//     устройству и снова спрашивает НОВЫЙ код, всего 3 попытки (client §7.2);
//   привязка (0.3.41, §7.5, необязательная): после сессии с кодом программа
//     предлагает устройству запомнить ПК (PAIR_OFFER); если на устройстве
//     поставили галочку, приходит PAIRED и ключ устройства сохраняется в
//     BlePairing. Следующие соединения с ним — привязанный HELLO без кода.
//     Устройство не знает ПК (ABORT 10/3) — запись забывается, новое
//     соединение с кодом; ключ не сошёлся — ошибка, на код НЕ переходим;
//   версия 1 (0.3.39): HELLO/HELLO_R/REVEAL -> ввод кода (3 попытки) и
//     «Совпадает» на устройстве -> READY.
// Дальше сессия живёт до
// «Отключить», обрыва или 9 минут без действий (T_IDLE_CLOSE); любые операции
// протокола 3 (HidOperation, мастер) идут через BleTransport поверх неё.
//
// Протокол (кадры, кредиты, записи, ключи, SEALED) — C-ядро src/cpb1/cpb1_pc.c.
// sendMessage()/takeMessage() можно звать из любого потока (BleTransport
// работает в потоке операции).

#ifndef FEATHER_MWBLELINK_H
#define FEATHER_MWBLELINK_H

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>

#include "BleRadio.h"
#include "ITransport.h"

struct cpb1_pc;   // src/cpb1/cpb1_pc.h
class QTimer;

namespace MwBle {

class BleLink : public QObject
{
    Q_OBJECT

public:
    enum State {
        Idle = 0,       // радио не занято
        Scanning,       // поиск, список устройств обновляется
        Connecting,     // соединение, INFO, подписка TX, HELLO -> HELLO_R
        Code,           // ввести код с экрана устройства (v2: затем проверка кода;
                        // v1: затем «Совпадает» на устройстве)
        Ready,          // сессия подтверждена, канал зашифрован
        Lost,           // обрыв / ошибка / сессия закрыта (lastError())
    };
    Q_ENUM(State)

    struct Device {
        QString name;          // «ColdPunk 1A2B-3C4D»
        QString handle;        // для BleRadio::open()
        int     rssi = -100;
        qint64  lastSeenMs = 0;
        bool    duplicate = false;   // то же имя с другого адреса (§4.1): сверять код внимательно
    };

    struct Stats {
        State   state = Idle;
        int     hsVersion = 0;        // версия рукопожатия из INFO (1 / 2)
        QString code;                 // v1: «791 840», только после верного ввода
        bool    codeOk = false;
        bool    codeChecking = false; // v2: код отправлен, устройство проверяет
        bool    devConfirmed = false; // v1: на устройстве нажали «Совпадает»
        int     codeTriesLeft = 3;    // v1: попытки ввода; v2: оставшиеся соединения
        int     codeAttempt = 1;      // v2: номер попытки (соединения) 1..3
        int     codeSecondsLeft = 0;  // до T_CODE
        QString deviceName, deviceId; // из HELLO_R / CONFIRMED
        bool    paired = false;       // 0.3.41: соединение по привязке, без кода
        bool    pairTrying = false;   // идёт привязанный HELLO
        bool    pairOffered = false;  // ушло PAIR_OFFER: ждём галочку на устройстве
        bool    pairRemembered = false; // пришло PAIRED, ключ сохранён
        int     mtu = 23;
        bool    rxProgress = false; quint32 rxDone = 0, rxTotal = 0;   // §7.2, байты сообщения
        bool    txProgress = false; quint32 txDone = 0, txTotal = 0;
        quint64 bytesTx = 0, bytesRx = 0;
        quint32 framesTx = 0, framesRx = 0;
        double  kBps = 0.0;           // КБ/с за последние ~2 с
        QString radio;                // «Qt Bluetooth» / «helper …»
    };

    static BleLink *instance();

    // Поиск (UI-поток). Радио переходит к линку (одно на приложение).
    bool startScan(std::unique_ptr<BleRadio> radio, QString *error);
    void stopScan();
    QList<Device> devices() const;

    // Соединиться с устройством из devices(). programName — до 32 ASCII,
    // его покажет устройство рядом с кодом.
    bool connectTo(const Device &dev, const QString &programName, QString *error);
    // «Отключить» / «Отмена»: после READY SEALED{CLOSE(0)}, до — ABORT(2);
    // через ≤ 300 мс разрыв (ble_client.md §7).
    void disconnectLink();

    // Код с экрана устройства (§8.4). Пробелы и прочее игнорируются.
    // v2: CodeSent — код ушёл на проверку (дальше Ready или codeWrong()).
    enum CodeResult { CodeOk = 0, CodeWrong, CodeFailed, CodeFormat, CodeNotNow, CodeSent };
    CodeResult enterCode(const QString &typed, int *triesLeft = nullptr);

    State   state() const { return State(m_state.load()); }
    bool    isReady() const { return state() == Ready; }
    QString code() const;
    QString lastError() const;
    QString describe() const;
    Stats   stats() const;

    // --- для BleTransport (любой поток) -----------------------------------
    bool sendMessage(const QByteArray &msg);
    MwLink::RecvStatus takeMessage(QByteArray *out, int waitMs);
    void dropMessages();
    bool busy() const { return m_busy.load(); }
    int  outstanding() const { return m_outstanding.load(); }
    qint64 msSinceActivity() const;

    static constexpr int kConnectTimeoutMs = 15000;       // T_CONNECT
    static constexpr int kIdleCloseMs = 9 * 60 * 1000;    // T_IDLE_CLOSE
    static constexpr int kDeviceGoneMs = 10000;           // строка списка без рекламы
    static constexpr int kCodeAttempts = 3;               // v2: соединений с неверным кодом (client §7.2)
    static constexpr int kRetryDelayMs = 1500;            // v2: пауза перед новым соединением

signals:
    void stateChanged(int state);
    void devicesChanged();
    void codeRequested();
    void codeAccepted(const QString &code);
    // v2: код неверный, идёт новое соединение; attempt — номер следующей попытки (2..3).
    void codeWrong(int attempt);
    void statsChanged();
    void linkLost(const QString &reason);
    void scanProblem(const QString &text);
    // 0.3.41: сообщение о привязке для пользователя («Устройство запомнило этот ПК…»).
    void pairingNotice(const QString &text);

private slots:
    void pump();
    void onTimer();

private:
    explicit BleLink(QObject *parent = nullptr);
    ~BleLink() override;

    void setState(State s);
    void fail(const QString &why);
    void endSession(const QString &why, bool normal);
    void onSeen(const QString &name, const QString &handle, int rssi);
    void onOpened(int mtu, const QByteArray &info);
    void onFrame(const QByteArray &frame);
    void onRadioClosed(const QString &why);
    bool retryAfterWrongCode();
    bool retryUnpaired();
    void scheduleReopen();
    void setupPairing(cpb1_pc *pc, uint8_t infoFlags);
    void checkPaired();
    void reopen();
    void updateStats();
    void markDuplicates();
    QString endText() const;

    std::unique_ptr<BleRadio> m_radio;
    QTimer *m_timer = nullptr;
    QList<Device> m_devices;
    Device  m_chosen;
    QByteArray m_program;
    qint64  m_connectStart = 0;
    qint64  m_codeStart = 0;
    qint64  m_lastUse = 0;
    bool    m_closing = false;        // наш «Отключить»: ждём, пока уйдут кадры
    qint64  m_closeDeadline = 0;
    bool    m_codeAsked = false;
    bool    m_codeSent = false;       // v2: HELLO с кодом ушёл
    int     m_attempt = 1;            // v2: попытка (соединение) 1..kCodeAttempts
    bool    m_retrying = false;       // v2: разрыв после неверного кода, ждём нового соединения
    bool    m_noPairing = false;      // 0.3.41: устройство не знает ПК — это соединение с кодом
    bool    m_pairTry = false;        // это соединение — привязанный HELLO
    QList<QByteArray> m_pairKeys;     // ключи устройств, которыми проверяли HELLO_R

    mutable std::mutex m_pcMx;        // ядро (UI-поток и поток операции)
    ::cpb1_pc *m_pc = nullptr;

    std::atomic_int    m_state{Idle};
    std::atomic_bool   m_busy{false};
    std::atomic_int    m_outstanding{0};
    std::atomic<qint64> m_lastActivity{0};

    mutable std::mutex      m_mx;     // всё ниже
    std::condition_variable m_cv;
    std::deque<QByteArray>  m_in;
    Stats   m_stats;
    QString m_code, m_error;
    struct Sample { qint64 ms; quint64 bytes; };
    std::deque<Sample> m_speed;
};

} // namespace MwBle

#endif // FEATHER_MWBLELINK_H
