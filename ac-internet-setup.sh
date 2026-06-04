#!/bin/bash
#
# RUN THIS ON THE AC (the AWS box running capwap + capwap-dp), as root.
#
# Gives tunnelled Wi-Fi clients real internet: DHCP + NAT on capwap-dp's TAP(s).
#   phone --(802.11)--> WTP --(CAPWAP tunnel)--> AC tapN --(NAT)--> AWS internet
#
# Updated for the in-kernel wtpdp_km datapath WTPs:
#   * MTU is derived from the WTP CAPWAP tunnel MTU (kernel default 1400) so the
#     WTP never has to fragment a client frame -- fewer packets, more goodput.
#   * Handles MULTIPLE taps (multiple deployed APs / capwap-dp forward ifaces).
#
# Reversible:  ./ac-internet-setup.sh down   removes everything.
#
set -u

# --- config (override via env) ---------------------------------------------
# Space-separated tap list, or "auto" to discover every tapN interface.
TAPS="${TAPS:-auto}"
WTP_MTU="${WTP_MTU:-1400}"          # the WTP's CAPWAP tunnel MTU (kernel = 1400)
# tap/client IP MTU = WTP_MTU - IP(20) - UDP(8) - CAPWAP(8) - eth(14) - VLAN(4).
# Keeping client frames <= this means the WTP never fragments them.
TUN_MTU="${TUN_MTU:-$((WTP_MTU - 54))}"     # 1400 -> 1346
BASE_NET="${BASE_NET:-10.99}"       # tapN gets BASE_NET.N.0/24, gw BASE_NET.N.1
DNS_UP="${DNS_UP:-8.8.8.8}"
PIDDIR=/run
DNSLOG=/run/capwap-dnsmasq.log

[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }

WAN="$(ip route show default 2>/dev/null | awk '/default/{print $5; exit}')"

discover_taps() {
    if [ "$TAPS" = auto ]; then
        ip -br link show 2>/dev/null | awk '$1 ~ /^tap[0-9]+/{print $1}'
    else
        echo "$TAPS"
    fi
}

down() {
    echo "== tearing down =="
    pkill -f "dnsmasq.*capwap-dnsmasq" 2>/dev/null
    rm -f "$PIDDIR"/capwap-dnsmasq-*.pid
    local idx=0 tap gw net
    for tap in $(discover_taps); do
        net="$BASE_NET.$idx.0/24"; gw="$BASE_NET.$idx.1"
        iptables -t nat -D POSTROUTING -s "$net" -o "$WAN" -j MASQUERADE 2>/dev/null
        iptables -D FORWARD -i "$tap" -o "$WAN" -j ACCEPT 2>/dev/null
        iptables -D FORWARD -i "$WAN" -o "$tap" -m state --state RELATED,ESTABLISHED -j ACCEPT 2>/dev/null
        ip addr del "$gw/24" dev "$tap" 2>/dev/null
        idx=$((idx+1))
    done
    iptables -t mangle -D FORWARD -p tcp --tcp-flags SYN,RST SYN -j TCPMSS --clamp-mss-to-pmtu 2>/dev/null
    echo "   done."
}

case "${1:-up}" in
  down) down; exit 0 ;;
esac

[ -n "$WAN" ] || { echo "ERROR: no default route / WAN interface found"; exit 1; }
command -v dnsmasq >/dev/null || { echo "install dnsmasq:  apt-get install -y dnsmasq"; exit 1; }

TAP_LIST="$(discover_taps)"
[ -n "$TAP_LIST" ] || {
    echo "ERROR: no tap interfaces found (TAPS=$TAPS)."
    echo "  Make sure capwap-dp is running and a client has been learned once,"
    echo "  or set TAPS='tap0 tap1' explicitly. Present interfaces:"
    ip -br link | awk '{print "   "$1}'
    exit 1
}

echo "== AC internet bridge  wan=$WAN  client-mtu=$TUN_MTU (WTP tunnel $WTP_MTU) =="
down 2>/dev/null

sysctl -qw net.ipv4.ip_forward=1
# one MSS-clamp rule covers every tunnelled flow
iptables -t mangle -A FORWARD -p tcp --tcp-flags SYN,RST SYN -j TCPMSS --clamp-mss-to-pmtu

DNS_IFACES=""; DNS_RANGES=""
idx=0
for tap in $TAP_LIST; do
    net="$BASE_NET.$idx.0/24"; gw="$BASE_NET.$idx.1"
    echo "== $tap -> $gw/24 (mtu $TUN_MTU), NAT out $WAN =="
    ip link set "$tap" up
    ip link set "$tap" mtu "$TUN_MTU"
    ip addr add "$gw/24" dev "$tap" 2>/dev/null || true

    iptables -t nat -A POSTROUTING -s "$net" -o "$WAN" -j MASQUERADE
    iptables -A FORWARD -i "$tap" -o "$WAN" -j ACCEPT
    iptables -A FORWARD -i "$WAN" -o "$tap" -m state --state RELATED,ESTABLISHED -j ACCEPT

    DNS_IFACES="$DNS_IFACES --interface=$tap --listen-address=$gw"
    DNS_RANGES="$DNS_RANGES --dhcp-range=$tap,$BASE_NET.$idx.50,$BASE_NET.$idx.200,255.255.255.0,1h"
    idx=$((idx+1))
done

echo "== start one dnsmasq serving all taps =="
# shellcheck disable=SC2086
dnsmasq \
    --pid-file="$PIDDIR/capwap-dnsmasq-0.pid" \
    --bind-dynamic $DNS_IFACES \
    $DNS_RANGES \
    --dhcp-option=6,"$DNS_UP" \
    --dhcp-option=26,"$TUN_MTU" \
    --server="$DNS_UP" \
    --log-dhcp --log-facility="$DNSLOG"

sleep 0.5
if pgrep -f "capwap-dnsmasq-0.pid" >/dev/null; then
    echo "   dnsmasq up, log: $DNSLOG"
else
    echo "ERROR: dnsmasq failed. Last log:"; tail -10 "$DNSLOG" 2>/dev/null; exit 1
fi

cat <<EOF

============================================================
 AC internet bridge ready for $(echo "$TAP_LIST" | wc -w) tap(s): $TAP_LIST
   client MTU : $TUN_MTU  (matches WTP tunnel $WTP_MTU -> no fragmentation)
   subnets    : ${BASE_NET}.<n>.0/24  (gw .1, pool .50-.200)
   nat egress : $WAN     upstream DNS: $DNS_UP

 Tear down:   $0 down
============================================================
EOF
