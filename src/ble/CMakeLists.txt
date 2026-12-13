# SPDX-License-Identifier: BSD-3-Clause
#
# feather_ble — линк CPB1 по Bluetooth LE с ColdPunk (третий транспорт рядом с
# USB HID и звуком). ColdPunk tools/docs/ble_link.md v1.3, ble_client.md v1.1.
#
#   BleRadio / QtBleRadio  — радио на Qt Bluetooth (если Qt6::Bluetooth найден)
#   HelperBleRadio         — радио через процесс-помощник (stdin/stdout JSON, §5.6)
#   BleLink                — общая сессия приложения поверх C-ядра feather_cpb1
#   BleTransport           — MwLink::ITransport поверх BleLink
#   BleConnectDialog       — «Connect ColdPunk by Bluetooth»
#   BlePrefs, BleSettingsWidget — настройки
#
# Нужны цели feather_hid (MwLink, Wallet, ITransport) и feather_cpb1.
# Qt Bluetooth необязателен: без него (сборка Guix — в depends нет
# qtconnectivity) работает только помощник.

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

option(WITH_QT_BLUETOOTH "Use Qt Bluetooth for the ColdPunk Bluetooth link when available" ON)
if (WITH_QT_BLUETOOTH AND Qt6Bluetooth_FOUND)
    target_sources(feather_ble PRIVATE QtBleRadio.h QtBleRadio.cpp)
    target_link_libraries(feather_ble PUBLIC Qt6::Bluetooth)
    target_compile_definitions(feather_ble PUBLIC FEATHER_HAVE_QTBLUETOOTH=1)
    message(STATUS "feather_ble: Qt Bluetooth + helper")
else()
    message(STATUS "feather_ble: helper only (no Qt6 Bluetooth)")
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
endif()
