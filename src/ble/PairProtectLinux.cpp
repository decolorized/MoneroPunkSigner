// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Защита «keyring» на Linux (ble_client.md §7.6) по D-Bus, без libsecret:
//   Secret Service (org.freedesktop.secrets: GNOME Keyring, KeePassXC, KWallet 6)
//   и KWallet 5 (org.kde.kwalletd5).
// Совместимо с пакетом Python keyring, которым пользуется mwlink:
//   Secret Service: коллекция по умолчанию, атрибуты {service, username,
//     application}, ищется по {service, username}, секрет — fk в base64 (text/plain);
//   KWallet: бумажник networkWallet(), папка = служба, ключ = имя.
// Какую связку писать — как у keyring: KWallet 5, если он есть и рабочий стол
// KDE, иначе Secret Service, иначе KWallet 5. Читаем из обеих.

#include "PairProtect.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDBusVariant>
#include <QEventLoop>
#include <QRandomGenerator>
#include <QTimer>

namespace {

struct SecretValue {
    QDBusObjectPath session;
    QByteArray params;
    QByteArray value;
    QString contentType;
};
using StrMap = QMap<QString, QString>;

QDBusArgument &operator<<(QDBusArgument &a, const SecretValue &s)
{
    a.beginStructure();
    a << s.session << s.params << s.value << s.contentType;
    a.endStructure();
    return a;
}
const QDBusArgument &operator>>(const QDBusArgument &a, SecretValue &s)
{
    a.beginStructure();
    a >> s.session >> s.params >> s.value >> s.contentType;
    a.endStructure();
    return a;
}

} // namespace

Q_DECLARE_METATYPE(SecretValue)

namespace MwBle {

namespace {

const QString kService = QStringLiteral("ColdPunk pairing");      // как KEYRING_SERVICE в pairing.py
const QString kSsName = QStringLiteral("org.freedesktop.secrets");
const QString kSsPath = QStringLiteral("/org/freedesktop/secrets");
const QString kSsIface = QStringLiteral("org.freedesktop.Secret.Service");
const QString kCollIface = QStringLiteral("org.freedesktop.Secret.Collection");
const QString kItemIface = QStringLiteral("org.freedesktop.Secret.Item");
const QString kDefaultColl = QStringLiteral("/org/freedesktop/secrets/aliases/default");
const QString kKwName = QStringLiteral("org.kde.kwalletd5");
const QString kKwPath = QStringLiteral("/modules/kwalletd5");
const QString kKwIface = QStringLiteral("org.kde.KWallet");
const QString kAppId = QStringLiteral("MoneroPunkSigner");
constexpr int kPromptMs = 120000;   // окно разблокировки связки

void registerTypes()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    qDBusRegisterMetaType<SecretValue>();
    qDBusRegisterMetaType<StrMap>();
}

bool nameUsable(const QString &name, bool needOwnerAndActivatable)
{
    QDBusConnectionInterface *bus = QDBusConnection::sessionBus().interface();
    if (!bus)
        return false;
    const bool owned = bus->isServiceRegistered(name).value();
    const QStringList act = bus->activatableServiceNames().value();
    return needOwnerAndActivatable ? (owned && act.contains(name)) : (owned || act.contains(name));
}

// ---------------------------------------------------------------- Secret Service

class PromptWaiter : public QObject
{
    Q_OBJECT
public:
    explicit PromptWaiter(QEventLoop *loop) : m_loop(loop) {}
    bool done = false, dismissed = false;
    QVariant result;
public slots:
    void completed(bool d, const QDBusVariant &r)
    {
        done = true;
        dismissed = d;
        result = r.variant();
        m_loop->quit();
    }
private:
    QEventLoop *m_loop;
};

class SecretService
{
public:
    static bool usable() { return nameUsable(kSsName, false); }

    bool open(QString *error)
    {
        registerTypes();
        QDBusInterface svc(kSsName, kSsPath, kSsIface, QDBusConnection::sessionBus());
        svc.setTimeout(10000);
        QDBusMessage r = svc.call(QStringLiteral("OpenSession"), QStringLiteral("plain"),
                                  QVariant::fromValue(QDBusVariant(QString())));
        if (r.type() != QDBusMessage::ReplyMessage || r.arguments().size() < 2) {
            if (error) *error = QStringLiteral("Secret Service: %1").arg(r.errorMessage());
            return false;
        }
        m_session = qvariant_cast<QDBusObjectPath>(r.arguments().at(1));
        m_coll = kDefaultColl;
        // Коллекции по умолчанию может не быть (KeePassXC, свежий профиль): создать
        if (!property(m_coll, kCollIface, QStringLiteral("Locked")).isValid()) {
            QVariantMap props;
            props.insert(QStringLiteral("org.freedesktop.Secret.Collection.Label"), QStringLiteral("Default keyring"));
            QDBusMessage c = svc.call(QStringLiteral("CreateCollection"), props, QStringLiteral("default"));
            if (c.type() != QDBusMessage::ReplyMessage || c.arguments().size() < 2) {
                if (error) *error = QStringLiteral("Secret Service: no default collection (%1)").arg(c.errorMessage());
                return false;
            }
            QString coll = qvariant_cast<QDBusObjectPath>(c.arguments().at(0)).path();
            const QString prompt = qvariant_cast<QDBusObjectPath>(c.arguments().at(1)).path();
            if (prompt != QLatin1String("/")) {
                QVariant res;
                if (!runPrompt(prompt, &res)) {
                    if (error) *error = QStringLiteral("Secret Service: creating the keyring was cancelled");
                    return false;
                }
                coll = qvariant_cast<QDBusObjectPath>(res).path();
            }
            if (coll.isEmpty() || coll == QLatin1String("/")) {
                if (error) *error = QStringLiteral("Secret Service: no default collection");
                return false;
            }
            m_coll = coll;
        }
        return unlock(m_coll, error);
    }

    bool get(const QString &user, QByteArray *value, bool *found, QString *error)
    {
        *found = false;
        const QStringList items = search(user, error);
        if (items.isEmpty())
            return error ? error->isEmpty() : true;
        for (const QString &item : items) {
            if (property(item, kItemIface, QStringLiteral("Locked")).toBool() && !unlock(item, error))
                return false;
            QDBusInterface it(kSsName, item, kItemIface, QDBusConnection::sessionBus());
            QDBusMessage r = it.call(QStringLiteral("GetSecret"), QVariant::fromValue(m_session));
            if (r.type() != QDBusMessage::ReplyMessage || r.arguments().isEmpty())
                continue;
            SecretValue s;
            r.arguments().at(0).value<QDBusArgument>() >> s;
            *value = s.value;
            *found = true;
            return true;
        }
        return true;
    }

    bool set(const QString &user, const QByteArray &value, QString *error)
    {
        StrMap attrs;
        attrs.insert(QStringLiteral("service"), kService);
        attrs.insert(QStringLiteral("username"), user);
        attrs.insert(QStringLiteral("application"), QStringLiteral("Python keyring library"));   // как keyring
        QVariantMap props;
        props.insert(QStringLiteral("org.freedesktop.Secret.Item.Label"),
                     QStringLiteral("Password for '%1' on '%2'").arg(user, kService));
        props.insert(QStringLiteral("org.freedesktop.Secret.Item.Attributes"), QVariant::fromValue(attrs));
        SecretValue s{m_session, QByteArray(), value, QStringLiteral("text/plain")};
        QDBusInterface coll(kSsName, m_coll, kCollIface, QDBusConnection::sessionBus());
        coll.setTimeout(10000);
        QDBusMessage r = coll.call(QStringLiteral("CreateItem"), props, QVariant::fromValue(s), true);
        if (r.type() != QDBusMessage::ReplyMessage || r.arguments().size() < 2) {
            if (error) *error = QStringLiteral("Secret Service: %1").arg(r.errorMessage());
            return false;
        }
        const QString prompt = qvariant_cast<QDBusObjectPath>(r.arguments().at(1)).path();
        if (prompt != QLatin1String("/")) {
            QVariant res;
            if (!runPrompt(prompt, &res)) {
                if (error) *error = QStringLiteral("Secret Service: saving was cancelled");
                return false;
            }
        }
        return true;
    }

    void remove(const QString &user)
    {
        QString e;
        for (const QString &item : search(user, &e)) {
            QDBusInterface it(kSsName, item, kItemIface, QDBusConnection::sessionBus());
            QDBusMessage r = it.call(QStringLiteral("Delete"));
            if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty()) {
                const QString prompt = qvariant_cast<QDBusObjectPath>(r.arguments().at(0)).path();
                QVariant res;
                if (prompt != QLatin1String("/"))
                    runPrompt(prompt, &res);
            }
        }
    }

private:
    QStringList search(const QString &user, QString *error)
    {
        StrMap q;
        q.insert(QStringLiteral("service"), kService);
        q.insert(QStringLiteral("username"), user);
        QDBusInterface coll(kSsName, m_coll, kCollIface, QDBusConnection::sessionBus());
        QDBusMessage r = coll.call(QStringLiteral("SearchItems"), QVariant::fromValue(q));
        if (r.type() != QDBusMessage::ReplyMessage || r.arguments().isEmpty()) {
            if (error) *error = QStringLiteral("Secret Service: %1").arg(r.errorMessage());
            return {};
        }
        QStringList out;
        for (const QDBusObjectPath &p : qdbus_cast<QList<QDBusObjectPath>>(r.arguments().at(0)))
            out << p.path();
        return out;
    }

    static QVariant property(const QString &path, const QString &iface, const QString &name)
    {
        QDBusInterface props(kSsName, path, QStringLiteral("org.freedesktop.DBus.Properties"), QDBusConnection::sessionBus());
        props.setTimeout(10000);
        QDBusMessage r = props.call(QStringLiteral("Get"), iface, name);
        if (r.type() != QDBusMessage::ReplyMessage || r.arguments().isEmpty())
            return {};
        return qvariant_cast<QDBusVariant>(r.arguments().at(0)).variant();
    }

    bool unlock(const QString &path, QString *error)
    {
        if (!property(path, path == m_coll ? kCollIface : kItemIface, QStringLiteral("Locked")).toBool())
            return true;
        QDBusInterface svc(kSsName, kSsPath, kSsIface, QDBusConnection::sessionBus());
        svc.setTimeout(10000);
        QDBusMessage r = svc.call(QStringLiteral("Unlock"), QVariant::fromValue(QList<QDBusObjectPath>{QDBusObjectPath(path)}));
        if (r.type() != QDBusMessage::ReplyMessage || r.arguments().size() < 2) {
            if (error) *error = QStringLiteral("Secret Service: %1").arg(r.errorMessage());
            return false;
        }
        const QString prompt = qvariant_cast<QDBusObjectPath>(r.arguments().at(1)).path();
        QVariant res;
        if (prompt != QLatin1String("/") && !runPrompt(prompt, &res)) {
            if (error) *error = QStringLiteral("the keyring stayed locked");
            return false;
        }
        return true;
    }

    // Окно связки (пароль и т. п.): ждём сигнал Completed.
    static bool runPrompt(const QString &prompt, QVariant *result)
    {
        QEventLoop loop;
        PromptWaiter w(&loop);
        QDBusConnection bus = QDBusConnection::sessionBus();
        bus.connect(kSsName, prompt, QStringLiteral("org.freedesktop.Secret.Prompt"), QStringLiteral("Completed"),
                    &w, SLOT(completed(bool, QDBusVariant)));
        QDBusInterface p(kSsName, prompt, QStringLiteral("org.freedesktop.Secret.Prompt"), bus);
        QDBusMessage r = p.call(QStringLiteral("Prompt"), QString());
        if (r.type() != QDBusMessage::ReplyMessage)
            return false;
        QTimer::singleShot(kPromptMs, &loop, &QEventLoop::quit);
        loop.exec();
        bus.disconnect(kSsName, prompt, QStringLiteral("org.freedesktop.Secret.Prompt"), QStringLiteral("Completed"),
                       &w, SLOT(completed(bool, QDBusVariant)));
        *result = w.result;
        return w.done && !w.dismissed;
    }

    QDBusObjectPath m_session;
    QString m_coll;
};

// ---------------------------------------------------------------- KWallet 5

class KWallet
{
public:
    // Как keyring: имя занято И активируемо.
    static bool usable() { return nameUsable(kKwName, true); }
    static bool preferred() { return qEnvironmentVariable("XDG_CURRENT_DESKTOP").split(QLatin1Char(':')).contains(QLatin1String("KDE")); }

    bool open(QString *error)
    {
        m_if.reset(new QDBusInterface(kKwName, kKwPath, kKwIface, QDBusConnection::sessionBus()));
        m_if->setTimeout(kPromptMs);
        QDBusReply<QString> w = m_if->call(QStringLiteral("networkWallet"));
        QDBusReply<int> h = w.isValid() ? m_if->call(QStringLiteral("open"), w.value(), qlonglong(0), kAppId)
                                        : QDBusReply<int>();
        if (!h.isValid() || h.value() < 0) {
            if (error) *error = QStringLiteral("KWallet: %1").arg(h.isValid() ? QStringLiteral("not opened") : h.error().message());
            return false;
        }
        m_h = h.value();
        return true;
    }
    bool get(const QString &user, QByteArray *value, bool *found, QString *error)
    {
        QDBusReply<bool> has = m_if->call(QStringLiteral("hasEntry"), m_h, kService, user, kAppId);
        *found = false;
        if (!has.isValid()) {
            if (error) *error = QStringLiteral("KWallet: %1").arg(has.error().message());
            return false;
        }
        if (!has.value())
            return true;
        QDBusReply<QString> r = m_if->call(QStringLiteral("readPassword"), m_h, kService, user, kAppId);
        if (!r.isValid()) {
            if (error) *error = QStringLiteral("KWallet: %1").arg(r.error().message());
            return false;
        }
        *value = r.value().toUtf8();
        *found = true;
        return true;
    }
    bool set(const QString &user, const QByteArray &value, QString *error)
    {
        QDBusReply<int> r = m_if->call(QStringLiteral("writePassword"), m_h, kService, user,
                                       QString::fromUtf8(value), kAppId);
        if (!r.isValid() || r.value() != 0) {
            if (error) *error = QStringLiteral("KWallet: %1").arg(r.isValid() ? QStringLiteral("write failed") : r.error().message());
            return false;
        }
        return true;
    }
    void remove(const QString &user)
    {
        m_if->call(QStringLiteral("removeEntry"), m_h, kService, user, kAppId);
    }

private:
    std::unique_ptr<QDBusInterface> m_if;
    int m_h = -1;
};

// ---------------------------------------------------------------- защита

class Keyring : public PairProtect
{
public:
    QString name() const override { return QStringLiteral("keyring"); }

    bool available() override
    {
        if (m_ok < 0) {
            m_ok = (QDBusConnection::sessionBus().isConnected() && (SecretService::usable() || KWallet::usable())) ? 1 : 0;
        }
        return m_ok > 0;
    }

    bool wrap(const QByteArray &fk, QJsonObject &meta, QString *error) override
    {
        QString user = meta.value(QStringLiteral("keyring_user")).toString();
        if (user.isEmpty()) {
            quint32 r[2];
            QRandomGenerator::system()->fillRange(r, 2);
            user = QStringLiteral("pairing-%1%2").arg(r[0], 8, 16, QLatin1Char('0')).arg(r[1], 8, 16, QLatin1Char('0'));
        }
        const QByteArray v = fk.toBase64();
        bool found = false;
        QByteArray back;
        bool ok;
        if (useKWallet()) {
            KWallet kw;
            ok = kw.open(error) && kw.set(user, v, error) && kw.get(user, &back, &found, error);
        } else {
            SecretService ss;
            ok = ss.open(error) && ss.set(user, v, error) && ss.get(user, &back, &found, error);
        }
        if (!ok)
            return false;
        if (!found || back != v) {
            if (error) *error = QStringLiteral("the keyring did not keep the key");
            return false;
        }
        meta.insert(QStringLiteral("keyring_user"), user);
        return true;
    }

    bool unwrap(const QJsonObject &meta, QByteArray *fk, QString *error) override
    {
        const QString user = meta.value(QStringLiteral("keyring_user")).toString();
        QByteArray v;
        bool found = false;
        QString e1, e2;
        // сначала та связка, которую выбрал бы keyring, затем другая
        const bool kwFirst = useKWallet();
        for (int pass = 0; pass < 2 && !found; ++pass) {
            const bool kw = (pass == 0) == kwFirst;
            QString &e = pass == 0 ? e1 : e2;
            if (kw) {
                if (!KWallet::usable())
                    continue;
                KWallet k;
                if (k.open(&e))
                    k.get(user, &v, &found, &e);
            } else {
                if (!SecretService::usable())
                    continue;
                SecretService s;
                if (s.open(&e))
                    s.get(user, &v, &found, &e);
            }
        }
        if (!found) {
            const QString why = !e1.isEmpty() ? e1 : e2;
            if (error)
                *error = why.isEmpty() || !available()
                    ? QStringLiteral("the pairing key is not in this user's keyring (file copied from another PC or "
                                     "user, or the keyring entry was removed)")
                    : QStringLiteral("the OS keyring is not available (%1)").arg(why);
            return false;
        }
        const auto d = QByteArray::fromBase64Encoding(v, QByteArray::AbortOnBase64DecodingErrors);
        if (!d || d.decoded.size() != 32) {
            if (error) *error = QStringLiteral("the keyring entry of the pairing file is damaged");
            return false;
        }
        *fk = d.decoded;
        return true;
    }

    void destroy(const QJsonObject &meta) override
    {
        const QString user = meta.value(QStringLiteral("keyring_user")).toString();
        if (user.isEmpty())
            return;
        QString e;
        if (SecretService::usable()) {
            SecretService s;
            if (s.open(&e))
                s.remove(user);
        }
        if (KWallet::usable()) {
            KWallet k;
            if (k.open(&e))
                k.remove(user);
        }
    }

private:
    static bool useKWallet()
    {
        const bool kw = KWallet::usable(), ss = SecretService::usable();
        if (kw && KWallet::preferred())
            return true;
        return !ss && kw;
    }

    int m_ok = -1;
};

} // namespace

namespace detail {
std::shared_ptr<PairProtect> makeKeyring() { return std::make_shared<Keyring>(); }
}

} // namespace MwBle

#include "PairProtectLinux.moc"
