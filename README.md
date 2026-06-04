# freeWTP + In-Kernel CAPWAP Datapath (`wtpdp_km`)

A complete, self-contained CAPWAP **WTP (access-point side)** for Qualcomm
qca-wifi / NSS access points, with an **in-kernel Local-MAC data plane**.

This single repo contains everything needed to build and deploy the kernel
datapath:

```
freewtp-kernel-datapath/
├── freewtp/        freeWTP — the CAPWAP CONTROL plane (Discovery/Join/Configure/Run)
│                   built with --enable-kernel-datapath; backend = src/kmod_km.c
├── wtpdp-km/       the DATA plane — wtpdp_km kernel module (this is the core deliverable)
│                   └── DEPLOYMENT.md  ← full architecture + deployment guide (READ THIS)
└── ac-internet-setup.sh   AC-side DHCP/NAT helper for tunnelled clients
```

## What it is

freeWTP runs the CAPWAP control plane (UDP/5246). The **`wtpdp_km` kernel
module** is the data plane (UDP/5247): it taps client 802.3 frames on the Wi-Fi
VAP, wraps them in CAPWAP, and tunnels them to the AC entirely in the kernel —
replacing the userspace `wtp-dp` daemon. See `wtpdp-km/DEPLOYMENT.md` for the
architecture diagram and full details.

```
client ─Wi-Fi→ ath0 ─ptype tap→ wtpdp_km ─CAPWAP/UDP→ AC      (uplink, in kernel)
client ←Wi-Fi─ ath0 ←inject──── wtpdp_km ←CAPWAP/UDP─ AC      (downlink, in kernel)
                  ▲ genl
              freeWTP (control plane, UDP/5246) ───────────→ AC
```

## ⚠️ The one rule that matters most

**Build the kernel module against the AP's *exact* kernel `.config`**
(`/proc/config.gz`). A matching vermagic is NOT enough — options like
`CONFIG_NET_CLS_ACT` change `struct net_device`'s layout and a mismatch makes the
module crash the AP on load. Full steps in `wtpdp-km/DEPLOYMENT.md` §5.

## Quick start

```bash
# 1) Build freeWTP with the kernel datapath backend (autotools or your OpenWrt feed):
cd freewtp && ./autogen.sh && ./configure --enable-kernel-datapath && make
#    -> produces the `wtp` binary (data backend = kmod_km.c, talks to wtpdp_km via genl)

# 2) Build the kernel module against the AP's kernel (see wtpdp-km/DEPLOYMENT.md §5):
make -C "$KDIR" M="$PWD/wtpdp-km" ARCH=arm CROSS_COMPILE=arm-openwrt-linux- modules
#    -> produces wtpdp-km/wtpdp_km.ko

# 3) Deploy on the AP:
/etc/init.d/wtp stop; /etc/init.d/wtp-dp stop      # stop any other datapath
brctl delif br-lan ath0                            # VAP standalone (Local-MAC)
insmod wtpdp_km.ko
WTPDP_IFNAME=ath0 wtp -c /etc/capwap/wtp.conf      # freeWTP, kernel backend

# 4) On the AC, give clients internet:
sudo TAPS=auto ./ac-internet-setup.sh
```

Verify: `lsmod | grep wtpdp_km`, `logread | grep "to RUN"`, and `wtp-dp` is NOT
running. Full verification + troubleshooting in `wtpdp-km/DEPLOYMENT.md`.

## Status / scope

* Local-MAC (802.3), IPv4 tunnel, DTLS off on the data channel.
* Measured ~82 Mbit/s at ~15 % CPU on IPQ8074 — datapath has large headroom;
  real-world throughput is usually limited by the AP↔AC path/RTT, not this code.
* CGNAT between AP and AC can intermittently split the control/data flows; use a
  regional AC or WireGuard for guaranteed stability (see DEPLOYMENT.md §9).
