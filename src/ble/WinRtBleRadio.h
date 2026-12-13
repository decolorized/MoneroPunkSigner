// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// BleRadio на Windows Runtime (winrt/WinRtBle): родной Bluetooth LE Windows
// 10+ в любой сборке — MinGW (Guix, MSYS2) и MSVC, без Qt Bluetooth и без
// помощника. Ядро присылает события из пула потоков; здесь они ставятся в
// очередь UI-потока, устаревшие (после close()/нового open()) отбрасываются.

#ifndef FEATHER_MWWINRTBLERADIO_H
#define FEATHER_MWWINRTBLERADIO_H

#include "BleRadio.h"

#include <atomic>
#include <memory>

namespace MwBle {

namespace winrt_ble { class Scanner; class Link; }

class WinRtBleRadio : public BleRadio
{
    Q_OBJECT

public:
    // writeWithoutResponse: как у QtBleRadio — быстрее, по умолчанию выкл.
    explicit WinRtBleRadio(bool writeWithoutResponse = false, QObject *parent = nullptr);
    ~WinRtBleRadio() override;

    QString name() const override;
    bool startScan(QString *error) override;
    void stopScan() override;
    void open(const QString &handle) override;
    void write(const QByteArray &frame) override;
    bool canWrite() const override;
    void close() override;
    int  mtu() const override { return m_mtu; }

    static constexpr int kMaxInFlightWwr = 6;   // ble_link.md §6.6: 4–8 записей «в полёте»

private:
    bool m_wwrWanted;
    std::unique_ptr<winrt_ble::Scanner> m_scanner;
    std::unique_ptr<winrt_ble::Link> m_link;
    unsigned m_scanGen = 0;                 // только UI-поток (захват при start)
    std::atomic<unsigned> m_linkGen{0};      // читается и из пула потоков
    bool m_open = false;
    bool m_wwr = false;
    int  m_inFlight = 0;
    int  m_mtu = 23;
};

} // namespace MwBle

#endif // FEATHER_MWWINRTBLERADIO_H
