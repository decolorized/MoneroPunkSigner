// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: The Feather Wallet Project
//
// Минимальные объявления Windows Runtime ABI для Bluetooth LE (только то, что
// нужно WinRtBle.cpp). Свои, а не <windows.devices.bluetooth.*.h>: в mingw-w64
// до v12 этих заголовков нет вовсе, а IBluetoothLEDevice3 там не определён и
// в v13/v14. Так код собирается одинаково MinGW (Guix, MSYS2) и MSVC.
//
// Правила:
//   * порядок методов в каждом интерфейсе — как в метаданных Windows SDK
//     (сверено с mingw-w64 master и windows-rs 0.58, см. tools/check_abi.py);
//   * интерфейс объявлен только до последнего нужного метода (префикс
//     vtable) — остальные слоты мы не вызываем и не реализуем;
//   * параметризованные интерфейсы (IAsyncOperation<T>, TypedEventHandler,
//     IVectorView<T>) имеют одинаковый ABI для любых T — один объявленный
//     тип на всех, а IID свой у каждой специализации (константы ниже,
//     совпадают с mingw-w64 и с расчётом pinterface по SHA-1).

#ifndef FEATHER_MWBLE_WINRTABI_H
#define FEATHER_MWBLE_WINRTABI_H

#ifndef _WIN32
#error "WinRtAbi.h is Windows-only"
#endif

#include <windows.h>
#include <inspectable.h>
#include <winstring.h>

#include <cstdint>

namespace MwBle {
namespace wrt {

struct Token { int64_t value; };              // EventRegistrationToken

// ---- IID --------------------------------------------------------------------

#define MWBLE_IID(name, l, w1, w2, b0, b1, b2, b3, b4, b5, b6, b7) \
    static constexpr GUID name = { l, w1, w2, { b0, b1, b2, b3, b4, b5, b6, b7 } }

MWBLE_IID(IID_IAgileObject,      0x94ea2b94, 0xe9cc, 0x49e0, 0xc0,0xff, 0xee,0x64,0xca,0x8f,0x5b,0x90);
MWBLE_IID(IID_IAsyncInfo,        0x00000036, 0x0000, 0x0000, 0xc0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46);
MWBLE_IID(IID_IClosable,         0x30d5a829, 0x7fa4, 0x4026, 0x83,0xbb, 0xd7,0x5b,0xae,0x4e,0xa9,0x9e);
MWBLE_IID(IID_IBuffer,           0x905a0fe0, 0xbc53, 0x11df, 0x8c,0x49, 0x00,0x1e,0x4f,0xc6,0x86,0xda);
MWBLE_IID(IID_IBufferByteAccess, 0x905a0fef, 0xbc53, 0x11df, 0x8c,0x49, 0x00,0x1e,0x4f,0xc6,0x86,0xda);
MWBLE_IID(IID_IBufferFactory,    0x71af914d, 0xc10f, 0x484b, 0xbc,0x50, 0x14,0xbc,0x62,0x3b,0x3a,0x27);

MWBLE_IID(IID_IBluetoothLEAdvertisementWatcher,           0xa6ac336f, 0xf3d3, 0x4297, 0x8d,0x6c, 0xc8,0x1e,0xa6,0x62,0x3f,0x40);
MWBLE_IID(IID_IBluetoothLEAdvertisementReceivedEventArgs, 0x27987ddf, 0xe596, 0x41be, 0x8d,0x43, 0x9e,0x67,0x31,0xd4,0xa9,0x13);
MWBLE_IID(IID_IBluetoothLEAdvertisement,                  0x066fb2b7, 0x33d1, 0x4e7d, 0x83,0x67, 0xcf,0x81,0xd0,0xf7,0x96,0x53);
MWBLE_IID(IID_IBluetoothLEAdvertisementWatcherStoppedEventArgs, 0xdd40f84d, 0xe7b9, 0x43e3, 0x9c,0x04, 0x06,0x85,0xd0,0x85,0xfd,0x8c);
MWBLE_IID(IID_IBluetoothLEDeviceStatics,  0xc8cf1a19, 0xf0b6, 0x4bf0, 0x86,0x89, 0x41,0x30,0x3d,0xe2,0xd9,0xf4);
MWBLE_IID(IID_IBluetoothLEDevice,         0xb5ee2f7b, 0x4ad8, 0x4642, 0xac,0x48, 0x80,0xa0,0xb5,0x00,0xe8,0x87);
MWBLE_IID(IID_IBluetoothLEDevice3,        0xaee9e493, 0x44ac, 0x40dc, 0xaf,0x33, 0xb2,0xc1,0x3c,0x01,0xca,0x46);
MWBLE_IID(IID_IBluetoothLEDevice4,        0x2b605031, 0x2248, 0x4b2f, 0xac,0xf0, 0x7c,0xee,0x36,0xfc,0x58,0x70);
MWBLE_IID(IID_IGattSessionStatics,        0x2e65b95c, 0x539f, 0x4db7, 0x82,0xa8, 0x73,0xbd,0xbb,0xf7,0x3e,0xbf);
MWBLE_IID(IID_IGattDeviceServicesResult,  0x171dd3ee, 0x016d, 0x419d, 0x83,0x8a, 0x57,0x6c,0xf4,0x75,0xa3,0xd8);
MWBLE_IID(IID_IGattDeviceService,         0xac7b7c05, 0xb33c, 0x47cf, 0x99,0x0f, 0x6b,0x8f,0x55,0x77,0xdf,0x71);
MWBLE_IID(IID_IGattDeviceService3,        0xb293a950, 0x0c53, 0x437c, 0xa9,0xb3, 0x5c,0x32,0x10,0xc6,0xe5,0x69);
MWBLE_IID(IID_IGattCharacteristicsResult, 0x1194945c, 0xb257, 0x4f3e, 0x9d,0xb7, 0xf6,0x8b,0xc9,0xa9,0xae,0xf2);
MWBLE_IID(IID_IGattCharacteristic,        0x59cb50c1, 0x5934, 0x4f68, 0xa1,0x98, 0xeb,0x86,0x4f,0xa4,0x4e,0x6b);
MWBLE_IID(IID_IGattReadResult,            0x63a66f08, 0x1aea, 0x4c4c, 0xa5,0x0f, 0x97,0xba,0xe4,0x74,0xb3,0x48);
MWBLE_IID(IID_IGattValueChangedEventArgs, 0xd21bdb54, 0x06e3, 0x4ed8, 0xa2,0x63, 0xac,0xfa,0xc8,0xba,0x73,0x13);
MWBLE_IID(IID_IGattSession,               0xd23b5143, 0xe04e, 0x4c24, 0x99,0x9c, 0x9c,0x25,0x6f,0x98,0x56,0xb1);

// Специализации параметризованных интерфейсов (pinterface IID).
MWBLE_IID(IID_AsyncOp_BluetoothLEDevice,            0x375f9d67, 0x74a2, 0x5f91, 0xa1,0x1d, 0x16,0x90,0x93,0x71,0x8d,0x41);
MWBLE_IID(IID_AsyncHandler_BluetoothLEDevice,       0x9156b79f, 0xc54a, 0x5277, 0x8f,0x8b, 0xd2,0xcc,0x43,0xc7,0xe0,0x04);
MWBLE_IID(IID_AsyncOp_GattSession,                  0x6d40b467, 0x46b9, 0x516f, 0x82,0x08, 0xdb,0x23,0xb7,0x86,0xea,0x48);
MWBLE_IID(IID_AsyncHandler_GattSession,             0xcae01a28, 0xfd33, 0x542e, 0xa5,0xad, 0x3d,0x87,0x8f,0x73,0xdb,0x90);
MWBLE_IID(IID_AsyncOp_GattDeviceServicesResult,     0xe7c667f6, 0xe874, 0x500f, 0x86,0xff, 0x76,0x0c,0xa6,0xf0,0x7a,0x58);
MWBLE_IID(IID_AsyncHandler_GattDeviceServicesResult,0x74ab0892, 0xa631, 0x5d6c, 0xb1,0xb4, 0xbd,0x2e,0x1a,0x74,0x1a,0x9b);
MWBLE_IID(IID_AsyncOp_GattCharacteristicsResult,    0x0972194a, 0xac1c, 0x5536, 0x98,0x86, 0x27,0xe5,0x8a,0x18,0xf2,0x73);
MWBLE_IID(IID_AsyncHandler_GattCharacteristicsResult,0xd6a15475, 0x1e72, 0x5c56, 0x98,0xe8, 0x88,0xf4,0xbc,0x3e,0x03,0x13);
MWBLE_IID(IID_AsyncOp_GattReadResult,               0xd40432a8, 0x1e14, 0x51d0, 0xb4,0x9b, 0xae,0x2c,0xe1,0xaa,0x05,0xe5);
MWBLE_IID(IID_AsyncHandler_GattReadResult,          0xd8992aa0, 0xeac2, 0x55b7, 0x92,0xc5, 0x89,0x48,0x86,0xbe,0xb0,0xca);
MWBLE_IID(IID_AsyncOp_GattCommunicationStatus,      0x3ff69516, 0x1bfb, 0x52e9, 0x9e,0xe6, 0xe5,0xcd,0xb7,0x8e,0x16,0x83);
MWBLE_IID(IID_AsyncHandler_GattCommunicationStatus, 0x2154117a, 0x978d, 0x59db, 0x99,0xcf, 0x6b,0x69,0x0c,0xb3,0x38,0x9b);
MWBLE_IID(IID_Typed_Watcher_Received,               0x90eb4eca, 0xd465, 0x5ea0, 0xa6,0x1c, 0x03,0x3c,0x8c,0x5e,0xce,0xf2);
MWBLE_IID(IID_Typed_Watcher_Stopped,                0x9936a4db, 0xdc99, 0x55c3, 0x9e,0x9b, 0xbf,0x48,0x54,0xbd,0x9e,0xab);
MWBLE_IID(IID_Typed_BluetoothLEDevice_Inspectable,  0xa90661e2, 0x372e, 0x5d1e, 0xbb,0xbb, 0xb8,0xa2,0xce,0x0e,0x7c,0x4d);
MWBLE_IID(IID_Typed_GattCharacteristic_ValueChanged,0xc1f420f6, 0x6292, 0x5760, 0xa2,0xc9, 0x9d,0xdf,0x98,0x68,0x3c,0xfc);
MWBLE_IID(IID_Typed_GattSession_Inspectable,        0x6c7ec2ec, 0x9f00, 0x5ea0, 0x9a,0x08, 0x60,0xe5,0x07,0x0b,0xcf,0x03);
MWBLE_IID(IID_VectorView_GattDeviceService,         0x7c8e7fdd, 0xa1a1, 0x528a, 0x81,0xd1, 0x29,0x67,0x69,0x22,0x7a,0x08);
MWBLE_IID(IID_VectorView_GattCharacteristic,        0xcb3ab3ae, 0xb561, 0x504f, 0xa8,0x08, 0x59,0x9d,0xec,0xeb,0x2d,0xf4);
MWBLE_IID(IID_Vector_GUID,                          0x482e676d, 0xb913, 0x5ec1, 0xaf,0xa8, 0x5f,0x96,0x92,0x2e,0x94,0xae);

#undef MWBLE_IID

// ---- перечисления (значения из метаданных) -----------------------------------

enum : int32_t { AsyncStarted = 0, AsyncCompleted = 1, AsyncCanceled = 2, AsyncError = 3 };
enum : int32_t { ScanPassive = 0, ScanActive = 1 };
enum : int32_t { ConnDisconnected = 0, ConnConnected = 1 };
enum : int32_t { CacheCached = 0, CacheUncached = 1 };
enum : int32_t { GattSuccess = 0, GattUnreachable = 1, GattProtocolError = 2, GattAccessDenied = 3 };
enum : int32_t { WriteWithResponse = 0, WriteWithoutResponse = 1 };
enum : int32_t { CccdNone = 0, CccdNotify = 1, CccdIndicate = 2 };
enum : uint32_t { PropWriteWithoutResponse = 0x4, PropWrite = 0x8, PropNotify = 0x10 };
enum : int32_t {
    BtSuccess = 0, BtRadioNotAvailable = 1, BtResourceInUse = 2, BtDeviceNotConnected = 3,
    BtOtherError = 4, BtDisabledByPolicy = 5, BtNotSupported = 6, BtDisabledByUser = 7,
    BtConsentRequired = 8, BtTransportNotSupported = 9
};

// ---- общие --------------------------------------------------------------------

struct IAsyncInfo : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Id(UINT32 *id) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Status(int32_t *status) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT *error_code) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

struct IClosable : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

// IAsyncOperation<T>; result — T* (указатель на интерфейс или на перечисление).
struct IAsyncOperation : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE put_Completed(IUnknown *handler) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Completed(IUnknown **handler) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetResults(void *result) = 0;
};

// AsyncOperationCompletedHandler<T> и TypedEventHandler<A, B>: оба — IUnknown
// плюс Invoke с двумя словами (указатель + AsyncStatus / указатель + указатель).
struct IAsyncCompletedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(IAsyncOperation *op, int32_t status) = 0;
};
struct ITypedEventHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable *sender, IInspectable *args) = 0;
};

// IVectorView<T> / IVector<T> (префикс: GetAt, get_Size). item — T*.
struct IVectorView : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetAt(UINT32 index, void *item) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(UINT32 *size) = 0;
};
using IVector = IVectorView;

struct IBuffer : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Capacity(UINT32 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Length(UINT32 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Length(UINT32 value) = 0;
};
struct IBufferByteAccess : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Buffer(BYTE **value) = 0;
};
struct IBufferFactory : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Create(UINT32 capacity, IBuffer **value) = 0;
};

// ---- Windows.Devices.Bluetooth.Advertisement ---------------------------------

struct IBluetoothLEAdvertisementWatcher : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_MinSamplingInterval(void *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_MaxSamplingInterval(void *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_MinOutOfRangeTimeout(void *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_MaxOutOfRangeTimeout(void *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Status(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ScanningMode(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ScanningMode(int32_t value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SignalStrengthFilter(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_SignalStrengthFilter(IInspectable *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AdvertisementFilter(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AdvertisementFilter(IInspectable *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE Start() = 0;
    virtual HRESULT STDMETHODCALLTYPE Stop() = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Received(ITypedEventHandler *handler, Token *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Received(Token token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_Stopped(ITypedEventHandler *handler, Token *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_Stopped(Token token) = 0;
};

struct IBluetoothLEAdvertisementReceivedEventArgs : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_RawSignalStrengthInDBm(INT16 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_BluetoothAddress(UINT64 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AdvertisementType(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Timestamp(void *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Advertisement(IInspectable **value) = 0;
};

struct IBluetoothLEAdvertisement : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Flags(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Flags(IInspectable *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_LocalName(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_LocalName(HSTRING value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ServiceUuids(IVector **value) = 0;
};

struct IBluetoothLEAdvertisementWatcherStoppedEventArgs : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Error(int32_t *value) = 0;
};

// ---- Windows.Devices.Bluetooth ------------------------------------------------

struct IBluetoothLEDeviceStatics : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE FromIdAsync(HSTRING id, IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE FromBluetoothAddressAsync(UINT64 addr, IAsyncOperation **async) = 0;
};

struct IBluetoothLEDevice : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DeviceId(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_GattServices(IVectorView **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ConnectionStatus(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_BluetoothAddress(UINT64 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattService(GUID uuid, IInspectable **service) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_NameChanged(ITypedEventHandler *handler, Token *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_NameChanged(Token token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_GattServicesChanged(ITypedEventHandler *handler, Token *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_GattServicesChanged(Token token) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ConnectionStatusChanged(ITypedEventHandler *handler, Token *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ConnectionStatusChanged(Token token) = 0;
};

struct IBluetoothLEDevice3 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DeviceAccessInformation(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE RequestAccessAsync(IAsyncOperation **operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesAsync(IAsyncOperation **operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesWithCacheModeAsync(int32_t mode, IAsyncOperation **operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesForUuidAsync(GUID uuid, IAsyncOperation **operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesForUuidWithCacheModeAsync(GUID uuid, int32_t mode, IAsyncOperation **operation) = 0;
};

struct IBluetoothLEDevice4 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_BluetoothDeviceId(IInspectable **value) = 0;
};

// ---- Windows.Devices.Bluetooth.GenericAttributeProfile ------------------------

struct IGattSessionStatics : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE FromDeviceIdAsync(IInspectable *deviceId, IAsyncOperation **async) = 0;
};

struct IGattDeviceServicesResult : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Status(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ProtocolError(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Services(IVectorView **value) = 0;
};

struct IGattDeviceService3 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DeviceAccessInformation(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Session(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SharingMode(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE RequestAccessAsync(IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE OpenAsync(int32_t mode, IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCharacteristicsAsync(IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCharacteristicsWithCacheModeAsync(int32_t mode, IAsyncOperation **async) = 0;
};

struct IGattCharacteristicsResult : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Status(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ProtocolError(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Characteristics(IVectorView **value) = 0;
};

struct IGattCharacteristic : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetDescriptors(GUID uuid, IVectorView **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_CharacteristicProperties(uint32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ProtectionLevel(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ProtectionLevel(int32_t value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_UserDescription(HSTRING *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Uuid(GUID *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AttributeHandle(UINT16 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_PresentationFormats(IVectorView **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReadValueAsync(IAsyncOperation **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReadValueWithCacheModeAsync(int32_t mode, IAsyncOperation **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE WriteValueAsync(IBuffer *value, IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE WriteValueWithOptionAsync(IBuffer *value, int32_t opt, IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReadClientCharacteristicConfigurationDescriptorAsync(IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE WriteClientCharacteristicConfigurationDescriptorAsync(int32_t value, IAsyncOperation **async) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ValueChanged(ITypedEventHandler *handler, Token *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ValueChanged(Token token) = 0;
};

struct IGattReadResult : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Status(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Value(IBuffer **value) = 0;
};

struct IGattValueChangedEventArgs : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_CharacteristicValue(IBuffer **value) = 0;
};

struct IGattSession : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DeviceId(IInspectable **value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_CanMaintainConnection(boolean *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_MaintainConnection(boolean value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_MaintainConnection(boolean *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_MaxPduSize(UINT16 *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_SessionStatus(int32_t *value) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_MaxPduSizeChanged(ITypedEventHandler *handler, Token *token) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_MaxPduSizeChanged(Token token) = 0;
};

} // namespace wrt
} // namespace MwBle

#endif // FEATHER_MWBLE_WINRTABI_H
