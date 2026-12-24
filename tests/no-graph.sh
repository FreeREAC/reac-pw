# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# Sourced by the shell tests that start the daemon and need no sound server. A network
# namespace closes the wire and not the sound graph: PipeWire is reached by a path, so the
# daemon under test put its nodes into the graph of whoever ran the test. From here on PipeWire
# is looked for in an empty directory of the test's own. The remote is a full path because an
# empty runtime directory is not enough: the library then tries a system-wide server in
# /run/pipewire.
#
# The caller's EXIT trap, where it has one of its own, removes "$NO_GRAPH" too.
NO_GRAPH=$(mktemp -d) || {
	echo "SKIP: no directory of its own, so the daemon would reach the caller's sound server"; exit 77; }
trap 'rm -rf "$NO_GRAPH"' EXIT
export XDG_RUNTIME_DIR="$NO_GRAPH" PIPEWIRE_RUNTIME_DIR="$NO_GRAPH" PIPEWIRE_REMOTE="$NO_GRAPH/pipewire-0"
