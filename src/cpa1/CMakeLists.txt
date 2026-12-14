# SPDX-License-Identifier: BSD-3-Clause
#
# feather_cpa1 — C-ядро звукового линка CPA1 (роль ПК).
#
#   transfer/, crypto/  — копия из прошивки ColdPunk (см. SOURCE.txt), НЕ править
#                         здесь: обновлять копированием из прошивки целиком.
#   cpa1_pc.c/.h        — роль ПК (порт cpa1_proto.py + правила курьера).
#   cpa1_os_random.c    — ГСЧ ОС (Windows / macOS / Linux / BSD).
#   cpa1_mw_random.c    — mw_random_bytes() для crypto/pake.c, pair.c (через ГСЧ ОС).
#
# Без Qt и без платформы; C99. Тесты: -DCPA1_BUILD_TESTS=ON, затем ctest.

# Крипто и ГСЧ ОС — общие для звука (CPA1) и Bluetooth (CPB1, src/cpb1).
if (NOT TARGET feather_mwcrypto)
    add_library(feather_mwcrypto STATIC
        cpa1_os_random.c
        cpa1_mw_random.c
        crypto/pake.c
        crypto/pair.c
        crypto/x25519.c
        crypto/aead_chacha.c
        crypto/sha2.c
        crypto/hmac_pbkdf2.c
        crypto/memzero.c
    )
    set_target_properties(feather_mwcrypto PROPERTIES
        C_STANDARD 99
        C_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON
    )
    target_include_directories(feather_mwcrypto PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(feather_mwcrypto PRIVATE MW_HOST_BUILD=1)
    if (WIN32)
        target_link_libraries(feather_mwcrypto PRIVATE bcrypt)
    endif()
endif()

add_library(feather_cpa1 STATIC
    cpa1_pc.c
    cpa1_pc.h
    transfer/cpa1.h
    transfer/cpa1_fec.c
    transfer/cpa1_modem.c
)

set_target_properties(feather_cpa1 PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)

target_include_directories(feather_cpa1 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# MW_HOST_BUILD: код прошивки собирается без ESP-IDF/Arduino.
target_compile_definitions(feather_cpa1 PRIVATE MW_HOST_BUILD=1)
target_link_libraries(feather_cpa1 PUBLIC feather_mwcrypto)

if (NOT MSVC)
    target_link_libraries(feather_cpa1 PUBLIC m)
endif()

option(CPA1_BUILD_TESTS "Build CPA1 sound link tests" OFF)
if (CPA1_BUILD_TESTS)
    enable_testing()
    # Устройство из прошивки нужно только тесту (ПК против устройства 0.3.40 и 0.3.39).
    # tests/dev_v1: устройство 0.3.39 (рукопожатие v1) для пути старых прошивок.
    add_executable(test_cpa1_pc tests/test_cpa1_pc.c transfer/cpa1_link.c tests/dev_v1/dev_v1.c)
    target_include_directories(test_cpa1_pc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests
                               ${CMAKE_CURRENT_SOURCE_DIR}/transfer)
    target_compile_definitions(test_cpa1_pc PRIVATE MW_HOST_BUILD=1)
    target_link_libraries(test_cpa1_pc PRIVATE feather_cpa1)
    add_test(NAME cpa1_pc COMMAND test_cpa1_pc)
endif()
