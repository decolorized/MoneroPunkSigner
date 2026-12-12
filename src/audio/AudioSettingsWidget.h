// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Страница настроек «ColdPunk sound link»: микрофон, динамик,
// «Макс. громкость», состояние звуковой сессии и кнопка
// «Connect…» / «Disconnect». Изменения сразу сохраняются (AudioPrefs)
// и действуют со следующего подключения.

#ifndef FEATHER_MWAUDIOSETTINGSWIDGET_H
#define FEATHER_MWAUDIOSETTINGSWIDGET_H

#include <QWidget>

class QComboBox;
class QLabel;
class QPushButton;
class QSpinBox;

namespace MwAudio {

class AudioSettingsWidget : public QWidget
{
    Q_OBJECT

public:
    explicit AudioSettingsWidget(QWidget *parent = nullptr);

private:
    void fillDevices();
    void save();
    void checkBluetooth();
    void refreshState();

    QComboBox   *m_in = nullptr;
    QComboBox   *m_out = nullptr;
    QSpinBox    *m_maxVol = nullptr;
    QLabel      *m_bt = nullptr;
    QLabel      *m_state = nullptr;
    QPushButton *m_btnConnect = nullptr;
    bool         m_filling = false;
};

} // namespace MwAudio

#endif // FEATHER_MWAUDIOSETTINGSWIDGET_H
