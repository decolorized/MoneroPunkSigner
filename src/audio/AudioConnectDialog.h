// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Диалог «Connect ColdPunk by sound» (audio_link.md §14): выбор микрофона и
// динамика, «Макс. громкость», «Connect» / «Disconnect», крупный код сессии
// с текстом «сверьте и нажмите „Совпадает“ на устройстве», уровень входа,
// профиль, ОСШ, громкость, скорость, прогресс «X KB of Y KB», подсказки.
//
// Линк общий (AudioLink::instance()): диалог можно закрыть, сессия
// останется; повторное открытие показывает текущее состояние.

#ifndef FEATHER_MWAUDIOCONNECTDIALOG_H
#define FEATHER_MWAUDIOCONNECTDIALOG_H

#include <QDialog>

class QComboBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTimer;

namespace MwAudio {

class AudioConnectDialog : public QDialog
{
    Q_OBJECT

public:
    explicit AudioConnectDialog(QWidget *parent = nullptr);

    // Имя программы, которое увидит устройство (до 32 ASCII).
    void setProgramName(const QString &name) { m_programName = name; }

    // Для вызова из операций (мастер, сверка кошелька): сразу начать
    // подключение с сохранёнными устройствами и закрыть окно, как только
    // код подтверждён на устройстве.
    void setConnectAndClose(bool on) { m_connectAndClose = on; }

    // Звуковой линк уже готов — true сразу. Иначе модально показывает этот
    // диалог в режиме setConnectAndClose(true) и возвращает, готов ли линк
    // после его закрытия.
    static bool ensureConnected(QWidget *parent);

protected:
    void showEvent(QShowEvent *event) override;

private slots:
    void onConnectClicked();
    void onStateChanged(int state);
    void refresh();
    void onHint(const QString &text);

private:
    void fillDevices();
    void startConnect();
    void checkBluetooth();
    static QString fmtKb(quint32 bytes);

    QComboBox   *m_in = nullptr;
    QComboBox   *m_out = nullptr;
    QSpinBox    *m_maxVol = nullptr;
    QPushButton *m_btn = nullptr;
    QLabel      *m_bt = nullptr;
    QLabel      *m_code = nullptr;
    QLabel      *m_codeText = nullptr;
    QLabel      *m_status = nullptr;
    QLabel      *m_details = nullptr;
    QLabel      *m_hint = nullptr;
    QProgressBar *m_level = nullptr;
    QProgressBar *m_progress = nullptr;
    QTimer      *m_timer = nullptr;
    QString      m_programName = QStringLiteral("MoneroPunkSigner");
    bool         m_connectAndClose = false;
    bool         m_autoStarted = false;
};

} // namespace MwAudio

#endif // FEATHER_MWAUDIOCONNECTDIALOG_H
