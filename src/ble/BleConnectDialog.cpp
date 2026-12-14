// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "BleConnectDialog.h"

#include <QDateTime>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QTimer>
#include <QVBoxLayout>

#include "BleLink.h"
#include "BlePrefs.h"
#include "BleRadio.h"
#include "cpb1_pc.h"

namespace MwBle {

namespace {
constexpr qint64 kScanHintMs = 10000;   // T_SCAN
qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QString shownName(const QString &name)
{
    char id[10];
    const QByteArray n = name.toLatin1();
    if (!cpb1_pc_name_id(n.constData(), id))
        return name;
    if (id[0])
        return name;
    if (name.startsWith(QLatin1String("ColdPunk ?")))
        return BleConnectDialog::tr("%1 (no ID — debug build)").arg(name);
    return BleConnectDialog::tr("%1 (ID hidden)").arg(name);
}

QString bars(int rssi)
{
    const int n = rssi >= -60 ? 4 : rssi >= -70 ? 3 : rssi >= -80 ? 2 : 1;
    return QString(n, QChar(0x25AE)) + QString(4 - n, QChar(0x25AF));
}
} // namespace

BleConnectDialog::BleConnectDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Connect ColdPunk by Bluetooth"));
    setMinimumWidth(500);
    auto *lay = new QVBoxLayout(this);

    m_intro = new QLabel(tr("Pick the name shown on the device screen. The ID is the same as on the "
                            "password screen."), this);
    m_intro->setWordWrap(true);
    lay->addWidget(m_intro);

    m_list = new QListWidget(this);
    m_list->setMinimumHeight(120);
    lay->addWidget(m_list);
    m_dup = new QLabel(tr("⚠ Two devices nearby use the same name. Compare the code with extra care."), this);
    m_dup->setWordWrap(true);
    m_dup->setStyleSheet(QStringLiteral("color: #c0392b;"));
    m_dup->hide();
    lay->addWidget(m_dup);

    auto *scanRow = new QHBoxLayout();
    m_search = new QPushButton(tr("Search"), this);
    m_connect = new QPushButton(tr("Connect"), this);
    m_connect->setDefault(true);
    scanRow->addWidget(m_search);
    scanRow->addStretch();
    scanRow->addWidget(m_connect);
    lay->addLayout(scanRow);
    connect(m_search, &QPushButton::clicked, this, &BleConnectDialog::onSearchClicked);
    connect(m_connect, &QPushButton::clicked, this, &BleConnectDialog::onConnectClicked);
    connect(m_list, &QListWidget::itemDoubleClicked, this, &BleConnectDialog::onConnectClicked);
    connect(m_list, &QListWidget::currentRowChanged, this, [this] { refresh(); });

    m_title = new QLabel(this);
    QFont tf = m_title->font();
    tf.setBold(true);
    m_title->setFont(tf);
    m_title->setWordWrap(true);
    lay->addWidget(m_title);

    m_code = new QLabel(this);
    QFont f = m_code->font();
    f.setPointSize(f.pointSize() * 3);
    f.setBold(true);
    f.setStyleHint(QFont::Monospace);
    m_code->setFont(f);
    m_code->setAlignment(Qt::AlignCenter);
    m_code->setTextInteractionFlags(Qt::NoTextInteraction);
    lay->addWidget(m_code);

    m_codeRow = new QWidget(this);
    auto *codeLay = new QHBoxLayout(m_codeRow);
    codeLay->setContentsMargins(0, 0, 0, 0);
    codeLay->addStretch();
    m_codeEdit = new QLineEdit(m_codeRow);
    m_codeEdit->setPlaceholderText(QStringLiteral("000 000"));
    m_codeEdit->setMaxLength(9);
    m_codeEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[0-9 \\-]{0,9}")), m_codeEdit));
    QFont ef = m_codeEdit->font();
    ef.setPointSize(ef.pointSize() * 2);
    ef.setStyleHint(QFont::Monospace);
    m_codeEdit->setFont(ef);
    m_codeEdit->setAlignment(Qt::AlignCenter);
    m_codeEdit->setFixedWidth(m_codeEdit->fontMetrics().horizontalAdvance(QStringLiteral("0000000000")));
    m_codeBtn = new QPushButton(tr("Check"), m_codeRow);
    codeLay->addWidget(m_codeEdit);
    codeLay->addWidget(m_codeBtn);
    codeLay->addStretch();
    m_codeRow->hide();
    lay->addWidget(m_codeRow);
    connect(m_codeEdit, &QLineEdit::returnPressed, this, &BleConnectDialog::onCodeEntered);
    connect(m_codeBtn, &QPushButton::clicked, this, &BleConnectDialog::onCodeEntered);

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
    m_foot = new QLabel(tr("No pairing. A new code on the device every time. If the system offers to "
                           "\"Add a device\" or asks for a PIN, cancel it."), this);
    m_foot->setWordWrap(true);
    m_foot->setStyleSheet(QStringLiteral("color: gray; font-size: small;"));
    lay->addWidget(m_foot);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    lay->addWidget(buttons);

    BleLink *link = BleLink::instance();
    connect(link, &BleLink::stateChanged, this, &BleConnectDialog::onStateChanged);
    connect(link, &BleLink::devicesChanged, this, &BleConnectDialog::onDevicesChanged);
    connect(link, &BleLink::statsChanged, this, &BleConnectDialog::refresh);
    connect(link, &BleLink::codeWrong, this, [this](int attempt) {   // v2: новое соединение, новый код
        m_codeNote = tr("Wrong code. Type the new code from the device screen (try %1 of %2).")
                         .arg(attempt).arg(BleLink::kCodeAttempts);
        m_codeEdit->clear();
        onStateChanged(BleLink::instance()->state());
    });
    connect(link, &BleLink::pairingNotice, this, [this](const QString &t) {   // 0.3.41, client §7.5
        if (BleLink::instance()->state() == BleLink::Ready)
            m_pairNote = t;
        else
            m_codeNote = t;       // «устройство больше не знает этот ПК — введите код»
        onStateChanged(BleLink::instance()->state());
    });
    connect(link, &BleLink::scanProblem, this, [this](const QString &t) {
        if (!t.isEmpty())
            m_status->setText(tr("Bluetooth: %1").arg(t));
    });
    m_timer = new QTimer(this);
    m_timer->setInterval(250);
    connect(m_timer, &QTimer::timeout, this, &BleConnectDialog::refresh);
    m_timer->start();
    onDevicesChanged();
    onStateChanged(link->state());
}

void BleConnectDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    if (m_autoStarted)
        return;
    m_autoStarted = true;
    const BleLink::State s = BleLink::instance()->state();
    if (s == BleLink::Idle || s == BleLink::Lost)
        QTimer::singleShot(0, this, &BleConnectDialog::startSearch);
}

void BleConnectDialog::startSearch()
{
    BleLink *link = BleLink::instance();
    QString err;
    std::unique_ptr<BleRadio> radio = makeRadio(blePrefs(), &err);
    if (!radio) {
        m_status->setText(err);
        return;
    }
    m_scanStart = nowMs();
    if (!link->startScan(std::move(radio), &err))
        m_status->setText(err.isEmpty() ? tr("Cannot search") : err);
    onStateChanged(link->state());
}

void BleConnectDialog::onSearchClicked()
{
    BleLink *link = BleLink::instance();
    const BleLink::State s = link->state();
    if (s == BleLink::Scanning) {
        link->stopScan();
        onStateChanged(link->state());
        return;
    }
    if (s == BleLink::Connecting || s == BleLink::Code || s == BleLink::Ready) {
        link->disconnectLink();
        onStateChanged(link->state());
        return;
    }
    startSearch();
}

void BleConnectDialog::onDevicesChanged()
{
    const QList<BleLink::Device> devs = BleLink::instance()->devices();
    const QString cur = m_list->currentItem() ? m_list->currentItem()->data(Qt::UserRole).toString() : QString();
    m_list->clear();
    QList<BleLink::Device> sorted = devs;
    std::sort(sorted.begin(), sorted.end(), [](const BleLink::Device &a, const BleLink::Device &b) {
        return a.rssi > b.rssi;
    });
    bool dup = false;
    for (const BleLink::Device &d : sorted) {
        QString text = QStringLiteral("%1   %2 dBm %3").arg(shownName(d.name)).arg(d.rssi).arg(bars(d.rssi));
        if (d.duplicate) {
            text += QStringLiteral("   ⚠ ") + tr("two devices with one name");
            dup = true;
        }
        auto *it = new QListWidgetItem(text, m_list);
        it->setData(Qt::UserRole, d.handle);
        if (d.handle == cur)
            m_list->setCurrentItem(it);
    }
    if (!m_list->currentItem() && m_list->count() == 1)
        m_list->setCurrentRow(0);
    m_dup->setVisible(dup);
    refresh();
}

void BleConnectDialog::onConnectClicked()
{
    BleLink *link = BleLink::instance();
    if (link->state() != BleLink::Scanning || !m_list->currentItem())
        return;
    const QString handle = m_list->currentItem()->data(Qt::UserRole).toString();
    for (const BleLink::Device &d : link->devices()) {
        if (d.handle != handle)
            continue;
        if (d.duplicate) {
            QMessageBox::warning(this, windowTitle(),
                                 tr("Two devices nearby use the same name. Compare the code with extra care."));
        }
        QString err;
        m_codeNote.clear();
        m_pairNote.clear();
        if (!link->connectTo(d, m_programName, &err))
            m_status->setText(err);
        break;
    }
    onStateChanged(link->state());
}

void BleConnectDialog::onCodeEntered()
{
    BleLink *link = BleLink::instance();
    int left = 0;
    switch (link->enterCode(m_codeEdit->text(), &left)) {
    case BleLink::CodeOk:
    case BleLink::CodeSent:
        m_codeNote.clear();
        m_codeEdit->clear();
        break;
    case BleLink::CodeWrong:
        m_codeNote = tr("Wrong code — check the digits (%n attempt(s) left).", nullptr, left);
        m_codeEdit->selectAll();
        m_codeEdit->setFocus();
        break;
    case BleLink::CodeFailed:
        m_codeNote.clear();
        m_codeEdit->clear();
        break;
    case BleLink::CodeFormat:
        m_codeNote = tr("Type the 6 digits shown on the device screen.");
        m_codeEdit->setFocus();
        break;
    case BleLink::CodeNotNow:
        break;
    }
    onStateChanged(link->state());
}

void BleConnectDialog::onStateChanged(int state)
{
    BleLink *link = BleLink::instance();
    const BleLink::Stats s = link->stats();
    const bool session = state == BleLink::Connecting || state == BleLink::Code || state == BleLink::Ready;
    m_list->setVisible(!session);
    m_intro->setVisible(!session);
    m_connect->setVisible(!session);
    m_search->setText(state == BleLink::Scanning ? tr("Stop search")
                      : state == BleLink::Ready  ? tr("Disconnect")
                      : session                  ? tr("Cancel")
                                                 : tr("Search"));
    if (state != BleLink::Code)
        m_codeRow->hide();
    if (!session)
        m_dup->setVisible(m_dup->isVisible() && state == BleLink::Scanning);
    const QString name = s.deviceName.isEmpty() ? QString() : s.deviceName;
    switch (state) {
    case BleLink::Scanning:
        m_title->setText(tr("Connection by Bluetooth"));
        m_code->clear();
        m_codeText->clear();
        m_status->setText(m_list->count()
                              ? tr("Select the device and press Connect.")
                              : tr("Searching…"));
        break;
    case BleLink::Connecting:
        m_title->setText(s.pairTrying ? tr("Connecting to %1 (paired, no code)…").arg(name)
                                      : tr("Connecting to %1…").arg(name));
        m_code->clear();
        m_codeText->setText(m_codeNote);     // v2: «Код неверный…» на время переподключения
        m_status->clear();
        break;
    case BleLink::Code:
        m_title->setText(tr("Pairing code — %1 · this program: %2").arg(name, m_programName));
        if (s.hsVersion == 2 && s.codeChecking) {
            m_codeRow->hide();
            m_code->clear();
            m_codeText->setText(tr("Checking the code…"));
        } else if (!s.codeOk) {
            m_code->clear();
            const bool wasHidden = m_codeRow->isHidden();
            m_codeRow->show();
            if (wasHidden)
                m_codeEdit->setFocus();
            QString text = tr("Type the code shown on the device screen.");
            if (s.devConfirmed)
                text += QStringLiteral("\n") + tr("«Совпадает» is already pressed on the device: the "
                                                  "connection starts after the code is typed here.");
            if (!m_codeNote.isEmpty())
                text = m_codeNote + QStringLiteral("\n") + text;
            m_codeText->setText(text);
        } else {
            m_codeRow->hide();
            m_code->setText(link->code());
            m_codeText->setText(tr("✓ Code is correct. Press «Совпадает» on the device."));
        }
        m_status->setText(s.codeChecking ? QString() : tr("%n second(s) left", nullptr, s.codeSecondsLeft));
        break;
    case BleLink::Ready:
        m_title->setText(s.paired
            ? tr("Connected: ColdPunk %1 · paired, no code").arg(s.deviceId.isEmpty() ? name : s.deviceId)
            : tr("Connected: ColdPunk %1").arg(s.deviceId.isEmpty() ? name : s.deviceId));
        m_code->clear();
        m_codeText->setText(m_pairNote.isEmpty()
            ? tr("The link is encrypted. You can close this window; the connection stays.")
            : tr("The link is encrypted. You can close this window; the connection stays.")
                  + QStringLiteral("\n") + m_pairNote);
        m_status->clear();
        if (m_connectAndClose && isVisible())
            QTimer::singleShot(800, this, [this] {
                if (BleLink::instance()->isReady())
                    accept();
            });
        break;
    case BleLink::Lost:
        m_title->setText(tr("Connection lost"));
        m_code->clear();
        m_codeText->clear();
        m_status->setText(link->lastError());
        break;
    default:
        m_title->clear();
        m_code->clear();
        m_codeText->clear();
        m_status->setText(tr("Not connected."));
        break;
    }
    refresh();
}

void BleConnectDialog::refresh()
{
    BleLink *link = BleLink::instance();
    const BleLink::Stats s = link->stats();
    m_connect->setEnabled(s.state == BleLink::Scanning && m_list->currentItem());
    if (s.state == BleLink::Scanning && m_list->count() == 0 && nowMs() - m_scanStart > kScanHintMs)
        m_status->setText(tr("Device not found. On the device: open the wallet → Bluetooth exchange. It "
                             "stays visible for 2 minutes. If it says \"Bluetooth off\", press "
                             "«Показаться ещё»."));
    if (s.state == BleLink::Code) {
        static thread_local bool inRefresh = false;
        if (!inRefresh) {
            inRefresh = true;
            onStateChanged(BleLink::Code);   // «Совпадает», отсчёт
            inRefresh = false;
        }
    }
    const bool active = s.state == BleLink::Connecting || s.state == BleLink::Code || s.state == BleLink::Ready;
    if (!active) {
        m_details->clear();
        m_progress->hide();
        return;
    }
    m_details->setText(tr("%1 · MTU %2 · %3 KB/s · %4 / %5 frames")
                           .arg(s.radio).arg(s.mtu).arg(s.kBps, 0, 'f', 1).arg(s.framesTx).arg(s.framesRx));
    if (s.txProgress || s.rxProgress) {
        const bool tx = s.txProgress;
        const quint32 done = tx ? s.txDone : s.rxDone, total = tx ? s.txTotal : s.rxTotal;
        m_progress->show();
        m_progress->setRange(0, int(total));
        m_progress->setValue(int(done));
        m_progress->setFormat((tx ? tr("Sending: %1 of %2 (%p%)") : tr("Receiving: %1 of %2 (%p%)"))
                                  .arg(bleFormatKb(done), bleFormatKb(total)));
    } else {
        m_progress->hide();
    }
}

bool BleConnectDialog::ensureConnected(QWidget *parent)
{
    if (BleLink::instance()->isReady())
        return true;
    BleConnectDialog dialog(parent);
    dialog.setConnectAndClose(true);
    dialog.exec();
    return BleLink::instance()->isReady();
}

} // namespace MwBle
