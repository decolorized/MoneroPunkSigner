// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Диалог «Connect ColdPunk by Bluetooth» (ble_client.md §11): поиск и список
// имён (RSSI, «⚠ два устройства с одним именем»), «Connect», поле ввода кода
// с экрана устройства (свой код не показан до верного ввода, 3 попытки,
// обратный отсчёт T_CODE), «Код верный. Нажмите „Совпадает“ на
// устройстве», затем «Подключено: ColdPunk 1A2B-3C4D», прогресс
// «X KB of Y KB», скорость, «Disconnect».
//
// Линк общий (BleLink::instance()): окно можно закрыть, сессия останется.

#ifndef FEATHER_MWBLECONNECTDIALOG_H
#define FEATHER_MWBLECONNECTDIALOG_H

#include <QDialog>

class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;
class QTimer;

namespace MwBle {

class BleConnectDialog : public QDialog
{
    Q_OBJECT

public:
    explicit BleConnectDialog(QWidget *parent = nullptr);

    void setProgramName(const QString &name) { m_programName = name; }
    // Из операций (мастер, сверка): сразу начать поиск и закрыть окно, как
    // только сессия готова.
    void setConnectAndClose(bool on) { m_connectAndClose = on; }

    // Линк уже готов — true сразу. Иначе модально показывает диалог и
    // возвращает, готов ли линк после его закрытия.
    static bool ensureConnected(QWidget *parent);

protected:
    void showEvent(QShowEvent *event) override;

private slots:
    void onSearchClicked();
    void onConnectClicked();
    void onStateChanged(int state);
    void onDevicesChanged();
    void onCodeEntered();
    void refresh();

private:
    void startSearch();

    QLabel      *m_intro = nullptr;
    QListWidget *m_list = nullptr;
    QLabel      *m_dup = nullptr;
    QPushButton *m_search = nullptr;
    QPushButton *m_connect = nullptr;
    QLabel      *m_title = nullptr;
    QLabel      *m_code = nullptr;
    QLabel      *m_codeText = nullptr;
    QWidget     *m_codeRow = nullptr;
    QLineEdit   *m_codeEdit = nullptr;
    QPushButton *m_codeBtn = nullptr;
    QString      m_codeNote;
    QString      m_pairNote;     // 0.3.41: «поставьте галочку…» / «устройство запомнило…»
    QLabel      *m_status = nullptr;
    QProgressBar *m_progress = nullptr;
    QLabel      *m_details = nullptr;
    QLabel      *m_foot = nullptr;
    QTimer      *m_timer = nullptr;
    QString      m_programName = QStringLiteral("MoneroPunkSigner");
    bool         m_connectAndClose = false;
    bool         m_autoStarted = false;
    qint64       m_scanStart = 0;
};

} // namespace MwBle

#endif // FEATHER_MWBLECONNECTDIALOG_H
