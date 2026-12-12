# SPDX-License-Identifier: BSD-3-Clause
#
# feather_cpa1 — C-ядро звукового линка CPA1 (роль ПК).
#
#   transfer/, crypto/  — копия из прошивки ColdPunk (см. SOURCE.txt), НЕ править
#                         здесь: обновлять копированием из прошивки целиком.
#   cpa1_pc.c/.h        — роль ПК (порт cpa1_proto.py + правила курьера).
#   cpa1_os_random.c    — ГСЧ ОС (Windows / macOS / Linux / BSD).
#
# Без Qt и без платформы; C99. Тесты: -DCPA1_BUILD_TESTS=ON, затем ctest.

add_library(feather_cpa1 STATIC
    cpa1_pc.c
    cpa1_pc.h
    cpa1_os_random.c
    transfer/cpa1.h
    transfer/cpa1_fec.c
    transfer/cpa1_modem.c
    crypto/x25519.c
    crypto/aead_chacha.c
    crypto/sha2.c
    crypto/hmac_pbkdf2.c
    crypto/memzero.c
)

set_target_properties(feather_cpa1 PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)

target_include_directories(feather_cpa1 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# MW_HOST_BUILD: код прошивки собирается без ESP-IDF/Arduino.
target_compile_definitions(feather_cpa1 PRIVATE MW_HOST_BUILD=1)

if (WIN32)
    target_link_libraries(feather_cpa1 PRIVATE bcrypt)
endif()
if (NOT MSVC)
    target_link_libraries(feather_cpa1 PUBLIC m)
endif()

option(CPA1_BUILD_TESTS "Build CPA1 sound link tests" OFF)
if (CPA1_BUILD_TESTS)
    enable_testing()
    # Устройство из прошивки нужно только тесту (ПК против устройства).
    add_executable(test_cpa1_pc tests/test_cpa1_pc.c transfer/cpa1_link.c)
    target_compile_definitions(test_cpa1_pc PRIVATE MW_HOST_BUILD=1)
    target_link_libraries(test_cpa1_pc PRIVATE feather_cpa1)
    add_test(NAME cpa1_pc COMMAND test_cpa1_pc)
endif()
