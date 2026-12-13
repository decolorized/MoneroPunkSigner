// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// «Verify wallet on ColdPunk»: REQ 3 (ColdPunk tools/docs/audio_link.md §11.3).
// Устройство после «Да» на экране отдаёт адрес и ОТКРЫТЫЕ ключи кошелька
// (ничего секретного). Окно сравнивает их с открытым в Feather кошельком
// и крупно показывает адрес для сверки с экраном устройства.
// Работает по USB (HID), по звуку и по Bluetooth (общие линки).

#ifndef FEATHER_COLDPUNKVERIFYDIALOG_H
#define FEATHER_COLDPUNKVERIFYDIALOG_H

#include <QDialog>

class QComboBox;
class QLabel;
class QPushButton;
class Wallet;
namespace MwLink { class HidOperation; }

class ColdPunkVerifyDialog : public QDialog
{
public:
    explicit ColdPunkVerifyDialog(Wallet *wallet, QWidget *parent = nullptr);
    ~ColdPunkVerifyDialog() override;

private:
    void ask();
    void setBusy(bool busy, const QString &status);
    void showResult(const QByteArray &json);

    Wallet      *m_wallet;
    QComboBox   *m_via = nullptr;
    QPushButton *m_btnAsk = nullptr;
    QLabel      *m_status = nullptr;
    QLabel      *m_verdict = nullptr;
    QLabel      *m_address = nullptr;
    QLabel      *m_details = nullptr;
    MwLink::HidOperation *m_op = nullptr;
};

#endif // FEATHER_COLDPUNKVERIFYDIALOG_H
