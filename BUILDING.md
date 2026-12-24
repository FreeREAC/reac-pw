# Building reac-pw

For installing a released package, see the [README](README.md). This page is for building
reac-pw from source, running its tests, and cutting a release.

Target: Fedora + PipeWire 1.4.

## Dependencies

```
sudo dnf install meson ninja-build gcc pipewire-devel libreac-devel libreac-transport-devel
sudo apt install meson pkgconf gcc libpipewire-0.3-dev libspa-0.2-dev libreac-dev libreac-transport-dev
```

The first line is for Fedora, the second for Debian and Raspberry Pi OS; both read the FreeMixer
channel described in the [README](README.md).

`libreac-devel` and `libreac-transport-devel` are hard requirements, found by pkg-config; nothing of
libreac is fetched or bundled. The version floors are the ones `meson.build` declares, and the spec
and `debian/control` repeat them as floors only; no consumer ceiling.

## Build and test

```
meson setup   build
meson compile -C build
meson test    -C build
```

`meson test -C build` runs the unit suite; it needs no PipeWire and no live REAC wire.
The whole-binary tests in the `netns` suite mint unprivileged user, net and pid namespaces
and skip (exit 77) on a machine that cannot; run them one at a time:

```
meson test -C build --suite netns --no-suite load --num-processes 1
```

**Rebuild with `tools/build.sh`, not a bare `meson compile`.** File capabilities live on
the inode and every relink drops them, so a freshly compiled `reac-pw` cannot open its raw
socket. `tools/build.sh [builddir]` compiles, sets
`cap_net_raw,cap_net_admin,cap_sys_nice=ep` and refuses if `getcap` does not show them.

## The CI suite

`.github/workflows/test.yml` runs `tools/ci-suite.sh` in a privileged `fedora:45`
container, against the libreac packages of the FreeREAC channel, which `dnf builddep
packaging/reac-pw.spec` installs at the floor the spec declares (`libreac-devel`,
`libreac-transport-devel` and `libreac-tests`, which carries `fake_box`, the far end several tests
drive). The same script runs on a desk with those packages installed:

```
tools/ci-suite.sh [builddir] [../reac-protocol]
```

It builds against the installed libreac, runs the unit suite,
then the `netns` suite, and fails if any namespace test did not report OK. With a
reac-protocol checkout it also builds against perturbed protocol facts
(`tools/facts-perturb-check.sh`).

`tests/on-installed-libreac.sh` is the quick part alone, about a minute: every test outside `netns` and
`load`, on the libreac that is installed. As root on Fedora it installs what it needs first. The CI of
libreac runs it on the packages of each change there, before the change is merged.

## Tools

`tools/` carries the on-wire diagnostics used to measure a running daemon without a
rebuild — among them `clock-drift.py` and `ring-depth.sh` (pacer/clock health),
`probe-ports.sh` and `wav-rms.py` (per-port level), and `tone-purity.py` / `sine-level.py`
(signal quality on a captured tone).

## Packages

`packaging/reac-pw.spec` builds the RPM and `debian/` the DEB; both run the unit suite, then the
`netns` suite one test at a time, and install the same user unit, preset, manual page and
`reac-pw-safe-enable.sh`. The release workflow builds the RPM from `git archive` of the tagged
commit, so only committed files reach the package build. The version is the spec's `Version:`,
`meson.build`'s `version:` and the newest entry of `debian/changelog`; a release bumps all three together,
by its last digit.

`reac-pw-devel` (RPM) and `reac-pw-dev` (DEB) ship the public facts headers under `<includedir>/reac-pw/`
(`reac_headamp_prop.h` with what it includes) and `reac-pw.pc`; `tests/devel-package-ships-the-pinned-headers.sh`
keeps the spec's `%files devel`, `debian/reac-pw-dev.install` and `meson.build`'s `install_headers` on the same
header list, floors only.

There is no changelog file: git history is the changelog. The spec's `%changelog` and `debian/changelog`
are packaging metadata and are edited by hand with the version bump.

## Releasing

Add the version's entry to the spec's `%changelog` and `debian/changelog`, set `Version:` in the spec and
`version:` in `meson.build`, then tag `vX.Y.Z`. The tag runs `.github/workflows/release.yml`, which
calls the shared `build-rpm.yml` and `build-deb.yml` workflows of FreeMixer/.github: signed RPMs for
Fedora 44 (x86_64, aarch64) and DEBs for Debian bookworm and trixie (amd64, arm64) are published to the
FreeMixer channel and attached to the GitHub release, whose notes are the git log since the previous tag. A pull request
or a branch runs the same workflows as a dry run that builds, lints and publishes nothing.

`libreac` and `libreac-transport` are build dependencies taken from the channel, so the libreac
release that `meson.build` asks for is published first.
