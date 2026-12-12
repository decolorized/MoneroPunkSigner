// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Проверка звукового слоя:
//  1. Resampler: пачка CPA1 A6 48 кГц -> 44,1 кГц -> 48 кГц декодируется
//     (так работает QtAudioBackend на устройствах без 48 кГц).
//  2. С аргументом --loop (нужен звуковой сервер, например PulseAudio с
//     null-sink, где микрофон — монитор динамика): один QtAudioBackend
//     играет пачку, второй записывает; запись декодируется.

#include <QCoreApplication>
#include <QDebug>
#include <QMediaDevices>
#include <QThread>

#include <cmath>
#include <cstring>

#include "QtAudioBackend.h"
#include "cpa1_pc.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { ++g_fail; qWarning("FAIL %s:%d: %s", __FILE__, __LINE__, #c); } } while (0)

static std::vector<int16_t> makeBurst(unsigned dp, unsigned cp, unsigned nblk, float levelDb,
                                      std::vector<std::vector<uint8_t>> &pay)
{
    uint8_t hdr[CPA1_HDR_LEN], ack[CPA1_ACK_LEN] = {0}, ccw[CPA1_CTRL_CW];
    cpa1_burst_header(hdr, CPA1_F_DEV, uint8_t(dp), uint8_t(cp), 0, 5, 0x12345678u, uint8_t(nblk), 0);
    for (int i = 0; i < CPA1_ACK_LEN; ++i) ack[i] = uint8_t(i * 7);
    cpa1_ctrl_block(ack, ccw);
    std::vector<uint8_t> blocks(nblk * CPA1_DATA_CW + 1);
    pay.assign(nblk, std::vector<uint8_t>(CPA1_DATA_PAYLOAD));
    for (unsigned b = 0; b < nblk; ++b) {
        for (int i = 0; i < CPA1_DATA_PAYLOAD; ++i) pay[b][i] = uint8_t(i * 13 + b);
        cpa1_data_block(uint16_t(b), pay[b].data(), CPA1_DATA_PAYLOAD, b, 0, blocks.data() + b * CPA1_DATA_CW);
    }
    cpa1_tx_t t = {hdr, ccw, blocks.data(), nblk, uint8_t(dp), uint8_t(cp), nullptr, std::pow(10.f, levelDb / 20.f)};
    std::vector<int16_t> x(cpa1_burst_len(dp, cp, nblk, CPA1_NDATA));
    std::vector<uint8_t> work(cpa1_tx_work(dp, cp, nblk));
    x.resize(cpa1_tx_burst(&t, x.data(), x.size(), work.data()));
    return x;
}

static bool decode(const std::vector<int16_t> &x, unsigned nblk, const std::vector<std::vector<uint8_t>> &pay,
                   float *snr)
{
    size_t pos = 0, next = 0;
    if (!cpa1_find_burst(x.data(), x.size(), 0, 0.25f, &pos, &next)) return false;
    static uint8_t data[CPA1_MAX_BLOCKS][CPA1_DATA_PAYLOAD];
    static cpa1_rx_t r;
    r.blk_data = data;
    std::vector<uint8_t> work(cpa1_rx_work_size());
    const uint8_t *masks[256] = {nullptr};
    cpa1_receive(x.data(), x.size(), pos, masks, work.data(), &r);
    *snr = r.snr_da;
    if (!r.ok || !r.ctrl_ok || r.nblocks_ok != nblk) return false;
    for (unsigned i = 0; i < nblk; ++i)
        if (std::memcmp(data[i], pay[r.blk_idx[i]].data(), CPA1_DATA_PAYLOAD)) return false;
    return true;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    cpa1_modem_init();
    std::vector<std::vector<uint8_t>> pay;
    const std::vector<int16_t> x = makeBurst(6, 2, 8, -12.0f, pay);

    // 1. 48 -> 44.1 -> 48 кГц
    {
        std::vector<float> f(x.size() + 6000, 0.0f), a, b;
        for (size_t i = 0; i < x.size(); ++i) f[3000 + i] = x[i] / 32768.0f;
        MwAudio::Resampler down, up;
        down.setup(48000, 44100);
        up.setup(44100, 48000);
        down.process(f.data(), f.size(), a);
        up.process(a.data(), a.size(), b);
        std::vector<int16_t> y(b.size());
        for (size_t i = 0; i < b.size(); ++i) y[i] = int16_t(std::lround(std::max(-1.0f, std::min(b[i], 0.99997f)) * 32768.0f));
        float snr = 0;
        CHECK(decode(y, 8, pay, &snr));
        qInfo("resampler 48 -> 44.1 -> 48 kHz: A6 burst decoded, SNR %.1f dB", double(snr));
        CHECK(snr > 25.0f);
    }

    // 2. Реальный звук через сервер (необязательно)
    if (argc > 1 && !std::strcmp(argv[1], "--loop")) {
        MwAudio::QtAudioBackend player{QAudioDevice{}, QAudioDevice{}}, recorder{QAudioDevice{}, QAudioDevice{}};
        QString err;
        CHECK(recorder.start(&err));
        CHECK(player.start(&err));
        if (!err.isEmpty()) qWarning() << err;
        qInfo() << "player:" << player.describe();
        QThread::msleep(300);
        const quint64 from = recorder.captured();
        std::atomic_bool stop{false};
        player.play(x.data(), x.size(), stop);
        QThread::msleep(500);
        std::vector<int16_t> cap;
        recorder.read(from, cap);
        float snr = 0;
        const bool ok = decode(cap, 8, pay, &snr);
        CHECK(ok);
        qInfo("loop through the sound server: %zu samples recorded, burst %s, SNR %.1f dB, input %.1f dBFS",
              cap.size(), ok ? "decoded" : "NOT decoded", double(snr), double(recorder.inputLevelDbfs()));
        player.stop();
        recorder.stop();
    }
    qInfo("%s", g_fail ? "FAILED" : "all ok");
    return g_fail ? 1 : 0;
}
