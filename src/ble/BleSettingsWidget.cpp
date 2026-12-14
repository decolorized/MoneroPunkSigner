// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "BleSettingsWidget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

#include "BleConnectDialog.h"
#include "BleLink.h"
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
    lay->addLayout(form);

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
    m_filling = false;

    connect(m_backend, &QComboBox::currentIndexChanged, this, &BleSettingsWidget::save);
    connect(m_helper, &QLineEdit::editingFinished, this, &BleSettingsWidget::save);
    connect(m_fast, &QCheckBox::toggled, this, &BleSettingsWidget::save);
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
    BleLink *link = BleLink::instance();
    switch (link->state()) {
    case BleLink::Ready:
        m_state->setText(tr("Connected: %1").arg(link->describe()));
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

} // namespace MwBle
