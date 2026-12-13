# SPDX-License-Identifier: BSD-3-Clause
#
# feather_cpb1 — C-ядро Bluetooth-линка CPB1 (роль ПК): кадры, кредиты,
# записи, сессия с кодом, вводимым на ПК (v2: PAKE, код проверяет
# устройство; v1: SAS), SEALED, протокол 3 внутри.
# ColdPunk tools/docs/ble_link.md v2.0, ble_client.md v2.0.
#
#   cpb1_pc.c/.h         — роль ПК (порт tools/ble_link/cpb1_client.py)
#   tests/device/        — копия устройства из прошивки 0.3.40 (только тест):
#                          cpb1.h, cpb1_link.c без изменений; link.h, link_stub.c —
#                          замена протокола 3 прошивки (только сборка LOG)
#
# Криптография и ГСЧ ОС — из feather_cpa1 (та же копия кода прошивки).
# Без Qt и без радио; C99. Тесты: -DCPB1_BUILD_TESTS=ON, затем ctest.

if (NOT TARGET feather_cpa1)
    message(WARNING "feather_cpb1: needs feather_cpa1 (crypto), Bluetooth link disabled")
    return()
endif()

add_library(feather_cpb1 STATIC
    cpb1_pc.c
    cpb1_pc.h
)
set_target_properties(feather_cpb1 PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(feather_cpb1 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(feather_cpb1 PUBLIC feather_cpa1)

option(CPB1_BUILD_TESTS "Build CPB1 Bluetooth link tests" OFF)
if (CPB1_BUILD_TESTS)
    enable_testing()
    add_executable(test_cpb1_pc tests/test_cpb1_pc.c tests/device/cpb1_link.c tests/device/link_stub.c)
    # cpb1_link.c включает "../crypto/…": ищется от src/cpa1/transfer
    target_include_directories(test_cpb1_pc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../cpa1/transfer)
    target_compile_definitions(test_cpb1_pc PRIVATE MW_HOST_BUILD=1)
    target_link_libraries(test_cpb1_pc PRIVATE feather_cpb1)
    add_test(NAME cpb1_pc COMMAND test_cpb1_pc)
endif()
