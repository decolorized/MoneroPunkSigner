// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BlePairing — привязанные устройства этого ПК (прошивка 0.3.41, ColdPunk
// tools/docs/ble_link.md §8.8, ble_client.md §7.5). Тот же файл и формат, что
// у mwlink (tools/tools/mwlink/pairing.py), поэтому Signer и mwlink видят
// общие привязки:
//
//   %APPDATA%\ColdPunk\pairing.json (Windows), ~/.coldpunk/pairing.json (иначе);
//   COLDPUNK_PAIRING=<путь> — другой файл, COLDPUNK_PAIRING=off — привязка выключена.
//
//   {"version": 1, "pc_priv": "<64 hex>", "devices": [
//      {"kind": "ble"|"audio", "dev_pub": "<64 hex>", "device_id": "1A2B-3C4D"|null,
//       "name": "ColdPunk 1A2B-3C4D"|null, "added": <unix time>}, ...]}
//
// В файле ЗАКРЫТЫЙ ключ ПК: кто его скопирует, подключится к привязанным
// устройствам без кода (подписать всё равно нельзя без устройства). Файл 0600,
// папка 0700. forgetAll() удаляет файл целиком.
//
// Звук (kind "audio") пользуется тем же классом, когда появится привязка звука.

#ifndef FEATHER_MWBLEPAIRING_H
#define FEATHER_MWBLEPAIRING_H

#include <QByteArray>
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
    explicit BlePairing(const QString &path);

    static QString defaultPath();
    // Имя этого ПК для устройства: имя компьютера, печатные ASCII ≤ 32, иначе «PC».
    static QByteArray pcName();
    // ID устройства из имени в эфире: «ColdPunk 1A2B-3C4D» -> «1A2B-3C4D»; «ColdPunk» -> "".
    static QString idFromName(const QString &advertised);

    QString path() const { return m_path; }
    bool    usable() const { return !m_path.isEmpty(); }

    // Закрытый ключ ПК (32 байта); create — создать файл при первом обращении.
    // Пусто: ключа нет (или не удалось записать файл, *error).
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
    // Ключ ПК и все записи: файл удаляется. True — файл был.
    bool forgetAll();

private:
    bool load();                 // m_loaded / m_ok
    bool save(QString *error);

    QString m_path;
    std::recursive_mutex m_mx;
    bool m_loaded = false;
    bool m_ok = false;           // файл прочитан и корректен
    QByteArray m_priv;
    QList<Record> m_devs;
};

} // namespace MwBle

#endif // FEATHER_MWBLEPAIRING_H
