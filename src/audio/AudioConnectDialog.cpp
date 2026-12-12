// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "AudioConnectDialog.h"

#include <QAudioDevice>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMediaDevices>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QtGlobal>

#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0) && QT_CONFIG(permissions)
#include <QPermissions>
#define MW_HAVE_QPERMISSIONS 1
#endif

#include "AudioLink.h"
#include "AudioPrefs.h"
#include "QtAudioBackend.h"

namespace MwAudio {

AudioConnectDialog::AudioConnectDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Connect ColdPunk by sound"));
    setMinimumWidth(480);

    auto *lay = new QVBoxLayout(this);
    auto *intro = new QLabel(tr("On the device open the wallet, then Menu → Sound exchange. "
                                "Put the device 10–30 cm from the microphone. Do not use "
                                "Bluetooth headsets or speakers."), this);
    intro->setWordWrap(true);
    lay->addWidget(intro);

    auto *form = new QFormLayout();
    m_in = new QComboBox(this);
    m_out = new QComboBox(this);
    m_maxVol = new QSpinBox(this);
    m_maxVol->setRange(10, 100);
    m_maxVol->setSingleStep(10);
    m_maxVol->setSuffix(QStringLiteral(" %"));
    m_maxVol->setValue(audioPrefs().maxVolumePct);
    m_maxVol->setToolTip(tr("Highest level the program may use (70 % = −9 dBFS). "
                            "Every connection starts quiet and gets louder step by step."));
    m_level = new QProgressBar(this);
    m_level->setRange(0, 60);
    m_level->setTextVisible(false);
    m_level->setMaximumHeight(10);
    form->addRow(tr("Microphone:"), m_in);
    form->addRow(QString(), m_level);
    form->addRow(tr("Speaker:"), m_out);
    form->addRow(tr("Max. volume:"), m_maxVol);
    lay->addLayout(form);

    m_bt = new QLabel(this);
    m_bt->setWordWrap(true);
    m_bt->setStyleSheet(QStringLiteral("color: #c0392b;"));
    m_bt->hide();
    lay->addWidget(m_bt);

    m_code = new QLabel(this);
    QFont f = m_code->font();
    f.setPointSize(f.pointSize() * 3);
    f.setBold(true);
    f.setStyleHint(QFont::Monospace);
    m_code->setFont(f);
    m_code->setAlignment(Qt::AlignCenter);
    m_code->setTextInteractionFlags(Qt::NoTextInteraction);
    lay->addWidget(m_code);
    m_codeText = new QLabel(this);
    m_codeText->setWordWrap(true);
    m_codeText->setAlignment(Qt::AlignCenter);
    lay->addWidget(m_codeText);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    lay->addWidget(m_status);
    m_progress = new QProgressBar(this);
    m_progress->hide();
    lay->addWidget(m_progress);
    m_details = new QLabel(this);
    m_details->setStyleSheet(QStringLiteral("color: gray;"));
    lay->addWidget(m_details);
    m_hint = new QLabel(this);
    m_hint->setWordWrap(true);
    m_hint->setStyleSheet(QStringLiteral("color: #b9770e;"));
    lay->addWidget(m_hint);

    auto *buttons = new QDialogButtonBox(this);
    m_btn = buttons->addButton(tr("Connect"), QDialogButtonBox::ActionRole);
    buttons->addButton(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_btn, &QPushButton::clicked, this, &AudioConnectDialog::onConnectClicked);
    lay->addWidget(buttons);

    fillDevices();
    connect(m_in, &QComboBox::currentIndexChanged, this, &AudioConnectDialog::checkBluetooth);
    connect(m_out, &QComboBox::currentIndexChanged, this, &AudioConnectDialog::checkBluetooth);
    checkBluetooth();

    AudioLink *link = AudioLink::instance();
    connect(link, &AudioLink::stateChanged, this, &AudioConnectDialog::onStateChanged);
    connect(link, &AudioLink::statsChanged, this, &AudioConnectDialog::refresh);
    connect(link, &AudioLink::hint, this, &AudioConnectDialog::onHint);
    m_timer = new QTimer(this);
    m_timer->setInterval(200);
    connect(m_timer, &QTimer::timeout, this, &AudioConnectDialog::refresh);
    m_timer->start();
    onStateChanged(link->state());
}

void AudioConnectDialog::fillDevices()
{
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
}

void AudioConnectDialog::checkBluetooth()
{
    QString in = m_in->currentIndex() > 0 ? m_in->currentText() : QMediaDevices::defaultAudioInput().description();
    QString out = m_out->currentIndex() > 0 ? m_out->currentText() : QMediaDevices::defaultAudioOutput().description();
    QStringList bad;
    if (QtAudioBackend::looksBluetooth(in)) bad << in;
    if (QtAudioBackend::looksBluetooth(out)) bad << out;
    m_bt->setVisible(!bad.isEmpty());
    if (!bad.isEmpty())
        m_bt->setText(tr("'%1' looks like a Bluetooth device. Bluetooth audio breaks the sound link: "
                         "use the built-in or a USB microphone and speaker.").arg(bad.join(QStringLiteral("', '"))));
}

void AudioConnectDialog::onConnectClicked()
{
    AudioLink *link = AudioLink::instance();
    const AudioLink::State s = link->state();
    if (s == AudioLink::Calling || s == AudioLink::Code || s == AudioLink::Ready) {
        m_btn->setEnabled(false);
        link->disconnectLink();
        m_btn->setEnabled(true);
        onStateChanged(link->state());
        return;
    }
#ifdef MW_HAVE_QPERMISSIONS
    QMicrophonePermission mic;
    switch (qApp->checkPermission(mic)) {
    case Qt::PermissionStatus::Undetermined:
        qApp->requestPermission(mic, this, [this](const QPermission &p) {
            if (p.status() == Qt::PermissionStatus::Granted)
                startConnect();
            else
                m_status->setText(tr("Microphone access was denied. Allow it in the system settings."));
        });
        return;
    case Qt::PermissionStatus::Denied:
        m_status->setText(tr("Microphone access was denied. Allow it in the system settings."));
        return;
    case Qt::PermissionStatus::Granted:
        break;
    }
#endif
    startConnect();
}

void AudioConnectDialog::startConnect()
{
    AudioPrefs prefs;
    prefs.inputId = m_in->currentData().toByteArray();
    prefs.outputId = m_out->currentData().toByteArray();
    prefs.maxVolumePct = m_maxVol->value();
    setAudioPrefs(prefs);
    QAudioDevice in, out;
    for (const QAudioDevice &d : QtAudioBackend::inputs()) if (d.id() == prefs.inputId) in = d;
    for (const QAudioDevice &d : QtAudioBackend::outputs()) if (d.id() == prefs.outputId) out = d;
    m_hint->clear();
    QString err;
    if (!AudioLink::instance()->connectLink(std::make_unique<QtAudioBackend>(in, out), prefs.maxVolumePct,
                                            m_programName, &err)) {
        m_status->setText(tr("Cannot start: %1").arg(err));
        return;
    }
    onStateChanged(AudioLink::instance()->state());
}

void AudioConnectDialog::onStateChanged(int state)
{
    AudioLink *link = AudioLink::instance();
    const bool active = state == AudioLink::Calling || state == AudioLink::Code || state == AudioLink::Ready;
    m_btn->setText(active ? tr("Disconnect") : tr("Connect"));
    m_in->setEnabled(!active);
    m_out->setEnabled(!active);
    m_maxVol->setEnabled(!active);
    switch (state) {
    case AudioLink::Calling:
        m_code->clear();
        m_codeText->clear();
        m_status->setText(tr("Calling the device…"));
        break;
    case AudioLink::Code:
        m_code->setText(link->code());
        m_codeText->setText(tr("Compare the code with the device screen and press "
                               "«Совпадает» ON THE DEVICE. Nothing to press here."));
        m_status->setText(tr("Waiting for the confirmation on the device…"));
        break;
    case AudioLink::Ready:
        m_code->setText(link->code());
        m_codeText->setText(tr("Code confirmed: the link is encrypted. The code is checked once "
                               "per connection."));
        m_status->setText(tr("Connected. You can close this window; the connection stays."));
        if (m_connectAndClose && isVisible())
            QTimer::singleShot(1200, this, [this] {
                if (AudioLink::instance()->isReady())
                    accept();
            });
        break;
    case AudioLink::Lost:
        m_code->clear();
        m_codeText->clear();
        m_status->setText(tr("Connection lost: %1").arg(link->lastError()));
        break;
    default:
        m_code->clear();
        m_codeText->clear();
        m_status->setText(tr("Not connected."));
        break;
    }
    refresh();
}

QString AudioConnectDialog::fmtKb(quint32 bytes)
{
    return audioFormatKb(bytes);
}

void AudioConnectDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    if (!m_connectAndClose || m_autoStarted)
        return;
    m_autoStarted = true;
    const AudioLink::State s = AudioLink::instance()->state();
    if (s == AudioLink::Idle || s == AudioLink::Lost)
        QTimer::singleShot(0, this, &AudioConnectDialog::onConnectClicked);
}

bool AudioConnectDialog::ensureConnected(QWidget *parent)
{
    if (AudioLink::instance()->isReady())
        return true;
    AudioConnectDialog dialog(parent);
    dialog.setConnectAndClose(true);
    dialog.exec();
    return AudioLink::instance()->isReady();
}

void AudioConnectDialog::refresh()
{
    AudioLink *link = AudioLink::instance();
    const AudioLink::Stats s = link->stats();
    const bool active = s.state == AudioLink::Calling || s.state == AudioLink::Code || s.state == AudioLink::Ready;
    m_level->setValue(active ? qBound(0, int(s.inputDbfs + 60.0f), 60) : 0);
    if (!active) {
        m_details->clear();
        m_progress->hide();
        return;
    }
    m_details->setText(tr("A%1/C%2 → device, A%3 ← device · SNR %4 dB · volume %5 dBFS · %6 kbit/s · "
                          "%7 bursts, %8 timeouts")
                           .arg(s.profTx).arg(s.ctrlTx).arg(s.profRx)
                           .arg(double(s.snrDb), 0, 'f', 1).arg(double(s.levelDbfs), 0, 'f', 0)
                           .arg(s.kbps, 0, 'f', 1).arg(s.bursts).arg(s.timeouts));
    if (s.txProgress || s.rxProgress) {
        const bool tx = s.txProgress;
        const quint32 done = tx ? s.txDone : s.rxDone, total = tx ? s.txTotal : s.rxTotal;
        m_progress->show();
        m_progress->setRange(0, int(total));
        m_progress->setValue(int(done));
        m_progress->setFormat((tx ? tr("Sending: %1 of %2 (%p%)") : tr("Receiving: %1 of %2 (%p%)"))
                                  .arg(fmtKb(done), fmtKb(total)));
    } else {
        m_progress->hide();
    }
}

void AudioConnectDialog::onHint(const QString &text)
{
    m_hint->setText(text);
}

} // namespace MwAudio
