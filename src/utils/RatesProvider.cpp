// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Monero Project

#include "RatesProvider.h"

#include <QDebug>
#include <QNetworkReply>
#include <QPointer>
#include <QSharedPointer>

#include "utils/config.h"
#include "utils/Networking.h"

namespace {
    const QString SRC_AUTO = QStringLiteral("auto");
    const QString SRC_WEBSOCKET = QStringLiteral("websocket");

    // Default fallback order. The first working source wins.
    const QStringList CRYPTO_CHAIN = {"coingecko", "kraken", "bitfinex", "cryptocompare"};
    const QStringList FIAT_CHAIN = {"erapi", "frankfurter", "coingecko", "cryptocompare"};

    const int REQUEST_TIMEOUT_MS = 20 * 1000;
    const int FIRST_CHECK_DELAY_MS = 15 * 1000; // give the websocket a chance first

    struct CoinInfo {
        const char *symbol;
        const char *name;
        const char *coingecko;  // CoinGecko coin id
        const char *kraken;     // Kraken pair (altname), "" = not listed
        const char *bitfinex;   // Bitfinex trading pair, "" = not listed
    };

    // Exchanges that delisted XMR (Binance, KuCoin, OKX, ...) are intentionally not used:
    // without an XMR price they are useless for this wallet.
    const QList<CoinInfo> COINS = {
        {"XMR",  "Monero",       "monero",       "XMRUSD",  "tXMRUSD"},
        {"BTC",  "Bitcoin",      "bitcoin",      "XBTUSD",  "tBTCUSD"},
        {"ETH",  "Ethereum",     "ethereum",     "ETHUSD",  "tETHUSD"},
        {"LTC",  "Litecoin",     "litecoin",     "LTCUSD",  "tLTCUSD"},
        {"ZEC",  "Zcash",        "zcash",        "ZECUSD",  "tZECUSD"},
        {"BCH",  "Bitcoin Cash", "bitcoin-cash", "BCHUSD",  "tBCHN:USD"},
        {"DOGE", "Dogecoin",     "dogecoin",     "XDGUSD",  "tDOGE:USD"},
        {"SOL",  "Solana",       "solana",       "SOLUSD",  "tSOLUSD"},
        {"XRP",  "XRP",          "ripple",       "XRPUSD",  "tXRPUSD"},
        {"ADA",  "Cardano",      "cardano",      "ADAUSD",  "tADAUSD"},
        {"DASH", "Dash",         "dash",         "DASHUSD", "tDSHUSD"},
        {"USDT", "Tether",       "tether",       "USDTUSD", "tUSTUSD"},
        {"USDC", "USD Coin",     "usd-coin",     "USDCUSD", "tUDCUSD"},
        {"WOW",  "Wownero",      "wownero",      "",        ""},
    };

    const CoinInfo* coinInfo(const QString &symbol) {
        for (const auto &c : COINS) {
            if (symbol.compare(c.symbol, Qt::CaseInsensitive) == 0) {
                return &c;
            }
        }
        return nullptr;
    }

    const QStringList DEFAULT_FIAT = {
        "USD", "EUR", "GBP", "CAD", "AUD", "RUB", "JPY", "CHF", "CNY", "SEK", "NOK", "DKK", "PLN",
        "CZK", "HUF", "BRL", "MXN", "INR", "KRW", "TRY", "UAH", "ZAR", "NZD", "SGD", "HKD", "ILS", "THB"
    };
}

RatesProvider::RatesProvider(QObject *parent)
    : QObject(parent)
    , m_network(new Networking(this))
{
    connect(&m_timer, &QTimer::timeout, this, &RatesProvider::onTimer);
    m_timer.setInterval(std::max(1, conf()->get(Config::ratesUpdateInterval).toInt()) * 60 * 1000);
    m_timer.start();

    QTimer::singleShot(FIRST_CHECK_DELAY_MS, this, &RatesProvider::onTimer);
}

QList<RatesProvider::SourceInfo> RatesProvider::cryptoSources() {
    return {
        {SRC_AUTO,        "Auto (Feather websocket, then exchanges)"},
        {SRC_WEBSOCKET,   "Feather websocket only"},
        {"coingecko",     "CoinGecko"},
        {"kraken",        "Kraken"},
        {"bitfinex",      "Bitfinex"},
        {"cryptocompare", "CryptoCompare"},
    };
}

QList<RatesProvider::SourceInfo> RatesProvider::fiatSources() {
    return {
        {SRC_AUTO,        "Auto (Feather websocket, then public APIs)"},
        {SRC_WEBSOCKET,   "Feather websocket only"},
        {"erapi",         "open.er-api.com"},
        {"frankfurter",   "Frankfurter (ECB, no RUB)"},
        {"coingecko",     "CoinGecko"},
        {"cryptocompare", "CryptoCompare"},
    };
}

QString RatesProvider::sourceName(const QString &id) {
    if (id == SRC_WEBSOCKET) return "Feather websocket";
    if (id == "coingecko") return "CoinGecko";
    if (id == "kraken") return "Kraken";
    if (id == "bitfinex") return "Bitfinex";
    if (id == "cryptocompare") return "CryptoCompare";
    if (id == "erapi") return "open.er-api.com";
    if (id == "frankfurter") return "Frankfurter";
    return id;
}

QString RatesProvider::statusText() const {
    auto fmt = [](const QString &title, const Status &s) {
        QString line = title + ": ";
        if (s.updated.isValid()) {
            line += QString("%1, updated %2").arg(s.source, s.updated.toLocalTime().toString("yyyy-MM-dd hh:mm:ss"));
        } else {
            line += "no data yet";
        }
        if (!s.error.isEmpty()) {
            line += QString("\n    last error: %1").arg(s.error);
        }
        return line;
    };
    return fmt("Crypto prices", m_cryptoStatus) + "\n" + fmt("Fiat rates", m_fiatStatus);
}

// ######################## Scheduling ########################

void RatesProvider::onSettingsChanged() {
    m_timer.setInterval(std::max(1, conf()->get(Config::ratesUpdateInterval).toInt()) * 60 * 1000);
    m_timer.start();
    this->refresh();
}

void RatesProvider::refresh() {
    if (conf()->get(Config::offlineMode).toBool()) {
        return;
    }

    QStringList crypto = this->chain(Kind::Crypto);
    if (!crypto.isEmpty()) {
        this->fetchCryptoChain(crypto, 0, ++m_cryptoGeneration, {});
    }

    QStringList fiat = this->chain(Kind::Fiat);
    if (!fiat.isEmpty()) {
        this->fetchFiatChain(fiat, 0, ++m_fiatGeneration, {});
    }
}

void RatesProvider::onTimer() {
    if (conf()->get(Config::offlineMode).toBool()) {
        return;
    }

    // In auto mode only fall back to external sources if the websocket is not delivering rates
    QString cryptoMode = conf()->get(Config::ratesSourceCrypto).toString();
    if (!(cryptoMode == SRC_AUTO && this->websocketFresh(Kind::Crypto))) {
        QStringList crypto = this->chain(Kind::Crypto);
        if (!crypto.isEmpty()) {
            this->fetchCryptoChain(crypto, 0, ++m_cryptoGeneration, {});
        }
    }

    QString fiatMode = conf()->get(Config::ratesSourceFiat).toString();
    if (!(fiatMode == SRC_AUTO && this->websocketFresh(Kind::Fiat))) {
        QStringList fiat = this->chain(Kind::Fiat);
        if (!fiat.isEmpty()) {
            this->fetchFiatChain(fiat, 0, ++m_fiatGeneration, {});
        }
    }
}

QStringList RatesProvider::chain(Kind kind) const {
    const QString mode = conf()->get(kind == Kind::Crypto ? Config::ratesSourceCrypto : Config::ratesSourceFiat).toString();
    const QStringList &defaults = (kind == Kind::Crypto) ? CRYPTO_CHAIN : FIAT_CHAIN;

    if (mode == SRC_WEBSOCKET) {
        return {};
    }
    if (mode == SRC_AUTO || !defaults.contains(mode)) {
        return defaults;
    }

    // Selected source first, the rest as fallback
    QStringList result{mode};
    for (const auto &s : defaults) {
        if (s != mode) {
            result << s;
        }
    }
    return result;
}

bool RatesProvider::websocketFresh(Kind kind) const {
    const QDateTime &last = (kind == Kind::Crypto) ? m_lastWsCrypto : m_lastWsFiat;
    if (!last.isValid()) {
        return false;
    }
    // Feather websocket pushes rates every few minutes
    int staleAfterSecs = std::max(10, 2 * conf()->get(Config::ratesUpdateInterval).toInt()) * 60;
    return last.secsTo(QDateTime::currentDateTimeUtc()) < staleAfterSecs;
}

// ######################## Websocket ########################

void RatesProvider::onWebsocketCryptoRates(const QJsonArray &data) {
    // WebsocketNotifier::emitCache() replays old messages: don't treat them as fresh data
    if (data == m_lastWsCryptoData) {
        return;
    }
    m_lastWsCryptoData = data;
    m_lastWsCrypto = QDateTime::currentDateTimeUtc();

    QString mode = conf()->get(Config::ratesSourceCrypto).toString();
    if (mode == SRC_AUTO || mode == SRC_WEBSOCKET) {
        m_cryptoStatus = {sourceName(SRC_WEBSOCKET), QDateTime::currentDateTimeUtc(), {}};
        emit cryptoRatesReceived(data);
        emit statusChanged();
    }
}

void RatesProvider::onWebsocketFiatRates(const QJsonObject &data) {
    if (data == m_lastWsFiatData) {
        return;
    }
    m_lastWsFiatData = data;
    m_lastWsFiat = QDateTime::currentDateTimeUtc();

    QString mode = conf()->get(Config::ratesSourceFiat).toString();
    if (mode == SRC_AUTO || mode == SRC_WEBSOCKET) {
        m_fiatStatus = {sourceName(SRC_WEBSOCKET), QDateTime::currentDateTimeUtc(), {}};
        emit fiatRatesReceived(data);
        emit statusChanged();
    }
}

// ######################## Fallback chains ########################

void RatesProvider::fetchCryptoChain(const QStringList &sources, int index, quint64 generation, QStringList errors) {
    if (generation != m_cryptoGeneration) {
        return; // superseded by a newer refresh
    }
    if (index >= sources.size()) {
        m_cryptoStatus.error = "all sources failed (" + errors.join(", ") + ")";
        qWarning() << "RatesProvider: could not fetch crypto prices:" << errors;
        emit statusChanged();
        return;
    }

    const QString source = sources[index];
    this->fetchCrypto(source, [this, sources, index, generation, errors, source](bool ok, const QJsonArray &data) mutable {
        if (generation != m_cryptoGeneration) {
            return;
        }
        if (ok && validCrypto(data)) {
            qInfo() << "RatesProvider: crypto prices from" << source;
            m_cryptoStatus = {sourceName(source), QDateTime::currentDateTimeUtc(), {}};
            emit cryptoRatesReceived(data);
            emit statusChanged();
            return;
        }
        errors << sourceName(source);
        this->fetchCryptoChain(sources, index + 1, generation, errors);
    });
}

void RatesProvider::fetchFiatChain(const QStringList &sources, int index, quint64 generation, QStringList errors) {
    if (generation != m_fiatGeneration) {
        return;
    }
    if (index >= sources.size()) {
        m_fiatStatus.error = "all sources failed (" + errors.join(", ") + ")";
        qWarning() << "RatesProvider: could not fetch fiat rates:" << errors;
        emit statusChanged();
        return;
    }

    const QString source = sources[index];
    this->fetchFiat(source, [this, sources, index, generation, errors, source](bool ok, const QJsonObject &data) mutable {
        if (generation != m_fiatGeneration) {
            return;
        }
        QJsonObject rates = data.value("rates").toObject();
        if (ok && rates.size() > 1) {
            qInfo() << "RatesProvider: fiat rates from" << source;
            m_fiatStatus = {sourceName(source), QDateTime::currentDateTimeUtc(), {}};
            emit fiatRatesReceived(data);
            emit statusChanged();
            return;
        }
        errors << sourceName(source);
        this->fetchFiatChain(sources, index + 1, generation, errors);
    });
}

void RatesProvider::fetchCrypto(const QString &source, const CryptoCallback &cb) {
    if (source == "coingecko") return this->cryptoCoinGecko(cb);
    if (source == "kraken") return this->cryptoKraken(cb);
    if (source == "bitfinex") return this->cryptoBitfinex(cb);
    if (source == "cryptocompare") return this->cryptoCryptoCompare(cb);
    cb(false, {});
}

void RatesProvider::fetchFiat(const QString &source, const FiatCallback &cb) {
    if (source == "erapi") return this->fiatErApi(cb);
    if (source == "frankfurter") return this->fiatFrankfurter(cb);
    if (source == "coingecko") return this->fiatCoinGecko(cb);
    if (source == "cryptocompare") return this->fiatCryptoCompare(cb);
    cb(false, {});
}

// ######################## Crypto sources ########################

void RatesProvider::cryptoCoinGecko(const CryptoCallback &cb) {
    QStringList ids;
    for (const auto &symbol : cryptoSymbols()) {
        if (auto c = coinInfo(symbol)) {
            ids << c->coingecko;
        }
    }

    // Response has the same format as the Feather websocket "crypto_rates" message
    QString url = "https://api.coingecko.com/api/v3/coins/markets?vs_currency=usd&ids=" + ids.join(",");
    this->getJson(url, [cb](bool ok, const QJsonDocument &doc) {
        if (!ok || !doc.isArray()) {
            return cb(false, {});
        }
        QJsonArray result;
        for (const auto &entry : doc.array()) {
            QJsonObject obj = entry.toObject();
            result.append(marketEntry(obj.value("symbol").toString().toUpper(),
                                      obj.value("current_price").toDouble(),
                                      obj.value("price_change_percentage_24h").toDouble()));
        }
        cb(true, result);
    });
}

void RatesProvider::cryptoKraken(const CryptoCallback &cb) {
    // Kraken rejects the whole request if one pair is unknown, so query each pair separately
    struct State {
        int pending = 0;
        QJsonArray result;
    };
    auto state = QSharedPointer<State>::create();

    QList<QPair<QString, QString>> pairs; // symbol, pair
    for (const auto &symbol : cryptoSymbols()) {
        auto c = coinInfo(symbol);
        if (c && qstrlen(c->kraken) > 0) {
            pairs.append(qMakePair(QString(c->symbol), QString(c->kraken)));
        }
    }
    if (pairs.isEmpty()) {
        return cb(false, {});
    }
    state->pending = pairs.size();

    for (const auto &p : pairs) {
        QString symbol = p.first;
        QString url = "https://api.kraken.com/0/public/Ticker?pair=" + p.second;
        this->getJson(url, [cb, state, symbol](bool ok, const QJsonDocument &doc) {
            if (ok) {
                QJsonObject res = doc.object().value("result").toObject();
                if (!res.isEmpty()) {
                    // Key is the internal pair name (e.g. XXMRZUSD), only one entry expected
                    QJsonObject t = res.value(res.keys().first()).toObject();
                    double last = t.value("c").toArray().at(0).toString().toDouble();
                    double open = t.value("o").toString().toDouble(); // opening price of the day (UTC)
                    double change = (open > 0) ? (last - open) / open * 100.0 : 0.0;
                    if (last > 0) {
                        state->result.append(marketEntry(symbol, last, change));
                    }
                }
            }
            if (--state->pending == 0) {
                cb(true, state->result);
            }
        });
    }
}

void RatesProvider::cryptoBitfinex(const CryptoCallback &cb) {
    QStringList symbols;
    QHash<QString, QString> pairToSymbol;
    for (const auto &symbol : cryptoSymbols()) {
        auto c = coinInfo(symbol);
        if (c && qstrlen(c->bitfinex) > 0) {
            symbols << c->bitfinex;
            pairToSymbol[c->bitfinex] = c->symbol;
        }
    }

    QString url = "https://api-pub.bitfinex.com/v2/tickers?symbols=" + symbols.join(",");
    this->getJson(url, [cb, pairToSymbol](bool ok, const QJsonDocument &doc) {
        if (!ok || !doc.isArray()) {
            return cb(false, {});
        }
        // [SYMBOL, BID, BID_SIZE, ASK, ASK_SIZE, DAILY_CHANGE, DAILY_CHANGE_RELATIVE, LAST_PRICE, ...]
        QJsonArray result;
        for (const auto &entry : doc.array()) {
            QJsonArray t = entry.toArray();
            if (t.size() < 8) continue;
            QString symbol = pairToSymbol.value(t.at(0).toString());
            if (symbol.isEmpty()) continue;
            result.append(marketEntry(symbol, t.at(7).toDouble(), t.at(6).toDouble() * 100.0));
        }
        cb(true, result);
    });
}

void RatesProvider::cryptoCryptoCompare(const CryptoCallback &cb) {
    QString url = "https://min-api.cryptocompare.com/data/pricemultifull?tsyms=USD&fsyms=" + cryptoSymbols().join(",");
    this->getJson(url, [cb](bool ok, const QJsonDocument &doc) {
        if (!ok || !doc.isObject()) {
            return cb(false, {});
        }
        QJsonObject raw = doc.object().value("RAW").toObject();
        QJsonArray result;
        for (const auto &symbol : raw.keys()) {
            QJsonObject usd = raw.value(symbol).toObject().value("USD").toObject();
            result.append(marketEntry(symbol, usd.value("PRICE").toDouble(), usd.value("CHANGEPCT24HOUR").toDouble()));
        }
        cb(true, result);
    });
}

// ######################## Fiat sources ########################
// All results are rates relative to USD: {"rates": {"USD": 1, "EUR": 0.92, ...}}

void RatesProvider::fiatErApi(const FiatCallback &cb) {
    this->getJson("https://open.er-api.com/v6/latest/USD", [cb](bool ok, const QJsonDocument &doc) {
        QJsonObject obj = doc.object();
        if (!ok || obj.value("result").toString() != "success") {
            return cb(false, {});
        }
        QJsonObject rates = obj.value("rates").toObject();
        rates["USD"] = 1.0;
        cb(true, QJsonObject{{"rates", rates}});
    });
}

void RatesProvider::fiatFrankfurter(const FiatCallback &cb) {
    this->getJson("https://api.frankfurter.app/latest?from=USD", [cb](bool ok, const QJsonDocument &doc) {
        if (!ok) {
            return cb(false, {});
        }
        QJsonObject rates = doc.object().value("rates").toObject();
        rates["USD"] = 1.0;
        cb(true, QJsonObject{{"rates", rates}});
    });
}

void RatesProvider::fiatCoinGecko(const FiatCallback &cb) {
    // CoinGecko has no direct fiat endpoint: derive cross rates from the BTC price in each currency
    QStringList currencies;
    for (const auto &f : fiatSymbols()) {
        currencies << f.toLower();
    }
    QString url = "https://api.coingecko.com/api/v3/simple/price?ids=bitcoin&vs_currencies=" + currencies.join(",");
    this->getJson(url, [cb](bool ok, const QJsonDocument &doc) {
        QJsonObject btc = doc.object().value("bitcoin").toObject();
        double usd = btc.value("usd").toDouble();
        if (!ok || usd <= 0) {
            return cb(false, {});
        }
        QJsonObject rates;
        for (const auto &key : btc.keys()) {
            double v = btc.value(key).toDouble();
            if (v > 0) {
                rates[key.toUpper()] = v / usd;
            }
        }
        rates["USD"] = 1.0;
        cb(true, QJsonObject{{"rates", rates}});
    });
}

void RatesProvider::fiatCryptoCompare(const FiatCallback &cb) {
    QString url = "https://min-api.cryptocompare.com/data/price?fsym=USD&tsyms=" + fiatSymbols().join(",");
    this->getJson(url, [cb](bool ok, const QJsonDocument &doc) {
        QJsonObject obj = doc.object();
        if (!ok || obj.contains("Response")) { // {"Response":"Error", ...}
            return cb(false, {});
        }
        QJsonObject rates;
        for (const auto &key : obj.keys()) {
            double v = obj.value(key).toDouble();
            if (v > 0) {
                rates[key] = v;
            }
        }
        rates["USD"] = 1.0;
        cb(true, QJsonObject{{"rates", rates}});
    });
}

// ######################## Helpers ########################

void RatesProvider::getJson(const QString &url, const JsonCallback &cb) {
    QNetworkReply *reply = m_network->getJson(this, url);
    if (!reply) { // offline mode
        cb(false, {});
        return;
    }

    QPointer<QNetworkReply> guard(reply);
    QTimer::singleShot(REQUEST_TIMEOUT_MS, reply, [guard]{
        if (guard && guard->isRunning()) {
            guard->abort();
        }
    });

    connect(reply, &QNetworkReply::finished, this, [reply, cb, url]{
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            qWarning() << "RatesProvider:" << url << "failed:" << reply->errorString();
            cb(false, {});
            return;
        }

        QJsonParseError err{};
        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll(), &err);
        if (err.error != QJsonParseError::NoError) {
            qWarning() << "RatesProvider:" << url << "invalid JSON:" << err.errorString();
            cb(false, {});
            return;
        }
        cb(true, doc);
    });
}

QStringList RatesProvider::cryptoSymbols() {
    QStringList result{"XMR", "BTC"};

    QStringList wanted = conf()->get(Config::cryptoSymbols).toStringList();
    for (const auto &ticker : conf()->get(Config::tickers).toStringList()) {
        wanted << ticker.split("/");
    }
    for (const auto &c : COINS) {
        wanted << c.symbol;
    }

    for (const auto &s : wanted) {
        QString symbol = s.trimmed().toUpper();
        if (!symbol.isEmpty() && coinInfo(symbol) && !result.contains(symbol)) {
            result << symbol;
        }
    }
    return result;
}

QStringList RatesProvider::fiatSymbols() {
    QStringList result = DEFAULT_FIAT;
    QStringList extra = conf()->get(Config::fiatSymbols).toStringList();
    extra << conf()->get(Config::preferredFiatCurrency).toString();
    for (const auto &s : extra) {
        QString symbol = s.trimmed().toUpper();
        if (!symbol.isEmpty() && !result.contains(symbol)) {
            result << symbol;
        }
    }
    return result;
}

QJsonObject RatesProvider::marketEntry(const QString &symbol, double priceUsd, double change24h) {
    auto c = coinInfo(symbol);
    return QJsonObject{
        {"symbol", symbol.toLower()},
        {"name", c ? QString(c->name) : symbol},
        {"image", ""},
        {"current_price", priceUsd},
        {"price_change_percentage_24h", change24h},
    };
}

bool RatesProvider::validCrypto(const QJsonArray &data) {
    for (const auto &entry : data) {
        QJsonObject obj = entry.toObject();
        if (obj.value("symbol").toString().toUpper() == "XMR" && obj.value("current_price").toDouble() > 0) {
            return true;
        }
    }
    return false;
}
