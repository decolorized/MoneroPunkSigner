// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleRadio через процесс-помощник (ble_client.md §5.6): Signer запускает
// его дочерним процессом, строки JSON (одна строка = одно сообщение) ходят
// через stdin/stdout. Помощник видит только кадры: рукопожатие и шифртекст.
// Доверять ему не нужно (seq и AEAD ловят потерю, перестановку и подмену).
//
// Signer -> помощник:
//   {"op":"scan"}                          поиск до "stop" / "open"
//   {"op":"stop"}                          (расширение) остановить поиск
//   {"op":"open","handle":"…"}
//   {"op":"write","frame":"<hex>"}         один кадр в RX
//   {"op":"close"}
// Помощник -> Signer:
//   {"ev":"dev","name":"…","handle":"…","rssi":-60}
//   {"ev":"open","mtu":247,"info":"<hex>"}  TX подписан, INFO прочитан
//   {"ev":"notify","frame":"<hex>"}         одно уведомление TX
//   {"ev":"closed","why":"…"}
// Расширения (необязательные, их шлёт cpb1_courier.py helper):
//   {"ev":"hello","version":1,"acks":true}  первой строкой: помощник шлёт "wrote"
//   {"ev":"wrote"}                          запись кадра завершена (темп записи)
//   {"ev":"mtu","mtu":185}                  MTU поменялся
//   {"ev":"error","text":"…"}               ошибка поиска / адаптера
// Без "acks" Signer держит до 6 кадров «в полёте» и отпускает их по таймеру.

#ifndef FEATHER_MWHELPERBLERADIO_H
#define FEATHER_MWHELPERBLERADIO_H

#include "BleRadio.h"

#include <QStringList>

class QProcess;
class QTimer;

namespace MwBle {

class HelperBleRadio : public BleRadio
{
    Q_OBJECT

public:
    // program + args: например "python3" ["cpb1_courier.py", "helper"].
    HelperBleRadio(const QString &program, const QStringList &args, QObject *parent = nullptr);
    ~HelperBleRadio() override;

    // "python3 /path/cpb1_courier.py helper" -> program + args (кавычки "…" для пробелов).
    static bool splitCommand(const QString &command, QString *program, QStringList *args);

    QString name() const override;
    bool startScan(QString *error) override;
    void stopScan() override;
    void open(const QString &handle) override;
    void write(const QByteArray &frame) override;
    bool canWrite() const override;
    void close() override;
    int  mtu() const override { return m_mtu; }

private:
    bool ensureStarted(QString *error);
    void send(const QJsonObject &o);
    void onReadyRead();
    void onLine(const QByteArray &line);

    QString     m_program;
    QStringList m_args;
    QProcess   *m_proc = nullptr;
    QTimer     *m_pace = nullptr;
    QByteArray  m_buf;
    bool  m_acks = false;
    bool  m_open = false;
    bool  m_opening = false;
    int   m_inFlight = 0;
    int   m_mtu = 23;
};

} // namespace MwBle

#endif // FEATHER_MWHELPERBLERADIO_H
