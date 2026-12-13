// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project

#include "WinRtBle.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32

#include "WinRtAbi.h"

#include <atomic>
#include <map>
#include <mutex>

namespace MwBle {
namespace winrt_ble {

using namespace wrt;

namespace {

// ---- combase.dll ----------------------------------------------------------------

struct Api {
    HRESULT (WINAPI *RoInitialize)(int) = nullptr;
    HRESULT (WINAPI *RoActivateInstance)(HSTRING, IInspectable **) = nullptr;
    HRESULT (WINAPI *RoGetActivationFactory)(HSTRING, REFIID, void **) = nullptr;
    HRESULT (WINAPI *WindowsCreateString)(LPCWSTR, UINT32, HSTRING *) = nullptr;
    HRESULT (WINAPI *WindowsDeleteString)(HSTRING) = nullptr;
    LPCWSTR (WINAPI *WindowsGetStringRawBuffer)(HSTRING, UINT32 *) = nullptr;
    bool ok = false;
};

template<class F> void sym(HMODULE m, const char *name, F *f)
{
    *f = reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(m, name)));
}

const Api &api()
{
    static const Api a = [] {
        Api r;
        HMODULE m = LoadLibraryW(L"combase.dll");
        if (!m)
            return r;
        sym(m, "RoInitialize", &r.RoInitialize);
        sym(m, "RoActivateInstance", &r.RoActivateInstance);
        sym(m, "RoGetActivationFactory", &r.RoGetActivationFactory);
        sym(m, "WindowsCreateString", &r.WindowsCreateString);
        sym(m, "WindowsDeleteString", &r.WindowsDeleteString);
        sym(m, "WindowsGetStringRawBuffer", &r.WindowsGetStringRawBuffer);
        r.ok = r.RoInitialize && r.RoActivateInstance && r.RoGetActivationFactory && r.WindowsCreateString
               && r.WindowsDeleteString && r.WindowsGetStringRawBuffer;
        return r;
    }();
    return a;
}

// Поток вызывающего: если COM ещё не инициализирован — MTA. В UI-потоке Qt уже
// STA (OleInitialize) — тогда RPC_E_CHANGED_MODE, это нормально: все наши
// объекты WinRT агильные.
bool ensureRuntime()
{
    const Api &a = api();
    if (!a.ok)
        return false;
    a.RoInitialize(1 /* RO_INIT_MULTITHREADED */);
    return true;
}

constexpr GUID kIID_IUnknown = { 0x00000000, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };

bool sameGuid(const GUID &a, const GUID &b) { return std::memcmp(&a, &b, sizeof(GUID)) == 0; }

GUID toGuid(const Uuid &u)
{
    GUID g;
    g.Data1 = (uint32_t(u.b[0]) << 24) | (uint32_t(u.b[1]) << 16) | (uint32_t(u.b[2]) << 8) | u.b[3];
    g.Data2 = uint16_t((u.b[4] << 8) | u.b[5]);
    g.Data3 = uint16_t((u.b[6] << 8) | u.b[7]);
    std::memcpy(g.Data4, u.b + 8, 8);
    return g;
}

// ---- умный указатель COM ---------------------------------------------------------

template<class T>
class Com
{
public:
    Com() = default;
    Com(const Com &o) : p(o.p) { if (p) p->AddRef(); }
    Com(Com &&o) noexcept : p(o.p) { o.p = nullptr; }
    ~Com() { reset(); }
    Com &operator=(Com o) noexcept { std::swap(p, o.p); return *this; }
    T *get() const { return p; }
    T *operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    T **put() { reset(); return &p; }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    template<class U> Com<U> as(const GUID &iid) const
    {
        Com<U> r;
        if (p)
            p->QueryInterface(iid, reinterpret_cast<void **>(r.put()));
        return r;
    }
    static Com fromRaw(IUnknown *raw, const GUID &iid)
    {
        Com r;
        if (raw)
            raw->QueryInterface(iid, reinterpret_cast<void **>(r.put()));
        return r;
    }
private:
    T *p = nullptr;
};

class HStr
{
public:
    explicit HStr(const wchar_t *s) { api().WindowsCreateString(s, UINT32(wcslen(s)), &h); }
    ~HStr() { if (h) api().WindowsDeleteString(h); }
    HSTRING get() const { return h; }
private:
    HSTRING h = nullptr;
};

std::string utf8(HSTRING h)
{
    if (!h)
        return {};
    UINT32 n = 0;
    LPCWSTR w = api().WindowsGetStringRawBuffer(h, &n);
    std::string out;
    if (w && n) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, w, int(n), nullptr, 0, nullptr, nullptr);
        if (len > 0) {
            out.resize(size_t(len));
            WideCharToMultiByte(CP_UTF8, 0, w, int(n), &out[0], len, nullptr, nullptr);
        }
    }
    api().WindowsDeleteString(h);
    return out;
}

template<class T>
Com<T> factory(const wchar_t *cls, const GUID &iid, HRESULT *hr)
{
    Com<T> f;
    HStr name(cls);
    *hr = api().RoGetActivationFactory(name.get(), iid, reinterpret_cast<void **>(f.put()));
    return f;
}

// ---- делегаты (AsyncOperationCompletedHandler<T>, TypedEventHandler<A, B>) -------

template<class Iface, class A, class B>
class Delegate final : public Iface
{
public:
    Delegate(const GUID &iid, std::function<void(A, B)> fn) : m_iid(iid), m_fn(std::move(fn)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override
    {
        if (!out)
            return E_POINTER;
        if (sameGuid(riid, kIID_IUnknown) || sameGuid(riid, m_iid) || sameGuid(riid, IID_IAgileObject)) {
            *out = static_cast<Iface *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = --m_ref;
        if (r == 0)
            delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(A a, B b) override
    {
        try {
            m_fn(a, b);
        } catch (...) {
        }
        return S_OK;
    }

private:
    ~Delegate() = default;
    std::atomic<ULONG> m_ref{1};
    GUID m_iid;
    std::function<void(A, B)> m_fn;
};

using CompletedDelegate = Delegate<IAsyncCompletedHandler, IAsyncOperation *, int32_t>;
using EventDelegate = Delegate<ITypedEventHandler, IInspectable *, IInspectable *>;

// Ждать завершения IAsyncOperation<T>. done(hr, op): hr — ошибка операции
// (S_OK — можно звать op->GetResults). Может вызваться сразу, в этом же потоке.
HRESULT await(IAsyncOperation *op, const GUID &handlerIid, std::function<void(HRESULT, IAsyncOperation *)> done)
{
    if (!op)
        return E_POINTER;
    auto *d = new CompletedDelegate(handlerIid, [done](IAsyncOperation *o, int32_t status) {
        HRESULT hr = S_OK;
        if (status != AsyncCompleted) {
            Com<IAsyncInfo> info = Com<IAsyncInfo>::fromRaw(o, IID_IAsyncInfo);
            HRESULT code = S_OK;
            if (info)
                info->get_ErrorCode(&code);
            hr = FAILED(code) ? code : E_ABORT;
        }
        done(hr, o);
    });
    const HRESULT hr = op->put_Completed(d);
    d->Release();
    return hr;
}

std::vector<uint8_t> bytesOf(IBuffer *buf)
{
    std::vector<uint8_t> out;
    if (!buf)
        return out;
    UINT32 len = 0;
    buf->get_Length(&len);
    Com<IBufferByteAccess> acc = Com<IBufferByteAccess>::fromRaw(buf, IID_IBufferByteAccess);
    BYTE *p = nullptr;
    if (acc && SUCCEEDED(acc->Buffer(&p)) && p && len)
        out.assign(p, p + len);
    return out;
}

void closeObject(IUnknown *o)
{
    Com<IClosable> c = Com<IClosable>::fromRaw(o, IID_IClosable);
    if (c)
        c->Close();
}

} // namespace

// ==== Scanner ======================================================================

struct ScanState {
    std::mutex cbMx;                       // держится на время обратного вызова
    std::mutex mx;
    unsigned gen = 0;
    bool running = false;
    GUID service{};
    Com<IBluetoothLEAdvertisementWatcher> watcher;
    Token recvTok{}, stopTok{};
    std::map<uint64_t, std::pair<std::string, bool>> seen;   // адрес -> (имя, есть служба)
    std::function<void(const Advert &)> onAdvert;
    std::function<void(int)> onStopped;
};

Scanner::Scanner() : m_s(std::make_shared<ScanState>()) {}
Scanner::~Scanner() { stop(); }

bool Scanner::start(const Uuid &service, std::function<void(const Advert &)> onAdvert,
                    std::function<void(int)> onStopped, Err *err, long *hrOut)
{
    stop();
    auto fail = [&](Err e, HRESULT hr) {
        if (err) *err = e;
        if (hrOut) *hrOut = hr;
        return false;
    };
    if (!ensureRuntime())
        return fail(Err::NoWinRt, E_NOTIMPL);
    Com<IInspectable> inst;
    HStr cls(L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementWatcher");
    HRESULT hr = api().RoActivateInstance(cls.get(), inst.put());
    if (FAILED(hr))
        return fail(Err::NoWinRt, hr);
    Com<IBluetoothLEAdvertisementWatcher> w = inst.as<IBluetoothLEAdvertisementWatcher>(IID_IBluetoothLEAdvertisementWatcher);
    if (!w)
        return fail(Err::NoWinRt, E_NOINTERFACE);
    w->put_ScanningMode(ScanActive);        // имя часто только в ответе на сканирование

    std::shared_ptr<ScanState> s = m_s;
    unsigned g;
    {
        std::lock_guard<std::mutex> cl(s->cbMx);
        std::lock_guard<std::mutex> lk(s->mx);
        g = ++s->gen;
        s->service = toGuid(service);
        s->seen.clear();
        s->onAdvert = std::move(onAdvert);
        s->onStopped = std::move(onStopped);
    }
    std::weak_ptr<ScanState> ws = s;

    auto *recv = new EventDelegate(IID_Typed_Watcher_Received, [ws, g](IInspectable *, IInspectable *args) {
        std::shared_ptr<ScanState> s = ws.lock();
        if (!s)
            return;
        Com<IBluetoothLEAdvertisementReceivedEventArgs> a =
            Com<IBluetoothLEAdvertisementReceivedEventArgs>::fromRaw(args, IID_IBluetoothLEAdvertisementReceivedEventArgs);
        if (!a)
            return;
        Advert adv;
        INT16 rssi = 0;
        a->get_RawSignalStrengthInDBm(&rssi);
        a->get_BluetoothAddress(&adv.address);
        adv.rssi = rssi;
        Com<IInspectable> advI;
        a->get_Advertisement(advI.put());
        Com<IBluetoothLEAdvertisement> ad = advI.as<IBluetoothLEAdvertisement>(IID_IBluetoothLEAdvertisement);
        GUID svc;
        {
            std::lock_guard<std::mutex> lk(s->mx);
            svc = s->service;
        }
        if (ad) {
            HSTRING name = nullptr;
            if (SUCCEEDED(ad->get_LocalName(&name)))
                adv.name = utf8(name);
            Com<IVector> uuids;
            if (SUCCEEDED(ad->get_ServiceUuids(uuids.put())) && uuids) {
                UINT32 n = 0;
                uuids->get_Size(&n);
                for (UINT32 i = 0; i < n && !adv.hasService; ++i) {
                    GUID u{};
                    if (SUCCEEDED(uuids->GetAt(i, &u)) && sameGuid(u, svc))
                        adv.hasService = true;
                }
            }
        }
        std::lock_guard<std::mutex> cl(s->cbMx);
        {
            std::lock_guard<std::mutex> lk(s->mx);
            if (s->gen != g || !s->running)
                return;
            auto &known = s->seen[adv.address];
            if (!adv.name.empty())
                known.first = adv.name;
            else
                adv.name = known.first;
            known.second = known.second || adv.hasService;
            adv.hasService = known.second;
        }
        if (s->onAdvert)
            s->onAdvert(adv);
    });
    auto *stopped = new EventDelegate(IID_Typed_Watcher_Stopped, [ws, g](IInspectable *, IInspectable *args) {
        std::shared_ptr<ScanState> s = ws.lock();
        if (!s)
            return;
        int32_t e = BtOtherError;
        Com<IBluetoothLEAdvertisementWatcherStoppedEventArgs> a =
            Com<IBluetoothLEAdvertisementWatcherStoppedEventArgs>::fromRaw(args, IID_IBluetoothLEAdvertisementWatcherStoppedEventArgs);
        if (a)
            a->get_Error(&e);
        std::lock_guard<std::mutex> cl(s->cbMx);
        {
            std::lock_guard<std::mutex> lk(s->mx);
            if (s->gen != g || !s->running)
                return;
            s->running = false;
        }
        if (s->onStopped)
            s->onStopped(e);
    });
    Token rt{}, st{};
    hr = w->add_Received(recv, &rt);
    recv->Release();
    if (SUCCEEDED(hr)) {
        hr = w->add_Stopped(stopped, &st);
        if (FAILED(hr))
            w->remove_Received(rt);
    }
    stopped->Release();
    if (FAILED(hr))
        return fail(Err::ScanStart, hr);
    {
        std::lock_guard<std::mutex> lk(s->mx);
        s->watcher = w;
        s->recvTok = rt;
        s->stopTok = st;
        s->running = true;
    }
    hr = w->Start();
    if (FAILED(hr)) {
        stop();
        return fail(Err::ScanStart, hr);
    }
    return true;
}

void Scanner::stop()
{
    Com<IBluetoothLEAdvertisementWatcher> w;
    Token rt{}, st{};
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        std::lock_guard<std::mutex> lk(m_s->mx);
        ++m_s->gen;
        m_s->running = false;
        std::swap(w, m_s->watcher);
        rt = m_s->recvTok;
        st = m_s->stopTok;
        m_s->onAdvert = nullptr;
        m_s->onStopped = nullptr;
    }
    if (w) {
        w->Stop();
        w->remove_Received(rt);
        w->remove_Stopped(st);
    }
}

// ==== Link =========================================================================

struct LinkState {
    std::mutex cbMx;
    std::mutex mx;
    unsigned gen = 0;
    bool dead = false;
    bool opened = false;
    bool connectedSeen = false;
    bool wwr = false;
    int  mtu = 23;
    GUID svcUuid{}, rxUuid{}, txUuid{}, infoUuid{};
    Link::Callbacks cb;
    Com<IBluetoothLEDevice> device;
    Com<IInspectable> service;
    Com<IGattSession> session;
    Com<IGattCharacteristic> rx, tx, info;
    Com<IBufferFactory> buffers;
    Token connTok{}, valueTok{}, pduTok{};
    bool hasConnTok = false, hasValueTok = false, hasPduTok = false;
};

namespace {

struct Held {   // объекты одной сессии — освобождаются вне блокировок
    Com<IBluetoothLEDevice> device;
    Com<IInspectable> service;
    Com<IGattSession> session;
    Com<IGattCharacteristic> rx, tx, info;
    Token connTok{}, valueTok{}, pduTok{};
    bool hasConnTok = false, hasValueTok = false, hasPduTok = false;
};

Held takeLocked(LinkState &s)
{
    Held h;
    std::swap(h.device, s.device);
    std::swap(h.service, s.service);
    std::swap(h.session, s.session);
    std::swap(h.rx, s.rx);
    std::swap(h.tx, s.tx);
    std::swap(h.info, s.info);
    h.connTok = s.connTok; h.hasConnTok = s.hasConnTok;
    h.valueTok = s.valueTok; h.hasValueTok = s.hasValueTok;
    h.pduTok = s.pduTok; h.hasPduTok = s.hasPduTok;
    s.hasConnTok = s.hasValueTok = s.hasPduTok = false;
    s.opened = false;
    s.connectedSeen = false;
    s.mtu = 23;
    return h;
}

void teardown(Held &h)
{
    if (h.tx && h.hasValueTok)
        h.tx->remove_ValueChanged(h.valueTok);
    if (h.session) {
        if (h.hasPduTok)
            h.session->remove_MaxPduSizeChanged(h.pduTok);
        h.session->put_MaintainConnection(0);
    }
    if (h.device && h.hasConnTok)
        h.device->remove_ConnectionStatusChanged(h.connTok);
    h.rx.reset();
    h.tx.reset();
    h.info.reset();
    closeObject(h.session.get());
    closeObject(h.service.get());
    closeObject(h.device.get());   // Windows рвёт соединение, когда закрыты все ссылки
    h.session.reset();
    h.service.reset();
    h.device.reset();
}

// Ошибка шага сессии g: закрыть и сообщить closed().
void failLink(const std::shared_ptr<LinkState> &s, unsigned g, Err e, HRESULT hr)
{
    Held h;
    {
        std::lock_guard<std::mutex> cl(s->cbMx);
        {
            std::lock_guard<std::mutex> lk(s->mx);
            if (s->dead || s->gen != g)
                return;
            ++s->gen;
            h = takeLocked(*s);
        }
        if (s->cb.closed)
            s->cb.closed(e, hr);
    }
    teardown(h);
}

// Вызвать обратный вызов, если сессия g ещё текущая.
template<class F>
void emitIf(const std::shared_ptr<LinkState> &s, unsigned g, F &&f)
{
    std::lock_guard<std::mutex> cl(s->cbMx);
    {
        std::lock_guard<std::mutex> lk(s->mx);
        if (s->dead || s->gen != g)
            return;
    }
    f();
}

bool current(const std::shared_ptr<LinkState> &s, unsigned g)
{
    std::lock_guard<std::mutex> lk(s->mx);
    return !s->dead && s->gen == g;
}

Err gattErr(int32_t status)
{
    return status == GattAccessDenied ? Err::AccessDenied : status == GattUnreachable ? Err::Unreachable : Err::Gatt;
}

void stepSubscribe(const std::shared_ptr<LinkState> &s, unsigned g, std::vector<uint8_t> info);

// 4. Прочитать INFO (без кэша), затем подписка.
void stepReadInfo(const std::shared_ptr<LinkState> &s, unsigned g)
{
    Com<IGattCharacteristic> info;
    {
        std::lock_guard<std::mutex> lk(s->mx);
        if (s->gen != g) return;
        info = s->info;
    }
    Com<IAsyncOperation> op;
    HRESULT hr = info->ReadValueWithCacheModeAsync(CacheUncached, op.put());
    if (SUCCEEDED(hr))
        hr = await(op.get(), IID_AsyncHandler_GattReadResult, [s, g](HRESULT hr, IAsyncOperation *o) {
            if (!current(s, g)) return;
            Com<IGattReadResult> r;
            if (SUCCEEDED(hr))
                hr = o->GetResults(r.put());
            if (FAILED(hr) || !r) {
                failLink(s, g, Err::Unreachable, hr);
                return;
            }
            int32_t st = GattUnreachable;
            r->get_Status(&st);
            if (st != GattSuccess) {
                failLink(s, g, gattErr(st), hr);
                return;
            }
            Com<IBuffer> buf;
            r->get_Value(buf.put());
            stepSubscribe(s, g, bytesOf(buf.get()));
        });
    if (FAILED(hr))
        failLink(s, g, Err::Gatt, hr);
}

// 5. Подписаться на уведомления TX (CCCD), затем opened().
void stepSubscribe(const std::shared_ptr<LinkState> &s, unsigned g, std::vector<uint8_t> info)
{
    Com<IGattCharacteristic> tx;
    {
        std::lock_guard<std::mutex> lk(s->mx);
        if (s->gen != g) return;
        tx = s->tx;
    }
    Com<IAsyncOperation> op;
    HRESULT hr = tx->WriteClientCharacteristicConfigurationDescriptorAsync(CccdNotify, op.put());
    if (SUCCEEDED(hr))
        hr = await(op.get(), IID_AsyncHandler_GattCommunicationStatus,
                   [s, g, info = std::move(info)](HRESULT hr, IAsyncOperation *o) {
            if (!current(s, g)) return;
            int32_t st = GattUnreachable;
            if (SUCCEEDED(hr))
                hr = o->GetResults(&st);
            if (FAILED(hr) || st != GattSuccess) {
                failLink(s, g, FAILED(hr) ? Err::Unreachable : gattErr(st), hr);
                return;
            }
            int mtu = 23;
            {
                std::lock_guard<std::mutex> lk(s->mx);
                if (s->gen != g) return;
                s->opened = true;
                if (s->session) {
                    UINT16 pdu = 0;
                    if (SUCCEEDED(s->session->get_MaxPduSize(&pdu)) && pdu >= 23)
                        s->mtu = pdu;
                }
                mtu = s->mtu;
            }
            emitIf(s, g, [&] { if (s->cb.opened) s->cb.opened(mtu, info); });
        });
    if (FAILED(hr))
        failLink(s, g, Err::Gatt, hr);
}

// 3. Характеристики службы (без кэша).
void stepCharacteristics(const std::shared_ptr<LinkState> &s, unsigned g)
{
    Com<IInspectable> svc;
    {
        std::lock_guard<std::mutex> lk(s->mx);
        if (s->gen != g) return;
        svc = s->service;
    }
    Com<IGattDeviceService3> svc3 = svc.as<IGattDeviceService3>(IID_IGattDeviceService3);
    if (!svc3) {
        failLink(s, g, Err::NoWinRt, E_NOINTERFACE);
        return;
    }
    // Сессия GATT: MTU (MaxPduSize) и удержание соединения.
    Com<IInspectable> sessI;
    if (SUCCEEDED(svc3->get_Session(sessI.put()))) {
        Com<IGattSession> sess = sessI.as<IGattSession>(IID_IGattSession);
        if (sess) {
            sess->put_MaintainConnection(1);
            std::weak_ptr<LinkState> ws = s;
            auto *d = new EventDelegate(IID_Typed_GattSession_Inspectable, [ws, g](IInspectable *sender, IInspectable *) {
                std::shared_ptr<LinkState> s = ws.lock();
                if (!s) return;
                Com<IGattSession> se = Com<IGattSession>::fromRaw(sender, IID_IGattSession);
                UINT16 pdu = 0;
                if (!se || FAILED(se->get_MaxPduSize(&pdu)) || pdu < 23)
                    return;
                bool tell = false;
                {
                    std::lock_guard<std::mutex> lk(s->mx);
                    if (s->gen != g) return;
                    tell = s->opened && s->mtu != pdu;
                    s->mtu = pdu;
                }
                if (tell)
                    emitIf(s, g, [&] { if (s->cb.mtuChanged) s->cb.mtuChanged(pdu); });
            });
            Token t{};
            const bool ok = SUCCEEDED(sess->add_MaxPduSizeChanged(d, &t));
            d->Release();
            std::lock_guard<std::mutex> lk(s->mx);
            if (s->gen == g) {
                s->session = sess;
                s->pduTok = t;
                s->hasPduTok = ok;
            } else if (ok) {
                sess->remove_MaxPduSizeChanged(t);
            }
        }
    }
    Com<IAsyncOperation> op;
    HRESULT hr = svc3->GetCharacteristicsWithCacheModeAsync(CacheUncached, op.put());
    if (SUCCEEDED(hr))
        hr = await(op.get(), IID_AsyncHandler_GattCharacteristicsResult, [s, g](HRESULT hr, IAsyncOperation *o) {
            if (!current(s, g)) return;
            Com<IGattCharacteristicsResult> r;
            if (SUCCEEDED(hr))
                hr = o->GetResults(r.put());
            if (FAILED(hr) || !r) {
                failLink(s, g, Err::Unreachable, hr);
                return;
            }
            int32_t st = GattUnreachable;
            r->get_Status(&st);
            if (st != GattSuccess) {
                failLink(s, g, gattErr(st), hr);
                return;
            }
            Com<IVectorView> list;
            r->get_Characteristics(list.put());
            UINT32 n = 0;
            if (list)
                list->get_Size(&n);
            GUID rxU, txU, infoU;
            {
                std::lock_guard<std::mutex> lk(s->mx);
                rxU = s->rxUuid; txU = s->txUuid; infoU = s->infoUuid;
            }
            Com<IGattCharacteristic> rx, tx, info;
            for (UINT32 i = 0; i < n; ++i) {
                Com<IGattCharacteristic> c;
                if (FAILED(list->GetAt(i, c.put())) || !c)
                    continue;
                GUID u{};
                c->get_Uuid(&u);
                if (sameGuid(u, rxU)) rx = c;
                else if (sameGuid(u, txU)) tx = c;
                else if (sameGuid(u, infoU)) info = c;
            }
            uint32_t rxProps = 0, txProps = 0;
            if (rx) rx->get_CharacteristicProperties(&rxProps);
            if (tx) tx->get_CharacteristicProperties(&txProps);
            if (!rx || !tx || !info || !(txProps & PropNotify) || !(rxProps & (PropWrite | PropWriteWithoutResponse))) {
                failLink(s, g, Err::NoCharacteristics, S_OK);
                return;
            }
            // Уведомления TX: подписка на событие до записи CCCD (ble_link.md §5.2).
            std::weak_ptr<LinkState> ws = s;
            auto *d = new EventDelegate(IID_Typed_GattCharacteristic_ValueChanged, [ws, g](IInspectable *, IInspectable *args) {
                std::shared_ptr<LinkState> s = ws.lock();
                if (!s) return;
                Com<IGattValueChangedEventArgs> a = Com<IGattValueChangedEventArgs>::fromRaw(args, IID_IGattValueChangedEventArgs);
                if (!a) return;
                Com<IBuffer> buf;
                a->get_CharacteristicValue(buf.put());
                std::vector<uint8_t> frame = bytesOf(buf.get());
                emitIf(s, g, [&] { if (s->cb.notified) s->cb.notified(std::move(frame)); });
            });
            Token t{};
            const HRESULT ah = tx->add_ValueChanged(d, &t);
            d->Release();
            if (FAILED(ah)) {
                failLink(s, g, Err::Gatt, ah);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(s->mx);
                if (s->gen != g) {
                    tx->remove_ValueChanged(t);
                    return;
                }
                if (s->wwr && !(rxProps & PropWriteWithoutResponse)) s->wwr = false;
                if (!s->wwr && !(rxProps & PropWrite)) s->wwr = true;
                s->rx = rx; s->tx = tx; s->info = info;
                s->valueTok = t; s->hasValueTok = true;
            }
            stepReadInfo(s, g);
        });
    if (FAILED(hr))
        failLink(s, g, Err::Gatt, hr);
}

// 2. Служба CPB1 (без кэша — это и есть соединение).
void stepServices(const std::shared_ptr<LinkState> &s, unsigned g)
{
    Com<IBluetoothLEDevice> dev;
    GUID svcU;
    {
        std::lock_guard<std::mutex> lk(s->mx);
        if (s->gen != g) return;
        dev = s->device;
        svcU = s->svcUuid;
    }
    Com<IBluetoothLEDevice3> dev3 = dev.as<IBluetoothLEDevice3>(IID_IBluetoothLEDevice3);
    if (!dev3) {
        failLink(s, g, Err::NoWinRt, E_NOINTERFACE);
        return;
    }
    Com<IAsyncOperation> op;
    HRESULT hr = dev3->GetGattServicesForUuidWithCacheModeAsync(svcU, CacheUncached, op.put());
    if (SUCCEEDED(hr))
        hr = await(op.get(), IID_AsyncHandler_GattDeviceServicesResult, [s, g](HRESULT hr, IAsyncOperation *o) {
            if (!current(s, g)) return;
            Com<IGattDeviceServicesResult> r;
            if (SUCCEEDED(hr))
                hr = o->GetResults(r.put());
            if (FAILED(hr) || !r) {
                failLink(s, g, Err::Unreachable, hr);
                return;
            }
            int32_t st = GattUnreachable;
            r->get_Status(&st);
            if (st != GattSuccess) {
                failLink(s, g, gattErr(st), hr);
                return;
            }
            Com<IVectorView> list;
            r->get_Services(list.put());
            UINT32 n = 0;
            if (list)
                list->get_Size(&n);
            Com<IInspectable> svc;
            if (n == 0 || FAILED(list->GetAt(0, svc.put())) || !svc) {
                failLink(s, g, Err::NoService, S_OK);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(s->mx);
                if (s->gen != g) return;
                s->service = svc;
            }
            stepCharacteristics(s, g);
        });
    if (FAILED(hr))
        failLink(s, g, Err::Gatt, hr);
}

} // namespace

Link::Link(Callbacks cb) : m_s(std::make_shared<LinkState>())
{
    m_s->cb = std::move(cb);
}

Link::~Link()
{
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        std::lock_guard<std::mutex> lk(m_s->mx);
        m_s->dead = true;
    }
    close();
}

void Link::open(uint64_t address, const Uuid &service, const Uuid &rx, const Uuid &tx, const Uuid &info,
                bool writeWithoutResponse)
{
    close();
    std::shared_ptr<LinkState> s = m_s;
    unsigned g;
    {
        std::lock_guard<std::mutex> lk(s->mx);
        g = ++s->gen;
        s->svcUuid = toGuid(service);
        s->rxUuid = toGuid(rx);
        s->txUuid = toGuid(tx);
        s->infoUuid = toGuid(info);
        s->wwr = writeWithoutResponse;
    }
    if (!ensureRuntime()) {
        failLink(s, g, Err::NoWinRt, E_NOTIMPL);
        return;
    }
    HRESULT hr;
    Com<IBluetoothLEDeviceStatics> statics =
        factory<IBluetoothLEDeviceStatics>(L"Windows.Devices.Bluetooth.BluetoothLEDevice", IID_IBluetoothLEDeviceStatics, &hr);
    Com<IBufferFactory> bufs = factory<IBufferFactory>(L"Windows.Storage.Streams.Buffer", IID_IBufferFactory, &hr);
    if (!statics || !bufs) {
        failLink(s, g, Err::NoWinRt, hr);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(s->mx);
        s->buffers = bufs;
    }
    // 1. Устройство по адресу (из рекламы; без сопряжения — ble_link.md §5.4).
    Com<IAsyncOperation> op;
    hr = statics->FromBluetoothAddressAsync(address, op.put());
    if (SUCCEEDED(hr))
        hr = await(op.get(), IID_AsyncHandler_BluetoothLEDevice, [s, g](HRESULT hr, IAsyncOperation *o) {
            if (!current(s, g)) return;
            Com<IBluetoothLEDevice> dev;
            if (SUCCEEDED(hr))
                hr = o->GetResults(dev.put());
            if (FAILED(hr)) {
                failLink(s, g, Err::Unreachable, hr);
                return;
            }
            if (!dev) {
                failLink(s, g, Err::NotFound, S_OK);
                return;
            }
            std::weak_ptr<LinkState> ws = s;
            auto *d = new EventDelegate(IID_Typed_BluetoothLEDevice_Inspectable, [ws, g](IInspectable *sender, IInspectable *) {
                std::shared_ptr<LinkState> s = ws.lock();
                if (!s) return;
                Com<IBluetoothLEDevice> dv = Com<IBluetoothLEDevice>::fromRaw(sender, IID_IBluetoothLEDevice);
                int32_t cs = ConnDisconnected;
                if (!dv || FAILED(dv->get_ConnectionStatus(&cs)))
                    return;
                bool lost = false;
                {
                    std::lock_guard<std::mutex> lk(s->mx);
                    if (s->gen != g) return;
                    if (cs == ConnConnected)
                        s->connectedSeen = true;
                    else
                        lost = s->connectedSeen || s->opened;
                }
                if (lost)
                    failLink(s, g, Err::Lost, S_OK);
            });
            Token t{};
            const bool ok = SUCCEEDED(dev->add_ConnectionStatusChanged(d, &t));
            d->Release();
            {
                std::lock_guard<std::mutex> lk(s->mx);
                if (s->gen != g) {
                    if (ok) dev->remove_ConnectionStatusChanged(t);
                    return;
                }
                s->device = dev;
                s->connTok = t;
                s->hasConnTok = ok;
            }
            stepServices(s, g);
        });
    if (FAILED(hr))
        failLink(s, g, Err::Unreachable, hr);
}

bool Link::write(const uint8_t *data, size_t len)
{
    std::shared_ptr<LinkState> s = m_s;
    Com<IGattCharacteristic> rx;
    Com<IBufferFactory> bufs;
    unsigned g;
    bool wwr;
    {
        std::lock_guard<std::mutex> lk(s->mx);
        if (!s->opened || !s->rx || !s->buffers)
            return false;
        rx = s->rx;
        bufs = s->buffers;
        g = s->gen;
        wwr = s->wwr;
    }
    Com<IBuffer> buf;
    HRESULT hr = bufs->Create(UINT32(len), buf.put());
    Com<IBufferByteAccess> acc;
    BYTE *p = nullptr;
    if (SUCCEEDED(hr)) {
        acc = buf.as<IBufferByteAccess>(IID_IBufferByteAccess);
        hr = acc ? acc->Buffer(&p) : E_NOINTERFACE;
    }
    if (SUCCEEDED(hr) && len) {
        if (!p)
            hr = E_POINTER;
        else
            std::memcpy(p, data, len);
    }
    if (SUCCEEDED(hr))
        hr = buf->put_Length(UINT32(len));
    Com<IAsyncOperation> op;
    if (SUCCEEDED(hr))
        hr = rx->WriteValueWithOptionAsync(buf.get(), wwr ? WriteWithoutResponse : WriteWithResponse, op.put());
    if (SUCCEEDED(hr))
        hr = await(op.get(), IID_AsyncHandler_GattCommunicationStatus, [s, g](HRESULT hr, IAsyncOperation *o) {
            if (!current(s, g)) return;
            int32_t st = GattUnreachable;
            if (SUCCEEDED(hr))
                hr = o->GetResults(&st);
            if (FAILED(hr) || st != GattSuccess) {
                failLink(s, g, FAILED(hr) ? Err::Gatt : gattErr(st), hr);
                return;
            }
            emitIf(s, g, [&] { if (s->cb.written) s->cb.written(); });
        });
    if (FAILED(hr)) {
        failLink(s, g, Err::Gatt, hr);
        return false;
    }
    return true;
}

void Link::close()
{
    Held h;
    {
        std::lock_guard<std::mutex> cl(m_s->cbMx);
        std::lock_guard<std::mutex> lk(m_s->mx);
        ++m_s->gen;
        h = takeLocked(*m_s);
    }
    teardown(h);
}

int Link::mtu() const
{
    std::lock_guard<std::mutex> lk(m_s->mx);
    return m_s->mtu;
}

bool Link::writeWithoutResponse() const
{
    std::lock_guard<std::mutex> lk(m_s->mx);
    return m_s->wwr;
}

} // namespace winrt_ble
} // namespace MwBle

#endif // _WIN32

namespace MwBle {
namespace winrt_ble {

bool parseUuid(const char *text, Uuid *out)
{
    if (!text || !out)
        return false;
    int n = 0;
    for (const char *p = text; *p; ++p) {
        if (*p == '-' || *p == '{' || *p == '}')
            continue;
        int v;
        if (*p >= '0' && *p <= '9') v = *p - '0';
        else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
        else return false;
        if (n >= 32)
            return false;
        if (n % 2 == 0) out->b[n / 2] = uint8_t(v << 4);
        else out->b[n / 2] |= uint8_t(v);
        ++n;
    }
    return n == 32;
}

std::string addressToString(uint64_t a)
{
    char buf[18];
    std::snprintf(buf, sizeof buf, "%02X:%02X:%02X:%02X:%02X:%02X",
                  unsigned(a >> 40) & 0xff, unsigned(a >> 32) & 0xff, unsigned(a >> 24) & 0xff,
                  unsigned(a >> 16) & 0xff, unsigned(a >> 8) & 0xff, unsigned(a) & 0xff);
    return buf;
}

bool addressFromString(const std::string &text, uint64_t *address)
{
    uint64_t a = 0;
    int digits = 0;
    for (char c : text) {
        if (c == ':' || c == '-')
            continue;
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else return false;
        a = (a << 4) | uint64_t(v);
        if (++digits > 12)
            return false;
    }
    if (digits != 12)
        return false;
    if (address)
        *address = a;
    return true;
}

} // namespace winrt_ble
} // namespace MwBle
