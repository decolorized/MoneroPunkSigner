// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Monero Project

#ifndef FEATHER_RATESPROVIDER_H
#define FEATHER_RATESPROVIDER_H

#include <functional>

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QTimer>

class Networking;

// Fetches crypto prices and fiat exchange rates.
//
// By default rates come from the Feather websocket (as before). When the websocket
// does not deliver rates (service down, websocket disabled) or the user selects a
// specific source, rates are fetched from public APIs of exchanges / aggregators
// (CoinGecko, Kraken, Bitfinex, CryptoCompare, open.er-api.com, Frankfurter/ECB).
// If the selected source fails, the remaining sources are tried in order.
//
// Output format is identical to the websocket messages, so Prices does not need
// to know where the data came from.
class RatesProvider : public QObject
{
    Q_OBJECT

public:
    struct SourceInfo {
        QString id;
        QString name;
    };

    explicit RatesProvider(QObject *parent = nullptr);

    static QList<SourceInfo> cryptoSources();
    static QList<SourceInfo> fiatSources();
    static QString sourceName(const QString &id);

    QString statusText() const;

public slots:
    // Fetch now from external sources (ignores websocket freshness in "auto" mode).
    void refresh();
    // Call after the source / interval settings were changed.
    void onSettingsChanged();

    void onWebsocketCryptoRates(const QJsonArray &data);
    void onWebsocketFiatRates(const QJsonObject &data);

signals:
    void cryptoRatesReceived(const QJsonArray &data);
    void fiatRatesReceived(const QJsonObject &data);
    void statusChanged();

private slots:
    void onTimer();

private:
    enum class Kind { Crypto, Fiat };

    struct Status {
        QString source;
        QDateTime updated;
        QString error;
    };

    using JsonCallback = std::function<void(bool ok, const QJsonDocument &doc)>;
    using CryptoCallback = std::function<void(bool ok, const QJsonArray &data)>;
    using FiatCallback = std::function<void(bool ok, const QJsonObject &data)>;

    void getJson(const QString &url, const JsonCallback &cb);

    QStringList chain(Kind kind) const;
    bool websocketFresh(Kind kind) const;

    void fetchCryptoChain(const QStringList &sources, int index, quint64 generation, QStringList errors);
    void fetchFiatChain(const QStringList &sources, int index, quint64 generation, QStringList errors);

    void fetchCrypto(const QString &source, const CryptoCallback &cb);
    void fetchFiat(const QString &source, const FiatCallback &cb);

    void cryptoCoinGecko(const CryptoCallback &cb);
    void cryptoKraken(const CryptoCallback &cb);
    void cryptoBitfinex(const CryptoCallback &cb);
    void cryptoCryptoCompare(const CryptoCallback &cb);

    void fiatErApi(const FiatCallback &cb);
    void fiatFrankfurter(const FiatCallback &cb);
    void fiatCoinGecko(const FiatCallback &cb);
    void fiatCryptoCompare(const FiatCallback &cb);

    static QStringList cryptoSymbols();
    static QStringList fiatSymbols();
    static QJsonObject marketEntry(const QString &symbol, double priceUsd, double change24h);
    static bool validCrypto(const QJsonArray &data);

    Networking *m_network;
    QTimer m_timer;

    quint64 m_cryptoGeneration = 0;
    quint64 m_fiatGeneration = 0;

    QDateTime m_lastWsCrypto;
    QDateTime m_lastWsFiat;
    QJsonArray m_lastWsCryptoData;
    QJsonObject m_lastWsFiatData;

    Status m_cryptoStatus;
    Status m_fiatStatus;
};

#endif //FEATHER_RATESPROVIDER_H
