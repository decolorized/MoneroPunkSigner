# src/cpa1 — C-ядро звукового линка CPA1 (роль ПК)

* `transfer/`, `crypto/` — копия из прошивки ColdPunk (см. SOURCE.txt). Не править.
* `cpa1_pc.c/.h` — роль ПК: HELLO/REVEAL, код из 6 цифр, SEALED-записи,
  тихий старт §8.4, ход §7.2, лестница профилей, прогресс «X КБ из Y КБ», CLOSE.
* `cpa1_os_random.c` — ГСЧ ОС (Windows BCryptGenRandom, macOS/BSD arc4random_buf,
  Linux getrandom или /dev/urandom).

Qt тут нет; Qt-часть (звук, общая сессия, диалог) — в `src/audio`.

## Тесты

    cmake -S . -B build -DCPA1_BUILD_TESTS=ON   # из src/cpa1, либо из корня Feather
    cmake --build build && ctest --test-dir build

`test_cpa1_pc` — векторы приложения A (A.10 побайтно), поддельный ACK,
«не слышно», обмены C ПК ↔ C устройство по трём каналам. `CPA1_VERBOSE=1` — лог ходов.

`tests/sim_pc.py` — C ПК против Python-устройства из ColdPunk/tools/audio_link
(папка ColdPunk только читается):

    cd tests
    cc -O2 -shared -fPIC -I.. -o libpc.so pc_shim.c ../cpa1_pc.c ../cpa1_os_random.c \
       ../transfer/cpa1_fec.c ../transfer/cpa1_modem.c ../crypto/*.c -lm
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> near_quiet,mid,near_loss20
