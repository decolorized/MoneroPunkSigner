// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Подделка winrt_ble::Scanner/Link для test_winrt_radio (не Windows): вместо
// радио — устройство из прошивки (src/cpb1/tests/device), обратные вызовы —
// из отдельного потока, как из пула потоков Windows, с той же гарантией:
// после close()/деструктора вызовов нет.

#include "winrt/WinRtBle.h"

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

extern "C" {
#include "device/cpb1.h"
#include "device/link.h"
}

#include "fake_winrt.h"

namespace {

std::string g_sasFile = "sas.txt";
bool g_reject = false;
std::atomic<int> g_dropAfterWrites{-1};
std::atomic<int> g_writes{0};

void dev_random(void *out, size_t n)
{
    static unsigned s = 777;
    auto *p = static_cast<unsigned char *>(out);
    for (size_t i = 0; i < n; i++) { s = s * 1103515245u + 12345u; p[i] = (unsigned char)(s >> 16); }
}

size_t dev_handle(const uint8_t *msg, size_t len, uint8_t *out, size_t cap)
{
    size_t n = 0;
    if (len < 24) { mw_link_msg_build(0xFF, 7, nullptr, 0, out, cap, &n); return n; }
    uint8_t cmd = msg[9], arg = msg[10];
    uint32_t pl = uint32_t(msg[12]) | (uint32_t(msg[13]) << 8) | (uint32_t(msg[14]) << 16) | (uint32_t(msg[15]) << 24);
    if (cmd == 0x01) mw_link_msg_build(0x81, arg, msg + 20, pl, out, cap, &n);
    else if (cmd == 0x03) mw_link_msg_build(0x83, 2, nullptr, 0, out, cap, &n);
    else if (cmd == 0x04) {
        const uint32_t k = 200000;
        auto *tmp = static_cast<uint8_t *>(malloc(k));
        for (uint32_t i = 0; i < k; i++) tmp[i] = uint8_t(i * 31);
        mw_link_msg_build(0x84, arg, tmp, k, out, cap, &n);
        free(tmp);
    } else mw_link_msg_build(0xFF, 1, nullptr, 0, out, cap, &n);
    return n;
}

// Один поток-«пул»: задачи по очереди.
class Pool
{
public:
    Pool() : m_th([this] { run(); }) {}
    ~Pool()
    {
        { std::lock_guard<std::mutex> lk(m_mx); m_stop = true; }
        m_cv.notify_all();
        m_th.join();
    }
    void post(std::function<void()> f)
    {
        { std::lock_guard<std::mutex> lk(m_mx); m_q.push_back(std::move(f)); }
        m_cv.notify_all();
    }
private:
    void run()
    {
        for (;;) {
            std::function<void()> f;
            {
                std::unique_lock<std::mutex> lk(m_mx);
                m_cv.wait(lk, [this] { return m_stop || !m_q.empty(); });
                if (m_q.empty()) return;
                f = std::move(m_q.front());
                m_q.pop_front();
            }
            f();
        }
    }
    std::mutex m_mx;
    std::condition_variable m_cv;
    std::deque<std::function<void()>> m_q;
    bool m_stop = false;
    std::thread m_th;
};

Pool &pool()
{
    static Pool p;
    return p;
}

} // namespace

void fakeWinRtConfigure(const char *sasFile, bool reject)
{
    g_sasFile = sasFile;
    g_reject = reject;
    g_writes = 0;
    g_dropAfterWrites = -1;
}

void fakeWinRtDropAfterWrites(int n)
{
    g_writes = 0;
    g_dropAfterWrites = n;
}

namespace MwBle {
namespace winrt_ble {

struct ScanState {
    std::mutex cbMx;
    unsigned gen = 0;
    std::function<void(const Advert &)> onAdvert;
};

Scanner::Scanner() : m_s(std::make_shared<ScanState>()) {}
Scanner::~Scanner() { stop(); }

bool Scanner::start(const Uuid &, std::function<void(const Advert &)> onAdvert, std::function<void(int)>,
                    Err *, long *)
{
    stop();
    unsigned g;
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        g = ++m_s->gen;
        m_s->onAdvert = std::move(onAdvert);
    }
    std::shared_ptr<ScanState> s = m_s;
    pool().post([s, g] {
        auto emit = [&](const Advert &a) {
            std::lock_guard<std::mutex> cl(s->cbMx);
            if (s->gen == g && s->onAdvert) s->onAdvert(a);
        };
        Advert other;                      // чужое устройство: не показывать
        other.address = 0x112233445566ull;
        other.name = "Headphones";
        other.rssi = -70;
        emit(other);
        Advert cp;
        cp.address = 0xAABBCCDDEE01ull;
        cp.name = "ColdPunk 1A2B-3C4D";
        cp.rssi = -55;
        emit(cp);
        Advert noName;                     // реклама без имени, но со службой
        noName.address = 0xAABBCCDDEE02ull;
        noName.hasService = true;
        noName.rssi = -80;
        emit(noName);
    });
    return true;
}

void Scanner::stop()
{
    std::lock_guard<std::mutex> cl(m_s->cbMx);
    ++m_s->gen;
    m_s->onAdvert = nullptr;
}

struct LinkState {
    std::mutex cbMx;
    unsigned gen = 0;
    bool dead = false;
    Link::Callbacks cb;
    cpb1_dev_t *dev = nullptr;     // только поток пула
    bool sasDone = false;
    bool open = false;
};

namespace {

template<class F>
bool emitIf(const std::shared_ptr<LinkState> &s, unsigned g, F &&f)
{
    std::lock_guard<std::mutex> cl(s->cbMx);
    if (s->dead || s->gen != g) return false;
    f();
    return true;
}

void failLink(const std::shared_ptr<LinkState> &s, unsigned g, Err e)
{
    std::lock_guard<std::mutex> cl(s->cbMx);
    if (s->dead || s->gen != g) return;
    ++s->gen;
    if (s->cb.closed) s->cb.closed(e, 0);
}

void flush(const std::shared_ptr<LinkState> &s, unsigned g)
{
    uint8_t f[600];
    size_t n;
    while ((n = cpb1_dev_next_frame(s->dev, f, 182)) > 0) {
        std::vector<uint8_t> v(f, f + n);
        emitIf(s, g, [&] { s->cb.notified(std::move(v)); });
    }
    cpb1_status_t st;
    cpb1_dev_status(s->dev, &st);
    if (!s->sasDone && st.code[0]) {          // v2: the new code is on the screen right after connecting
        s->sasDone = true;
        if (FILE *fp = fopen(g_sasFile.c_str(), "w")) { fputs(st.code, fp); fclose(fp); }
    }
    if (cpb1_dev_drop_wanted(s->dev) && st.state != CPB1_S_IDLE) {
        cpb1_dev_disconnect(s->dev);
        failLink(s, g, Err::Lost);
    }
}

} // namespace

Link::Link(Callbacks cb) : m_s(std::make_shared<LinkState>())
{
    m_s->cb = std::move(cb);
    std::shared_ptr<LinkState> s = m_s;
    pool().post([s] {
        cpb1_port_t p;
        memset(&p, 0, sizeof p);
        p.handle = dev_handle;
        p.random = dev_random;
        s->dev = cpb1_dev_create(&p, CPB1_RX_WINDOW);
        cpb1_dev_set_identity(s->dev, "ColdPunk 1A2B-3C4D", "1A2B-3C4D");
    });
}

Link::~Link()
{
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        m_s->dead = true;
    }
    close();
    std::shared_ptr<LinkState> s = m_s;
    pool().post([s] { if (s->dev) cpb1_dev_destroy(s->dev); s->dev = nullptr; });
}

void Link::open(uint64_t address, const Uuid &, const Uuid &, const Uuid &, const Uuid &, bool)
{
    close();
    unsigned g;
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        g = ++m_s->gen;
    }
    std::shared_ptr<LinkState> s = m_s;
    pool().post([s, g, address] {
        if (address == 0xAABBCCDDEE02ull) {        // «не ColdPunk»
            failLink(s, g, Err::NoService);
            return;
        }
        s->sasDone = false;
        s->open = true;
        cpb1_dev_connect(s->dev, 185, 1000);
        cpb1_dev_subscribe(s->dev, true);
        {
            cpb1_status_t st;
            cpb1_dev_status(s->dev, &st);       // v2: the new code on the screen
            if (FILE *fp = fopen(g_sasFile.c_str(), "w")) { fputs(st.code, fp); fclose(fp); }
            s->sasDone = true;
        }
        uint8_t info[64];
        const size_t k = cpb1_info_value("ColdPunk 1A2B-3C4D", false, info, sizeof info);
        std::vector<uint8_t> v(info, info + k);
        emitIf(s, g, [&] { s->cb.opened(185, std::move(v)); });
    });
}

bool Link::write(const uint8_t *data, size_t len)
{
    unsigned g;
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        g = m_s->gen;
    }
    std::shared_ptr<LinkState> s = m_s;
    std::vector<uint8_t> frame(data, data + len);
    pool().post([s, g, frame] {
        {
            std::lock_guard<std::mutex> cl(s->cbMx);
            if (s->dead || s->gen != g) return;
        }
        const int drop = g_dropAfterWrites.load();
        if (drop >= 0 && ++g_writes > drop) {
            failLink(s, g, Err::Lost);
            return;
        }
        cpb1_dev_on_frame(s->dev, frame.data(), frame.size(), 2000);
        emitIf(s, g, [&] { s->cb.written(); });
        flush(s, g);
    });
    return true;
}

void Link::close()
{
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        ++m_s->gen;
    }
    std::shared_ptr<LinkState> s = m_s;
    pool().post([s] {
        if (s->open && s->dev) cpb1_dev_disconnect(s->dev);
        s->open = false;
    });
}

int Link::mtu() const { return 185; }
bool Link::writeWithoutResponse() const { return false; }

} // namespace winrt_ble
} // namespace MwBle
