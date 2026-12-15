// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// AudioLink — звуковой линк CPA1 с ColdPunk (ColdPunk tools/docs/audio_link.md).
//
// Один на всё приложение (instance()): подключение, ввод 6-значного кода с
// экрана устройства ОДИН раз за подключение, дальше сессия живёт до
// «Отключить» или потери связи. v6.0 (§6.7, §7.1): сначала вызов «R2-D2» —
// до 7 свистящих кадров CALL (−36 … −12 dBFS); устройство 0.3.42+ отвечает
// ANSWER, и сразу спрашиваем код (HELLO v2 на уровне ответа, профили A0/C0).
// Нет ответа — прошивка старше: как в v5.0 (§10.4): пробная HELLO v1;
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
#include <QStringList>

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
        Calling,        // вызов CALL (stats.callTry из 7) или пробная HELLO; громкость растёт по шагам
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
        // вызов «R2-D2» (v6.0)
        int     callTry = 0;          // номер CALL в эфире 1..7 (0 — не было)
        bool    answered = false;     // устройство ответило на вызов
        bool    callFallback = false; // 7 вызовов без ответа: прошивка до 0.3.42
        float   callLevel = 0.0f;     // уровень CALL, на который ответили
        float   answerSnr = 0.0f;     // ОСШ ответа у нас
        float   callSnr = 0.0f;       // ОСШ нашего CALL у устройства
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

    // Отладка (§14 п. 10). Журнал пишется всегда: в память (последние строки),
    // в файл <dir>/coldpunk_audio.log и сигналом debugLine. Запись звука
    // (WAV каждой пачки и окна ответа) — только если включить её явно; папка
    // <dir>/coldpunk_audio_<дата-время>/ создаётся при подключении.
    void setDebugDir(const QString &dir);
    QString debugDir() const;
    void setRecordAudio(bool on) { m_record.store(on); }
    bool recordAudio() const { return m_record.load(); }
    QString recordingDir() const;               // папка текущей записи (пусто — нет)
    QStringList debugLog() const;               // последние строки журнала
    QString debugLogPath() const;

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
    void debugLine(const QString &line);  // строка журнала отладки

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
    void log(const QString &line);
    void saveWav(const QString &name, const int16_t *x, size_t n);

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
    QString m_debugDir, m_recDir;
    QStringList m_log;
    std::atomic_bool m_record{false};
    int m_turnNo = 0;
};

} // namespace MwAudio

#endif // FEATHER_MWAUDIOLINK_H
