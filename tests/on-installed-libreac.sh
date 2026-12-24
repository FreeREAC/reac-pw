#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# THE QUICK TESTS OF THIS REPOSITORY, ON THE libreac THAT IS INSTALLED.
#
#   tests/on-installed-libreac.sh [builddir, under the source; default build]
#
# The one entrance for this repository's CI and for libreac's, which runs it on the packages
# of a change before that change is merged. As root on Fedora it installs what the tests need
# and the machine lacks; a libreac that is already there stays. Then it builds and runs every
# test outside the `netns` and `load` suites.
#
# Exit: 0 passed, 1 the build or a test failed, 2 the tests could not be set up. What ran is
# in <builddir>/meson-logs/testlog.json.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 2
if [ "$(id -u)" = 0 ] && command -v dnf >/dev/null; then
	dnf install -y -q --setopt=install_weak_deps=False --setopt=retries=10 \
		gcc make git meson ninja-build pkgconf-pkg-config python3 python3-pyyaml dnf5-plugins \
		pipewire pipewire-devel pipewire-utils wireplumber \
		iproute iproute-tc tcpdump libcap procps-ng util-linux which findutils \
		diffutils gawk sed grep coreutils rsync || exit 2
	# libreac, libreac-transport and libreac-tests, at the floor the spec declares
	dnf builddep -y --setopt=retries=10 packaging/reac-pw.spec || exit 2
fi
exec tools/ci-suite.sh --quick "${1:-build}"
