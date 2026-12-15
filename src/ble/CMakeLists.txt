# SPDX-License-Identifier: BSD-3-Clause
#
# feather_ble — линк CPB1 по Bluetooth LE с ColdPunk (третий транспорт рядом с
# USB HID и звуком). ColdPunk tools/docs/ble_link.md v2.1, ble_client.md v2.1.
#
#   BleRadio               — интерфейс радио
#   WinRtBleRadio + winrt/ — Windows: родной Bluetooth LE через WinRT ABI
#                            (MinGW и MSVC, без Qt Bluetooth и без Python)
#   QtBleRadio             — Linux/macOS: Qt Bluetooth (если Qt6::Bluetooth найден)
#   HelperBleRadio         — радио через процесс-помощник (stdin/stdout JSON, §5.6)
#   BleLink                — общая сессия приложения поверх C-ядра feather_cpb1
#   BleTransport           — MwLink::ITransport поверх BleLink
#   BleConnectDialog       — «Connect ColdPunk by Bluetooth»
#   BlePrefs, BleSettingsWidget — настройки
#   BlePairing             — привязанные устройства (0.3.41), файл общий с mwlink
#   PairProtect*           — защита файла привязки (§7.6): TPM + DPAPI / DPAPI
#                            (Windows), Secret Service / KWallet по D-Bus (Linux),
#                            Keychain (macOS)
#
# Нужны цели feather_hid (MwLink, Wallet, ITransport) и feather_cpb1.
# На Linux/macOS Qt Bluetooth необязателен: без него работает только помощник.

if (NOT TARGET feather_hid OR NOT TARGET feather_cpb1)
    message(WARNING "feather_ble: needs feather_hid and feather_cpb1, Bluetooth link disabled")
    return()
endif()

find_package(Qt6 COMPONENTS Core Widgets REQUIRED)
find_package(Qt6 COMPONENTS Bluetooth QUIET)

add_library(feather_ble STATIC
    BleRadio.h
    HelperBleRadio.h
    HelperBleRadio.cpp
    BleLink.h
    BleLink.cpp
    BleTransport.h
    BleTransport.cpp
    BleConnectDialog.h
    BleConnectDialog.cpp
    BlePrefs.h
    BlePrefs.cpp
    BlePairing.h
    BlePairing.cpp
    PairProtect.h
    PairProtect.cpp
    BleSettingsWidget.h
    BleSettingsWidget.cpp
)

set_target_properties(feather_ble PROPERTIES AUTOMOC ON AUTOUIC OFF AUTORCC OFF)
target_include_directories(feather_ble PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(feather_ble
    PUBLIC
        feather_hid
        feather_cpb1
        Qt6::Core
        Qt6::Widgets
)
target_compile_features(feather_ble PUBLIC cxx_std_17)

# Защита файла привязки (ble_client.md §7.6)
if (WIN32)
    target_sources(feather_ble PRIVATE PairProtectWin.cpp)
    target_compile_definitions(feather_ble PRIVATE FEATHER_PAIRPROTECT_WIN=1)
    target_link_libraries(feather_ble PRIVATE ncrypt crypt32)
elseif (APPLE)
    target_sources(feather_ble PRIVATE PairProtectMac.cpp)
    target_compile_definitions(feather_ble PRIVATE FEATHER_PAIRPROTECT_MAC=1)
    target_link_libraries(feather_ble PRIVATE "-framework Security" "-framework CoreFoundation")
else()
    find_package(Qt6 COMPONENTS DBus QUIET)
    if (Qt6DBus_FOUND)
        target_sources(feather_ble PRIVATE PairProtectLinux.cpp)
        target_link_libraries(feather_ble PRIVATE Qt6::DBus)
        target_compile_definitions(feather_ble PRIVATE FEATHER_PAIRPROTECT_DBUS=1)
    else()
        message(WARNING "feather_ble: Qt6 DBus not found: the pairing file will not be protected by the "
            "OS keyring (plain file, mode 0600)")
    endif()
endif()

option(WITH_QT_BLUETOOTH "Use Qt Bluetooth for the ColdPunk Bluetooth link when available (Linux, macOS)" ON)
if (WIN32)
    target_sources(feather_ble PRIVATE
        WinRtBleRadio.h WinRtBleRadio.cpp
        winrt/WinRtAbi.h winrt/WinRtBle.h winrt/WinRtBle.cpp)
    target_compile_definitions(feather_ble PUBLIC FEATHER_HAVE_WINRTBLE=1)
    # combase.dll грузится при первом вызове (LoadLibrary): import-библиотеки не нужны
    message(STATUS "feather_ble: Windows Bluetooth (WinRT) + helper")
elseif (WITH_QT_BLUETOOTH AND Qt6Bluetooth_FOUND)
    target_sources(feather_ble PRIVATE QtBleRadio.h QtBleRadio.cpp)
    target_link_libraries(feather_ble PUBLIC Qt6::Bluetooth)
    target_compile_definitions(feather_ble PUBLIC FEATHER_HAVE_QTBLUETOOTH=1)
    if (UNIX AND NOT APPLE)
        # MTU из BlueZ по D-Bus: Qt Bluetooth его на Linux не сообщает (QtBleRadio.cpp)
        find_package(Qt6 COMPONENTS DBus QUIET)
        if (Qt6DBus_FOUND)
            target_link_libraries(feather_ble PRIVATE Qt6::DBus)
            target_compile_definitions(feather_ble PRIVATE FEATHER_HAVE_QTDBUS=1)
        else()
            message(WARNING "feather_ble: Qt6 DBus not found: on Linux the Bluetooth link will use "
                "20-byte frames (slow)")
        endif()
    endif()
    message(STATUS "feather_ble: Qt Bluetooth + helper")
elseif (NOT WITH_QT_BLUETOOTH)
    message(STATUS "feather_ble: helper only (WITH_QT_BLUETOOTH=OFF)")
else()
    # Без Qt Bluetooth в Signer нет «System Bluetooth», только помощник на Python.
    message(WARNING "feather_ble: Qt6 Bluetooth not found: the build will have NO system "
        "Bluetooth (only the Python helper). Install the Qt 6 Bluetooth development package "
        "and run cmake again in a clean build directory:\n"
        "  Debian/Ubuntu/Mint: sudo apt install qt6-connectivity-dev\n"
        "  Fedora:             sudo dnf install qt6-qtconnectivity-devel\n"
        "  Arch/Manjaro:       sudo pacman -S qt6-connectivity\n"
        "  openSUSE:           sudo zypper install qt6-bluetooth-devel\n"
        "The Qt Bluetooth package must have the same version as Qt Base. Linux also needs "
        "BlueZ (bluetoothd) running.")
endif()

if (CPB1_BUILD_TESTS)
    # BleLink + HelperBleRadio против устройства из прошивки за фиктивным
    # помощником (tests/fake_helper.c), без радио.
    add_executable(test_ble_link tests/test_ble_link.cpp)
    set_target_properties(test_ble_link PROPERTIES AUTOMOC ON)
    target_link_libraries(test_ble_link PRIVATE feather_ble)
    add_executable(cpb1_fake_helper tests/fake_helper.c
                   ../cpb1/tests/device/cpb1_link.c ../cpb1/tests/device/link_stub.c)
    target_compile_definitions(cpb1_fake_helper PRIVATE MW_HOST_BUILD=1)
    target_include_directories(cpb1_fake_helper PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cpa1/transfer ${CMAKE_CURRENT_SOURCE_DIR}/../cpb1/tests)
    target_link_libraries(cpb1_fake_helper PRIVATE feather_cpa1)
    add_test(NAME ble_link COMMAND test_ble_link $<TARGET_FILE:cpb1_fake_helper>)
    # файл привязки версии 2 (§7.6) с поддельной защитой
    add_executable(test_ble_pairing tests/test_ble_pairing.cpp)
    target_link_libraries(test_ble_pairing PRIVATE feather_ble)
    add_test(NAME ble_pairing COMMAND test_ble_pairing)

    if (WIN32)
        # Проверка родного Bluetooth на настоящем Windows без Signer:
        # winrt_ble_smoke.exe [адрес] [--wwr] — поиск, соединение, сессия CPB1 до
        # кода и PING, журнал каждого кадра со временем.
        add_executable(winrt_ble_smoke winrt/winrt_ble_smoke.cpp winrt/WinRtBle.cpp)
        target_compile_features(winrt_ble_smoke PRIVATE cxx_std_17)
        target_link_libraries(winrt_ble_smoke PRIVATE feather_cpb1)
    else()
        # WinRtBleRadio + BleLink против устройства прошивки за подделкой ядра
        # winrt_ble (tests/fake_winrt.cpp) — логика радио без Windows.
        find_package(Threads REQUIRED)
        add_executable(test_winrt_radio tests/test_winrt_radio.cpp tests/fake_winrt.cpp tests/fake_winrt.h
                       WinRtBleRadio.h WinRtBleRadio.cpp winrt/WinRtBle.cpp
                       ../cpb1/tests/device/cpb1_link.c ../cpb1/tests/device/link_stub.c)
        set_target_properties(test_winrt_radio PROPERTIES AUTOMOC ON)
        set_source_files_properties(../cpb1/tests/device/cpb1_link.c ../cpb1/tests/device/link_stub.c
                                    PROPERTIES COMPILE_DEFINITIONS MW_HOST_BUILD=1)
        target_include_directories(test_winrt_radio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cpa1/transfer
                                   ${CMAKE_CURRENT_SOURCE_DIR}/../cpb1/tests)
        target_link_libraries(test_winrt_radio PRIVATE feather_ble Threads::Threads)
        add_test(NAME winrt_radio COMMAND test_winrt_radio)
    endif()
endif()
