// SPDX-License-Identifier: GPL-2.0
/*
 * main.c - wtpdp_km module entry point
 *
 * wtpdp_km: in-kernel userspace-free CAPWAP Local-MAC WTP data plane for
 * qca-wifi full-offload Wi-Fi. It is the in-kernel equivalent of the userspace
 * wtp-dp daemon -- a per-device ptype tap on the VAP tunnels client 802.3 to
 * the AC as CAPWAP/802.3 and injects downlink data back -- driven by freeWTP
 * over generic netlink (wtpdp_km_genl.h). Needs no mac80211 patch (it taps
 * 802.3 at the netdev, not 802.11 in mac80211) and no NSS CAPWAP offload.
 *
 * NOTE: build this module against the TARGET kernel's exact .config
 * (e.g. /proc/config.gz). A vermagic match is NOT sufficient -- options like
 * CONFIG_NET_CLS_ACT change struct net_device's layout and a mismatch makes
 * dev_hold() deref a garbage pointer.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/mutex.h>

#include "wtpdp_km.h"
#include "wtpdp_km_genl.h"

struct wtpdp_km g_wtpdp;

static int __init wtpdp_km_init(void)
{
	int err;

	memset(&g_wtpdp, 0, sizeof(g_wtpdp));
	mutex_init(&g_wtpdp.ctl_lock);
	wtpdp_uplink_init(&g_wtpdp);

	err = wtpdp_genl_register();
	if (err) {
		pr_err("wtpdp_km: genl register failed: %d\n", err);
		return err;
	}

	pr_info("wtpdp_km: loaded (genl family '%s', keepalive %ds)\n",
		WTPDP_GENL_NAME, WTPDP_KM_KEEPALIVE_SECS);
	return 0;
}

static void __exit wtpdp_km_exit(void)
{
	/* Stop accepting control ops, then tear the session and VAP down. */
	wtpdp_genl_unregister();

	mutex_lock(&g_wtpdp.ctl_lock);
	wtpdp_tunnel_reset(&g_wtpdp);
	mutex_unlock(&g_wtpdp.ctl_lock);

	wtpdp_vap_detach(&g_wtpdp);	/* dev_remove_pack is self-locking, no rtnl */
	wtpdp_uplink_fini(&g_wtpdp);

	pr_info("wtpdp_km: unloaded\n");
}

module_init(wtpdp_km_init);
module_exit(wtpdp_km_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("In-kernel CAPWAP Local-MAC WTP data plane (freeWTP backend)");
MODULE_AUTHOR("fresh-wtp");
MODULE_VERSION("0.1.0");
