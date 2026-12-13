#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Сверка WinRtAbi.h с заголовками mingw-w64 (master) и расчётом pinterface IID.
#
#   python3 check_abi.py <mingw-w64-headers/include> [windows-rs Devices/Bluetooth/mod.rs]
#
# Проверяет: IID каждого интерфейса и каждой специализации; порядок методов
# каждого объявленного интерфейса — префикс vtable из mingw-w64 (или из
# windows-rs для IBluetoothLEDevice3, которого нет в mingw-w64).
import hashlib, re, sys, uuid, pathlib

here = pathlib.Path(__file__).resolve().parent
abi = (here / 'WinRtAbi.h').read_text()
inc = pathlib.Path(sys.argv[1])
hdr = ''.join(p.read_text(errors='ignore') for p in inc.glob('windows.*.h')) \
    + ''.join((inc / n).read_text(errors='ignore') for n in ('robuffer.h', 'asyncinfo.h'))
rs = pathlib.Path(sys.argv[2]).read_text() if len(sys.argv) > 2 else ''
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL', msg)

def guid_of(args):
    p = [int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', args)]
    return '%08x-%04x-%04x-%02x%02x-%s' % (p[0], p[1], p[2], p[3], p[4], ''.join('%02x' % b for b in p[5:11]))

ours = {m.group(1): guid_of(m.group(2)) for m in re.finditer(r"MWBLE_IID\((\w+),([^)]*0x[^)]*)\)", abi)}

# 1) IID простых интерфейсов
for name, g in ours.items():
    iface = name[4:]
    if not iface.startswith('I') or '_' in iface:
        continue
    m = re.search(r'MIDL_INTERFACE\("([0-9a-f-]+)"\)\s*\n\s*' + iface + r'\s*:', hdr)
    if m:
        if m.group(1) != g:
            fail(f'{iface}: {g} != mingw {m.group(1)}')
        continue
    m = re.search(r'define_interface!\(' + iface + r', \w+, 0x([0-9a-f_]+)\)', rs)
    if m:
        h = m.group(1).replace('_', '')
        rg = f'{h[0:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:32]}'
        if rg != g:
            fail(f'{iface}: {g} != windows-rs {rg}')
        continue
    if iface not in ('IAgileObject', 'IAsyncInfo'):
        fail(f'{iface}: no reference IID found')

# 2) IID специализаций: mingw DEFINE_GUID + расчёт pinterface
NS = uuid.UUID('11f47ad5-7b73-42c0-abae-878b1e16adee').bytes
def piid(sig):
    h = bytearray(hashlib.sha1(NS + sig.encode()).digest()[:16])
    h[6] = (h[6] & 0x0f) | 0x50
    h[8] = (h[8] & 0x3f) | 0x80
    return str(uuid.UUID(bytes=bytes(h)))
AO, AOH = '{9fc2b0bb-e446-44e2-aa61-9cab8f636af2}', '{fcdcf02c-e5d8-4478-915a-4d90b74b83a5}'
TEH, VV, V = '{9de1c534-6ae1-11e0-84e1-18a905bcc53f}', '{bbe1fa4c-b0e3-4583-baef-1f1b2e483e56}', '{913337e9-11a1-4345-a3a2-4e7f956e222d}'
def rc(cls, iface):
    return f'rc({cls};{{{ours["IID_" + iface]}}})'
BT, GATT, ADV = 'Windows.Devices.Bluetooth', 'Windows.Devices.Bluetooth.GenericAttributeProfile', 'Windows.Devices.Bluetooth.Advertisement'
dev = rc(BT + '.BluetoothLEDevice', 'IBluetoothLEDevice')
spec = {
    'IID_AsyncOp_BluetoothLEDevice': f'pinterface({AO};{dev})',
    'IID_AsyncHandler_BluetoothLEDevice': f'pinterface({AOH};{dev})',
    'IID_AsyncOp_GattSession': f'pinterface({AO};{rc(GATT + ".GattSession", "IGattSession")})',
    'IID_AsyncHandler_GattSession': f'pinterface({AOH};{rc(GATT + ".GattSession", "IGattSession")})',
    'IID_AsyncOp_GattDeviceServicesResult': f'pinterface({AO};{rc(GATT + ".GattDeviceServicesResult", "IGattDeviceServicesResult")})',
    'IID_AsyncHandler_GattDeviceServicesResult': f'pinterface({AOH};{rc(GATT + ".GattDeviceServicesResult", "IGattDeviceServicesResult")})',
    'IID_AsyncOp_GattCharacteristicsResult': f'pinterface({AO};{rc(GATT + ".GattCharacteristicsResult", "IGattCharacteristicsResult")})',
    'IID_AsyncHandler_GattCharacteristicsResult': f'pinterface({AOH};{rc(GATT + ".GattCharacteristicsResult", "IGattCharacteristicsResult")})',
    'IID_AsyncOp_GattReadResult': f'pinterface({AO};{rc(GATT + ".GattReadResult", "IGattReadResult")})',
    'IID_AsyncHandler_GattReadResult': f'pinterface({AOH};{rc(GATT + ".GattReadResult", "IGattReadResult")})',
    'IID_AsyncOp_GattCommunicationStatus': f'pinterface({AO};enum({GATT}.GattCommunicationStatus;i4))',
    'IID_AsyncHandler_GattCommunicationStatus': f'pinterface({AOH};enum({GATT}.GattCommunicationStatus;i4))',
    'IID_Typed_Watcher_Received': f'pinterface({TEH};{rc(ADV + ".BluetoothLEAdvertisementWatcher", "IBluetoothLEAdvertisementWatcher")};{rc(ADV + ".BluetoothLEAdvertisementReceivedEventArgs", "IBluetoothLEAdvertisementReceivedEventArgs")})',
    'IID_Typed_Watcher_Stopped': f'pinterface({TEH};{rc(ADV + ".BluetoothLEAdvertisementWatcher", "IBluetoothLEAdvertisementWatcher")};{rc(ADV + ".BluetoothLEAdvertisementWatcherStoppedEventArgs", "IBluetoothLEAdvertisementWatcherStoppedEventArgs")})',
    'IID_Typed_BluetoothLEDevice_Inspectable': f'pinterface({TEH};{dev};cinterface(IInspectable))',
    'IID_Typed_GattCharacteristic_ValueChanged': f'pinterface({TEH};{rc(GATT + ".GattCharacteristic", "IGattCharacteristic")};{rc(GATT + ".GattValueChangedEventArgs", "IGattValueChangedEventArgs")})',
    'IID_Typed_GattSession_Inspectable': f'pinterface({TEH};{rc(GATT + ".GattSession", "IGattSession")};cinterface(IInspectable))',
    'IID_VectorView_GattDeviceService': f'pinterface({VV};{rc(GATT + ".GattDeviceService", "IGattDeviceService")})',
    'IID_VectorView_GattCharacteristic': f'pinterface({VV};{rc(GATT + ".GattCharacteristic", "IGattCharacteristic")})',
    'IID_Vector_GUID': f'pinterface({V};g16)',
}
mingw_guids = {guid_of(m.group(1)) for m in re.finditer(r'DEFINE_GUID\(IID___F\w+,([^)]*)\)', hdr)}
for name, sig in spec.items():
    if piid(sig) != ours[name]:
        fail(f'{name}: {ours[name]} != pinterface {piid(sig)}')
    if ours[name] not in mingw_guids:
        fail(f'{name}: {ours[name]} not in mingw-w64 headers')

# 3) порядок методов (префикс vtable)
def methods(text):
    return re.findall(r'STDMETHODCALLTYPE (\w+)\(', text)
for m in re.finditer(r'struct (I\w+) : public I\w+ \{(.*?)\n\};', abi, re.S):
    name, body = m.group(1), m.group(2)
    mine = methods(body)
    if name in ('IAsyncOperation', 'IAsyncCompletedHandler', 'ITypedEventHandler', 'IVectorView'):
        refname = {'IAsyncOperation': '__FIAsyncOperation_1_Windows__CDevices__CBluetooth__CBluetoothLEDevice',
                   'IAsyncCompletedHandler': '__FIAsyncOperationCompletedHandler_1_Windows__CDevices__CBluetooth__CBluetoothLEDevice',
                   'ITypedEventHandler': '__FITypedEventHandler_2_Windows__CDevices__CBluetooth__CBluetoothLEDevice_IInspectable',
                   'IVectorView': '__FIVectorView_1_Windows__CDevices__CBluetooth__CGenericAttributeProfile__CGattDeviceService'}[name]
        r = re.search(r'typedef struct ' + refname + r'Vtbl \{(.*?)\} ' + refname + 'Vtbl;', hdr, re.S)
        ref = [x for x in re.findall(r'HRESULT \(STDMETHODCALLTYPE \*(\w+)\)', r.group(1))
               if x not in ('QueryInterface', 'AddRef', 'Release', 'GetIids', 'GetRuntimeClassName', 'GetTrustLevel')] if r else None
    else:
        r = re.search(r'MIDL_INTERFACE\("[0-9a-f-]+"\)\s*\n\s*' + name + r'\s*:\s*public\s+\w+\s*\{(.*?)\n\s*\};', hdr, re.S)
        ref = methods(r.group(1)) if r else None
        if ref is None and rs:
            r = re.search(r'pub struct ' + name + r'_Vtbl \{(.*?)\n\}', rs, re.S)
            if r:
                ref = []
                for x in re.findall(r'^\s*(?:pub )?(\w+): ', r.group(1), re.M):
                    if x != 'base__' and (not ref or ref[-1] != x):
                        ref.append(x)
                # windows-rs: имена без get_ у свойств
                mine = [x[4:] if x.startswith(('get_', 'put_')) and x[4:] in ref else x for x in mine]
    if ref is None:
        fail(f'{name}: no reference vtable')
        continue
    if ref[:len(mine)] != mine:
        fail(f'{name}: order {mine} != reference {ref[:len(mine)]}')
    else:
        print(f'ok  {name}: {len(mine)} of {len(ref)} methods')
print('FAILED' if bad else 'ALL OK', bad)
sys.exit(1 if bad else 0)
