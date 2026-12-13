# src/cpa1 — C-ядро звукового линка CPA1 (роль ПК)

* `transfer/`, `crypto/` — копия из прошивки ColdPunk 0.3.40 (см. SOURCE.txt). Не править.
* `cpa1_pc.c/.h` — роль ПК (audio_link.md v5.0): пробная HELLO v1; на ABORT(3)
  прошивки 0.3.40 — ввод кода с экрана устройства и HELLO v2 с PAKE (CPace,
  `crypto/pake.c`), проверка `tag_dev`, CONFIRM; неверный код — ABORT(9)
  с доставкой, новый код, не больше 3 попыток. Со старой прошивкой
  (0.3.38–0.3.39) — v1: REVEAL, ввод кода, «Совпадает». Дальше SEALED-записи,
  тихий старт §8.4, ход §7.2, лестница профилей, прогресс «X КБ из Y КБ», CLOSE.
* `cpa1_os_random.c` — ГСЧ ОС (Windows BCryptGenRandom, macOS/BSD arc4random_buf,
  Linux getrandom или /dev/urandom).
* `cpa1_mw_random.c` — `mw_random_bytes()` для `crypto/pake.c` через ГСЧ ОС
  (отдельный объект: тест со своим `mw_random_bytes` его не подтягивает).

Цели CMake: `feather_mwcrypto` (ГСЧ + весь `crypto/`, общая с Bluetooth
`src/cpb1`) и `feather_cpa1` (линкует её PUBLIC).

Qt тут нет; Qt-часть (звук, общая сессия, диалог) — в `src/audio`.

## Тесты

    cmake -S . -B build -DCPA1_BUILD_TESTS=ON   # из src/cpa1, либо из корня Feather
    cmake --build build && ctest --test-dir build

`test_cpa1_pc` — векторы приложения A (A.10a и A.10 побайтно, PAKE),
проба и ввод кода, неверный код 1–3 раза, отмена, поддельный ACK,
«не слышно», обмены C ПК ↔ C устройство 0.3.40 по трём каналам и с
устройством 0.3.39 (`tests/dev_v1`). `CPA1_VERBOSE=1` — лог ходов.

`tests/sim_pc.py` — C ПК против Python-устройства из ColdPunk/tools/audio_link
(папка ColdPunk только читается):

    cd tests
    cc -O2 -shared -fPIC -DMW_HOST_BUILD=1 -I.. -o libpc.so pc_shim.c ../cpa1_pc.c \
       ../cpa1_os_random.c ../cpa1_mw_random.c ../transfer/cpa1_fec.c \
       ../transfer/cpa1_modem.c ../crypto/*.c -lm
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> near_quiet,mid,near_loss20
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> mid --wrong 1   # 1..3 неверных кода
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> mid --v1        # устройство 0.3.39
