# Development

**English** · [Українська](DEVELOPMENT_UA.md)

Building the packages, CI and releases, testing without a flight controller, translations and the layout of
the code. How to build and run fpl: [README](README.md).

## Packages

### deb and rpm

`tools/pkg/build.sh` builds the packages in a container, so it works the same on any distribution.
They go to `dist/<arch>/`:

| | deb | rpm |
|---|---|---|
| Built on | Debian 13 | AlmaLinux 10 |
| Files | `fpl_0.4.0_amd64.deb`, `fpl-dbgsym_…ddeb` | `fpl-0.4.0-1.x86_64.rpm`, `fpl-debuginfo-…rpm` |
| Installs on | Debian 13, Ubuntu 24.04 or newer | Fedora, openSUSE Leap 16 / Tumbleweed, RHEL / AlmaLinux / Rocky 10 |

```sh
tools/pkg/build.sh deb             # for the architecture of this machine
tools/pkg/build.sh rpm arm64       # amd64 or arm64; another architecture runs under QEMU
tools/pkg/install-test.sh rpm      # install and start it in clean containers of those systems

sudo apt install ./dist/amd64/fpl_*.deb
sudo dnf install ./dist/amd64/fpl-0*.rpm      # zypper install --allow-unsigned-rpm on openSUSE
```

- **What you need:** Podman, Docker or Apple `container` (the first one found; `CONTAINER_ENGINE=` picks
  one). For another architecture you also need QEMU user emulation
  (`pacman -S qemu-user-static qemu-user-static-binfmt`, `apt install qemu-user-binfmt`).
  The build downloads MAVLink, cJSON and notcurses, so it needs the network.
- **What's inside:** notcurses is linked statically (Debian 13 has none). The other libraries (curl, expat,
  ncurses, libunistring, zlib) become dependencies: through `dpkg-shlibdeps` in the deb, as sonames
  (`libcurl.so.4()(64bit)`, …) in the rpm. Sonames don't depend on package names, so one rpm fits every
  RPM distribution. AlmaLinux 10 has the oldest glibc among them (2.39), so the rpm needs no newer one.
- **Portability of the bundled notcurses:** it is built with zlib instead of libdeflate (RHEL 10 has
  libdeflate only in EPEL), and its `del_curterm(cur_term)` becomes `del_curterm(set_curterm(NULL))`:
  openSUSE builds ncurses with the reentrant ABI, where `cur_term` is a function, and a binary built
  elsewhere would stop there with "undefined symbol: cur_term" (`cmake/Notcurses.cmake`).
- **Version:** the one in `project()` of `CMakeLists.txt`. To install a new build over an old one, raise it.
  The rpm release (`-1`) counts the packagings of one version.
- **Maintainer** (deb) / **Vendor** (rpm): `$DEB_MAINTAINER` if set (CI uses the author's GitHub noreply
  address), otherwise `git config user.name` / `user.email` of whoever builds the package.
- Settings: `cmake/DebPackage.cmake`, `cmake/RpmPackage.cmake`; containers and scripts: `tools/pkg/`.

### Package for Arch Linux

`tools/pkg/arch/PKGBUILD` builds from the release tarball of GitHub, with notcurses and cJSON from
`[extra]` and MAVLink as a source of the PKGBUILD; `check()` runs `tools/ci/smoke.sh`. On Arch,
`tools/pkg/arch/build.sh` builds it from the working tree (no container) into `dist/arch/` and checks
it with `namcap`:

```sh
sudo pacman -S --needed base-devel cmake notcurses cjson curl expat namcap
tools/pkg/arch/build.sh
sudo pacman -U dist/arch/fpl-0.4.0-1-x86_64.pkg.tar.zst
```

The checksum of the release tarball is `SKIP` until the release the package is published for
(then `updpkgsums`); `pkgver` has to equal `project()` of `CMakeLists.txt`.

### Homebrew (macOS)

`HomebrewFormula/fpl.rb` makes the repository a Homebrew tap ([installing](README.md#installing)):
notcurses, cJSON and gettext from homebrew/core, curl and expat of macOS, MAVLink as a resource of the
formula.

`tools/pkg/homebrew/build.sh` builds the formula from the working tree in a local tap (`local/fpl`),
installs it and runs `brew test` and `brew linkage`:

```sh
tools/pkg/homebrew/build.sh
fpl
HOMEBREW_NO_AUTOREMOVE=1 brew uninstall fpl && brew untap local/fpl   # to remove it
```

On a release the formula takes the url of the new tag and its `sha256`, `curl -sL <url> | shasum -a 256`
once the tag is pushed; the version in the url has to equal `project()` of `CMakeLists.txt`.

## CI and releases

GitHub Actions (`.github/workflows/ci.yml`) runs on every push and pull request:

- `clang-format` 23.1.3 check;
- an ASan build with `-Werror` on Ubuntu 24.04 and the smoke test `tools/ci/smoke.sh`;
- the same on macOS (Apple Silicon) with the Homebrew libraries, then the Homebrew formula via
  `tools/pkg/homebrew/build.sh`;
- deb and rpm for amd64 and arm64 (native ARM runner, no QEMU) via `tools/pkg/build.sh`, then
  `tools/pkg/install-test.sh`: they install and start on Debian 13, Ubuntu 24.04 and 26.04 (deb) and on
  Fedora, AlmaLinux 10, openSUSE Leap 16.0 and Tumbleweed (rpm). The packages are kept as artifacts of
  the run.

A release is a tag. Raise `project(fpl VERSION …)` in `CMakeLists.txt`, commit, then:

```sh
git tag v0.4.0 && git push origin v0.4.0
```

When all the checks pass, the workflow publishes a GitHub release with the deb and rpm packages for both
architectures and notes generated from the commits. The tag has to match the version in `CMakeLists.txt`,
otherwise there is no release.

## Testing without hardware

`build/fakevehicle` is a minimal vehicle: HEARTBEAT, AUTOPILOT_VERSION, the parameter protocol and MAVFTP
(`@PARAM/param.pck` with defaults, like ArduPilot). A reboot makes it silent for `--boot-time` seconds (over TCP the
connection goes away, like a USB port), then report `MAV_STATE_BOOT` for a while; `STAT_BOOTCNT` counts the boots.

```sh
build/fakevehicle --loss 20 --count 1500     # ArduPilot over UDP → 127.0.0.1:14550, 20% loss
build/fakevehicle --px4 --tcp 5760           # PX4 (byte-wise) as a TCP server
build/fakevehicle --pty                      # prints /dev/pts/N — emulates a serial port
build/fakevehicle --no-ftp                   # no MAVFTP: exercises the PARAM_REQUEST_LIST fallback
build/fakevehicle --armed                    # armed: a reboot is refused
build/fakevehicle --set-noreply 1000         # applies PARAM_SET but the echo is lost (reads are answered)
build/fakevehicle --outage-after 3 --outage 5  # the 3rd PARAM_SET is applied, not answered, then the link
                                             # is gone for 5 s (TCP: closed, like USB; UDP: silent, like a radio)
build/fakevehicle --appear-on-boot 2         # the first reboot adds NEW_P0000, NEW_P0001 (hardware turned on)
build/fakevehicle --reset-on-boot BATT_CAPACITY  # a reboot sets it back to its first value
build/fakevehicle --starting 2               # MAV_STATE_BOOT for 2 s, as just powered on
```

It resets its parameters to the values it started with like the real ones: `MAV_CMD_PREFLIGHT_STORAGE` 2 or 4
(ArduPilot at the next boot, PX4 at once), `FORMAT_VERSION` 0 (ArduPilot) or `SYS_AUTOCONFIG` 1 (PX4, the `CAL_*`
and `SYS_AUTOSTART` stay) at the next boot.

`tools/ci/smoke.sh [BUILD_DIR]` downloads the parameters with `fpl --dump` from it over MAVFTP, over
`PARAM_REQUEST_LIST`, with 30% packet loss and as PX4, and checks that every path gives the same values.
Then it writes with `fpl --set`: confirmed by the echo, refused, with every echo lost, with the link going away
in the middle over TCP and over UDP (PX4), and with a vehicle that never comes back; after each write a
`--dump` from the same fake vehicle checks that it has what was reported as written.
Finally files: `--save` picks the format by `--format`, the extension or the firmware, a file just saved
loads back with `--load --dry-run` as all unchanged (Mission Planner and QGroundControl, ArduPilot and PX4),
a hand-made file gives every kind of result (changed, unknown, invalid, skipped, a `--set` over the file),
`--dry-run` writes nothing, `--reboot` reboots only when something was written and not an armed vehicle,
writes the parameters that appear after the reboot and reports a value the reboot set back as `not-kept`, and
`--reset` in each mode (with a `--save` before and a `--set` after it, refused when armed or `keep-airframe` on
ArduPilot), and conflicting options exit with 2 (CI runs it on an ASan build).

PX4 SITL ([quickstart](https://docs.px4.io/main/en/simulation/px4_simulation_quickstart)): on Linux
`docker run --rm -it --network host px4io/px4-sitl:latest`, on macOS (Docker Desktop, OrbStack) the same
without `--network host`: the container sends MAVLink to UDP 14550 of the host by itself. Then just `fpl`.

`tools/px4-sitl/run.sh [BUILD_DIR]` starts it and writes with `fpl --set` through
`tools/px4-sitl/lossy_proxy.py`, a UDP proxy that loses chosen MAVLink packets while PX4 stays as it is:
nothing lost, every echo lost, the link gone for 6 s after the 4th of 12 PARAM_SETs, the link gone for good.
After each write a `--dump` straight from PX4 checks what it has. It takes about a minute and needs UDP 14550
and 14650 free; CI does not run it. What PX4 does that the fake vehicle does not: a PARAM_SET that changes a
value is answered with two PARAM_VALUEs, ~20 ms apart, and a repeated one with an echo as well.
Then, straight to PX4, it saves the parameters with `--save` in both formats (`.params` QGC, `.param` Mission
Planner), checks the headers, the component id and the types, and that `--load --dry-run` of each finds every
value `unchanged` (an exact float32 / int32 round trip). It loads an edited copy (two floats, an int32 and an
int32 above 2^24) and a file with another component's line and a fraction for an int32 (`skipped`, `invalid`,
exit 4), checks PX4 with `--dump` and restores the saved file.

The screenshots of the README: `tools/screenshots/shoot.py [BUILD_DIR]` (with [uv](https://docs.astral.sh/uv/)).
fakevehicle serves `tools/screenshots/copter.params` (an ArduCopter 4.7.3), fpl runs in a virtual terminal
(pyte), and each screen goes into `docs/screenshots/<screen>.<en|uk>.svg`.

## Localisation

GNU gettext is used (libintl is part of glibc). The language comes from `LANG` / `LC_MESSAGES`:

```sh
LANG=uk_UA.UTF-8 ./build/fpl   # Ukrainian
LANG=C ./build/fpl             # English
```

- `po/LINGUAS`: list of languages, `po/<lang>.po`: translations, `po/fpl.pot`: template.
- The build compiles `.mo` files into `build/locale/`, so translations work from the build directory without
  installing. `make install` puts them into `share/locale`. `FPL_LOCALEDIR` overrides the directory.
- After changing strings in the code run `cmake --build build --target pot`. It updates the template and merges
  the new strings into every `.po`. Poedit or Weblate work well for translating.
- New language: `msginit -i po/fpl.pot -l <lang> -o po/<lang>.po`, then add it to `po/LINGUAS`.
- In the code: `_("…")` translates a string, `N_("…")` marks strings in static tables, `ngettext()` handles
  plurals. Pitfall: `_("")` returns the catalog header, so empty strings are never translated.
- Not translated: key names, the debug log, the TSV header of `--dump`, and parameter descriptions from the
  metadata (see [Translated parameter descriptions](README.md#translated-parameter-descriptions) for those).
- Without gettext: `-DFPL_NLS=OFF`.

## Layout

```
src/main.c        command line
src/app.c         poll() main loop: detection → session → metadata → UI
src/link.c        transports: serial (termios), UDP in/out, TCP; MAVLink parser per link
src/detect.c      auto-detection (sysfs, VID/PID, UDP 14550, TCP 5760)
src/vehicle.c     heartbeat, AUTOPILOT_VERSION, parameter protocol
src/ftp.c         MAVFTP client (file download)
src/parampck.c    ArduPilot @PARAM/param.pck parser
src/params.c      parameter store, C-cast / byte-wise encoding, groups, defaults
src/meta.c        apm.pdef.xml (expat) and PX4 JSON (cJSON) parsers, metadata translations
src/metafetch.c   background metadata download and cache (libcurl, pthread)
src/paramfile.c   MP/QGC parameter files
src/favs.c        favourites
src/ui*.c         notcurses UI: table, editors, groups, dialogs
src/i18n.c        gettext: locating the catalogs
po/               UI translations (gettext)
translations/     machine translations of PX4 and ArduPilot metadata
tools/fakevehicle.c
tools/px4-translate/, tools/ardupilot-translate/   how the metadata translations were made
tools/pkg/        deb and rpm builds in containers, install test
tools/pkg/arch/   PKGBUILD for Arch Linux, local build with makepkg
HomebrewFormula/  Homebrew formula for macOS (the repository is its tap)
tools/pkg/homebrew/ local build of the formula in a tap
tools/ci/smoke.sh smoke test against fakevehicle
tools/px4-sitl/   writes to PX4 SITL through a proxy that loses packets
tools/screenshots/ screenshots of the README (SVG into docs/screenshots/)
.github/workflows/ CI and releases
```
