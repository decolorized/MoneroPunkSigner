// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "ColdPunkVerifyDialog.h"

#ifdef FEATHER_HAVE_HID

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>

#include <memory>

#include "HidOperation.h"
#include "MwWallet.h"
#include "libwalletqt/Wallet.h"
#include "utils/AudioConfig.h"
#include "utils/BleConfig.h"

#ifdef FEATHER_HAVE_AUDIO
#include "AudioConnectDialog.h"
#include "AudioLink.h"
#include "AudioTransport.h"
#endif
#ifdef FEATHER_HAVE_BLE
#include "BleConnectDialog.h"
#include "BleLink.h"
#include "BleTransport.h"
#endif

namespace {
constexpr int kViaUsb = 0;
constexpr int kViaSound = 1;
constexpr int kViaBle = 2;

QString networkName(NetworkType::Type t)
{
    switch (t) {
    case NetworkType::TESTNET:  return QStringLiteral("testnet");
    case NetworkType::STAGENET: return QStringLiteral("stagenet");
    default:                    return QStringLiteral("mainnet");
    }
}

// Адрес по 4 символа с пробелами: так его проще сверять с экраном.
QString groupAddress(const QString &a)
{
    QString out;
    for (int i = 0; i < a.size(); i += 4) {
        if (i) out += (i % 32 == 0) ? QStringLiteral("\n") : QStringLiteral(" ");
        out += a.mid(i, 4);
    }
    return out;
}

QString mark(bool ok)
{
    return ok ? QStringLiteral("✅") : QStringLiteral("❌");
}
}

ColdPunkVerifyDialog::ColdPunkVerifyDialog(Wallet *wallet, QWidget *parent)
    : QDialog(parent)
    , m_wallet(wallet)
{
    setWindowTitle("Verify wallet on ColdPunk");
    setMinimumWidth(560);

    auto *lay = new QVBoxLayout(this);
    auto *intro = new QLabel("Asks the ColdPunk device for the address and the public keys of the open "
                             "wallet (nothing secret) and checks that they match this wallet. "
                             "Confirm the request on the device.", this);
    intro->setWordWrap(true);
    lay->addWidget(intro);

    auto *row = new QHBoxLayout();
    row->addWidget(new QLabel("Connection:", this));
    m_via = new QComboBox(this);
    m_via->addItem("USB cable", kViaUsb);
#ifdef FEATHER_HAVE_AUDIO
    m_via->addItem("Sound", kViaSound);
    if (MwAudio::AudioLink::instance()->isReady())
        m_via->setCurrentIndex(m_via->findData(kViaSound));
#endif
#ifdef FEATHER_HAVE_BLE
    m_via->addItem("Bluetooth", kViaBle);
    if (MwBle::BleLink::instance()->isReady())
        m_via->setCurrentIndex(m_via->findData(kViaBle));
#endif
    row->addWidget(m_via);
    row->addStretch();
    m_btnAsk = new QPushButton("Ask the device", this);
    row->addWidget(m_btnAsk);
    lay->addLayout(row);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText);
    lay->addWidget(m_status);

    m_verdict = new QLabel(this);
    QFont vf = m_verdict->font();
    vf.setBold(true);
    vf.setPointSize(vf.pointSize() + 2);
    m_verdict->setFont(vf);
    m_verdict->setWordWrap(true);
    lay->addWidget(m_verdict);

    m_address = new QLabel(this);
    QFont af = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    af.setPointSize(af.pointSize() + 3);
    m_address->setFont(af);
    m_address->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_address->setAlignment(Qt::AlignCenter);
    lay->addWidget(m_address);

    m_details = new QLabel(this);
    m_details->setWordWrap(true);
    m_details->setTextFormat(Qt::PlainText);
    m_details->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lay->addWidget(m_details);
    lay->addStretch();

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    lay->addWidget(buttons);

    connect(m_btnAsk, &QPushButton::clicked, this, [this] { ask(); });
}

ColdPunkVerifyDialog::~ColdPunkVerifyDialog()
{
    if (m_op) {
        m_op->disconnect(this);
        delete m_op;   // отменяет обмен и дожидается фонового потока
        m_op = nullptr;
    }
}

void ColdPunkVerifyDialog::setBusy(bool busy, const QString &status)
{
    m_btnAsk->setEnabled(!busy);
    m_via->setEnabled(!busy);
    m_status->setText(status);
}

void ColdPunkVerifyDialog::ask()
{
    if (m_op || !m_wallet)
        return;

    const bool viaSound = m_via->currentData().toInt() == kViaSound;
    const bool viaBle = m_via->currentData().toInt() == kViaBle;
#ifdef FEATHER_HAVE_BLE
    if (viaBle) {
        installBleConfig();
        if (!MwBle::BleConnectDialog::ensureConnected(this)) {
            m_status->setText("Not connected by Bluetooth.");
            return;
        }
    }
#endif
#ifdef FEATHER_HAVE_AUDIO
    if (viaSound) {
        installAudioConfig();
        if (!MwAudio::AudioConnectDialog::ensureConnected(this)) {
            m_status->setText("Not connected by sound.");
            return;
        }
    }
#endif

    m_verdict->clear();
    m_address->clear();
    m_details->clear();

    auto result = std::make_shared<QByteArray>();
    m_op = new MwLink::HidOperation(this);
    // Старый ответ на REQ (вид 4) не должен быть принят за этот.
    m_op->addStep(QStringLiteral("Preparing device…"),
        [](MwLink::Wallet &dev) { return dev.clear(MwLink::KExport); }, /*critical=*/true);
    m_op->addStep(QStringLiteral("Asking the device…"),
        [](MwLink::Wallet &dev) { return dev.request(MwLink::ReqPubKeys); });
    m_op->addStep(QStringLiteral("Confirm the request on the device…"),
        [result](MwLink::Wallet &dev) { return dev.waitForRequest(result.get(), 300000); });
    m_op->addCleanup(QStringLiteral("Clearing device state…"),
        [](MwLink::Wallet &dev) { return dev.clear(MwLink::KExport); });

    connect(m_op, &MwLink::HidOperation::stepStarted, this,
            [this](int, const QString &d) { m_status->setText(d); });
    connect(m_op, &MwLink::HidOperation::finished, this,
            [this, result](bool ok, const QString &err) {
        if (m_op) {
            m_op->deleteLater();
            m_op = nullptr;
        }
        if (!ok) {
            QString text = err.isEmpty() ? QStringLiteral("unknown error") : err;
            if (text.contains(QStringLiteral("bad command"), Qt::CaseInsensitive))
                text += QStringLiteral("\nThe device firmware does not support this request yet (REQ 3). "
                                       "Update ColdPunk.");
            setBusy(false, QStringLiteral("❌ %1").arg(text));
            return;
        }
        setBusy(false, QString());
        showResult(*result);
    });

    setBusy(true, QStringLiteral("Starting…"));
    bool started;
#ifdef FEATHER_HAVE_AUDIO
    if (viaSound)
        started = m_op->start([] { return std::make_unique<MwAudio::AudioTransport>(); });
    else
#endif
#ifdef FEATHER_HAVE_BLE
    if (viaBle)
        started = m_op->start([] { return std::make_unique<MwBle::BleTransport>(); });
    else
#endif
        started = m_op->start();
    Q_UNUSED(viaSound);
    Q_UNUSED(viaBle);
    if (!started) {
        const QString e = m_op->lastError();
        m_op->deleteLater();
        m_op = nullptr;
        setBusy(false, QStringLiteral("❌ Unable to start: %1").arg(e.isEmpty() ? QStringLiteral("unknown error") : e));
    }
}

void ColdPunkVerifyDialog::showResult(const QByteArray &json)
{
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        m_verdict->setText(QStringLiteral("❌ Can't parse the device answer: %1").arg(perr.errorString()));
        return;
    }
    const QJsonObject o = doc.object();
    const QString devAddress = o.value("address").toString();
    const QString devSpend = o.value("public_spend_key").toString().toLower();
    const QString devView = o.value("public_view_key").toString().toLower();
    const QString devNet = o.value("network").toString();
    const QString devName = o.value("wallet").toString();

    if (devAddress.isEmpty() || devSpend.isEmpty() || devView.isEmpty()) {
        m_verdict->setText("❌ The device did not send the address and the public keys.");
        return;
    }

    const QString myAddress = m_wallet->address(0, 0);
    const QString mySpend = m_wallet->getPublicSpendKey().toLower();
    const QString myView = m_wallet->getPublicViewKey().toLower();
    const QString myNet = networkName(m_wallet->nettype());

    const bool okAddr = devAddress == myAddress;
    const bool okSpend = devSpend == mySpend;
    const bool okView = devView == myView;
    const bool okNet = devNet.isEmpty() || devNet == myNet;
    const bool all = okAddr && okSpend && okView && okNet;

    m_verdict->setText(all
        ? QStringLiteral("✅ This wallet belongs to the ColdPunk device%1.")
              .arg(devName.isEmpty() ? QString() : QStringLiteral(" (wallet «%1»)").arg(devName))
        : QStringLiteral("❌ This wallet does NOT match the wallet on the device."));
    m_verdict->setStyleSheet(all ? QStringLiteral("color: #1e8449;") : QStringLiteral("color: #c0392b;"));

    m_address->setText(groupAddress(devAddress));

    QStringList lines;
    lines << QStringLiteral("Compare the address above with the device screen.");
    lines << QString();
    lines << QStringLiteral("%1 Network: device %2, Feather %3").arg(mark(okNet), devNet.isEmpty() ? QStringLiteral("?") : devNet, myNet);
    lines << QStringLiteral("%1 Primary address").arg(mark(okAddr));
    lines << QStringLiteral("%1 Public spend key: %2").arg(mark(okSpend), devSpend);
    lines << QStringLiteral("%1 Public view key: %2").arg(mark(okView), devView);
    const qint64 height = o.value("restore_height").toVariant().toLongLong();
    if (height > 0)
        lines << QStringLiteral("Restore height on the device: %1").arg(height);
    m_details->setText(lines.join(QStringLiteral("\n")));
}

#else  // !FEATHER_HAVE_HID

ColdPunkVerifyDialog::ColdPunkVerifyDialog(Wallet *wallet, QWidget *parent)
    : QDialog(parent), m_wallet(wallet) {}
ColdPunkVerifyDialog::~ColdPunkVerifyDialog() = default;
void ColdPunkVerifyDialog::ask() {}
void ColdPunkVerifyDialog::setBusy(bool, const QString &) {}
void ColdPunkVerifyDialog::showResult(const QByteArray &) {}

#endif // FEATHER_HAVE_HID
