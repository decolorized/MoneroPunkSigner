// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// AudioLink — звуковой линк CPA1 с ColdPunk (ColdPunk tools/docs/audio_link.md).
//
// Один на всё приложение (instance()): подключение, ввод 6-значного кода с
// экрана устройства ОДИН раз за подключение, дальше сессия живёт до
// «Отключить» или потери связи. v5.0 (§10.4): сначала пробная HELLO v1;
// прошивка 0.3.40 отвечает ABORT(3) — тогда спрашиваем код (Code), шлём
// HELLO v2 с PAKE (Checking), код проверяет само устройство; неверный —
// снова Code с «попытка N из 3». Старая прошивка (0.3.38–0.3.39): v1 —
// ввод кода после REVEAL и «Совпадает» на устройстве (§10.7). Любые
// операции протокола 3 (HidOperation, визард) идут через AudioTransport
// поверх текущего линка и не начинают новое рукопожатие.
//
// Внутри — поток, который крутит ход §7.2: пачка ПК -> ожидание ответа ->
// пачка ПК ..., опрос через 1 или 5 с. Протокол (сессия, блоки, ACK,
// адаптация) — C-ядро src/cpa1/cpa1_pc.c, звук — AudioBackend.
//
// Сигналы испускаются из потока линка: подключайтесь обычным connect()
// (для получателя в UI-потоке Qt сам поставит их в очередь).

#ifndef FEATHER_MWAUDIOLINK_H
#define FEATHER_MWAUDIOLINK_H

#include <QByteArray>
#include <QObject>
#include <QSet>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "AudioBackend.h"
#include "ITransport.h"

struct cpa1_pc;   // src/cpa1/cpa1_pc.h

namespace MwAudio {

class AudioLink : public QObject
{
    Q_OBJECT

public:
    enum State {
        Idle = 0,       // не подключено
        Calling,        // ждём ответа устройства (пробная HELLO); громкость растёт по шагам
        Code,           // ввести код с экрана устройства (v1: затем «Совпадает» на устройстве)
        Ready,          // код подтверждён, канал зашифрован
        Lost,           // связь потеряна / сессия закрыта (см. lastError())
        Checking,       // v2: «Проверка кода…» (или сообщаем устройству о неверном коде)
    };
    Q_ENUM(State)

    struct Stats {
        State   state = Idle;
        QString code;                 // v1: "891 803", только после верного ввода
        int     hs = 0;               // рукопожатие устройства: 0 неизвестно, 1 (0.3.38–39), 2 (0.3.40+)
        bool    codeOk = false;       // код верный (v2: устройство доказало, что знает его)
        bool    codeWrong = false;    // v2: последний введённый код неверный
        int     codeAttempt = 1;      // номер попытки 1..3
        bool    devConfirmed = false; // устройство подтвердило (v1: нажали «Совпадает»)
        int     codeTriesLeft = 3;
        int     profTx = 2, ctrlTx = 1, profRx = 0;
        float   levelDbfs = -36.0f;   // моя громкость
        float   snrDb = 0.0f;         // ОСШ ответа устройства
        float   sigDbfs = -100.0f;    // уровень устройства в микрофоне
        float   inputDbfs = -100.0f;  // индикатор уровня входа
        bool    rxProgress = false; quint32 rxDone = 0, rxTotal = 0;   // §9.1, байты файла
        bool    txProgress = false; quint32 txDone = 0, txTotal = 0;
        quint32 bursts = 0, timeouts = 0, blocksBad = 0, blocksRx = 0;
        bool    peerBusy = false;
        double  kbps = 0.0;           // за последние 2 пачки с данными
    };

    static AudioLink *instance();

    // Начать подключение (UI-поток). backend — звук (обычно QtAudioBackend).
    // maxVolumePct — «Макс. громкость» 10..100 (70 = −9 dBFS).
    bool connectLink(std::unique_ptr<AudioBackend> backend, int maxVolumePct,
                     const QString &programName, QString *error);
    // «Отключить»: SEALED{CLOSE} устройству (если сессия есть), до
    // подтверждения — ABORT(2) («Отмена», §10.4), стоп звука.
    void disconnectLink();

    // Пользователь ввёл код с экрана устройства. Пробелы и прочее
    // игнорируются. Любой поток; ответ сразу. v2: CodeChecking — код ушёл на
    // проверку, итог придёт состоянием (Ready / снова Code с codeWrong /
    // Lost после 3 неверных). v1: CodeOk / CodeWrong / CodeFailed сразу.
    enum CodeResult { CodeOk = 0, CodeWrong, CodeFailed, CodeFormat, CodeNotNow, CodeChecking };
    CodeResult enterCode(const QString &typed, int *triesLeft = nullptr);
    // v1: срок на ввод кода и «Совпадает» (T_CODE: устройство ждёт 120 с).
    // v2 устройство ждёт ввода сколько угодно (код на экране, связи нет).
    static constexpr int kCodeTimeoutMs = 125000;

    State   state() const { return State(m_state.load()); }
    bool    isReady() const { return state() == Ready; }
    QString code() const;
    QString lastError() const;
    QString describe() const;
    Stats   stats() const;

    // --- для AudioTransport (любой поток) ---------------------------------
    bool sendMessage(const QByteArray &msg);
    // Следующее сообщение протокола 3 (включая LOG). Timeout — ничего за
    // waitMs; Error — линк мёртв.
    MwLink::RecvStatus takeMessage(QByteArray *out, int waitMs);
    void dropMessages();
    // Байты в пути (в любую сторону) или запросы без ответа.
    bool busy() const { return m_busy.load(); }
    int  outstanding() const { return m_outstanding.load(); }
    qint64 msSinceActivity() const;

signals:
    void stateChanged(int state);
    void codeRequested();                 // просить ввести код (v2: на каждую попытку)
    void codeAccepted(const QString &code);   // v1: код введён верно (v2: стало Ready)
    void statsChanged();
    // Подсказка пользователю (§14 п. 9). Одна и та же — один раз за подключение.
    void hint(const QString &text);
    void linkLost(const QString &reason);

private:
    explicit AudioLink(QObject *parent = nullptr);
    ~AudioLink() override;

    void run(int maxVolumePct, QByteArray name);
    // Своя пачка и ответ на неё (ход §7.2). Возвращает cpa1_pc_turn_end();
    // INT_MIN — прервано stop / ошибка звука. *answered — устройство ответило.
    int  turn(::cpa1_pc *pc, std::unique_lock<std::mutex> &pcl, std::vector<int16_t> &burst,
              std::vector<int16_t> &cap, const std::atomic_bool &stop, bool *answered, bool *hdrFail,
              bool *lastBurst);
    void setState(State s);
    void fail(const QString &why);
    void emitHint(const QString &text);

    std::unique_ptr<AudioBackend> m_backend;
    std::mutex        m_pcMx;               // ядро cpa1_pc (поток линка и enterCode)
    ::cpa1_pc        *m_pc = nullptr;
    std::atomic_bool  m_kick{false};        // разбудить паузу опроса
    std::thread       m_thread;
    std::atomic_bool  m_stop{false};
    std::atomic_int   m_state{Idle};
    std::atomic_bool  m_busy{false};
    std::atomic_int   m_outstanding{0};
    std::atomic<qint64> m_lastActivity{0};

    mutable std::mutex      m_mx;           // всё ниже
    std::condition_variable m_cv;           // новое исходящее / входящее / стоп
    std::deque<QByteArray>  m_out;          // ждут передачи в поток линка
    std::deque<QByteArray>  m_in;           // приняты от устройства
    Stats   m_stats;
    QString m_code, m_error, m_describe;
    QSet<QString> m_hintsShown;
};

} // namespace MwAudio

#endif // FEATHER_MWAUDIOLINK_H
