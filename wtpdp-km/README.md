# wtpdp_km — in-kernel CAPWAP Local-MAC WTP data plane

The kernel-module form of `wtp-dp`. Same job and **same on-wire CAPWAP bytes**
as the userspace `wtp-dp` (so it stays compatible with the Travelping
`capwap-dp` AC), but the datapath runs **in the kernel** for ~2–4× the
throughput: no per-packet userspace copy/syscall/context-switch.

- **Uplink:** a `netdev_rx_handler` on the VAP (e.g. `ath0`) grabs each client
  802.3 frame in softirq, prepends the CAPWAP data header, fragments to the
  tunnel MTU, and `udp_tunnel_xmit_skb`s it to the AC — then returns
  `RX_HANDLER_CONSUMED` (no local bridging; no AF_PACKET copy).
- **Downlink:** a UDP-tunnel `encap_rcv` decaps CAPWAP, reassembles, strips the
  header, and `dev_queue_xmit`s the 802.3 frame onto the VAP (qca-wifi TX).
- **Keepalive:** a kernel timer emits the CAPWAP data keepalive every 25 s
  (same wire format as wtp-dp), and relays AC keepalives back to freeWTP.
- **Control:** generic-netlink family `wtpdp` — freeWTP drives CREATE / RESET /
  KEEPALIVE / ADD_STATION / DEL_STATION and subscribes to the `events`
  multicast group for `EV_KEEPALIVE`.

Why a kmod and not the mac80211 patch: this taps **802.3 at the netdev**, not
802.11 inside mac80211, so it needs **no mac80211 patch** and **no NSS**. It
works wherever the userspace wtp-dp's AF_PACKET capture works (same
`__netif_receive_skb_core` tap point) — keep the VAP out of `br-lan`.

## Files
| File | Role |
|---|---|
| `capwap.{c,h}` | CAPWAP data header/keepalive builders (verbatim byte port of `../src/capwap.*`) |
| `frag.{c,h}` | downlink reassembly (port of `../src/frag.*`) |
| `tunnel.c` | datapath: rx_handler, encap_rcv, keepalive, session lifecycle |
| `genl.c` | generic-netlink control plane |
| `main.c` | module init/exit |
| `wtpdp_km.h` | shared context |
| `wtpdp_km_genl.h` | **shared** genl contract (also used by the freeWTP backend) |

## Build
Host (for syntax/sanity against your running kernel):
```sh
cd wtp-dp/kmod && make
```
Cross against the QSDK kernel (from the OpenWrt build tree):
```sh
make KDIR=<staging_dir>/.../linux-5.4.x ARCH=arm CROSS_COMPILE=arm-openwrt-linux-
```
For QSDK, wrap this in an OpenWrt kmod package (mirror `../openwrt/`):
`define KernelPackage/wtpdp-km` … `FILES:=$(PKG_BUILD_DIR)/wtpdp_km.ko`.

## Run (manual smoke test, no freeWTP)
```sh
insmod wtpdp_km.ko
# drive it from userspace with libnl/`genl` once a control tool exists, or via
# freeWTP's genl backend. The session is created with: peer sockaddr (AC data
# 5247), 16-byte session-id, mtu, flags, rid, and the VAP ifname/ifindex.
dmesg | grep wtpdp_km        # "session up -> <AC>:5247 ..."
```

## freeWTP integration (next step — not in this dir)
Add `freewtp/src/kmod_km.c`: a third `wtp_kmod_*` backend (alongside `kmod.c`
and `kmod_extdp.c`) that speaks this genl family via libnl (freeWTP already
links libnl for the original `kmod.c`). Map:
`wtp_kmod_create → WTPDP_CMD_CREATE`, `resetsession → RESET`,
`send_keepalive → KEEPALIVE`, `add/del_station → ADD/DEL_STATION`, and the
`EV_KEEPALIVE` multicast → `wtp_recv_data_keepalive()`. Select it with a new
`--enable-kernel-datapath` (compiled instead of `kmod.c`/`kmod_extdp.c`).
`wtpdp_km_genl.h` is the shared contract — keep a copy in `freewtp/src/`.

## FIRST-CUT caveats — verify when building against QSDK 5.4
1. **IPv4 only.** IPv6 peer returns `-EAFNOSUPPORT` (`tunnel.c` / `genl.c`).
2. **`encap_rcv` UDP pull:** assumes `skb->data` is at the UDP header on entry
   (l2tp/vxlan convention) and `__skb_pull`s it. Confirm on the target kernel.
3. **genl API:** uses family-level `.policy`/`.maxattr` (pre-5.9 / 5.4 style).
   On ≥5.9 move them per-op.
4. **Per-packet route lookup** in `wtpdp_xmit` — correct but a `dst_cache`
   (vxlan-style) is the obvious optimisation. GRO-in + GSO-out + WAN-NIC csum
   offload are the levers toward line rate.
5. **rx_handler frame reconstruction:** `skb_push(skb, skb->mac_len)` to rebuild
   the L2 frame — verify `mac_len`/headroom on the qca-wifi VAP.
6. **VAP must be out of `br-lan`** (only one rx_handler per netdev; the bridge
   claims it) — same requirement as the userspace wtp-dp.
7. Station table / uplink filtering is a no-op (AC learn-on-miss handles it).
