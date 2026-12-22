# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# Sourced by the shell tests: every REAC protocol number as FACT_<NAME>, read from the one
# declaration (facts/reac_facts.h, or $REACPW_FACTS_DIR) by tools/facts.py. Exported, so an
# `unshare ... bash -s` body inherits them. `--rate "$FACT_SAMPLE_RATE_96K"`, never 96000.
eval "$(python3 "$(dirname "${BASH_SOURCE[0]}")/../tools/facts.py" env)" || {
	echo "FAIL: tools/facts.py could not read the protocol facts"; exit 1; }

# free_ports <home> <nic>...: the operator's "nothing is ever latched here" for each port, for a
# test whose SUBJECT is what the daemon does beside a master. By default a port with a master on
# it becomes a Listener (openmixer 2026-08-20-reac-master-arbitration.md §2d) and no role is ever
# taken; tests/listener-port-sends-nothing.sh holds that default. A drop-in of its own, so a test
# that rewrites reac-pw.conf keeps it.
free_ports() {
	local home="$1" nic; shift
	mkdir -p "$home/.config/reac-pw/reac-pw.conf.d"
	for nic in "$@"; do printf '[port %s]\nlistener = no\n' "$nic"; done \
		> "$home/.config/reac-pw/reac-pw.conf.d/10-free-ports.conf"
}
export -f free_ports
