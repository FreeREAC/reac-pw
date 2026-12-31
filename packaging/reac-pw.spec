# SPDX-License-Identifier: GPL-3.0-or-later
# reac-pw — PipeWire-native REAC endpoint, for the Fedora MiniPC target.
Name:           reac-pw
# meson.build's project version is the same number; a release tag is v<Version>.
Version:        1.0.48
Release:        %{?omx_build}%{!?omx_build:1}%{?dist}
Summary:        PipeWire-native Roland REAC endpoint (RX source + TX sink + stagebox FSM)

License:        GPL-3.0-or-later
URL:            https://github.com/FreeREAC/reac-pw
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  meson >= 0.60
BuildRequires:  ninja-build
BuildRequires:  gcc
BuildRequires:  pkgconfig(libpipewire-0.3)
BuildRequires:  pkgconfig(libspa-0.2)
# >=1.4.0 SINCE 1.0.23: <reac/reac_knock.h> and <reac/reac_tapwait.h> are the library's now
# (operator ruling 2026-09-22 — deciding what a wire is belongs to libreac, this daemon deals
# with enrolled nodes). Against an older libreac the build dies at the #include; the floor is
# raised anyway so the refusal arrives at configure time with a sentence somebody can read.
# >=1.5.1 SINCE 1.0.27: the grant takes a box up to 40 channels wide (a 40 in / 0 out box).
# >=1.10.0 SINCE 1.0.42: ONE HOME — <reac/reac_code.h> is the one code list and
# reac_etf_qdisc_stats_read the one counter read; the daemon's copies are gone.
# >=1.11.0 SINCE 1.0.43: libreac's soname is libreac.so.7 (struct pcap_source grew), and the
# master, hunt and rx bind to their peer (a second MAC's JOIN no longer re-courts an
# established box); the tests assert that contract. There is no ceiling.
# >=1.12.0 SINCE 1.0.44: the pace-code member is pace_code (it was console_field), the width-keyed
# reac_ctrl_build_config_announce is gone, and so are the REAC_ROLE_STATE_* aliases.
# >=1.12.0 SINCE the hardware launch (reac-pw#98): the offload install and read, the pacer's
# launch stamps, and the pacer socket's SO_PRIORITY that puts its frames on the launch queue.
# >=1.12.3 SINCE 1.0.45: libreac's soname is 1 for good (libreac.so.1, libreac-transport.so.1),
# so the soname no longer says which release this build needs: the floors below do.
# >=1.14.0 SINCE 1.0.46: a head-amp command names its box and the pacer starts from a bank, one
# table for each box; an older header does not compile.
# >=1.14.0 SINCE 1.0.47: building and decoding a frame take the size of the caller's buffer, and
# struct reac_ring grew; an older header does not compile.
# >=1.14.1 SINCE 1.0.48: the etf qdisc's delta, compiled in here, is 1250 us, and the pacer takes the
# etf catch-up budget from the lead. An older header builds and keeps the old values.
BuildRequires:  pkgconfig(libreac) >= 1.14.1
# libreac-transport (2026-09-11-reac-transport-library, 0.5.11): the
# sockets, SCHED_FIFO pacer, RT threads, VLAN/topology scan, ring and segment lock that used
# to be built here as src/*.c now come from this package; 0.5.10 and earlier never linked it.
BuildRequires:  pkgconfig(libreac-transport) >= 1.14.1
# fake_box, the stagebox emulator the whole-binary tests drive (tools/ci-suite.sh): first shipped in libreac-tests
# 1.7.3; floored at 1.14.1 with the libraries above, the libreac this daemon is built against.
BuildRequires:  libreac-tests >= 1.14.1
# systemd_user_post/_preun/_postun below, and %%{_userunitdir}/%%{_userpresetdir} in
# %%files -- the RPM now packages its own USER unit (1.0.8, this changelog entry).
BuildRequires:  systemd-rpm-macros
Requires:       pipewire
# `ip` for reac-pw-nm-unmanaged (link up, link monitor).
Requires:       iproute
# tc, for reac-pw-listener: a Listener port's kernel drop at boot and on a replug.
Requires:       iproute-tc
# phc2sys, for reac-pw-phc2sys@.service: the hardware launch needs it, audio does not.
Recommends:     linuxptp
# THE FLOOR TIES THE INSTALL TO ITS LIBRARY. rpm generates libreac.so.1()(64bit) from the link,
# and libreac's soname is 1 for every release (owner ruling 2026-12-03), so it no longer says which
# release is needed: these runtime floors do, at the libreac this daemon is built against. No ceiling.
Requires:       libreac >= 1.14.1
Requires:       libreac-transport >= 1.14.1
%{?systemd_requires}

%description
reac-pw puts Roland REAC stageboxes on your Linux audio graph. Plug a box into a
network port and its inputs appear as PipeWire capture channels and its outputs as
playback channels, sized and named from what the box itself says on the wire, with
its firmware alongside — no configuration, no model list to keep up to date.

reac-pw exposes a Roland REAC stream as PipeWire graph nodes: reac:capture
decodes the master's 40-channel downstream broadcast into mono DSP sources, and
reac:playback encodes graph audio back onto the wire (EtherType 0x8819). It also
carries the virtual-stagebox JOIN/HOLD connection FSM so the node can present
local inputs to a real Roland master. Built for a Fedora MiniPC running a
PREEMPT_RT kernel + PipeWire.

Links dynamically against the system libreac (>= 1.14.1), which carries the
shared REAC byte-layout core AND, since 0.8.0, the whole CONTROL PLANE — the
enrolment FSMs, the hunt, the grant and the frame builders behind
<reac/reac_link.h>. This daemon is sockets, the pacer and PipeWire; it does not
decide the protocol. The byte-layout half is: frame validation, 24-bit decode of the braid in
both directions (downstream and box upstream), the braided encode, the
f32<->s24 sample pair, the OHRCA +2 length rule, capture and pcap replay.
Nothing is vendored.

The floor is 0.8.0 because that is the release the control plane moved into, and
a daemon built against it will not resolve reac_link's symbols in anything older.
The 0.7.0 floor below is kept as the history of why a floor exists at all:
it was the release that removed
reac_ctrl_build_name_frame() and reac_ctrl_build_extra_frame() and replaced them
with reac_ctrl_build_identity_first(), which this package calls. libreac shipped
that break once as 0.6.0 with its soname still 0, and every guard was inert at
the same moment: this floor accepted the library with and without the symbols,
the unchanged NEVRA made `rpm -U` a no-op, and the installed binary loaded the
new libreac.so.0 and died on `undefined symbol`. 0.7.0 carries soname 1, so
rpm's generated runtime requires now refuses a mismatched pair at install time
rather than at exec.

Earlier floors, subsumed: 0.6.0 was the release that actually SHIPPED the
control-block core in the shared object (reac_ctrl_*, reac_headamp_*,
reac_ports_parse) -- up to 0.5.0 the spec's hand-kept object list left
reac_ctrlblk.o and reac_ports.o out of libreac.so while -devel installed the
headers declaring them, so a build resolved every include and then failed at
link. 0.5.0 was the floor for the decode side (the release whose downstream
decode reads the same braid its encoder writes; a 0.4.x libreac-devel links
happily and mis-decodes every downstream frame).

Keep this in step with meson.build's dependency() floor.

%package devel
Summary:        Facts headers of reac-pw for consumers (head-amp property prefix, protocol numbers)
BuildArch:      noarch
# FLOORS ONLY: reac_headamp_prop.h includes <reac/reac_headamp_tx.h> and reac_facts_pw.h the libreac
# headers; the floor is the libreac the daemon itself is built against.
Requires:       libreac-devel >= 1.14.1
Requires:       pkgconf-pkg-config

%description devel
The public facts headers of reac-pw, installed under %{_includedir}/reac-pw with reac-pw.pc:
reac_headamp_prop.h (the per-channel head-amp key prefix inside SPA_PROP_params) and the
headers it includes. A consumer that pins those facts reads them from here instead of from
a source checkout.

%prep
%autosetup -n %{name}-%{version}

%build
# Explicit meson (the host uses a pip-installed meson, not the dnf macros).
# %%set_build_flags exports the Fedora CFLAGS/LDFLAGS (incl. -g and the linker
# build-id) so the plain buildtype still yields a real debuginfo package.
# --wrap-mode=nofallback: no dependency is ever fetched; libreac resolves to the system
# libreac-devel (pkg-config) -- the RPM links
# libreac dynamically (runtime dep auto-generated from the libreac.so.1 soname).
%set_build_flags
meson setup _build --prefix=%{_prefix} --buildtype=plain --wrap-mode=nofallback
meson compile -C _build

%install
DESTDIR=%{buildroot} meson install -C _build
# THE RPM OWNS THE UNIT. It ships reac-pw.service, a USER unit that reads the layered
# ~/.config/reac-pw/ conf; a console that drives reac-pw drives this unit. No configuration
# in /etc/reac-pw: every fact reac_conf.h reads is per-user (%%h/.config/reac-pw/), by design
# (see reac-pw.env.example, and reac-pw.conf.example for the ONE override file). That
# directory holds only the list reac-pw-listener writes for the next boot.
install -D -m0644 packaging/reac-pw.service %{buildroot}%{_userunitdir}/reac-pw.service
install -D -m0644 packaging/90-reac-pw.preset %{buildroot}%{_userpresetdir}/90-reac-pw.preset
install -D -m0755 packaging/reac-pw-safe-enable.sh %{buildroot}%{_libexecdir}/reac-pw/reac-pw-safe-enable.sh
install -D -m0644 packaging/reac-pw.1 %{buildroot}%{_mandir}/man1/reac-pw.1
# THE REAC NIC IS NOT NETWORKMANAGER'S (2026-10-11). The daemon marks every interface it
# serves with a `reac-pw:` alias; this root service turns the marks into
# /etc/NetworkManager/conf.d/90-reac-pw.conf. Under %%{_prefix}/lib, not %%{_libexecdir},
# because the system unit names one path on every distribution this package builds for.
install -D -m0755 packaging/reac-pw-nm-unmanaged.sh %{buildroot}%{_prefix}/lib/reac-pw/reac-pw-nm-unmanaged
install -D -m0644 packaging/reac-pw-nm-unmanaged.service %{buildroot}%{_unitdir}/reac-pw-nm-unmanaged.service
install -D -m0644 packaging/90-reac-pw-nm-unmanaged.preset %{buildroot}%{_presetdir}/90-reac-pw-nm-unmanaged.preset
# A LISTENER PORT SENDS NOTHING AFTER A REBOOT OR A REPLUG EITHER: the root half of the
# kernel drop the daemon installs (the script's header).
install -D -m0755 packaging/reac-pw-listener.sh %{buildroot}%{_prefix}/lib/reac-pw/reac-pw-listener
# The interface-name check the two root scripts share, read from beside them.
install -D -m0644 packaging/reac-pw-ifname.sh %{buildroot}%{_prefix}/lib/reac-pw/reac-pw-ifname.sh
install -d -m0755 %{buildroot}%{_sysconfdir}/reac-pw
install -D -m0644 packaging/reac-pw-listener.service %{buildroot}%{_unitdir}/reac-pw-listener.service
install -D -m0644 packaging/90-reac-pw-listener.preset %{buildroot}%{_presetdir}/90-reac-pw-listener.preset
install -D -m0644 packaging/70-reac-pw-listener.rules %{buildroot}%{_udevrulesdir}/70-reac-pw-listener.rules
# THE HARDWARE LAUNCH'S CLOCK (reac-pw#98): a template, enabled per NIC by whoever owns the
# rig (`systemctl enable --now reac-pw-phc2sys@reac0`), never by a preset: only the operator
# knows whether ptp4l (AES67) owns that NIC's PHC instead.
install -D -m0644 packaging/reac-pw-phc2sys@.service %{buildroot}%{_unitdir}/reac-pw-phc2sys@.service
install -D -m0755 packaging/reac-pw-phc2sys-check.sh %{buildroot}%{_prefix}/lib/reac-pw/reac-pw-phc2sys-check

%check
# THE NAMESPACE TESTS RUN ONE AT A TIME. Each of them mints a veth pair, a nested network
# namespace and its own PipeWire; meson's default is one process per core, so a dozen of
# them raced for the builder's namespace and PipeWire startup budget and the losers timed
# out -- a flake that looked like the daemon and was the harness. Everything else still
# runs in parallel. tests/netns-tests-are-serial.sh keeps both halves of this honest.
meson test -C _build --no-suite netns --no-suite load
meson test -C _build --no-suite load --suite netns --num-processes 1

%files
%license LICENSE
%doc README.md
# THE EXPERT'S DISCOVERABLE PATH ("fix installation" — operator, 2026-09-17). A fixed
# install has no way to type a segment declaration or an override until these two
# examples are ON THE MACHINE — before this line they existed only in the source
# tarball, never in the RPM. reac-pw itself prints where to look for them (S_NO_OVERRIDES,
# main.c) the first time it runs with no ~/.config/reac-pw/reac-pw.conf.
%doc packaging/reac-pw.conf.example packaging/reac-pw.env.example
# File capabilities, applied by rpm itself (%%caps survives rpm -V / --restore;
# no setcap scriptlet needed):
#
#   cap_net_raw    raw 0x8819 capture/emit without root
#   cap_sys_nice   SCHED_FIFO for the cadence pacer
#   cap_net_admin  the VLAN sub-interfaces the daemon mints and marks -- AND, since
#                  1.0.7, the launch-time pacer, which needs it TWICE. SO_TXTIME is
#                  capability-gated in the kernel (measured: EPERM on both an
#                  AF_PACKET and a UDP socket from uid 0 holding NET_RAW and not
#                  NET_ADMIN), and the daemon installs its own ETF qdisc over
#                  rtnetlink on the device it binds, which is an RTM_NEWQDISC.
#                  Without it the ETF default falls back to the thread backend,
#                  loudly, and publishes reac.pace.backend-refusal -- the desk still
#                  carries audio, with a ~10x looser egress cadence.
#
# The unit's own comments getcap-guard on nothing (systemd cannot read file caps
# before exec), so it is the daemon's own preflight, and a console's
# deploy script, that refuse a start/restart without them. This stays a
# USER unit: a file capability is what the daemon needs, not root.
%caps(cap_net_raw,cap_net_admin,cap_sys_nice=ep) %{_bindir}/reac-pw
%{_userunitdir}/reac-pw.service
%{_userpresetdir}/90-reac-pw.preset
%{_mandir}/man1/reac-pw.1*
%dir %{_libexecdir}/reac-pw
%{_libexecdir}/reac-pw/reac-pw-safe-enable.sh
%dir %{_prefix}/lib/reac-pw
%{_prefix}/lib/reac-pw/reac-pw-nm-unmanaged
%{_unitdir}/reac-pw-nm-unmanaged.service
%{_prefix}/lib/reac-pw/reac-pw-listener
%{_prefix}/lib/reac-pw/reac-pw-ifname.sh
%{_unitdir}/reac-pw-listener.service
%{_presetdir}/90-reac-pw-listener.preset
%{_udevrulesdir}/70-reac-pw-listener.rules
%{_unitdir}/reac-pw-phc2sys@.service
%{_prefix}/lib/reac-pw/reac-pw-phc2sys-check
%{_presetdir}/90-reac-pw-nm-unmanaged.preset
# Generated at run time by reac-pw-listener; owned here for the same reason as the next.
%dir %{_sysconfdir}/reac-pw
%ghost %config(missingok,noreplace) %{_sysconfdir}/reac-pw/listeners
# Generated at run time by reac-pw-nm-unmanaged; owned here so removing the package
# removes it.
%ghost %config(missingok,noreplace) %{_sysconfdir}/NetworkManager/conf.d/90-reac-pw.conf

%files devel
%{_includedir}/reac-pw/reac_facts.h
%{_includedir}/reac-pw/reac_facts_pw.h
%{_includedir}/reac-pw/reac_facts_undef.h
%{_includedir}/reac-pw/reac_headamp_prop.h
%{_includedir}/reac-pw/reac_headamp_state.h
%{_datadir}/pkgconfig/reac-pw.pc

%pre
# An upgrade from a version without reac-pw-listener.service says so to %%post, which cannot
# tell it from one where the operator disabled the unit.
if [ $1 -gt 1 ] && [ ! -e %{_unitdir}/reac-pw-listener.service ]; then
    mkdir -p %{_localstatedir}/lib/rpm-state && : >%{_localstatedir}/lib/rpm-state/reac-pw-listener.new || :
fi

%post
# The root services are SYSTEM units: their preset enables them on a fresh install.
%systemd_post reac-pw-nm-unmanaged.service reac-pw-listener.service
# %%systemd_post applies a preset on a fresh install only, so a unit an upgrade brings gets
# its own here. %%posttrans starts it.
if [ -e %{_localstatedir}/lib/rpm-state/reac-pw-listener.new ]; then
    rm -f %{_localstatedir}/lib/rpm-state/reac-pw-listener.new
    systemctl --no-reload preset reac-pw-listener.service >/dev/null 2>&1 || :
fi
# NO %%systemd_user_post, SINCE 1.0.19. That macro expands to
# `systemd-update-helper install-user-units reac-pw.service`, which runs
# `systemctl --no-reload preset --global reac-pw.service` -- `--global`, not scoped to
# whichever user ran `dnf`. Measured 2026-09-18: `sudo dnf install reac-pw-1.0.18` ran
# %%post as root during the transaction, applied 90-reac-pw.preset's `enable
# reac-pw.service` GLOBALLY (a symlink under /etc/systemd/user/default.target.wants/,
# read by EVERY systemd --user instance on the host, present or future), and the very
# next `sudo` invocation that spawned root's own user manager started a SECOND reac-pw
# as root. It won the abstract segment-lock socket the console user's daemon needed,
# which logged "the segment is held: stop the holder" and every box vanished (links
# 206 -> 46) until the root instance was killed by hand.
# This package enables the unit for NOBODY, ever, from a scriptlet. The operator runs,
# once, as the console user (README.md, docs/install/services.md):
#   systemctl --user enable --now reac-pw

%posttrans
# THE SAFE AUTO-ENABLE (#104). %%post above enables the unit for nobody, because a
# scriptlet running as root cannot know who the console user is and `--global` reaches
# every user manager on the host. This does the one thing that is safe instead: when
# there is EXACTLY ONE real interactive login session (logind class `user`, not root),
# enable the unit for THAT user through their own manager --
#   systemctl --machine=<user>@.host --user enable --now reac-pw.service
# -- and in every other case (nobody logged in, several users, root only, linger only)
# touch nothing, leaving the manual step in README.md exactly as it was. It cannot
# enable a session that does not exist yet, which is what the 1.0.19 incident was.
# %%posttrans, not %%post: it runs once, after the whole transaction has settled.
# The decision lives in the helper so it is tested without an rpm transaction
# (tests/safe-enable-selects-one-user.sh); `|| :` because a helper never fails an install.
%{_libexecdir}/reac-pw/reac-pw-safe-enable.sh || :
# Start the two root services once they are enabled (a fresh install, or an upgrade
# that brings one); an upgrade restarts a running one from %%postun.
for u in reac-pw-listener reac-pw-nm-unmanaged; do
    if systemctl is-enabled --quiet $u.service 2>/dev/null; then
        systemctl start $u.service >/dev/null 2>&1 || :
    fi
done

%preun
%systemd_user_preun reac-pw.service
%systemd_preun reac-pw-nm-unmanaged.service reac-pw-listener.service
# On removal, take every Listener's drop off and hand every REAC interface back to
# NetworkManager before the scripts go.
if [ $1 -eq 0 ]; then
    %{_prefix}/lib/reac-pw/reac-pw-listener --remove || :
    %{_prefix}/lib/reac-pw/reac-pw-nm-unmanaged --remove || :
fi

%postun
%systemd_user_postun reac-pw.service
%systemd_postun_with_restart reac-pw-nm-unmanaged.service reac-pw-listener.service

%changelog
* Thu Dec 31 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.48-1
- With the card's launch-time queue, a stall of the machine of up to 1250 us sends the queued
  frames late instead of losing them; before, one over 300 us lost them. No latency is added
- Packaging: needs libreac 1.14.1 or later, to build and to run

* Mon Dec 28 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.47-1
- A network card that got its real name after reac-pw had begun to listen to it, and that the
  conf ignores, could send nothing any more, not even after reac-pw was stopped. The card is
  let go now, also after a crash (#196)
- The volume of a box output was applied twice: at half volume it came out at a quarter. It is
  applied once now (#197)
- The volume of a box output is no longer remembered. It starts at full level (unity) each
  time, so check your outputs after this update: they may be louder than before
- A preamp change that was lost on the way to the box was shown as set. It is sent again now,
  and shown as set once it has left, about 0.4 seconds after the change (#198)
- The capture and playback nodes are named after the box and no longer after the network card,
  so the name stays when the box moves to another port. Connections saved under the old names
  have to be made once more (#155)
- A box's node says which preamps the box has, in the property omx.caps (#167)
- Packaging: needs libreac 1.14.0 or later, to build and to run

* Wed Dec 23 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.46-1
- The 48 V, pad and gain a client sets are kept over a restart, for the box they were set on.
- A box plugged in after another no longer gets the 48 V of the first (FreeREAC/libreac#117).
- A box heard while the master still probes is no refusal (FreeREAC/libreac#120).
- When the system clock is set back the launch queue is renewed, so the master is not silent
  until the clock has caught up (FreeREAC/libreac#127).
- A master whose port is kept silent sends nothing, also while the clock is set back
  (FreeREAC/libreac#127).
- The sink steers by the ring it fills, and what the slave role sends is two graph cycles old at
  the most (FreeREAC/libreac#127).
- A port that stood aside for a desk stays aside when the desk enrols a stagebox
  (FreeREAC/libreac#129).
- A port that is down no longer keeps a thread busy (#178).
- Packaging: libreac is floored at 1.13.0, at build and at run time.

* Sat Nov 21 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.45-1
- The hardware launch where the NIC can take it, held for the daemon's life; the health line names what launches the frames (FreeREAC/reac-pw#102, FreeREAC/reac-pw#139).
- reac-pw-phc2sys@.service, the hardware launch's clock (FreeREAC/reac-pw#139).
- A bridge, veth or tun is not a REAC segment: a physical NIC or a VLAN on one (FreeREAC/reac-pw#101, FreeREAC/reac-pw#140).
- Packaging: libreac is floored at 1.12.3, whose soname is 1 for good (libreac.so.1), at build and at run time.

* Tue Nov 17 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.44-1
- New reac-pw-devel package (Debian: reac-pw-dev) with the facts headers consumers pin (#108, #110).
- Packaging declares floors only on libreac: no consumer ceiling (#111).
- The source node's follower rate is clamped at the sink's ppm bound, and clamps are counted (#114).
- The sink and source process callbacks check the stream buffer before reading it, an out-of-bounds fix (#116).
- The trunk's declared VLANs are minted cold and knocked on (#99, #100).
- reac-pw's own unit tests for main.c, the sink and the capture node, and the script-audit cuts (#117).
- reac_ifscan's test fails by name, not SIGSEGV, on a host without the NICs it makes up (#124).
- A threat model; fuzz checks proven; the shared workflows, commit checker and channel from Open-Mixer (#88, #89, #90, #94, #96).

* Fri Nov 06 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.43-1
- Built against libreac 1.11 (libreac.so.7, libreac7): libreac, libreac-transport and
  libreac-tests are declared >= 1.11.0 < 1.12 (libreac-tests keeps its 1.7.3 floor).
- libreac 1.11's peer binding: test_reac_master asserts that a second MAC's JOIN, BYE or
  heartbeat moves nothing while a box is established, and that a box swap works once the
  old box drains to PROBING; test_reac_hunt asserts that one frame decides no role and
  feeds its desk and box-on-M fixtures as streams.
- Slave side: the receive gate locks to the desk we slave to (#7), from the hunt's MAC at
  open and from the learned master MAC once it has held (src/reac_rx_bind.c).

* Wed Oct 28 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.42-1
- ONE HOME (libreac's 2026-09-29-shared-code-has-one-home, #20 #21 #69): <reac/reac_code.h> is
  the one refusal/status token list (src/reac_code.h is gone; the daemon's share of it is named
  by enumerator in tests/reac-code-daemon-tokens.txt and every one must be emitted), and
  libreac-transport's reac_etf_qdisc_stats_read is the one RTM_GETQDISC counter read
  (src/reac_qdisc.c's copy is gone; the health line, the wire probe and the unit test read
  through libreac's door). The conformance test refuses a code list, a reac_cfg.h value spelled
  as a literal, a PACKET_AUXDATA read or an RTM_GETQDISC request in src/, each against a planted
  copy. fuzz_qdisc keeps the catch-up budget only; libreac 1.10.0 fuzzes the one reader. Floors
  move to libreac 1.10.0 (< 1.11).

* Tue Oct 27 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.41-1
- The knock has one content (#61): the control frames of one hunting cycle, never the stream.
  The `escalate` and `stream` plans and the `knock =` key are removed; a `knock =` line in the
  conf is refused by name with the reason. No wire is streamed at before a box answered on it,
  in any case: a plan that sent one cycle of the stream onto an unheard wire was a flood by
  configuration (45 199 untagged frames in 95 s onto a switch's native VLAN, 2026-10-27).
  The host's NIC keeps being refused the PHY edge; the knock on it is the same as anywhere.
  The wire model's arms A, B2 and H hold every wire to zero FILLER in ten silent minutes.

* Tue Oct 27 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.40-1
- A box that answers the knock is granted on that answer (#58). 1.0.39 lost every real box on a
  bare NIC: the master started only three seconds after the box spoke (the hunt's slow-desk window
  ran on top of the knock's answer) and then held the box's JOIN for a second push of the scene the
  knock had already delivered, granting 0.7 s later; a knocked S-4000S holds 2 s, an S-1608 5 s, and
  the S-1608 left 1.2 s after ESTABLISHED on every cycle. Now the knock's answer is the master's cue
  (the wire was proven masterless before the knock) and the master starts credited with the knock's
  transfer, so the carried JOIN takes the edge as it is ingested. Measured on both boxes: enrolled
  within a second of the answer, streaming for the whole take.
- The default knock plan is `control`; `escalate` is opt-in (docs/KNOCK.md). Both box families on
  the rig answered a control knock within a second, on a bare NIC and on a VLAN (75 answers over the
  day's takes, 65 of them to knock 1, none to a stream knock). The escalate plan's stream knock
  streamed a trunk parent before its first tagged frame had named it a trunk: 45 199
  untagged REAC frames in 95 s onto the switch's native VLAN, waking nothing.

* Tue Oct 27 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.39-1
- A NIC the host uses is never bounced and never streamed at (#46): a wire carrying an address wider
  than link scope, a VLAN, macvlan or ipvlan child stacked on it, a bridge or bond it is enslaved to,
  or a default route out of it is the host's (reac_link_owner: three rtnetlink dumps, unprivileged, at
  most once a second per wire; an unreadable wire counts as the host's). A master on such a NIC
  refuses HOST_NIC instead of cycling the link, and the knock sends its stream rungs there as control
  knocks. The trade: a box that answers only the stream, straight on such a NIC, is not found there;
  through its own VLAN sub-interface it is a bare wire and is knocked on in full.

* Tue Oct 27 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.38-1
- libreac, libreac-transport and libreac-tests 1.9 are in range: the ceiling is the next minor (< 1.10).
  1.0.37 pinned them below 1.9, so a channel carrying libreac 1.9.0 could not install it. The floor is
  unchanged.

* Mon Oct 26 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.37-1
- A silent wire is knocked on instead of driven: a master stays off a wire where no box has been
  heard, knocks with a backed-off plan (two control knocks, then one hunting cycle, at most three)
  and streams only on the box that answered (#40, #31, #39). Until now the autodetection took a
  silent wire as its own and drove it at the stream rate for as long as it ran. Two limits remain
  on a NIC the host shares: the third knock is still one full cycle at the stream rate, and the
  wake ladder still cycles the link when nothing answers.

* Mon Oct 26 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.36-1
- libreac, libreac-transport and libreac-tests 1.8 are in range: the ceiling is the next minor (< 1.9).
  1.0.35 pinned them below 1.8, so a channel carrying libreac 1.8.0 could not install it.

* Wed Oct 14 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.35-1
- libreac, libreac-transport and libreac-tests are declared once, in the package, with a floor and a
  ceiling (the next minor). The build and the tests take them from the FreeMixer channel instead of
  cloning libreac or falling back to a bundled copy.

* Sun Oct 11 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.34-1
- NetworkManager no longer touches the network interfaces reac-pw serves. A new
  system service, reac-pw-nm-unmanaged, enabled on install, lists them in
  /etc/NetworkManager/conf.d/90-reac-pw.conf and keeps them up with IPv6 off.
  Before, every time reac-pw bounced the link to wake a box, NetworkManager
  re-added its addresses and a browser on the same machine dropped all its
  connections, the console's included.
- reac-pw marks each interface it serves with the alias reac-pw:served and
  removes the mark when it exits cleanly.

* Thu Oct 08 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.33-1
- A stagebox with no outputs, like a 40 in / 0 out S-4000S, no longer leaves a
  stereo output on the graph. A build that asked for its playback node at zero
  channels got a two-channel sink named reac-playback and described as "REAC
  segment door (no box recognized yet)"; a zero width now means no playback
  node at all, for a box found on the wire and for one pinned with --box
  alike.
- For such a box, reac-capture carries everything reac-playback carries for a
  box with outputs: the segment's master state, rate, role, discovery, health
  and head-amp properties, and it takes the reac.cfg.rate, reac.cfg.role and
  reac.headamp writes. When a box with outputs gets its playback node back
  after a failed start, reac-capture stops being the door.

* Thu Oct 08 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.32-1
- reac-pw is now installed from the FreeMixer package channel: signed RPMs for
  Fedora 44 (x86_64, aarch64) and DEBs for Debian bookworm and trixie,
  including Raspberry Pi OS (amd64, arm64). Add the channel once, then install
  or update with dnf or apt. The daemon itself does not change.
- The Debian package installs the same user service as the RPM, gives the
  daemon the file capabilities it needs to run without root, and starts the
  service for the user who is logged in when exactly one user is. With nobody
  or several users logged in it changes nothing, and the one command to run is
  `systemctl --user enable --now reac-pw`.
- reac-pw has a manual page, `man reac-pw`.
- Needs libreac and libreac-transport 1.7.0 or later, from the same channel.

* Wed Oct 07 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.31-1
- 1.0.30 was tagged but never published: its source tarball lacked
  BUILDING.md, so the package's own checks failed while it was being built.
  1.0.31 is the same code with the tarball fixed, and it carries everything
  listed under 1.0.30.

* Wed Oct 07 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.30-1
- Every stagebox is now described by what it says on the wire. Its capture and
  playback channels follow the inputs and outputs it declares, its name comes
  from its own identity (S-1608, S-0808, S-4000S-3208, S-4000S-1624 ...), and
  its firmware and hardware block are shown beside it. A box that declares no
  outputs, like a 40 in / 0 out S-4000S, gets no playback node.
- The box's name is published as reac.box-name, next to reac.box-model.
- A box whose family has never been seen is named by its channel counts
  (REAC-0816) and the log asks for a capture of it.
- The built-in model list is no longer used for a connected box. If it
  disagrees with the box, the box wins and the log says "catalogue defect".
- An S-0808 now shows its firmware and hardware block: its identity is asked
  for again after it joins, and its name, sent in two pieces, is read.
- A stagebox in master mode is listened to again on libreac 1.6 and later.
- Needs libreac 1.7.0.

* Tue Oct 06 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.28-1
- The source tarball carries the protocol's numbers (facts/) and NOTICE.
  1.0.27's tarball had neither and its package build stopped, so 1.0.27 was
  tagged and never packaged; 1.0.28 is 1.0.27's code.

* Tue Oct 06 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.27-1
- A box that no model row matches gets nodes sized from its declaration: the
  capture node takes the declared inputs, the playback node the declared
  outputs, and the box is named S-4000S-<in><out> unless a Roland row has the
  same widths. A box that declares no outputs (40 in / 0 out) gets no playback
  node.
- A box with no playback node carries its identity on the capture node:
  firmware, REAC version, hardware block and MAC are stamped on both nodes,
  and a capture node rebuilt after a configuration change is stamped at once
  instead of staying blank.
- Built against libreac 1.5.1, which grants a box up to 40 channels wide.

* Thu Sep 24 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.26-1
- A playback node that fails alone no longer tears down a healthy capture
  node. Recovery judges each side of the pair, and each rebuild line names its
  own node and reason.
- The pacer's fallback from the ETF qdisc says what happened: it reports a
  qdisc as removed only when this daemon installed it, and a failed removal is
  retried at exit.
- The log line about too many VLANs says the extra segments are not served.

* Wed Sep 23 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.25-1
- A node whose PipeWire server died is no longer taken for one still on the
  graph. After a PipeWire restart the pair is rebuilt, where before a box
  could stay established with no node for the better part of an hour.
- The daemon no longer restarts a wire it is not sending on, and says once per
  change why it holds.
- A declared VLAN is created only after its tag is heard on the trunk; the
  declaration pins the role.

* Tue Sep 22 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.24-1
- A VLAN heard from any tagged frame is a segment: a trunk's cold VLANs appear
  from the switch's own traffic instead of having to be declared, and the
  journal says "REAC heard on this vid" when the frame arrives. Needs libreac
  and libreac-transport 1.5.0.
- A wire carrying 2000 frames a second is no longer taken for silent while a
  segment is being served, which made the daemon take the master role and
  yield it back.

* Thu Sep 17 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.19-1
- Installing reac-pw no longer enables the service for every user of the
  machine. A second daemon, started under root's user manager by `sudo dnf
  install`, had won the segment lock and locked the console user out. The
  package now only removes any such leftover from an older install; you enable
  the service once, as the console user, with `systemctl --user enable --now
  reac-pw`.
- The daemon refuses to start as root.
- When the segment is already held, the refusal names the holder's process and
  user where the system allows it.

* Fri Sep 11 2026 Pau Aliagas <linuxnow@gmail.com> - 1.0.0-1
- The PipeWire-native REAC endpoint on libreac and libreac-transport 1.0.0:
  trunk VLAN segments, master and slave at 44.1, 48 and 96 kHz, and head-amp
  control on the wire.
