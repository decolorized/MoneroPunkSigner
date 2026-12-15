// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "BleSettingsWidget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

#include "BleConnectDialog.h"
#include "BleLink.h"
#include "BlePairing.h"
#include "PairProtect.h"
#include "BlePrefs.h"

namespace MwBle {

BleSettingsWidget::BleSettingsWidget(QWidget *parent)
    : QWidget(parent)
{
    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);
    auto *form = new QFormLayout();
    m_backend = new QComboBox(this);
    m_backend->addItem(tr("Automatic"), int(Backend::Auto));
    m_backend->addItem(tr("System Bluetooth"), int(Backend::System));
    m_backend->addItem(tr("Helper program"), int(Backend::Helper));
    m_helper = new QLineEdit(this);
    m_helper->setPlaceholderText(QStringLiteral("python3 cpb1_courier.py helper --coldpunk <ColdPunk folder>"));
    m_helper->setToolTip(tr("A program that only relays Bluetooth frames (stdin/stdout JSON). The session, "
                            "the code and the encryption stay in this program, so the helper needs no trust."));
    m_fast = new QCheckBox(tr("Fast writes (Write Without Response)"), this);
    m_fast->setToolTip(tr("Several times faster (recommended). If the link keeps dropping during transfers "
                          "on your computer, turn it off: slower, but every frame is acknowledged."));
    form->addRow(tr("Bluetooth:"), m_backend);
    form->addRow(tr("Helper command:"), m_helper);
    form->addRow(QString(), m_fast);
    m_pairing = new QCheckBox(tr("Connect to paired devices without the code"), this);
    m_pairing->setToolTip(tr("ColdPunk firmware 0.3.41+: after a connection with the code the device offers "
                             "«Запомнить этот ПК». Once ticked, later connections need no code; both sides "
                             "prove their keys. Signing is still confirmed on the device."));
    form->addRow(QString(), m_pairing);
    auto *prow = new QHBoxLayout();
    m_pairInfo = new QLabel(this);
    m_pairInfo->setWordWrap(true);
    m_forget = new QPushButton(tr("Forget paired devices"), this);
    prow->addWidget(m_pairInfo, 1);
    prow->addWidget(m_forget);
    lay->addLayout(form);
    lay->addLayout(prow);

    m_note = new QLabel(this);
    m_note->setWordWrap(true);
    m_note->setStyleSheet(QStringLiteral("color: gray;"));
    lay->addWidget(m_note);

    auto *row = new QHBoxLayout();
    m_state = new QLabel(this);
    m_state->setWordWrap(true);
    m_btn = new QPushButton(this);
    row->addWidget(m_state, 1);
    row->addWidget(m_btn);
    lay->addLayout(row);

    m_filling = true;
    const BlePrefs p = blePrefs();
    m_backend->setCurrentIndex(qMax(0, m_backend->findData(int(p.backend))));
    m_helper->setText(p.helperCommand);
    m_fast->setChecked(p.fastWrites);
    m_pairing->setChecked(p.pairing);
    m_filling = false;

    connect(m_backend, &QComboBox::currentIndexChanged, this, &BleSettingsWidget::save);
    connect(m_helper, &QLineEdit::editingFinished, this, &BleSettingsWidget::save);
    connect(m_fast, &QCheckBox::toggled, this, &BleSettingsWidget::save);
    connect(m_pairing, &QCheckBox::toggled, this, &BleSettingsWidget::save);
    connect(m_forget, &QPushButton::clicked, this, [this] {
        BlePairing &store = BlePairing::instance();
        const auto r = QMessageBox::question(this, tr("Forget paired devices"),
            tr("Delete this PC's pairing key and the list of paired devices (%1), with its key in the "
               "TPM or the OS keyring?\n\n"
               "Every device will ask for the code again. The file is shared with mwlink, so it "
               "forgets them too. On the device the PC is removed in Settings → «Привязанные ПК».")
                .arg(QDir::toNativeSeparators(store.path())));
        if (r != QMessageBox::Yes)
            return;
        store.forgetAll();
        refreshPairing();
    });
    connect(BleLink::instance(), &BleLink::pairingNotice, this, &BleSettingsWidget::refreshPairing);
    connect(m_btn, &QPushButton::clicked, this, [this] {
        BleLink *link = BleLink::instance();
        const BleLink::State s = link->state();
        if (s == BleLink::Connecting || s == BleLink::Code || s == BleLink::Ready) {
            link->disconnectLink();
        } else {
            BleConnectDialog dlg(this);
            dlg.exec();
        }
        refreshState();
    });
    connect(BleLink::instance(), &BleLink::stateChanged, this, &BleSettingsWidget::refreshState);
    refreshState();
}

void BleSettingsWidget::save()
{
    if (m_filling)
        return;
    BlePrefs p;
    p.backend = Backend(m_backend->currentData().toInt());
    p.helperCommand = m_helper->text().trimmed();
    p.fastWrites = m_fast->isChecked();
    p.pairing = m_pairing->isChecked();
    setBlePrefs(p);
    refreshState();
}

void BleSettingsWidget::refreshState()
{
    const Backend b = Backend(m_backend->currentData().toInt());
    m_helper->setEnabled(b != Backend::System);
    m_fast->setEnabled(haveSystemBluetooth() && b != Backend::Helper);
    if (!haveSystemBluetooth())
        m_note->setText(tr("This build has no system Bluetooth support: use the helper program "
                           "(python3 cpb1_helper.py)."));
    else
        m_note->setText(tr("Automatic: the computer's own Bluetooth (Windows 10+, BlueZ on Linux, "
                           "Core Bluetooth on macOS). The helper program is only a fallback."));
    refreshPairing();
    BleLink *link = BleLink::instance();
    switch (link->state()) {
    case BleLink::Ready:
        m_state->setText(link->stats().paired ? tr("Connected (paired, no code): %1").arg(link->describe())
                                              : tr("Connected: %1").arg(link->describe()));
        m_btn->setText(tr("Disconnect"));
        break;
    case BleLink::Connecting:
    case BleLink::Code:
        m_state->setText(tr("Connecting…"));
        m_btn->setText(tr("Cancel"));
        break;
    case BleLink::Lost:
        m_state->setText(tr("Not connected: %1").arg(link->lastError()));
        m_btn->setText(tr("Connect…"));
        break;
    default:
        m_state->setText(tr("Not connected."));
        m_btn->setText(tr("Connect…"));
        break;
    }
}

void BleSettingsWidget::refreshPairing()
{
    BlePairing &store = BlePairing::instance();
    if (!store.usable()) {
        m_pairing->setEnabled(false);
        m_forget->setEnabled(false);
        m_pairInfo->setText(tr("Pairing is turned off (COLDPUNK_PAIRING=off)."));
        return;
    }
    m_pairing->setEnabled(true);
    const QString prot = store.protection();
    m_forget->setEnabled(QFile::exists(store.path()));
    if (prot == QLatin1String("locked")) {
        m_pairInfo->setText(tr("The pairing file cannot be opened on this computer (made on another PC or user, "
                               "or the TPM was cleared). Pairing is off. To start again: «Forget paired devices», "
                               "then remove this PC on the device and pair again."));
        m_pairInfo->setToolTip(store.lockedReason());
        return;
    }
    m_pairInfo->setToolTip(QDir::toNativeSeparators(store.path()));
    const QList<BlePairing::Record> devs = store.devices(QStringLiteral("ble"));
    QStringList names;
    for (const BlePairing::Record &r : devs)
        names << (r.name.isEmpty() ? (r.deviceId.isEmpty() ? tr("unnamed") : r.deviceId) : r.name);
    QString text = devs.isEmpty() ? tr("No paired devices.")
                                  : tr("Paired: %1").arg(names.join(QStringLiteral(", ")));
    if (!prot.isEmpty())   // §7.6: показать защиту файла
        text += QStringLiteral(" ") + (prot == QLatin1String("none")
            ? tr("The pairing file is not encrypted (no TPM, DPAPI or OS keyring here): only file permissions protect it.")
            : tr("The pairing file is encrypted: %1.").arg(pairProtectTitle(prot)));
    m_pairInfo->setText(text);
}

} // namespace MwBle
