# Full Parameter List (`fpl`)

**English** · [Українська](README_UA.md)

A terminal (TUI) parameter editor for **ArduPilot** and **PX4** over MAVLink. The command is `fpl`.
The table has the same columns as Mission Planner's "Full Parameter List":
`Command | Value | Units | Options | Desc | Fav`.

- Plain C (C11), UI built with [notcurses](https://github.com/dankamongmen/notcurses),
  protocol via [mavlink/c_library_v2](https://github.com/mavlink/c_library_v2) (`ardupilotmega` dialect).
- Finds the vehicle automatically like QGroundControl does, or connects to what you give on the command line.
- Downloads parameters re-requesting missing indices; writes with retries and checks the vehicle's answer.
- Parameter metadata (units, ranges, enums, bitmasks, descriptions) is downloaded automatically and cached.

![The parameter table](docs/screenshots/table.en.svg)

With `v`, multi-line rows like Mission Planner's:

![The parameter table with multi-line rows](docs/screenshots/table-wrap.en.svg)

## Installing

The packages of every release are on [GitHub Releases](https://github.com/jlab13/fplist/releases), for amd64 and
arm64:

| System | |
|---|---|
| Debian 13, Ubuntu 24.04 or newer | `sudo apt install ./fpl_<version>_amd64.deb` |
| Fedora, RHEL / AlmaLinux / Rocky 10 | `sudo dnf install ./fpl-<version>-1.x86_64.rpm` |
| openSUSE Leap 16 / Tumbleweed | `sudo zypper install --allow-unsigned-rpm ./fpl-<version>-1.x86_64.rpm` |
| Arch Linux | `tools/pkg/arch/PKGBUILD`, see [DEVELOPMENT.md](DEVELOPMENT.md#package-for-arch-linux) |

On macOS, with Homebrew: the repository is a tap with the formula `HomebrewFormula/fpl.rb`.

```sh
brew tap jlab13/fplist https://github.com/jlab13/fplist
brew install jlab13/fplist/fpl
brew upgrade jlab13/fplist/fpl
brew install --HEAD jlab13/fplist/fpl      # master instead of the release
```

The tap needs its URL: the repository is not named `homebrew-*`. Homebrew 7 loads formulae of a third-party
tap only when they are trusted; `brew install` with the full name `jlab13/fplist/fpl` records that by itself,
so no `brew trust` is needed.

## Building

Requirements: CMake ≥ 3.20, a C compiler, `pkg-config`, `libcurl`, `expat`, `ncursesw`,
`libunistring`, `zlib` (on Arch: `pacman -S curl expat ncurses libunistring zlib`).
On macOS the libraries are those of Homebrew: `brew install cmake pkgconf gettext cjson notcurses`
(curl and expat come with macOS).

```sh
cmake -S . -B build
cmake --build build -j
./build/fpl
```

CMake downloads MAVLink (a pinned revision). If the system has `notcurses-core` ≥ 3.0
it is used; otherwise notcurses 3.0.17 is built statically inside `build/` (no multimedia, no C++).
cJSON likewise: the system `libcjson` ≥ 1.7.19, otherwise the bundled 1.7.19.
To force the bundled ones: `-DFPL_SYSTEM_NOTCURSES=OFF`, `-DFPL_SYSTEM_CJSON=OFF`.
Sanitizer build: `-DFPL_ASAN=ON`.

Building the packages, tests, translations, the layout of the code: [DEVELOPMENT.md](DEVELOPMENT.md).

## Running

```sh
fpl                          # auto-detect
fpl /dev/ttyACM0             # USB (the baud rate doesn't matter for CDC)
fpl /dev/ttyUSB0:57600       # telemetry radio
fpl /dev/cu.usbmodem01       # macOS: USB (the cu.* device, not tty.*)
fpl udp:14550                # listen on UDP (PX4 SITL, companion computer, ESP telemetry)
fpl udpout:192.168.4.1:14550 # send to a given address
fpl tcp:127.0.0.1:5760       # ArduPilot SITL
fpl --list                   # show the serial ports found and how they are classified
fpl --dump > params.tsv      # no UI: download the parameters, print TSV and exit
fpl --save backup.param      # no UI: save the parameters to a file (Mission Planner format)
fpl --load backup.param --dry-run   # no UI: show what loading the file would change
fpl --load backup.param      # no UI: write the parameters of the file, print what was confirmed
fpl --load backup.param --reboot    # and reboot when they need it, then write what appeared
fpl --save old.param --reset # no UI: save, then reset the parameters to their defaults and reboot
fpl --set MPC_XY_VEL_MAX=10 --set MIS_TAKEOFF_ALT=5 udp:14550   # no UI: write, print what was confirmed
```

More options: `fpl --help`. The language of the interface follows `LANG`: `LANG=uk_UA.UTF-8 fpl` for Ukrainian.

### Auto-detection

Like QGroundControl's `LinkManager`:

- **USB**: `ttyACM*`/`ttyUSB*` are enumerated through sysfs (on macOS: the `/dev/cu.*` ports of USB
  devices, through IOKit; `cu.usbmodem*` there is what `ttyACM*` is on Linux) and classified by USB VID/PID
  (3DR/PX4, ArduPilot ChibiOS `1209:5740/5741`, CubePilot, Holybro, CUAV, ARK, NXP, STM32 VCP,
  SiK radios on FTDI/CP210x). Unknown `ttyACM*` ports are tried too, unknown USB-UARTs (`ttyUSB*`) are not.
  Ports in bootloader mode are skipped, and a port is given 1 s after it appears.
  For radios, the baud rate alternates between 57600 and 115200 until something is recognised.
- **UDP**: listens on `0.0.0.0:14550`.
- **TCP**: tries `127.0.0.1:5760` (ArduPilot SITL; QGC doesn't do this, Mission Planner does).

A GCS HEARTBEAT is sent at 1 Hz on every candidate (PX4 only starts MAVLink on USB after it sees
traffic). The first link that delivers an autopilot HEARTBEAT wins.
If the link drops it is reopened every second; the table and unwritten edits are kept.

If `/dev/ttyACM*` can't be opened, the search screen tells you which group to join
(`uucp` on Arch).

## Parameter protocol

- **ArduPilot:** parameters are downloaded the way QGroundControl and Mission Planner do it: as one file,
  `@PARAM/param.pck?withdefaults=1`, over MAVFTP. That takes under 1 s over USB instead of ~18 s, and the
  firmware's default values (which account for the board and frame) come with the values. Packets lost in the
  middle of the stream are read again separately. The size ArduPilot reports when the file is opened is only an
  estimate, so the end of the file is where EOF arrives.
  If the file doesn't exist, the vehicle doesn't answer or MAVFTP is too slow, the regular
  `PARAM_REQUEST_LIST` below is used. `--no-ftp` disables MAVFTP.

- `PARAM_REQUEST_LIST` (retried up to 4 times if the vehicle is silent), then missing indices are
  re-requested with `PARAM_REQUEST_READ` in batches of 32. The next batch goes out as soon as the previous one
  has arrived, or after 0.6 s of silence on slow links.
- Value encoding: C-cast for ArduPilot, byte-wise for PX4. Taken from `AUTOPILOT_VERSION.capabilities`
  (`MAV_CMD_REQUEST_MESSAGE`, falling back to `REQUEST_AUTOPILOT_CAPABILITIES`), and from the autopilot type
  until that answer arrives.
- Writing: `PARAM_SET`, up to 8 at a time, confirmed by a `PARAM_VALUE` echo with the same value,
  4 attempts with a 1.2 s timeout. If the vehicle returns another value, it is shown as an error.

### When a write gets no answer

A `PARAM_SET` without an echo does not tell whether the vehicle took the value: it may be the echo that got lost.
fpl never reports such a write as failed (or as written) without asking the vehicle:

- After 4 attempts without an echo, the value is read back (`PARAM_REQUEST_READ` by name, 4 attempts). The new
  value there means it was written ("confirmed by reading back"); another value means it was not, and that value
  is shown as the vehicle's.
- If the link drops or the heartbeat stops in the middle of a write (USB pulled, a radio out of range), the
  values in flight become **not confirmed** (orange, "NOT CONFIRMED" under the table); the table keeps showing
  the value read before. Writes not sent yet wait.
- When the vehicle is heard again, the not-confirmed values are read back: those the vehicle has are confirmed,
  those that never arrived are written again, and then the queued ones go out.
- The status line sums it up, e.g. `Wrote 12 of 20 parameters: 0 failed, 8 not confirmed - they will be read
  back when the vehicle answers`, and then `Wrote 8 parameters (1 confirmed by reading back)`.
- A reload (`r`) settles them too: a "write FAILED" whose value the vehicle does have turns into written.

`--set NAME=VALUE` (repeatable) does the same without the UI and prints a TSV with the value asked for, the
vehicle's value (`?` when not known) and the result: `ok`, `ok-readback`, `unchanged`, `failed`,
`unconfirmed`, `not-sent` or `unknown` (no such parameter). It waits for a vehicle that went away until
`--timeout`. The exit code is 0 when every value is confirmed, 4 when not, 3 on a timeout.
`--dry-run` only prints what would change (`would-change`) and writes nothing.
- `STATUSTEXT` messages from the flight controller appear in the status line.

## Parameter files

Two formats, both read and written:

- **Mission Planner** (`.param`, `.parm`): `NAME,VALUE` per line.
- **QGroundControl** (`.params`): `sysid compid NAME VALUE TYPE`, tab separated, with a `#` header.
  Mission Planner cannot read it.

A file is saved (`s` in the UI, `--save FILE` without it, `-` for stdout) in the format given by `--format mp|qgc`,
otherwise by the extension, otherwise by the firmware: Mission Planner for ArduPilot, QGroundControl for PX4 (the
default file name then ends in `.params`). Values are written so that they read back as the same float32.
`--save` writes only a complete download: if some parameters never arrived, nothing is written and the exit code
is 2 (1 when the file can't be written, 3 on a timeout). A flight controller that is still starting up (just
powered on: ArduPilot registers its parameters then) is waited for before the download, also in the UI.
fpl keeps only the autopilot's component, so a QGroundControl file saved by fpl is not a full backup of a vehicle
with several components (a gimbal, a camera, CAN peripherals with their own parameters).

Loading (`l` in the UI, `--load FILE` without it, `-` for stdin) reads either format, line by line.
Some parameters are skipped, as in Mission Planner: counters and calibration that belong to one particular
vehicle (`SYS_NUM_RESETS`, `GND_ABS_PRESS`, `BAROn_GND_PRESS`, `ARSPD_OFFSET`, `FORMAT_VERSION`, ...),
read-only parameters, the gyro offsets ArduPilot calibrates at every boot (`INS_GYROFFS_*`, `INS_GYRn_CALTEMP`, unless
`INS_GYR_CAL` is 0), and the rows of another component in a QGroundControl file. A fraction for an integer
parameter, or a value out of the range of its type, is `invalid` and not written. In the UI the loaded values become unwritten edits
(`w` writes them) and the status line counts the skipped and invalid ones.

`--load` writes like `--set` and prints the same TSV, with `skipped` and `invalid` as extra results.
Parameters of the file that the vehicle doesn't have are `unknown` rows but don't change the exit code (with
`--set` they make it 2): if the file turns on hardware or features whose parameters appear only after a reboot,
use `--reboot` (below). `--set` can be added to `--load` and wins over the file.
A file is loaded only into a complete download: if some parameters never arrived, nothing is written and the
exit code is 2. Otherwise it is 0 when every value is confirmed or unchanged, 4 when something is invalid or not
confirmed, 3 on a timeout.

`--reboot` (with `--load` or `--set`) reboots the flight controller after the writes when one of them needs it
(the metadata says so, or there is no metadata to ask), but never an armed vehicle (exit 4 then). fpl waits for
the vehicle to come back, downloads the parameters again and checks that every value written is still there
(`not-kept` and exit 4 when not). Parameters of the file that the vehicle has only now, turned on by the values
just written (`BATT_MONITOR`, `SENS_EN_*`, ...), are written next, with another reboot when they need it too
(at most 3 reboots). `--timeout` counts again from each reboot.

```sh
fpl --save - --format qgc udp:14550 > px4.params
fpl --load backup.param --set SYSID_THISMAV=2 --dry-run
```

## Resetting to defaults

`D` (or `--reset` without the UI) resets the parameters to their defaults and reboots the flight controller, then
downloads them again. Setup and calibration are lost: save them first (`s`, or `--save FILE` / `--dump` before
`--reset` on the same command line). It asks which reset and takes only its own keys, not `Enter`:

| | ArduPilot | PX4 |
|---|---|---|
| `y`, `--reset` | the parameters (`MAV_CMD_PREFLIGHT_STORAGE` 2, as QGroundControl); missions stay | all but the flight time (`MAV_CMD_PREFLIGHT_STORAGE` 2); the airframe too |
| `f`, `--reset=full` | all the storage, missions, fence and rally too (`FORMAT_VERSION` 0, as Mission Planner): as a board flashed for the first time | everything, the flight time too (`MAV_CMD_PREFLIGHT_STORAGE` 4) |
| `k`, `--reset=keep-airframe` | — | the airframe's defaults (`SYS_AUTOCONFIG` 1): the airframe, calibration, flight time and `MAV_SYS_ID` stay |

Not while the vehicle is armed. On the command line the steps go in order: `--dump` / `--save`, the reset (with
the reboot), then `--load` / `--set`, so

```sh
fpl --save before.param --reset --load backup.param --reboot
```

saves what the vehicle has, resets it and loads a backup into a clean vehicle: nothing of the setup before stays,
such as hardware turned on once. The exit code is 4 when the reset was refused or the reboot failed.

After `f` on ArduPilot the flight controller rewrites all its storage while it starts, and goes on writing flash
for a while: parameters written in the first seconds came back from the next reboot with garbage on a SpeedyBee F4.
So for 30 s after that start nothing is written (`w` says how long to wait, `--load` / `--set` wait by themselves)
and no reboot is sent.

## Rebooting the flight controller

`R` reboots the flight controller (`MAV_CMD_PREFLIGHT_REBOOT_SHUTDOWN`), for example after writing a parameter that
only takes effect after a reboot: the write message then ends with "(R)".

- It asks first and needs `y`: `Enter` does not confirm it.
- Refused while the vehicle is armed (the autopilot refuses it too) and while a write is in progress.
- Sent 5 s after the last parameter write at the earliest: the firmware writes parameters to flash in the
  background and reboots 200 ms after the command, and a reboot in the middle can lose them (ArduPilot on an F4
  board lost all of them that way: the storage was formatted at the next boot). `--reboot` waits the same way.
- The command is sent once and never repeated by itself: a repeat that arrives after a reboot whose answer got lost
  would restart the vehicle a second time.
- fpl then waits for the vehicle to go away (the USB port disappears, or the heartbeat stops) and come back,
  without the usual "link lost" errors. The title shows `REBOOTING`.
- It downloads the parameters again once the vehicle has finished starting up: ArduPilot registers parameters
  while it starts (a SpeedyBee F4 had 928 of its 1082 two seconds after the first heartbeat) and reports
  `MAV_STATE_BOOT` in the heartbeat until then. Parameters of hardware found later, such as `GPS1_*` once a GPS is
  detected, can appear after that; `r` loads them.
- Edits not written yet stay in the table.

## Default values

The default comes from the firmware (ArduPilot, over MAVFTP), or else from the metadata (PX4, the `default`
field). As in QGC, the firmware's value wins. PX4's metadata defaults are generic and don't account for the
airframe, so the `n` filter also shows what the airframe set. Parameters with an unknown default
(for example ArduPilot with `--no-ftp`) don't appear in the `n` filter.

## Parameter groups

As in QGroundControl, parameters are organised in two levels: category → group.

![Parameter groups](docs/screenshots/groups.en.svg)

- **PX4:** category and group come from the metadata (`category`, `group`, e.g. "Multicopter Position Control").
  Group names are translated when PX4 has a translation.
- **ArduPilot:** the category is the `User` field (Standard / Advanced). The group is the name up to the first `_`
  without trailing digits, so `SERIAL1_BAUD` and `SERIAL2_PROTOCOL` go to the "SERIAL" group. Groups with a single
  parameter are moved to "Misc".
- The "Standard" category comes first and "Other" last. The "Misc" group is last within its category.

## Metadata

| Firmware | Source | Cache |
|---|---|---|
| ArduPilot | `autotest.ardupilot.org/Parameters/versioned/<Copter\|Plane\|Rover\|Sub\|Tracker>/stable-X.Y.Z/apm.pdef.xml` for official releases, otherwise `…/Parameters/<ArduCopter\|…>/apm.pdef.xml` (master) | forever for versioned files, 7 days for master |
| PX4 | `PX4ParameterFactMetaData.json` from the QGroundControl repository | 7 days |

The cache lives in `$XDG_CACHE_HOME/fpl` (`~/.cache/fpl`). `--offline` downloads nothing,
`--meta FILE` uses your own `apm.pdef.xml` or PX4 `.json`.

### Translated parameter descriptions

- **PX4**: the official community translations from
  [PX4/PX4-Metadata-Translations](https://github.com/PX4/PX4-Metadata-Translations) (Crowdin) are used,
  file `translated/parameters_<ll_CC>.ts`, cached for 7 days. The language comes from `LANGUAGE` / `LC_MESSAGES`;
  `--meta-lang uk_UA` sets it explicitly (`--meta-lang en` disables translation). About 20% of the strings are
  translated into Ukrainian by the community (short descriptions, enum values, bits).
- A translation is applied only if its English `<source>` matches the current description.
  A translation of an older version of the text is never shown.
- The `t` key switches the whole table between the translation and the English original; the title shows
  `uk_UA` or `EN`.
- Search looks in both the translation and the original. `--dump` always prints English.
- **PX4 machine translation.** Strings missing from the community translation are filled from the machine
  translation in `translations/px4/parameters_uk_UA.mt.ts`. It was made with Claude Sonnet following the PX4
  translation guide and term sheet and checked mechanically, but nobody has reviewed it. Community translations
  always win. Such descriptions are marked "machine translation" in the details pane.
  How it was generated: `tools/px4-translate/`.
- **ArduPilot** has no official translations, so every description is machine translated:
  `translations/ardupilot/parameters_uk_UA.mt.ts` holds 10,244 unique strings from the master metadata of all
  vehicle types (Copter, Plane, Rover, Sub, AntennaTracker, Blimp, Heli) and the latest stable versions. It is keyed
  by the English text, so it fits any vehicle and version with the same description, and a description changed in
  ArduPilot is shown in English. Flight mode names stay in English. How it was generated:
  `tools/ardupilot-translate/`.
- PX4 translations can be completed in PX4's Crowdin, which also benefits QGroundControl users.

## Keys

| Key | Action |
|---|---|
| `↑↓` `PgUp PgDn` `Home End`, mouse wheel | navigation |
| `Enter` / `e` / double click | edit the value: a list for enums, checkboxes for bitmasks, text otherwise (`↑↓` step by `Increment`) |
| `w` | write the edited parameters to the vehicle (like "Write Params" in MP) |
| `r` | re-download all parameters |
| `R` | reboot the flight controller, then re-download the parameters (asks first, `y` to confirm) |
| `D` | reset the parameters to their defaults, then reboot (asks which reset: `y` / `f` / `k`) |
| `z` / `Z` | undo the edit of this / all parameters |
| `/` | search names and descriptions (name matches first), `Esc` clears |
| `m` | only parameters edited in this session (not written yet, or failed to write) |
| `n` | only parameters that differ from the default, like "Modified" in QGroundControl. Such values are highlighted and the default is shown in the details pane |
| `g` | parameter groups like QGroundControl (category → group). Typing filters the group list right away (`Esc` clears the filter, or closes the dialog when it is empty), `Enter` selects; the selected group filters the table, and `Esc` in the table removes that filter |
| `f` / `Space` / click in the Fav column | favourite (favourites sort first, stored in `~/.config/fpl/favorites`) |
| `v` | multi-line rows, like Mission Planner |
| `d` | details pane (type, range, step, default, reboot required, full description) |
| `t` | parameter descriptions: translation / English original |
| `s` / `l` | save / load a parameter file |
| `?` | help |
| `q` / `Ctrl-C` | quit (asks first if there are unwritten edits) |

![Choosing a value from a list](docs/screenshots/pick.en.svg)

![Bits of a bitmask](docs/screenshots/bits.en.svg)

Values outside the recommended range need a second `Enter`.
Read-only parameters can't be edited.

The letter keys also work on a Ukrainian or Russian layout (`й` is `q`, Ctrl+`с` is Ctrl+C), except in
text input; punctuation keys (`/`, `?`) need the Latin layout.

`s` saves a parameter file, `l` loads one: see [Parameter files](#parameter-files). Loaded values become
unwritten edits; press `w` to send them to the vehicle.

## Limitations / next steps

- PX4: metadata comes from QGC master, not from the vehicle itself (component metadata over MAVFTP is not
  implemented yet).
- Serial ports are enumerated on Linux (sysfs) and macOS (IOKit); the transport code itself is POSIX.
- notcurses waits for the terminal's reply to a DA1 query, so it doesn't start inside a *detached* tmux with no
  client. It works in a normal terminal and in tmux with an attached client.

## License

[MIT](LICENSE). Dependencies have their own licenses: notcurses (Apache-2.0), MAVLink c_library_v2 (MIT),
cJSON (MIT), expat (MIT), libcurl (curl license).
