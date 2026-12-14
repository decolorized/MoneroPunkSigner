// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Блок «Bluetooth» на странице настроек ColdPunk: какое радио (Qt Bluetooth
// или помощник, ble_client.md §5.6), команда помощника, быстрая запись,
// привязка без кода (0.3.41, §7.5) и «Forget paired devices»,
// состояние сессии и «Connect…» / «Disconnect». Сохраняется сразу
// (BlePrefs), действует со следующего подключения.

#ifndef FEATHER_MWBLESETTINGSWIDGET_H
#define FEATHER_MWBLESETTINGSWIDGET_H

#include <QWidget>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;

namespace MwBle {

class BleSettingsWidget : public QWidget
{
    Q_OBJECT

public:
    explicit BleSettingsWidget(QWidget *parent = nullptr);

private:
    void save();
    void refreshState();
    void refreshPairing();

    QComboBox   *m_backend = nullptr;
    QLineEdit   *m_helper = nullptr;
    QCheckBox   *m_fast = nullptr;
    QCheckBox   *m_pairing = nullptr;
    QPushButton *m_forget = nullptr;
    QLabel      *m_pairInfo = nullptr;
    QLabel      *m_note = nullptr;
    QLabel      *m_state = nullptr;
    QPushButton *m_btn = nullptr;
    bool         m_filling = false;
};

} // namespace MwBle

#endif // FEATHER_MWBLESETTINGSWIDGET_H
