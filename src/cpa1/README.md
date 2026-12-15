# src/cpa1 — C-ядро звукового линка CPA1 (роль ПК)

* `transfer/`, `crypto/` — копия из прошивки ColdPunk 0.3.42 (см. SOURCE.txt). Не править.
* `cpa1_pc.c/.h` — роль ПК (audio_link.md v6.0): сначала вызов «R2-D2» (§6.7,
  §7.1) — до 7 кадров CALL на −36, −30 … −12 dBFS; устройство 0.3.42+
  отвечает ANSWER — сразу ввод кода и HELLO v2 на уровне ответа, профили
  A0/C0, дальше скорость меняется на одну ступень за пачку (§8.1). Нет
  ответа — прошивка старше, как раньше: пробная HELLO v1; на ABORT(3)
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
вызов CALL/ANSWER (кадр CALL по A.13), проба и ввод кода, неверный код
1–3 раза, отмена, поддельный ACK, «не слышно» (7 вызовов, затем проба),
обмены C ПК ↔ C устройство 0.3.42 по трём каналам (шаг профиля не больше 1)
и с устройством 0.3.39 (`tests/dev_v1`, без ответа на вызов).
`CPA1_VERBOSE=1` — лог ходов.

`tests/sim_pc.py` — C ПК против Python-устройства из ColdPunk/tools/audio_link
(папка ColdPunk только читается):

    cd tests
    cc -O2 -shared -fPIC -DMW_HOST_BUILD=1 -I.. -o libpc.so pc_shim.c ../cpa1_pc.c \
       ../cpa1_os_random.c ../cpa1_mw_random.c ../transfer/cpa1_fec.c \
       ../transfer/cpa1_modem.c ../crypto/*.c -lm
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> near_quiet,mid,near_loss20
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> mid --wrong 1   # 1..3 неверных кода
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> mid --v1        # устройство 0.3.39
    python3 -B sim_pc.py --coldpunk <путь к ColdPunk> mid --no-answer # 0.3.40-0.3.41: без вызова

Заметка: поиск чирпа прошивки 0.3.42 (`cpa1_find_burst`) принимает окно из
точных нулей рядом со звуком (и иногда тишину сразу после громкого тона) за
чирп. Поэтому `QtAudioBackend` не глушит вход нулями и добавляет дизеринг
±1 МЗР, а `cpa1_pc_scan` после нераспознанного чирпа ищет дальше, а не
заканчивает ход.
