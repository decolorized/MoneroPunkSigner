// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// PairProtect — защита ключа файла привязки (ColdPunk ble_client.md §7.6,
// эталон tools/tools/mwlink/pairing.py). Содержимое pairing.json шифруется
// случайным ключом файла fk (ChaCha20-Poly1305, BlePairing), а fk «обёрнут»
// защитой ОС, чтобы копия файла не работала на другом ПК / у другого пользователя:
//
//   tpm      Windows + TPM 2.0: RSA-2048 в CNG «Microsoft Platform Crypto
//            Provider» (ключ пользователя, закрытая часть не покидает TPM),
//            fk -> RSA-OAEP (SHA256, иначе SHA1) -> DPAPI.
//            Поля: tpm_key, oaep, tpm (base64).
//   dpapi    Windows: CryptProtectData(fk), пользователь, энтропия
//            «ColdPunk pairing v2», без окон. Поле: dpapi (base64).
//   keyring  Linux: Secret Service (GNOME Keyring, KeePassXC, KWallet 6) или
//            KWallet 5 по D-Bus; macOS: Keychain. fk (base64) лежит в связке
//            под службой «ColdPunk pairing», учётная запись keyring_user
//            («pairing-<16 hex>»). Те же атрибуты, что у пакета Python
//            keyring, поэтому mwlink и Signer открывают файлы друг друга.
//
// unwrap() == false — файл на этом ПК не открывается (*error — почему).

#ifndef FEATHER_MWPAIRPROTECT_H
#define FEATHER_MWPAIRPROTECT_H

#include <QByteArray>
#include <QJsonObject>
#include <QString>

#include <memory>

namespace MwBle {

class PairProtect
{
public:
    virtual ~PairProtect() = default;
    virtual QString name() const = 0;
    // Есть ли защита на этом ПК (проверка один раз, результат запоминается).
    virtual bool available() = 0;
    // Обернуть fk: поля защиты кладутся в meta (уходят в файл).
    virtual bool wrap(const QByteArray &fk, QJsonObject &meta, QString *error) = 0;
    // Достать fk по полям файла. false — не открывается здесь.
    virtual bool unwrap(const QJsonObject &meta, QByteArray *fk, QString *error) = 0;
    // «Забыть»: удалить то, что живёт вне файла (ключ TPM, запись связки).
    virtual void destroy(const QJsonObject &meta) = 0;
    // auto: TPM есть, но ключи не создаёт — больше не предлагать.
    virtual void markUnavailable() {}
};

// Защита по имени ("tpm", "dpapi", "keyring"); nullptr — нет такой в этой сборке/ОС.
PairProtect *pairProtect(const QString &name);
// Что выбрать для нового / переводимого файла: want — значение
// COLDPUNK_PAIRING_PROTECT (пусто = auto). auto: Windows — tpm, затем dpapi;
// Linux/macOS — keyring; иначе "none". Явная недоступная — "" и *error.
QString choosePairProtection(const QString &want, QString *error);
// none 0 < keyring = dpapi 1 < tpm 2; неизвестная -1.
int pairProtectRank(const QString &name);
// Человеческое имя: «TPM + DPAPI», «DPAPI», «OS keyring», «none».
QString pairProtectTitle(const QString &name);

// Для тестов: подменить защиту с этим именем (nullptr — вернуть настоящую).
void setPairProtectOverride(const QString &name, std::shared_ptr<PairProtect> p);

namespace detail {
// Платформенные реализации (PairProtectWin.cpp / PairProtectLinux.cpp / PairProtectMac.cpp).
std::shared_ptr<PairProtect> makeDpapi();
std::shared_ptr<PairProtect> makeTpm(std::shared_ptr<PairProtect> dpapi);
std::shared_ptr<PairProtect> makeKeyring();
}

} // namespace MwBle

#endif // FEATHER_MWPAIRPROTECT_H
