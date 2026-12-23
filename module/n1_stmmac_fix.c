// SPDX-License-Identifier: GPL-2.0
/*
 * Phicomm N1 (meson8b-dwmac): keep zero-length skb fragments away from stmmac.
 *
 * stmmac_xmit() gives every fragment its own DMA descriptor, including empty
 * ones. On DWMAC1000 a zero-length last descriptor can stall the TX DMA (see
 * openwrt/openwrt#27716 and istoreos/istoreos#3085). This module wraps
 * ndo_start_xmit of eth0 and hands the driver a linear copy of such packets.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/device.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/string.h>

#define TARGET_DEV	"eth0"
#define TARGET_DRV	"meson8b-dwmac"

static struct net_device *target;
static const struct net_device_ops *orig_ops;
static struct net_device_ops wrapped_ops;

/* Updated under the TX queue lock; this MAC has a single TX queue. */
static unsigned long fixed;
module_param(fixed, ulong, 0444);
MODULE_PARM_DESC(fixed, "Packets with an empty fragment seen so far");

static bool has_empty_frag(const struct sk_buff *skb)
{
	const struct skb_shared_info *si = skb_shinfo(skb);
	unsigned int i;

	for (i = 0; i < si->nr_frags; i++)
		if (!skb_frag_size(&si->frags[i]))
			return true;

	return false;
}

static netdev_tx_t n1fix_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct sk_buff *copy;
	netdev_tx_t ret;

	if (likely(!has_empty_frag(skb)))
		return orig_ops->ndo_start_xmit(skb, dev);

	fixed++;
	if (is_power_of_2(fixed))
		pr_warn("empty fragment #%lu: len=%u headlen=%u frags=%u\n",
			fixed, skb->len, skb_headlen(skb),
			skb_shinfo(skb)->nr_frags);

	/* The skb may be a clone sharing its fragments, so do not edit it. */
	copy = skb_copy(skb, GFP_ATOMIC);
	if (unlikely(!copy)) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	ret = orig_ops->ndo_start_xmit(copy, dev);
	if (likely(ret == NETDEV_TX_OK))
		dev_consume_skb_any(skb);
	else
		/* Ring full: the stack still owns skb and will retry it. */
		dev_kfree_skb_any(copy);

	return ret;
}

static int __init n1fix_init(void)
{
	struct net_device *dev;
	int err = -ENODEV;

	rtnl_lock();

	dev = __dev_get_by_name(&init_net, TARGET_DEV);
	if (!dev || !dev->dev.parent || !dev->dev.parent->driver ||
	    strcmp(dev->dev.parent->driver->name, TARGET_DRV)) {
		pr_err("%s is not a %s device, not loading\n",
		       TARGET_DEV, TARGET_DRV);
		goto out;
	}

	dev_hold(dev);
	target = dev;
	orig_ops = dev->netdev_ops;
	wrapped_ops = *orig_ops;
	wrapped_ops.ndo_start_xmit = n1fix_xmit;
	/* Publish wrapped_ops only after it is fully initialised. */
	smp_store_release(&dev->netdev_ops, &wrapped_ops);

	pr_info("active on %s\n", dev->name);
	err = 0;
out:
	rtnl_unlock();
	return err;
}

static void __exit n1fix_exit(void)
{
	rtnl_lock();
	WRITE_ONCE(target->netdev_ops, orig_ops);
	rtnl_unlock();

	/* Wait for transmits that may still be running in n1fix_xmit(). */
	synchronize_net();
	dev_put(target);
	pr_info("removed, %lu packets handled\n", fixed);
}

module_init(n1fix_init);
module_exit(n1fix_exit);

MODULE_DESCRIPTION("Phicomm N1 stmmac empty TX fragment workaround");
MODULE_LICENSE("GPL");
