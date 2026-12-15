// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BlePairing — привязанные устройства этого ПК (прошивка 0.3.41, ColdPunk
// tools/docs/ble_link.md §8.8, ble_client.md §7.5, §7.6). Тот же файл и
// формат, что у mwlink (tools/tools/mwlink/pairing.py), поэтому Signer и
// mwlink видят общие привязки:
//
//   %APPDATA%\ColdPunk\pairing.json (Windows), ~/.coldpunk/pairing.json (иначе);
//   COLDPUNK_PAIRING=<путь> — другой файл, COLDPUNK_PAIRING=off — привязка выключена;
//   COLDPUNK_PAIRING_PROTECT=auto (по умолчанию)|tpm|dpapi|keyring|none — защита.
//
// Содержимое (версия 1):
//   {"version": 1, "pc_priv": "<64 hex>", "devices": [
//      {"kind": "ble"|"audio", "dev_pub": "<64 hex>", "device_id": "1A2B-3C4D"|null,
//       "name": "ColdPunk 1A2B-3C4D"|null, "added": <unix time>}, ...]}
// Файл версии 2 (§7.6) — то же содержимое в ChaCha20-Poly1305 под случайным
// ключом fk, а fk обёрнут защитой ОС (PairProtect: TPM + DPAPI, DPAPI,
// связка ключей):
//   {"version": 2, "protect": "tpm"|"dpapi"|"keyring", <поля защиты>,
//    "nonce": base64(12), "box": base64(ct ‖ tag)}, aad = "ColdPunk pairing v2|" ‖ protect.
// Без защиты на этом ПК — версия 1 открытым текстом, файл 0600, папка 0700.
//
// Файл версии 1 при первом чтении переводится в выбранную защиту (auto —
// только вверх). Файл, который здесь не открывается (другой ПК / пользователь,
// очищен TPM, нет записи в связке, AEAD не сошёлся), НИКОГДА не
// перезаписывается: привязка выключена (locked()), пока пользователь не
// нажмёт «Forget paired devices» (forgetAll() удаляет и его ключ TPM / запись связки).
//
// Файл перечитывается, когда меняется на диске (его может менять mwlink).
// Звук (kind "audio") пользуется тем же классом, когда появится привязка звука.

#ifndef FEATHER_MWBLEPAIRING_H
#define FEATHER_MWBLEPAIRING_H

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>

#include <mutex>

namespace MwBle {

class BlePairing
{
public:
    struct Record {
        QString    kind;        // "ble" / "audio"
        QByteArray devPub;      // 32 байта
        QString    deviceId;    // пусто — неизвестен
        QString    name;
        qint64     added = 0;
    };

    static constexpr int kMaxDevices = 32;

    // Хранилище по умолчанию (путь как у mwlink). Пустой path() — выключено
    // через COLDPUNK_PAIRING=off.
    static BlePairing &instance();
    // protect: пусто — COLDPUNK_PAIRING_PROTECT / auto.
    explicit BlePairing(const QString &path, const QString &protect = QString());
    ~BlePairing();

    static QString defaultPath();
    // Имя этого ПК для устройства: имя компьютера, печатные ASCII ≤ 32, иначе «PC».
    static QByteArray pcName();
    // ID устройства из имени в эфире: «ColdPunk 1A2B-3C4D» -> «1A2B-3C4D»; «ColdPunk» -> "".
    static QString idFromName(const QString &advertised);

    QString path() const { return m_path; }
    bool    usable() const { return !m_path.isEmpty(); }

    // Защита файла на диске: "tpm" / "dpapi" / "keyring" / "none", "locked"
    // (не открывается здесь) или "" (файла нет).
    QString protection();
    // Почему файл не открывается (пусто — открывается или его нет).
    QString lockedReason();

    // Закрытый ключ ПК (32 байта); create — создать файл при первом обращении.
    // Пусто: ключа нет, файл заблокирован или не записался (*error).
    QByteArray key(bool create, QString *error = nullptr);
    QByteArray pcId();                          // 8 байт или пусто

    QList<Record> devices(const QString &kind = QString());
    // Ключи для привязанного HELLO: записи этого ID, если он известен, иначе все
    // записи без ID; без ID — все записи этого вида (pairing.py candidates()).
    QList<QByteArray> candidates(const QString &kind, const QString &deviceId);
    // PAIRED: сохранить ключ устройства (запись того же ID / ключа заменяется).
    bool remember(const QString &kind, const QByteArray &devPub, const QString &deviceId,
                  const QString &name, QString *error = nullptr);
    // Удалить подходящие записи (пустой аргумент — любой); сколько удалено.
    int  forget(const QString &kind, const QByteArray &devPub = QByteArray(), const QString &deviceId = QString());
    // Ключ ПК и все записи: файл удаляется (и заблокированный тоже) вместе с
    // ключом TPM / записью связки. True — файл был.
    bool forgetAll();

private:
    enum class Load { None, Ok, Locked };
    Load load();                                 // с диска, если файл изменился
    bool parse(const QByteArray &raw);           // m_locked при отказе
    bool save(const QString &protect, QString *error);
    void upgrade();
    void clear();
    void lock(const QString &why);
    QString wanted() const;
    QJsonObject plainJson() const;

    QString m_path, m_want;
    std::recursive_mutex m_mx;
    // что прочитано с диска
    bool      m_have = false;        // m_priv/m_devs/m_prot действительны
    QString   m_locked;              // файл не открывается здесь
    QDateTime m_stampTime;           // отметка файла, по которой прочитано
    qint64    m_stampSize = -1;
    QByteArray m_priv;
    QList<Record> m_devs;
    QString   m_prot;                // защита файла на диске
    QJsonObject m_meta;              // поля защиты (без nonce/box)
    QByteArray m_fk;                 // ключ файла (версия 2)
};

} // namespace MwBle

#endif // FEATHER_MWBLEPAIRING_H
