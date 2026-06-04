# wtpdp_km — In-Kernel CAPWAP Local-MAC Datapath: Architecture & Deployment Guide

This document explains **what `wtpdp_km` is, how it works, how to build it
correctly, and how to deploy it** on a Qualcomm qca-wifi (NSS) access point so a
deployment team can roll it out with confidence.

> TL;DR: `wtpdp_km` is a kernel module that moves Wi-Fi client traffic into a
> CAPWAP tunnel **inside the kernel**, replacing the userspace `wtp-dp` daemon.
> It is driven by freeWTP over generic netlink. The single most important build
> rule: **compile it against the AP's *exact* kernel `.config`** (see §5).

---

## 1. What this is and when to use it

freeWTP (the WTP / "AP" side of CAPWAP, RFC 5415) handles the **control plane**
(Discovery → Join → Configure → Data-Check → Run on UDP/5246) but delegates the
**data plane** (moving client 802.3 frames in/out of the CAPWAP tunnel on
UDP/5247) to a pluggable backend. There are three backends:

| Backend (freeWTP `src/`) | Data plane | Runs as |
|---|---|---|
| `kmod.c` | mac80211 in-kernel | needs a mac80211 patch (not qca-wifi) |
| `kmod_extdp.c` | **userspace `wtp-dp` daemon** (AF_PACKET) | a process |
| **`kmod_km.c`** | **`wtpdp_km` kernel module** (this) | a kernel module |

Use **`wtpdp_km`** (the kernel datapath) on **qca-wifi / NSS** APs when you want
the data plane in the kernel (lower per-packet overhead than the userspace
`wtp-dp` daemon) **without** needing NSS-CAPWAP firmware offload or a mac80211
port.

It is **Local-MAC**: the AP bridges client **802.3** frames to the AC; the AC
terminates the clients' L2/L3 (DHCP, routing, NAT).

---

## 2. Architecture

```
            ┌──────────────────────────  ACCESS POINT (qca-wifi / NSS)  ──────────────────────────┐
            │                                                                                      │
  Wi-Fi     │   ath0 (VAP)            wtpdp_km.ko (kernel)                  WAN (eth/br-lan)        │
  client ──▶│  802.3 frame  ──ptype tap──▶  uplink: CAPWAP-encap  ──udp_tunnel_xmit──▶  UDP/5247 ──┼──▶ AC
            │                 (dev_add_pack    (tasklet)                                            │
            │                  ETH_P_ALL)                                                           │
            │                                                                                      │
  Wi-Fi     │   ath0 (VAP)  ◀──dev_queue_xmit──  downlink: CAPWAP-decap ◀──encap_rcv──  UDP/5247 ◀──┼──◀ AC
  client ◀──│  802.3 frame      (inject)         (+reassembly)                                      │
            │                                                                                      │
            │        ▲ genl (CREATE / KEEPALIVE / RESET / ADD_STATION)                             │
            │        │                                                                              │
            │   freeWTP (wtp-km, kmod_km.c backend)  ──control plane──  UDP/5246  ─────────────────┼──▶ AC
            └──────────────────────────────────────────────────────────────────────────────────────┘
```

### Components

* **`wtpdp_km.ko`** — the data plane. Three source areas:
  * `tunnel.c` — uplink (ptype tap → encap), downlink (encap_rcv → decap →
    inject), the UDP tunnel socket, the data keepalive, fragmentation/reassembly.
  * `genl.c` — generic-netlink control surface (the `wtp_kmod_*` commands).
  * `main.c` — module init/exit. `capwap.c` / `frag.c` — wire-format + reassembly.
* **freeWTP** (`wtp-km` binary, built with `--enable-kernel-datapath`) — the
  control plane. `src/kmod_km.c` is the backend that talks to `wtpdp_km` over
  genl (family `wtpdp`). **No `wtp-dp` daemon runs.**

### How the pieces connect at runtime

1. freeWTP starts, opens a genl socket to the `wtpdp` family, sends **HELLO**
   (with `WTPDP_IFNAME=ath0`). The module attaches its **ptype tap** to `ath0`.
2. freeWTP runs Discovery/Join/Configure with the AC on UDP/5246.
3. On reaching Data-Check, freeWTP sends **CREATE** with the AC's data address,
   the 16-byte CAPWAP Session-ID, and the tunnel MTU. The module:
   * opens a kernel UDP socket bound to an **ephemeral** source port,
   * installs an `encap_rcv` handler on it (so AC → module packets are demuxed),
   * sends the first **data keepalive** (carrying the Session-ID) to bind the
     data channel, and arms a 25-s keepalive timer.
4. Session reaches **RUN**. Client data now flows through the kernel:
   * **Uplink:** client frame on `ath0` → ptype tap copies it → a tasklet
     prepends the 8-byte CAPWAP data header, fragments to the tunnel MTU if
     needed, and `udp_tunnel_xmit`s it to the AC.
   * **Downlink:** AC packet on the data socket → `encap_rcv` → strip CAPWAP
     (reassemble fragments) → `dev_queue_xmit` the 802.3 frame onto `ath0`.

---

## 3. Why a *ptype tap* (and not an rx_handler)

The module captures uplink frames with `dev_add_pack(ETH_P_ALL, dev=ath0)` — the
**same kernel hook AF_PACKET uses**, which is proven to work on qca-wifi/NSS
VAPs. A netdev `rx_handler` was tried first and **crashes** the NSS receive path,
so it is **not** used. The ptype tap is passive (gets a copy, never consumes the
driver's skb), which is why it is safe.

---

## 4. Prerequisites

* AP: Qualcomm qca-wifi + NSS (e.g. IPQ807x/IPQ6018), OpenWrt/QSDK kernel 5.4.x.
* A QSDK build tree matching the AP firmware (to cross-compile the module).
* freeWTP built with `--enable-kernel-datapath` (produces the `wtp` binary whose
  data backend is `kmod_km.c`).
* The AC: a CAPWAP controller that speaks Local-MAC 802.3 (e.g. Travelping
  `capwap` + `capwap-dp`), reachable on UDP 5246/5247.

---

## 5. Building the module  ⚠️ READ THIS

**The module MUST be compiled against the AP's exact running kernel `.config`.**
A matching *vermagic* string is **not** sufficient — kernel options such as
`CONFIG_NET_CLS_ACT` change the layout of `struct net_device`, and a mismatch
makes `dev_hold()` dereference a garbage pointer → instant kernel oops/reboot the
moment the VAP is attached. This cost us ~26 reboots to diagnose; do not skip it.

### 5.1 Get the AP's real config

```bash
# On the AP:
cat /proc/config.gz > /tmp/ap-config.gz      # then copy it to the build host
```

### 5.2 Point the kernel build tree at that config

```bash
# In the QSDK kernel build dir (KDIR), e.g.
KDIR=.../build_dir/target-arm_cortex-a7+neon-vfpv4_musl_eabi/linux-ipq807x_ipq807x_32/linux-5.4.213
zcat /tmp/ap-config.gz > "$KDIR/.config"
make -C "$KDIR" ARCH=arm CROSS_COMPILE=arm-openwrt-linux- olddefconfig      # regenerates autoconf.h
make -C "$KDIR" ARCH=arm CROSS_COMPILE=arm-openwrt-linux- modules_prepare   # needs `bc`
```

> If `modules_prepare` fails on `bc not found` and `CONFIG_HZ` is unchanged, you
> can `touch "$KDIR/include/generated/timeconst.h"` to skip that one step.

### 5.3 Build the module

```bash
export STAGING_DIR=.../staging_dir/toolchain-arm_cortex-a7+neon-vfpv4_gcc-7.5.0_musl_eabi
export PATH=$STAGING_DIR/bin:$PATH
# run from the repo root; the module sources live in wtpdp-km/
make -C "$KDIR" M="$(pwd)/wtpdp-km" ARCH=arm CROSS_COMPILE=arm-openwrt-linux- modules
arm-openwrt-linux-muslgnueabi-strip --strip-debug wtpdp-km/wtpdp_km.ko   # optional: shrink for deploy
```

Sanity check the layout is right (offset will differ if config still mismatches):

```bash
arm-openwrt-linux-muslgnueabi-objdump -d wtpdp-km/wtpdp_km.ko | grep -A2 '<wtpdp_vap_attach>'
# the dev_hold load (ldr r3,[r5,#NNN]) must match the running kernel's net_device
```

Artifact: **`wtpdp-km/wtpdp_km.ko`**.

---

## 6. Deploying on the AP

```bash
# 1. Stop the userspace datapath if it's running (mutually exclusive with this).
/etc/init.d/wtp stop;  /etc/init.d/wtp-dp stop

# 2. Take the VAP out of the LAN bridge so client frames only go to the tunnel
#    (Local-MAC: the AC owns the clients' L2/L3, not the local bridge).
brctl delif br-lan ath0 2>/dev/null

# 3. Load the kernel module (the correctly-built .ko).
insmod /root/wtpdp_km.ko        # dmesg: "wtpdp_km: loaded (genl family 'wtpdp', keepalive 25s)"

# 4. Start freeWTP with the kernel backend, telling it which VAP to capture.
WTPDP_IFNAME=ath0 /usr/bin/wtp -c /etc/capwap/wtp.conf
```

`wtp.conf` points freeWTP at the AC (control address) and carries the usual WTP
settings. The data-channel MTU defaults to 1400 in the module
(`WTPDP_KM_DEFAULT_MTU`).

To make it permanent, wrap steps 2–4 in the WTP init script (and make sure the
userspace `wtp-dp` init is disabled).

---

## 7. AC-side setup (give clients internet)

On the AC, `ac-internet-setup.sh` (in this repo) configures DHCP + NAT on the
capwap-dp tap(s) so tunnelled clients get addresses and internet:

```bash
sudo TAPS=auto ./ac-internet-setup.sh        # discovers tapN, NATs them out
sudo ./ac-internet-setup.sh down             # reverse it
```

It sets the client MTU to `WTP_MTU - 54` (1346 for the default 1400 tunnel) so
the WTP never has to fragment a client frame, and supports multiple APs/taps.

---

## 8. Verifying it works

```bash
# Module loaded and capturing on the VAP:
lsmod | grep wtpdp_km
dmesg | grep -E "wtpdp_km: (loaded|capturing on VAP|session up)"

# freeWTP reached RUN:
logread | grep capwap | grep -E "to RUN|Data channel connected|Keep-Alive"

# Datapath actually moving data (with a client connected):
PORT=$(dmesg | grep "data sock bound" | tail -1 | grep -oE ':[0-9]+ ' | tr -dc 0-9)
tcpdump -nni any "udp and host <AC_IP> and port $PORT"   # see 1300-byte data frames both ways

# Confirm the userspace daemon is NOT running:
pidof wtp-dp && echo "ERROR: stop wtp-dp" || echo "good (kernel datapath)"
```

Expected healthy state: `wtpdp_km` loaded, `wtp` running, `wtp-dp` **not**
running, session in RUN, bidirectional 1300-byte UDP frames on the data port.

---

## 9. Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| **AP reboots the instant the VAP attaches** / oops `PC at wtpdp_vap_attach` | module built against a **different kernel `.config`** than the AP runs → `net_device` layout mismatch in `dev_hold()` | Rebuild against the AP's `/proc/config.gz` (§5). |
| Session reaches RUN then tears down ~30–70 s later; AC log shows **"CAPWAP data from unknown WTP \<ip\>:port"** with control and data on **different public IPs** | **Carrier CGNAT** maps the control (5246) and data (5247) flows to different public IPs, so the AC can't correlate them | Put the AC where it isn't behind carrier NAT, or run **WireGuard AP↔AC** and point freeWTP at the WG IP. Intermittent by nature. |
| `kern.crit: protocol 0800 is buggy, dev ath0` flooding | (already fixed in this code) injected downlink skb missing a network header | Ensure you're on this version (`skb_set_network_header` in `decap_inject`). |
| Data keepalive never reaches the AC | wrong source port / TTL | Already handled: ephemeral source port + `IPDEFTTL`. Confirm with tcpdump on the data port. |
| Need a kernel oops trace but the AP reboots before you can read it (no serial/netconsole/pstore) | `panic_on_oops=1` turns the oops into a reboot | `echo 0 > /proc/sys/kernel/panic_on_oops` — the oops then stays in `dmesg`; restore to `1` after. |

---

## 10. Performance & tuning

* **The datapath is not the bottleneck for typical links.** Measured on a live
  IPQ8074: **82 Mbit/s at ~15 % CPU** (one of four A53 cores barely used) — i.e.
  ~5–6× headroom, capable of several hundred Mbit/s.
* If your throughput looks low, it is almost always the **path/RTT** (e.g. a
  far-away AC over a high-latency link), not this code. TCP throughput ≈
  window ÷ RTT. Fix the path (closer AC), use more parallel streams to measure
  true capacity (`iperf3 -P 16`), or reduce RTT with a regional AC.
* **MTU:** keep the AC-side client MTU at `WTP_MTU - 54` to avoid tunnel
  fragmentation (the included AC script does this).
* **Line-rate roadmap (only if you approach line rate):** single-copy uplink,
  UDP-csum offload, GRO-in/GSO-out, or — for true hardware line rate — the
  NSS-CAPWAP offload (separate effort, firmware-gated).

---

## 11. Known limitations

* IPv4 tunnel only (IPv6 peer = TODO).
* DTLS off (control plane DTLS handled by freeWTP; data channel unencrypted).
* One VAP per module instance (`WTPDP_IFNAME`).
* Local-MAC only (802.3); not Split-MAC / native 802.11.
* CGNAT between AP and AC is a network-environment issue, not solvable in the
  module (see §9 / WireGuard).

---

## 12. Repo layout (unified `freewtp-kernel-datapath` repo)

```
freewtp-kernel-datapath/
├── freewtp/              ← freeWTP CONTROL plane (build with --enable-kernel-datapath)
│   └── src/kmod_km.c     ← freeWTP's kernel-datapath backend (talks to wtpdp_km via genl)
│       (freewtp/kmod/ is freeWTP's own mac80211 module — NOT used by this datapath)
├── wtpdp-km/             ← the kernel module (this DATA plane)
│   ├── main.c            module init/exit
│   ├── genl.c            generic-netlink control plane
│   ├── tunnel.c          uplink/downlink/keepalive/socket  ← the datapath
│   ├── capwap.c/.h       CAPWAP wire format
│   ├── frag.c/.h         downlink reassembly
│   ├── wtpdp_km.h        internal types
│   ├── wtpdp_km_genl.h   genl contract (shared with freeWTP)
│   ├── Makefile
│   ├── README.md
│   └── DEPLOYMENT.md     ← this file
└── ac-internet-setup.sh  ← AC-side DHCP/NAT helper
```
```
