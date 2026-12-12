# Розробка

[English](DEVELOPMENT.md) · **Українська**

Збірка пакетів, CI і релізи, тестування без польотного контролера, переклади і структура коду. Як зібрати й
запустити fpl: [README](README_UA.md).

## Пакети

### deb і rpm

`tools/pkg/build.sh` збирає пакети в контейнері, тож однаково на будь-якому дистрибутиві. Вони лягають у
`dist/<arch>/`:

| | deb | rpm |
|---|---|---|
| Збирається на | Debian 13 | AlmaLinux 10 |
| Файли | `fpl_0.4.0_amd64.deb`, `fpl-dbgsym_…ddeb` | `fpl-0.4.0-1.x86_64.rpm`, `fpl-debuginfo-…rpm` |
| Ставиться на | Debian 13, Ubuntu 24.04 і новіші | Fedora, openSUSE Leap 16 / Tumbleweed, RHEL / AlmaLinux / Rocky 10 |

```sh
tools/pkg/build.sh deb             # під архітектуру цієї машини
tools/pkg/build.sh rpm arm64       # amd64 або arm64; чужа архітектура йде під QEMU
tools/pkg/install-test.sh rpm      # поставити й запустити в чистих контейнерах цих систем

sudo apt install ./dist/amd64/fpl_*.deb
sudo dnf install ./dist/amd64/fpl-0*.rpm      # на openSUSE: zypper install --allow-unsigned-rpm
```

- **Що потрібно:** Podman, Docker або Apple `container` (береться перший знайдений; `CONTAINER_ENGINE=`
  вибирає явно). Для чужої архітектури потрібна ще емуляція QEMU
  (`pacman -S qemu-user-static qemu-user-static-binfmt`, `apt install qemu-user-binfmt`).
  Збірка завантажує MAVLink, cJSON і notcurses, тож потрібна мережа.
- **Що всередині:** notcurses вшитий статично (у Debian 13 його немає). Решта бібліотек (curl, expat,
  ncurses, libunistring, zlib) стають залежностями: у deb через `dpkg-shlibdeps`, у rpm як soname
  (`libcurl.so.4()(64bit)`, …). Soname не залежить від назви пакета, тому один rpm підходить усім
  RPM-дистрибутивам. У AlmaLinux 10 найстаріша glibc серед них (2.39), тож rpm не вимагає новішої.
- **Портабельність вбудованого notcurses:** він збирається з zlib замість libdeflate (у RHEL 10 libdeflate
  є лише в EPEL), а його `del_curterm(cur_term)` замінюється на `del_curterm(set_curterm(NULL))`. openSUSE
  збирає ncurses з reentrant ABI, де `cur_term` — функція, і бінарник, зібраний деінде, зупинився б там з
  «undefined symbol: cur_term» (`cmake/Notcurses.cmake`).
- **Версія:** та, що в `project()` у `CMakeLists.txt`. Щоб нова збірка ставилася поверх старої, версію треба
  підняти. Реліз rpm (`-1`) рахує пакування однієї версії.
- **Maintainer** (deb) / **Vendor** (rpm): `$DEB_MAINTAINER`, якщо задано (CI використовує noreply-адресу
  автора на GitHub), інакше `git config user.name` / `user.email` того, хто збирає пакет.
- Налаштування: `cmake/DebPackage.cmake`, `cmake/RpmPackage.cmake`; контейнери і скрипти: `tools/pkg/`.

### Пакет для Arch Linux

`tools/pkg/arch/PKGBUILD` збирає з релізного архіву GitHub: notcurses і cJSON з `[extra]`, MAVLink —
джерело самого PKGBUILD; `check()` запускає `tools/ci/smoke.sh`. На Arch `tools/pkg/arch/build.sh`
збирає його з робочого дерева (без контейнера) у `dist/arch/` і перевіряє `namcap`:

```sh
sudo pacman -S --needed base-devel cmake notcurses cjson curl expat namcap
tools/pkg/arch/build.sh
sudo pacman -U dist/arch/fpl-0.4.0-1-x86_64.pkg.tar.zst
```

Контрольна сума релізного архіву — `SKIP` до релізу, з яким пакет публікуватиметься (тоді
`updpkgsums`); `pkgver` має дорівнювати `project()` у `CMakeLists.txt`.

### Homebrew (macOS)

`HomebrewFormula/fpl.rb` робить репозиторій tap'ом Homebrew ([встановлення](README_UA.md#встановлення)):
notcurses, cJSON і gettext з homebrew/core, curl і expat з macOS, MAVLink — ресурс формули.

`tools/pkg/homebrew/build.sh` збирає формулу з робочого дерева в локальному tap (`local/fpl`),
встановлює її і запускає `brew test` та `brew linkage`:

```sh
tools/pkg/homebrew/build.sh
fpl
HOMEBREW_NO_AUTOREMOVE=1 brew uninstall fpl && brew untap local/fpl   # щоб видалити
```

На релізі формула отримує url нового тегу та його `sha256`, `curl -sL <url> | shasum -a 256` після push
тегу; версія в url має дорівнювати `project()` у `CMakeLists.txt`.

## CI і релізи

GitHub Actions (`.github/workflows/ci.yml`) запускається на кожен push і pull request:

- перевірка форматування `clang-format` 23.1.3;
- ASan-збірка з `-Werror` на Ubuntu 24.04 і smoke-тест `tools/ci/smoke.sh`;
- те саме на macOS (Apple Silicon) з бібліотеками Homebrew, а потім формула Homebrew через
  `tools/pkg/homebrew/build.sh`;
- deb і rpm для amd64 і arm64 (на справжньому ARM-раннері, без QEMU) через `tools/pkg/build.sh`, а потім
  `tools/pkg/install-test.sh`: пакети ставляться й запускаються на Debian 13, Ubuntu 24.04 і 26.04 (deb) та
  на Fedora, AlmaLinux 10, openSUSE Leap 16.0 і Tumbleweed (rpm). Пакети зберігаються як артефакти
  запуску.

Реліз — це тег. Підніміть `project(fpl VERSION …)` у `CMakeLists.txt`, закомітьте, тоді:

```sh
git tag v0.4.0 && git push origin v0.4.0
```

Коли всі перевірки пройшли, workflow публікує GitHub Release з пакетами deb і rpm для обох архітектур та
нотатками, згенерованими з комітів. Тег має збігатися з версією в `CMakeLists.txt`, інакше релізу не буде.

## Тестування без заліза

`build/fakevehicle` — мінімальний апарат: HEARTBEAT, AUTOPILOT_VERSION, протокол параметрів і MAVFTP
(`@PARAM/param.pck` з типовими значеннями, як у ArduPilot). Після перезавантаження він мовчить `--boot-time` секунд
(через TCP з'єднання зникає, як USB-порт), потім якийсь час повідомляє `MAV_STATE_BOOT`; `STAT_BOOTCNT` рахує
запуски.

```sh
build/fakevehicle --loss 20 --count 1500     # ArduPilot через UDP → 127.0.0.1:14550, 20% втрат
build/fakevehicle --px4 --tcp 5760           # PX4 (byte-wise) як TCP-сервер
build/fakevehicle --pty                      # друкує /dev/pts/N — емуляція серійного порту
build/fakevehicle --no-ftp                   # без MAVFTP: перевірка запасного PARAM_REQUEST_LIST
build/fakevehicle --armed                    # взведений: перезавантаження відхиляється
build/fakevehicle --set-noreply 1000         # застосовує PARAM_SET, але луна губиться (на читання відповідає)
build/fakevehicle --outage-after 3 --outage 5  # 3-й PARAM_SET застосовано без відповіді, потім зв'язку немає
                                             # 5 с (TCP: з'єднання закрито, як USB; UDP: тиша, як радіомодем)
build/fakevehicle --appear-on-boot 2         # перше перезавантаження додає NEW_P0000, NEW_P0001 (нове обладнання)
build/fakevehicle --reset-on-boot BATT_CAPACITY  # перезавантаження повертає йому перше значення
build/fakevehicle --starting 2               # MAV_STATE_BOOT перші 2 с, як щойно ввімкнений
```

Він скидає параметри до значень, з якими стартував, як справжні: `MAV_CMD_PREFLIGHT_STORAGE` 2 або 4 (ArduPilot —
на наступному старті, PX4 — одразу), `FORMAT_VERSION` 0 (ArduPilot) або `SYS_AUTOCONFIG` 1 (PX4, `CAL_*` і
`SYS_AUTOSTART` лишаються) — на наступному старті.

`tools/ci/smoke.sh [КАТАЛОГ_ЗБІРКИ]` завантажує з нього параметри через `fpl --dump`: через MAVFTP, через
`PARAM_REQUEST_LIST`, з 30% втрат пакетів і як PX4, і перевіряє, що всі шляхи дають ті самі значення.
Потім записує через `fpl --set`: з підтвердженням луною, з відмовою, з утраченою луною, з обривом зв'язку
посередині через TCP і через UDP (PX4) та з апаратом, що не повертається; після кожного запису `--dump` з того
самого апарата перевіряє, що в ньому є те, що оголошено записаним. Нарешті файли: `--save` вибирає формат за
`--format`, розширенням або прошивкою, щойно збережений файл через `--load --dry-run` дає лише unchanged
(Mission Planner і QGroundControl, ArduPilot і PX4), саморобний файл дає всі види результатів (змінені,
unknown, invalid, skipped, `--set` поверх файлу), `--dry-run` нічого не записує, `--reboot` перезавантажує лише
коли щось записано і не взведений апарат, записує параметри, що з'явилися після перезавантаження, і позначає
`not-kept` значення, яке перезавантаження повернуло, `--reset` у кожному режимі (з `--save` перед ним і `--set`
після, з відмовою для взведеного апарата і для `keep-airframe` на ArduPilot), а несумісні опції завершуються з кодом 2 (CI запускає його
на ASan-збірці).

PX4 SITL ([quickstart](https://docs.px4.io/main/en/simulation/px4_simulation_quickstart)): на Linux
`docker run --rm -it --network host px4io/px4-sitl:latest`, на macOS (Docker Desktop, OrbStack) те саме без
`--network host`: контейнер сам надсилає MAVLink на UDP 14550 хоста. Потім просто `fpl`.

`tools/px4-sitl/run.sh [КАТАЛОГ_ЗБІРКИ]` запускає його і записує через `fpl --set` крізь
`tools/px4-sitl/lossy_proxy.py` — UDP-проксі, що губить вибрані пакети MAVLink, а PX4 лишається як є:
без втрат, з утраченою луною, з обривом на 6 с після 4-го з 12 PARAM_SET, з обривом назавжди. Після кожного
запису `--dump` напряму з PX4 перевіряє, що в ньому. Триває близько хвилини, потрібні вільні UDP 14550 і
14650; CI його не запускає. Чого fakevehicle не вміє, а PX4 робить: на PARAM_SET, що змінює значення, він
відповідає двома PARAM_VALUE з інтервалом ~20 мс, а на повторний — теж луною.
Далі, напряму до PX4, він зберігає параметри через `--save` в обох форматах (`.params` — QGC, `.param` —
Mission Planner), перевіряє заголовки, component id і типи, а також що `--load --dry-run` кожного файлу дає
всі значення `unchanged` (точний round trip float32 / int32). Потім завантажує змінену копію (два float, int32 і
int32 понад 2^24) та файл із рядком іншого компонента й дробом для int32 (`skipped`, `invalid`, код 4),
перевіряє PX4 через `--dump` і відновлює збережений файл.

Скріншоти README: `tools/screenshots/shoot.py [BUILD_DIR]` (через [uv](https://docs.astral.sh/uv/)).
fakevehicle віддає `tools/screenshots/copter.params` (ArduCopter 4.7.3), fpl працює у віртуальному терміналі
(pyte), а кожен екран потрапляє в `docs/screenshots/<екран>.<en|uk>.svg`.

## Локалізація

Використовується GNU gettext (libintl входить у glibc). Мова береться з `LANG` / `LC_MESSAGES`:

```sh
LANG=uk_UA.UTF-8 ./build/fpl   # українською
LANG=C ./build/fpl             # англійською
```

- `po/LINGUAS`: список мов, `po/<мова>.po`: переклади, `po/fpl.pot`: шаблон.
- Збірка компілює `.mo` у `build/locale/`, тож з каталогу збірки переклад працює без встановлення.
  `make install` ставить їх у `share/locale`. Каталог можна перевизначити змінною `FPL_LOCALEDIR`.
- Після зміни рядків у коді виконайте `cmake --build build --target pot`. Ця ціль оновить шаблон і зіллє нові
  рядки в усі `.po`. Перекладати зручно в Poedit або Weblate.
- Нова мова: `msginit -i po/fpl.pot -l <мова> -o po/<мова>.po`, потім додайте мову в `po/LINGUAS`.
- У коді: `_("…")` перекладає рядок, `N_("…")` позначає рядки в статичних таблицях, а для множини є `ngettext()`.
  Пастка: `_("")` повертає заголовок каталогу, тому порожні рядки не перекладаємо.
- Не перекладаються: назви клавіш, debug-лог, заголовок TSV у `--dump`, описи параметрів з метаданих
  (ArduPilot і PX4 публікують їх лише англійською).
- Без gettext: `-DFPL_NLS=OFF`.

## Структура

```
src/main.c        аргументи командного рядка
src/app.c         головний цикл poll(): пошук → сесія → метадані → UI
src/link.c        транспорти: serial (termios), UDP in/out, TCP; парсер MAVLink на канал
src/detect.c      автопошук (sysfs, VID/PID, UDP 14550, TCP 5760)
src/vehicle.c     heartbeat, AUTOPILOT_VERSION, протокол параметрів
src/ftp.c         MAVFTP-клієнт (завантаження файлу)
src/parampck.c    розбір ArduPilot @PARAM/param.pck
src/params.c      сховище параметрів, кодування C-cast / byte-wise, групи, типові значення
src/meta.c        парсери apm.pdef.xml (expat) і PX4 JSON (cJSON)
src/metafetch.c   фонове завантаження і кешування метаданих (libcurl, pthread)
src/paramfile.c   файли параметрів MP/QGC
src/favs.c        обране
src/ui*.c         notcurses UI: таблиця, редактори, групи, діалоги
src/i18n.c        gettext: пошук каталогів перекладів
po/               переклади інтерфейсу (gettext)
translations/     машинні переклади метаданих PX4 і ArduPilot
tools/fakevehicle.c
tools/px4-translate/, tools/ardupilot-translate/   як згенеровано переклади метаданих
tools/pkg/        збірка deb і rpm у контейнерах, тест встановлення
tools/pkg/arch/   PKGBUILD для Arch Linux, локальна збірка makepkg
HomebrewFormula/  формула Homebrew для macOS (репозиторій — її tap)
tools/pkg/homebrew/ локальна збірка формули в tap
tools/ci/smoke.sh smoke-тест проти fakevehicle
tools/px4-sitl/   запис у PX4 SITL через проксі, що губить пакети
tools/screenshots/ скріншоти README (SVG у docs/screenshots/)
.github/workflows/ CI і релізи
```
