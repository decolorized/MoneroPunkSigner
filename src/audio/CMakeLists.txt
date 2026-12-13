# SPDX-License-Identifier: BSD-3-Clause
#
# feather_audio — звуковой линк CPA1 с ColdPunk (вторым транспортом рядом с HID).
#
#   AudioBackend / QtAudioBackend — звук (Qt Multimedia: WASAPI, CoreAudio,
#                                   PulseAudio/PipeWire), 48 кГц моно int16
#   AudioLink                     — общая сессия приложения, ход §7.2
#   AudioTransport                — MwLink::ITransport поверх AudioLink
#   AudioConnectDialog            — «Connect ColdPunk by sound»
#
# Нужны цели feather_hid (MwLink, Wallet, ITransport) и feather_cpa1.

if (NOT TARGET feather_hid OR NOT TARGET feather_cpa1)
    message(WARNING "feather_audio: needs feather_hid and feather_cpa1, sound link disabled")
    return()
endif()

find_package(Qt6 COMPONENTS Core Widgets Multimedia QUIET)
if (NOT Qt6Multimedia_FOUND)
    message(WARNING "feather_audio: Qt6 Multimedia not found, sound link disabled")
    return()
endif()

add_library(feather_audio STATIC
    AudioBackend.h
    QtAudioBackend.h
    QtAudioBackend.cpp
    AudioLink.h
    AudioLink.cpp
    AudioTransport.h
    AudioTransport.cpp
    AudioConnectDialog.h
    AudioConnectDialog.cpp
    AudioPrefs.h
    AudioPrefs.cpp
    AudioSettingsWidget.h
    AudioSettingsWidget.cpp
)

set_target_properties(feather_audio PROPERTIES AUTOMOC ON AUTOUIC OFF AUTORCC OFF)
target_include_directories(feather_audio PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(feather_audio
    PUBLIC
        feather_hid
        Qt6::Core
        Qt6::Widgets
        Qt6::Multimedia
    PRIVATE
        feather_cpa1
)
target_compile_features(feather_audio PUBLIC cxx_std_17)
# M_PI в MSVC
target_compile_definitions(feather_audio PRIVATE _USE_MATH_DEFINES)

if (CPA1_BUILD_TESTS)
    # устройство 0.3.40 и (tests/dev_v1) 0.3.39 из прошивки
    add_executable(test_audio_link tests/test_audio_link.cpp ../cpa1/transfer/cpa1_link.c
                   ../cpa1/tests/dev_v1/dev_v1.c)
    target_include_directories(test_audio_link PRIVATE ../cpa1/tests ../cpa1/transfer)
    set_target_properties(test_audio_link PROPERTIES AUTOMOC ON)
    target_compile_definitions(test_audio_link PRIVATE MW_HOST_BUILD=1)
    target_link_libraries(test_audio_link PRIVATE feather_audio feather_cpa1)
    add_test(NAME audio_link COMMAND test_audio_link)
endif()

if (CPA1_BUILD_TESTS)
    add_executable(test_qt_backend tests/test_qt_backend.cpp)
    target_link_libraries(test_qt_backend PRIVATE feather_audio feather_cpa1)
    add_test(NAME qt_backend_resampler COMMAND test_qt_backend)
endif()
