# shellcheck shell=sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# Read by reac-pw-listener and reac-pw-nm-unmanaged, from the directory they are in.

# A Linux interface name that either script may write to a file: 1-15 bytes, no '/', no
# whitespace, none of the separators ';' and ',', not '.' or '..'.
valid_name() {
    case $1 in
        ''|.|..|*/*|*' '*|*'	'*|*';'*|*','*) return 1 ;;
    esac
    [ "${#1}" -le 15 ]
}
