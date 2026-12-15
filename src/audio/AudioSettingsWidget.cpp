// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "AudioSettingsWidget.h"

#include <QAudioDevice>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMediaDevices>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include "AudioConnectDialog.h"
#include "AudioLink.h"
#include "AudioPrefs.h"
#include "QtAudioBackend.h"

namespace MwAudio {

AudioSettingsWidget::AudioSettingsWidget(QWidget *parent)
    : QWidget(parent)
{
    auto *lay = new QVBoxLayout(this);

    auto *info = new QLabel(tr("The ColdPunk device can exchange data with this program by sound: "
                               "no cable, only the microphone and the speaker. Every connection "
                               "starts quiet and gets louder step by step; the 6-digit code from "
                               "the device screen is typed here once per connection.\n\n"
                               "Use the built-in or a USB microphone and speaker. Bluetooth "
                               "headsets and speakers do not work."), this);
    info->setWordWrap(true);
    lay->addWidget(info);

    auto *form = new QFormLayout();
    m_in = new QComboBox(this);
    m_out = new QComboBox(this);
    m_maxVol = new QSpinBox(this);
    m_maxVol->setRange(10, 100);
    m_maxVol->setSingleStep(10);
    m_maxVol->setSuffix(QStringLiteral(" %"));
    m_maxVol->setToolTip(tr("Highest level the program may use (70 % = −9 dBFS)."));
    form->addRow(tr("Microphone:"), m_in);
    form->addRow(tr("Speaker:"), m_out);
    form->addRow(tr("Max. volume:"), m_maxVol);
    lay->addLayout(form);

    m_bt = new QLabel(this);
    m_bt->setWordWrap(true);
    m_bt->setStyleSheet(QStringLiteral("color: #c0392b;"));
    m_bt->hide();
    lay->addWidget(m_bt);

    auto *note = new QLabel(tr("Changes apply to the next connection."), this);
    note->setStyleSheet(QStringLiteral("color: gray;"));
    lay->addWidget(note);

    auto *row = new QHBoxLayout();
    m_state = new QLabel(this);
    m_state->setWordWrap(true);
    m_btnConnect = new QPushButton(this);
    row->addWidget(m_state, 1);
    row->addWidget(m_btnConnect);
    lay->addLayout(row);
    lay->addStretch();

    fillDevices();
    m_maxVol->setValue(audioPrefs().maxVolumePct);

    connect(m_in, &QComboBox::currentIndexChanged, this, [this] { save(); checkBluetooth(); });
    connect(m_out, &QComboBox::currentIndexChanged, this, [this] { save(); checkBluetooth(); });
    connect(m_maxVol, &QSpinBox::valueChanged, this, [this] { save(); });
    checkBluetooth();

    connect(m_btnConnect, &QPushButton::clicked, this, [this] {
        AudioLink *link = AudioLink::instance();
        const AudioLink::State s = link->state();
        const bool needCode = s == AudioLink::Code && !link->stats().codeOk;
        if (!needCode && (s == AudioLink::Calling || s == AudioLink::Code || s == AudioLink::Ready
                          || s == AudioLink::Checking)) {
            link->disconnectLink();
        } else {
            AudioConnectDialog dialog(this);
            dialog.exec();
        }
        refreshState();
    });
    connect(AudioLink::instance(), &AudioLink::stateChanged, this, &AudioSettingsWidget::refreshState);
    connect(AudioLink::instance(), &AudioLink::statsChanged, this, &AudioSettingsWidget::refreshState);
    refreshState();
}

void AudioSettingsWidget::fillDevices()
{
    m_filling = true;
    m_in->clear();
    m_out->clear();
    m_in->addItem(tr("System default"), QByteArray());
    m_out->addItem(tr("System default"), QByteArray());
    for (const QAudioDevice &d : QtAudioBackend::inputs())
        m_in->addItem(d.description(), d.id());
    for (const QAudioDevice &d : QtAudioBackend::outputs())
        m_out->addItem(d.description(), d.id());
    const AudioPrefs prefs = audioPrefs();
    const int i = m_in->findData(prefs.inputId), o = m_out->findData(prefs.outputId);
    m_in->setCurrentIndex(i < 0 ? 0 : i);
    m_out->setCurrentIndex(o < 0 ? 0 : o);
    m_filling = false;
}

void AudioSettingsWidget::save()
{
    if (m_filling)
        return;
    AudioPrefs p;
    p.inputId = m_in->currentData().toByteArray();
    p.outputId = m_out->currentData().toByteArray();
    p.maxVolumePct = m_maxVol->value();
    setAudioPrefs(p);
}

void AudioSettingsWidget::checkBluetooth()
{
    const QString in = m_in->currentIndex() > 0 ? m_in->currentText()
                                                : QMediaDevices::defaultAudioInput().description();
    const QString out = m_out->currentIndex() > 0 ? m_out->currentText()
                                                  : QMediaDevices::defaultAudioOutput().description();
    QStringList bad;
    if (QtAudioBackend::looksBluetooth(in)) bad << in;
    if (QtAudioBackend::looksBluetooth(out)) bad << out;
    m_bt->setVisible(!bad.isEmpty());
    if (!bad.isEmpty())
        m_bt->setText(tr("'%1' looks like a Bluetooth device. Bluetooth audio breaks the sound link.")
                          .arg(bad.join(QStringLiteral("', '"))));
}

void AudioSettingsWidget::refreshState()
{
    AudioLink *link = AudioLink::instance();
    switch (link->state()) {
    case AudioLink::Calling: {
        const AudioLink::Stats st = link->stats();
        m_state->setText(st.callTry > 0 && !st.callFallback
                             ? tr("Calling the device… (attempt %1 of 7)").arg(st.callTry)
                             : tr("Connecting…"));
        m_btnConnect->setText(tr("Disconnect"));
        break;
    }
    case AudioLink::Code:
        m_state->setText(link->stats().codeOk
            ? tr("Code correct: waiting for «Совпадает» on the device.")
            : tr("Type the code from the device screen in the connection window."));
        m_btnConnect->setText(link->stats().codeOk ? tr("Disconnect") : tr("Enter code…"));
        break;
    case AudioLink::Checking:
        m_state->setText(tr("Checking the code…"));
        m_btnConnect->setText(tr("Disconnect"));
        break;
    case AudioLink::Ready:
        m_state->setText(link->code().isEmpty() ? tr("Connected by sound.")
                                                : tr("Connected by sound (code %1).").arg(link->code()));
        m_btnConnect->setText(tr("Disconnect"));
        break;
    case AudioLink::Lost:
        m_state->setText(tr("Connection lost: %1").arg(link->lastError()));
        m_btnConnect->setText(tr("Connect…"));
        break;
    default:
        m_state->setText(tr("Not connected."));
        m_btnConnect->setText(tr("Connect…"));
        break;
    }
}

} // namespace MwAudio
