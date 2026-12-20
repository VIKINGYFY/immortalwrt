// SPDX-License-Identifier: GPL-2.0-only
/*
 * RTL9303 with an external CPU attached to a front-panel MAC, not port 28.
 * Register layouts follow OpenWrt's rtl83xx/rtl930x.c and the OEM register
 * descriptions. Management travels over the parent SPI regmap.
 *
 * RX service VLANs preserve ingress identity while sharing a bridge FID.
 * Separate, non-learning TX VLANs deliver CPU packets to exactly one port.
 * Local VLAN-aware unicast forwarding uses the switch's VLAN and L2 tables.
 * Multicast requiring software replication goes to the Linux bridge.
 */
#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/dsa/rtl9303.h>
#include <linux/if_bridge.h>
#include <linux/etherdevice.h>
#include <linux/unaligned.h>
#include <linux/if_vlan.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/pcs/pcs.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>
#include <net/dsa.h>

#define RTL9303_PORTS		28
#define RTL9303_RESET_VID	1
#define RTL9303_VID_BASE		0xe00
#define RTL9303_TX_VID_BASE	0xf00
#define RTL9303_PROFILE		7
#define RTL9303_TX_PROFILE	6
#define RTL9303_FID_BASE	48
#define RTL9303_BRIDGES		3
#define RTL9303_L2_ENTRIES	16384
#define RTL9303_IVC_CTRL(p)	(0x9768 + (p) * 4)
#define RTL9303_IVC_ENABLE	BIT(4)
#define RTL9303_IVC_BLOCKS	0x9764
#define RTL9303_IVC_BLOCK0	GENMASK(15, 14)
#define RTL9303_IVC_MODE_C2SC	1
#define RTL9303_IVC_BLOCK_ROWS	128
#define RTL9303_IVC_WORDS	6
#define RTL9303_IVC_VALID	BIT(31)
#define RTL9303_BR_FLAGS		(BR_LEARNING | BR_FLOOD | BR_BCAST_FLOOD | \
				 BR_MCAST_FLOOD | BR_ISOLATED)
#define RTL9303_TPID_SLOT		3
#define RTL9303_C_TPID_SLOT	0
#define RTL9303_AD_TPID_SLOT	1
#define RTL9303_TAG_TPID(slot)	(0xc7ac + (slot) * 4)
#define RTL9303_C_TPID_MASK(p)	(0x327c + (p) * 64)
#define RTL9303_EGR_TPID_CTRL(p)	(0xce98 + (p) * 4)
#define RTL9303_ITPID_IDX	GENMASK(2, 1)
#define RTL9303_ITPID_KEEP	BIT(0)
#define RTL9303_VLAN_AFT(p)	(0x8260 + (p) * 4)
#define RTL9303_VLAN_CTRL	0x82d4
#define RTL9303_UC_SVL_FID	GENMASK(17, 6)
#define RTL9303_VLAN_PVID(p)	(0x82d8 + (p) * 4)
#define RTL9303_VLAN_FWD(p)	(0x834c + (p) * 4)
#define RTL9303_TAG_STATUS(p)	(0xce24 + (p) * 4)
#define RTL9303_TAG_S_MODE	GENMASK(7, 6)
#define RTL9303_TAG_S_STRIP	1
#define RTL9303_TAG_S_INSERT	2
#define RTL9303_TAG_C_KEEP_EGRESS	BIT(2)
#define RTL9303_TAG_C_KEEP_INGRESS	BIT(0)
#define RTL9303_MAC_CTRL(p)	(0x3268 + (p) * 64)
#define RTL9303_MAC_MAX_LEN(p)	(0x326c + (p) * 64)
#define RTL9303_MAC_FORCE(p)	(0xca1c + (p) * 4)
#define RTL9303_LED_GLOBAL		0xcc00
#define RTL9303_LED_PORT_NUM(p)	(0xcc04 + (((p) >> 4) * 4))
#define RTL9303_LED_SET0_0		0xcc28
#define RTL9303_LED_PORT_COPR_SET(p)	(0xcc2c + (((p) >> 4) * 4))
#define RTL9303_LED_PORT_FIB_SET(p)	(0xcc34 + (((p) >> 4) * 4))
#define RTL9303_LED_PORT_COPR_MASK	0xcc3c
#define RTL9303_LED_PORT_FIB_MASK	0xcc40
#define RTL9303_LED_PORT_COMBO_MASK	0xcc44
#define RTL9303_LED_ACTIVE_LOW		BIT(22)
#define RTL9303_LED_SET_REG(set, led)	(RTL9303_LED_SET0_0 - ((set) * 8) - (((led) / 2) * 4))
#define RTL9303_LED_SHIFT(led)		(16 * ((led) % 2))
#define RTL9303_MAC_RX_TX		GENMASK(1, 0)
#define RTL9303_FORCE_EN		BIT(0)
#define RTL9303_FORCE_LINK	BIT(1)
#define RTL9303_DUPLEX		BIT(2)
#define RTL9303_SPEED		GENMASK(6, 3)
#define RTL9303_TX_PAUSE		BIT(7)
#define RTL9303_RX_PAUSE		BIT(8)
#define RTL9303_FORCE_FC		BIT(9)
#define RTL9303_MAX_FRAME		12288
#define RTL9303_PORT_MIB(p)	(0x0664 + (p) * 0x100 + 0xfc)
#define RTL9303_STATS_INTERVAL	(3 * HZ)

enum rtl9303_mib_idx {
	RTL9303_RX_OCTETS,
	RTL9303_TX_OCTETS,
	RTL9303_RX_UCAST,
	RTL9303_RX_MCAST,
	RTL9303_RX_BCAST,
	RTL9303_TX_UCAST,
	RTL9303_TX_MCAST,
	RTL9303_TX_BCAST,
	RTL9303_RX_DISCARDS,
	RTL9303_TX_DISCARDS,
	RTL9303_RX_CRC_ALIGN,
	RTL9303_TX_COLLISIONS,
	RTL9303_MIB_COUNT,
};

/* RTL930x standard port MIB offsets, measured back from the last word. */
static const u8 rtl9303_mib_offsets[RTL9303_MIB_COUNT] = {
	[RTL9303_RX_OCTETS]	= 0xf8,
	[RTL9303_TX_OCTETS]	= 0xf0,
	[RTL9303_RX_UCAST]	= 0xe8,
	[RTL9303_RX_MCAST]	= 0xe0,
	[RTL9303_RX_BCAST]	= 0xd8,
	[RTL9303_TX_UCAST]	= 0xd0,
	[RTL9303_TX_MCAST]	= 0xc8,
	[RTL9303_TX_BCAST]	= 0xc0,
	[RTL9303_RX_DISCARDS]	= 0xb8,
	[RTL9303_TX_DISCARDS]	= 0xbc,
	[RTL9303_RX_CRC_ALIGN]	= 0x80,
	[RTL9303_TX_COLLISIONS]	= 0x5c,
};

struct rtl9303_port_stats {
	spinlock_t lock;
	struct rtnl_link_stats64 totals;
	u64 last[RTL9303_MIB_COUNT];
	bool valid;
};

struct rtl9303_port {
	u8 bridge;
	u8 stp;
	u8 led_set;
	bool led_valid;
	bool filtering;
	u16 vlan_proto;
	u16 pvid;
	u16 vlan_uppers;
	unsigned long flags;
};

struct rtl9303_vlan {
	u32 members;
	u32 untagged;
	u32 hw_members;
	u32 hw_untagged;
};

struct rtl9303_fdb_entry {
	struct list_head list;
	u8 addr[ETH_ALEN];
	u16 vid;
	u16 key;
	u16 hw_vid;
	u8 port;
	u8 bridge;
};

struct rtl9303 {
	struct dsa_switch ds;
	struct regmap *map;
	/* Serializes the shared table command/data registers. */
	struct mutex table_lock;
	struct rtl9303_port ports[RTL9303_PORTS];
	struct rtl9303_vlan *vlans;
	DECLARE_BITMAP(reserved_vids, VLAN_N_VID);
	struct rtl9303_tag_data tag_data;
	struct list_head fdb;
	struct rtl9303_port_stats stats[RTL9303_PORTS];
	struct delayed_work stats_work;
	bool bridge_valid;
	bool cpu_ivc;
	u32 enabled;
	u32 user_mask;
	u32 vlan_offload;
	int cpu_port;
};

static int rtl9303_fdb_sync(struct rtl9303 *priv, u32 forwarding);

static int rtl9303_mib_read(struct rtl9303 *priv, int port, int index, u64 *value)
{
	u32 reg = RTL9303_PORT_MIB(port) - rtl9303_mib_offsets[index];
	u32 high, low, check;
	int ret;

	if (index <= RTL9303_TX_BCAST) {
		ret = regmap_read(priv->map, reg - 4, &high);
		if (ret)
			return ret;
		ret = regmap_read(priv->map, reg, &low);
		if (ret)
			return ret;
		ret = regmap_read(priv->map, reg - 4, &check);
		if (ret)
			return ret;
		if (high != check)
			return -EAGAIN;
		*value = (u64)high << 32 | low;
		return 0;
	}

	ret = regmap_read(priv->map, reg, &low);
	if (!ret)
		*value = low;
	return ret;
}

static void rtl9303_update_stats(struct rtl9303 *priv, int port)
{
	struct rtl9303_port_stats *stats = &priv->stats[port];
	struct rtnl_link_stats64 *totals = &stats->totals;
	u64 raw[RTL9303_MIB_COUNT], delta[RTL9303_MIB_COUNT];
	bool reset;
	int i;

	for (i = 0; i < RTL9303_MIB_COUNT; i++)
		if (rtl9303_mib_read(priv, port, i, &raw[i]))
			return;

	spin_lock_bh(&stats->lock);
	if (!stats->valid) {
		/* A warm boot can leave counters from the previous driver instance. */
		memcpy(stats->last, raw, sizeof(raw));
		stats->valid = true;
		goto unlock;
	}
	reset = raw[RTL9303_RX_OCTETS] < stats->last[RTL9303_RX_OCTETS] ||
		raw[RTL9303_TX_OCTETS] < stats->last[RTL9303_TX_OCTETS];
	for (i = 0; i < RTL9303_MIB_COUNT; i++) {
		u64 previous = reset ? 0 : stats->last[i];

		delta[i] = raw[i] - previous;
		if (i > RTL9303_TX_BCAST)
			delta[i] = (u32)delta[i];
		stats->last[i] = raw[i];
	}
	totals->rx_bytes += delta[RTL9303_RX_OCTETS];
	totals->tx_bytes += delta[RTL9303_TX_OCTETS];
	totals->rx_packets += delta[RTL9303_RX_UCAST] + delta[RTL9303_RX_MCAST] +
			      delta[RTL9303_RX_BCAST];
	totals->tx_packets += delta[RTL9303_TX_UCAST] + delta[RTL9303_TX_MCAST] +
			      delta[RTL9303_TX_BCAST];
	totals->multicast += delta[RTL9303_RX_MCAST];
	totals->rx_dropped += delta[RTL9303_RX_DISCARDS];
	totals->tx_dropped += delta[RTL9303_TX_DISCARDS];
	totals->rx_crc_errors += delta[RTL9303_RX_CRC_ALIGN];
	totals->rx_errors += delta[RTL9303_RX_CRC_ALIGN];
	totals->collisions += delta[RTL9303_TX_COLLISIONS];
unlock:
	spin_unlock_bh(&stats->lock);
}

static void rtl9303_stats_poll(struct work_struct *work)
{
	struct rtl9303 *priv = container_of(to_delayed_work(work), struct rtl9303,
					   stats_work);
	struct dsa_port *dp;

	/* SPI reads may sleep. The netdevice callback reads only the cache. */
	dsa_switch_for_each_user_port(dp, &priv->ds)
		rtl9303_update_stats(priv, dp->index);
	schedule_delayed_work(&priv->stats_work, RTL9303_STATS_INTERVAL);
}

static void rtl9303_get_stats64(struct dsa_switch *ds, int port,
			       struct rtnl_link_stats64 *totals)
{
	struct rtl9303 *priv = ds->priv;
	struct rtl9303_port_stats *stats = &priv->stats[port];

	spin_lock_bh(&stats->lock);
	*totals = stats->totals;
	spin_unlock_bh(&stats->lock);
}

static u16 rtl9303_vid(struct dsa_switch *ds, int port)
{
	return RTL9303_VID_BASE | (ds->index << 5) | port;
}

static int rtl9303_table(struct rtl9303 *priv, int engine, int table,
			 int index, u32 *data, int words, bool write)
{
	unsigned int ctrl = engine == 2 ? 0xb320 : engine == 1 ? 0xce04 : 0xb340;
	unsigned int data_reg = engine == 2 ? 0xb334 : ctrl + 4;
	unsigned int bit = engine == 2 ? 18 : engine == 1 ? 14 : 16;
	u32 value, cmd = BIT(bit + 1) | (table << (engine == 2 ? 16 : 12)) | index;
	int i, ret;

	lockdep_assert_held(&priv->table_lock);
	ret = regmap_read_poll_timeout(priv->map, ctrl, value,
				       !(value & BIT(bit + 1)), 100, 20000);
	if (ret)
		return ret;
	if (write) {
		for (i = 0; i < words; i++) {
			ret = regmap_write(priv->map, data_reg + i * 4, data[i]);
			if (ret)
				return ret;
		}
		cmd |= BIT(bit);
	}
	ret = regmap_write(priv->map, ctrl, cmd);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(priv->map, ctrl, value,
				       !(value & BIT(bit + 1)), 100, 20000);
	if (ret || write)
		return ret;
	for (i = 0; i < words; i++) {
		ret = regmap_read(priv->map, data_reg + i * 4, &data[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int rtl9303_ivc_release(struct rtl9303 *priv)
{
	u32 clear[RTL9303_IVC_WORDS] = {};
	int port, ret, err;

	lockdep_assert_held(&priv->table_lock);
	WRITE_ONCE(priv->cpu_ivc, false);
	ret = regmap_clear_bits(priv->map, RTL9303_IVC_CTRL(priv->cpu_port),
				RTL9303_IVC_ENABLE);
	err = regmap_clear_bits(priv->map, RTL9303_IVC_BLOCKS, RTL9303_IVC_BLOCK0);
	ret = ret ?: err;
	if (ret)
		return ret;
	for (port = 0; port < RTL9303_PORTS; port++) {
		if (!(priv->user_mask & BIT(port)))
			continue;
		err = rtl9303_table(priv, 0, 0, port, clear, ARRAY_SIZE(clear), true);
		ret = ret ?: err;
	}
	return ret;
}

/* The received VID identifies the source port. On CPU ingress only, map
 * that VID to the existing directed TX VLAN before the FDB lookup. The
 * original TX VLAN remains accepted, including with customer tags.
 */
static int rtl9303_ivc_setup(struct rtl9303 *priv)
{
	u32 readback[RTL9303_IVC_WORDS], blocks, ctrl;
	int port, row, ret;

	lockdep_assert_held(&priv->table_lock);
	ret = regmap_read(priv->map, RTL9303_IVC_BLOCKS, &blocks);
	if (!ret)
		ret = regmap_read(priv->map, RTL9303_IVC_CTRL(priv->cpu_port), &ctrl);
	if (ret)
		return ret;
	/* Enabling lookup searches all active blocks. Take ownership only
	 * when no other conversion policy would apply to the CPU port.
	 */
	if ((blocks & GENMASK(15, 0)) || (ctrl & GENMASK(4, 0)))
		return 0;
	for (row = 0; row < RTL9303_IVC_BLOCK_ROWS; row++) {
		ret = rtl9303_table(priv, 0, 0, row, readback, ARRAY_SIZE(readback), false);
		if (ret)
			return ret;
		if (readback[0] & RTL9303_IVC_VALID)
			return 0;
	}
	for (port = 0; port < RTL9303_PORTS; port++) {
		u16 rx_vid = rtl9303_vid(&priv->ds, port);
		u16 tx_vid = RTL9303_TX_VID_BASE | (priv->ds.index << 5) | port;
		u32 rule[RTL9303_IVC_WORDS] = {
			[0] = RTL9303_IVC_VALID | (priv->cpu_port << 24) |
			      BIT(23) | (rx_vid << 8),
			/* Exact physical port, outer tag present and exact VID. */
			[2] = GENMASK(23, 16) | GENMASK(12, 1),
			/* Assign outer VID, split at bit 32. */
			[4] = BIT(5) | (tx_vid >> 7),
			[5] = (u32)tx_vid << 25,
		};

		if (!(priv->user_mask & BIT(port)))
			continue;
		ret = rtl9303_table(priv, 0, 0, port, rule, ARRAY_SIZE(rule), true);
		if (!ret)
			ret = rtl9303_table(priv, 0, 0, port, readback,
					    ARRAY_SIZE(readback), false);
		if (ret || memcmp(rule, readback, sizeof(rule))) {
			ret = ret ?: -EIO;
			goto out;
		}
	}
	ret = regmap_update_bits(priv->map, RTL9303_IVC_BLOCKS, RTL9303_IVC_BLOCK0,
				 FIELD_PREP(RTL9303_IVC_BLOCK0, RTL9303_IVC_MODE_C2SC));
	if (!ret)
		ret = regmap_set_bits(priv->map, RTL9303_IVC_CTRL(priv->cpu_port),
				      RTL9303_IVC_ENABLE);
	if (ret)
		goto out;
	WRITE_ONCE(priv->cpu_ivc, true);
	return 0;

out:
	dev_warn(priv->ds.dev, "could not initialize conduit VLAN conversion: %d\n", ret);
	return rtl9303_ivc_release(priv);
}

static void rtl9303_teardown(struct dsa_switch *ds)
{
	struct rtl9303 *priv = ds->priv;
	struct rtl9303_fdb_entry *entry, *next;

	cancel_delayed_work_sync(&priv->stats_work);
	guard(mutex)(&priv->table_lock);
	WRITE_ONCE(priv->tag_data.fwd_mask, 0);
	if (priv->cpu_ivc && rtl9303_ivc_release(priv))
		dev_err(ds->dev, "failed to release conduit VLAN conversion\n");
	list_for_each_entry_safe(entry, next, &priv->fdb, list) {
		list_del(&entry->list);
		kfree(entry);
	}
}

static int rtl9303_get_symmetric_vlan(struct dsa_switch *ds, int port,
				      __be16 *proto, u16 *vid)
{
	struct rtl9303 *priv = ds->priv;

	if (!READ_ONCE(priv->cpu_ivc) || !(priv->user_mask & BIT(port)))
		return -EOPNOTSUPP;
	*proto = htons(ETH_P_8021AD);
	*vid = rtl9303_vid(ds, port);
	return 0;
}

static int rtl9303_isolate(struct rtl9303 *priv, int port, u32 members)
{
	u32 value = members << 3;

	return rtl9303_table(priv, false, 6, port, &value, 1, true);
}

static int rtl9303_vlan_write(struct rtl9303 *priv, u16 vid, u32 members,
			      u32 untagged, bool shared, int profile)
{
	u32 data[2] = {
		/* Bits 34:29 select MSTI, not the unicast FID. Use MSTI 0. */
		members << 3,
		(profile << 24) | (shared ? BIT(28) : 0),
	};
	int ret;

	ret = rtl9303_table(priv, 0, 1, vid, data, 2, true);
	if (ret)
		return ret;
	untagged <<= 3;
	return rtl9303_table(priv, 1, 0, vid, &untagged, 1, true);
}

/* Customer VLAN IDs share the table with the service VIDs and the L2 key
 * space with VLAN-unaware bridge FIDs. Leave a conflicting bridge on its
 * transparent CPU path while the conflicting configuration exists.
 */
static u32 rtl9303_vlan_offload_mask(struct rtl9303 *priv, u32 *svl)
{
	u32 bridges[RTL9303_BRIDGES + 1] = {};
	u32 aware = 0, supported = 0, candidates = 0, conflicts = 0;
	int p, br, vid, shared = 0;

	for (p = 0; p < RTL9303_PORTS; p++) {
		struct rtl9303_port *port = &priv->ports[p];

		if (!port->bridge)
			continue;
		bridges[port->bridge] |= BIT(p);
		if (port->filtering)
			aware |= BIT(p);
		if (port->filtering && !port->vlan_uppers &&
		    (port->vlan_proto == ETH_P_8021Q || port->vlan_proto == ETH_P_8021AD))
			supported |= BIT(p);
	}
	/* Longan has one global unicast SVL domain. Prefer the bridge with
	 * the most user ports. Other unaware bridges use the CPU path, just
	 * like VLAN conflicts, until the hardware domain becomes available.
	 */
	for (br = 1; br <= RTL9303_BRIDGES; br++) {
		if (!(bridges[br] & aware) &&
		    hweight32(bridges[br]) > hweight32(bridges[shared]))
			shared = br;
		if (hweight32(bridges[br]) > 1 && !(bridges[br] & ~supported))
			candidates |= bridges[br];
	}
	*svl = bridges[shared];

	if (!candidates)
		return 0;
	for (vid = 1; vid < VLAN_VID_MASK; vid++) {
		u32 members = priv->vlans[vid].members & candidates;
		bool reserved;

		if (!members)
			continue;
		reserved = test_bit(vid, priv->reserved_vids);
		if (shared && vid == RTL9303_FID_BASE + shared)
			reserved = true;
		for (br = 1; br <= RTL9303_BRIDGES; br++)
			if ((members & bridges[br]) && (reserved || (members & ~bridges[br])))
				conflicts |= bridges[br];
	}
	return candidates & ~conflicts;
}

static int rtl9303_vlan_sync(struct rtl9303 *priv, u32 vlan_offload)
{
	int vid, ret;

	for (vid = 1; vid < VLAN_VID_MASK; vid++) {
		struct rtl9303_vlan *vlan = &priv->vlans[vid];
		u32 members = vlan->members & vlan_offload;
		u32 untagged = vlan->untagged & members;

		if (members == vlan->hw_members && untagged == vlan->hw_untagged)
			continue;
		/* Retry even if one of the two writes fails before rollback. */
		vlan->hw_members = U32_MAX;
		ret = rtl9303_vlan_write(priv, vid,
					 members ? members | BIT(priv->cpu_port) : 0,
					 untagged, false, RTL9303_PROFILE);
		if (ret)
			return ret;
		vlan->hw_members = members;
		vlan->hw_untagged = untagged;
	}
	return 0;
}

/* Remove managed ports from any VLAN rows left by earlier switch users.
 * Unmanaged VLANs keep their remaining membership and profile.
 */
static int rtl9303_vlan_reset(struct rtl9303 *priv)
{
	u32 managed = (priv->user_mask | BIT(priv->cpu_port)) << 3;
	u32 row[2], untagged;
	int p, vid, ret;

	for (p = 0; p < RTL9303_PORTS; p++) {
		if (!(priv->user_mask & BIT(p)))
			continue;
		__set_bit(rtl9303_vid(&priv->ds, p), priv->reserved_vids);
		__set_bit(RTL9303_TX_VID_BASE | (priv->ds.index << 5) | p,
			  priv->reserved_vids);
	}
	for (vid = 0; vid < VLAN_N_VID; vid++) {
		u32 remove = managed;

		ret = rtl9303_table(priv, 0, 1, vid, row, ARRAY_SIZE(row), false);
		if (ret)
			return ret;
		/* After reset, VID 1 contains every port including the unconnected
		 * internal CPU. Reclaim this default row only if both masks and
		 * the default shared-L2 profile match the reset state.
		 */
		if (vid == RTL9303_RESET_VID && row[1] == (BIT(28) | BIT(27)) &&
		    (row[0] == GENMASK(31, 3) || row[0] == (GENMASK(31, 3) & ~managed))) {
			ret = rtl9303_table(priv, 1, 0, vid, &untagged, 1, false);
			if (ret)
				return ret;
			if (untagged == row[0])
				remove = row[0];
		}
		if (row[0] & GENMASK(31, 3) & ~remove)
			__set_bit(vid, priv->reserved_vids);
		if (!(row[0] & remove))
			continue;
		row[0] &= ~remove;
		ret = rtl9303_table(priv, 0, 1, vid, row, ARRAY_SIZE(row), true);
		if (ret)
			return ret;
		ret = rtl9303_table(priv, 1, 0, vid, &untagged, 1, false);
		if (ret)
			return ret;
		untagged &= ~remove;
		ret = rtl9303_table(priv, 1, 0, vid, &untagged, 1, true);
		if (ret)
			return ret;
		cond_resched();
	}
	return 0;
}

static int rtl9303_vlan_port(struct rtl9303 *priv, int p, bool native)
{
	struct regmap *map = priv->map;
	u16 pvid = native ? priv->ports[p].pvid : 0;
	unsigned int slot = priv->ports[p].vlan_proto == ETH_P_8021AD ?
			    RTL9303_AD_TPID_SLOT : RTL9303_C_TPID_SLOT;
	u32 tpid = RTL9303_ITPID_KEEP;
	u32 tag = RTL9303_TAG_C_KEEP_INGRESS;
	int ret;

	if (native) {
		/* A trunk without a PVID still needs to deliver untagged link
		 * control frames. Its private RX VID reaches only the CPU,
		 * where the bridge can apply the protocol-specific policy.
		 */
		if (!pvid)
			pvid = rtl9303_vid(&priv->ds, p);
		tag |= FIELD_PREP(RTL9303_TAG_S_MODE, RTL9303_TAG_S_STRIP);
		/* Keep the switch's outer parser for the private conduit VLAN.
		 * In an 802.1ad bridge, match the customer's outer tag in the
		 * inner parser and leave the customer's remaining tags opaque.
		 */
		if (slot == RTL9303_AD_TPID_SLOT)
			tpid = FIELD_PREP(RTL9303_ITPID_IDX, slot);
	} else {
		tag |= RTL9303_TAG_C_KEEP_EGRESS;
	}

	/* Supply the original customer tag to the CPU. On a VLAN-aware user
	 * egress, use the VLAN table's tag state instead of keeping the ingress
	 * state. CPU injection uses its directed service VID as before.
	 */
	ret = regmap_update_bits(map, RTL9303_C_TPID_MASK(p), 0xf, native ? BIT(slot) : 0);
	if (!ret)
		ret = regmap_update_bits(map, RTL9303_VLAN_PVID(p), GENMASK(13, 0), pvid << 2);
	if (!ret)
		ret = regmap_update_bits(map, RTL9303_VLAN_FWD(p), 0xf, native ? 0 : 0xf);
	if (!ret)
		ret = regmap_update_bits(map, RTL9303_TAG_STATUS(p), 0xff, tag);
	if (!ret)
		ret = regmap_update_bits(map, RTL9303_EGR_TPID_CTRL(p),
					 RTL9303_ITPID_IDX | RTL9303_ITPID_KEEP, tpid);
	return ret;
}

static int rtl9303_stp(struct rtl9303 *priv, int port, int msti, unsigned int state)
{
	unsigned int index = 1 - (port + 3) / 16;
	unsigned int shift = 2 * ((port + 3) % 16);
	u32 data[2];
	int ret;

	ret = rtl9303_table(priv, 0, 4, msti, data, 2, false);
	if (ret)
		return ret;
	data[index] &= ~(3 << shift);
	data[index] |= state << shift;
	return rtl9303_table(priv, 0, 4, msti, data, 2, true);
}

/* Dynamic entries only; static bridge/host entries are owned by DSA. */
static int rtl9303_flush_port(struct rtl9303 *priv, int port)
{
	u32 value;
	int ret;

	ret = regmap_read_poll_timeout(priv->map, 0x9404, value,
				       !(value & BIT(30)), 100, 20000);
	if (ret)
		return ret;
	ret = regmap_write(priv->map, 0x9408, port << 11);
	if (ret)
		return ret;
	ret = regmap_write(priv->map, 0x9404, BIT(30) | BIT(26));
	if (ret)
		return ret;
	return regmap_read_poll_timeout(priv->map, 0x9404, value,
				       !(value & BIT(30)), 100, 20000);
}

static int rtl9303_learning(struct rtl9303 *priv, int port, bool enable)
{
	unsigned int shift = (port % 16) * 2;

	/* SALRN: 0 = hardware learning, 2 = disabled (OEM SDK). */
	return regmap_update_bits(priv->map, 0x8fec + (port / 16) * 4,
				 3 << shift, (enable ? 0 : 2) << shift);
}

static void rtl9303_stop(struct rtl9303 *priv)
{
	int p;

	priv->bridge_valid = false;
	WRITE_ONCE(priv->tag_data.fwd_mask, 0);
	for (p = 0; p < RTL9303_PORTS; p++)
		if (priv->user_mask & BIT(p))
			regmap_update_bits(priv->map, RTL9303_MAC_CTRL(p),
					   RTL9303_MAC_RX_TX, 0);
}

/* RTNL serializes configuration; table_lock also excludes FDB work. Stop
 * user MACs while changing membership so no intermediate state can bridge
 * two domains. On an SPI error leave them stopped until rollback succeeds.
 */
static int rtl9303_apply_bridge(struct rtl9303 *priv)
{
	u32 vlan_offload, forwarding, svl;
	u16 fid;
	int p, q, ret;

	lockdep_assert_held(&priv->table_lock);
	vlan_offload = rtl9303_vlan_offload_mask(priv, &svl);
	forwarding = vlan_offload | svl;
	fid = svl ? RTL9303_FID_BASE + priv->ports[__ffs(svl)].bridge : 0;
	priv->bridge_valid = false;
	for (p = 0; p < RTL9303_PORTS; p++) {
		if (!(priv->user_mask & BIT(p)))
			continue;
		ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(p), RTL9303_MAC_RX_TX, 0);
		if (ret)
			goto fail;
		ret = rtl9303_learning(priv, p, false);
		if (ret)
			goto fail;
	}
	ret = rtl9303_vlan_sync(priv, vlan_offload);
	if (ret)
		goto fail;
	ret = regmap_update_bits(priv->map, RTL9303_VLAN_CTRL, RTL9303_UC_SVL_FID,
				 FIELD_PREP(RTL9303_UC_SVL_FID, fid));
	if (ret)
		goto fail;
	ret = rtl9303_fdb_sync(priv, forwarding);
	if (ret)
		goto fail;

	for (p = 0; p < RTL9303_PORTS; p++) {
		struct rtl9303_port *port = &priv->ports[p];
		u32 members = BIT(p) | BIT(priv->cpu_port);
		u32 forward = BIT(priv->cpu_port);
		bool bridged, native, learning;

		if (!(priv->user_mask & BIT(p)))
			continue;
		native = vlan_offload & BIT(p);
		bridged = forwarding & BIT(p);
		for (q = 0; q < RTL9303_PORTS; q++) {
			struct rtl9303_port *other = &priv->ports[q];

			if (!(priv->user_mask & BIT(q)) || q == p ||
			    !bridged || port->bridge != other->bridge)
				continue;
			if (!native)
				members |= BIT(q);
			if (port->stp == BR_STATE_FORWARDING &&
			    other->stp == BR_STATE_FORWARDING &&
			    !((port->flags & other->flags) & BR_ISOLATED))
				forward |= BIT(q);
		}
		ret = rtl9303_vlan_port(priv, p, native);
		if (ret)
			goto fail;
		ret = rtl9303_vlan_write(priv, rtl9303_vid(&priv->ds, p), members,
					 members & priv->user_mask, svl & BIT(p), RTL9303_PROFILE);
		if (ret)
			goto fail;
		/* CPU-originated frames must never be looked up in a bridge FID:
		 * even a broadcast is delivered to this one user port only.
		 */
		ret = rtl9303_vlan_write(priv, RTL9303_TX_VID_BASE | (priv->ds.index << 5) | p,
					 BIT(p) | BIT(priv->cpu_port), BIT(p),
					 false, RTL9303_TX_PROFILE);
		if (ret)
			goto fail;
		ret = rtl9303_isolate(priv, p, forward);
		if (ret)
			goto fail;
		ret = rtl9303_flush_port(priv, p);
		if (ret)
			goto fail;
		learning = bridged && (port->flags & BR_LEARNING) &&
			   (port->stp == BR_STATE_LEARNING || port->stp == BR_STATE_FORWARDING);
		ret = rtl9303_learning(priv, p, learning);
		if (ret)
			goto fail;
	}
	WRITE_ONCE(priv->tag_data.fwd_mask, forwarding);
	for (p = 0; p < RTL9303_PORTS; p++) {
		if (!(priv->enabled & BIT(p)))
			continue;
		ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(p),
					 RTL9303_MAC_RX_TX, RTL9303_MAC_RX_TX);
		if (ret)
			goto fail;
	}
	priv->vlan_offload = vlan_offload;
	priv->bridge_valid = true;
	return 0;
fail:
	rtl9303_stop(priv);
	return ret;
}

static void rtl9303_rollback(struct rtl9303 *priv)
{
	int ret = rtl9303_apply_bridge(priv);

	if (ret)
		dev_err(priv->ds.dev, "bridge rollback failed: %d; LAN MAC stop requested\n", ret);
}

static int rtl9303_bridge_join(struct dsa_switch *ds, int port,
			       struct dsa_bridge bridge, bool *tx_fwd_offload,
			       struct netlink_ext_ack *extack)
{
	struct rtl9303 *priv = ds->priv;
	struct net_device *dev = dsa_to_port(ds, port)->user;
	struct rtl9303_port old;
	u16 proto;
	int ret;

	if (!br_port_flag_is_set(dev, BR_FLOOD) ||
	    !br_port_flag_is_set(dev, BR_BCAST_FLOOD) ||
	    br_port_flag_is_set(dev, BR_HAIRPIN_MODE | BR_PORT_LOCKED))
		return -EOPNOTSUPP;
	if (!bridge.num || bridge.num > RTL9303_BRIDGES)
		return -EOPNOTSUPP;

	mutex_lock(&priv->table_lock);
	old = priv->ports[port];
	priv->ports[port].bridge = bridge.num;
	priv->ports[port].filtering = br_vlan_enabled(bridge.dev);
	priv->ports[port].vlan_proto = br_vlan_get_proto(bridge.dev, &proto) ? 0 : proto;
	priv->ports[port].stp = br_port_get_stp_state(dev);
	priv->ports[port].flags = BR_FLOOD | BR_BCAST_FLOOD | BR_MCAST_FLOOD;
	if (br_port_flag_is_set(dev, BR_LEARNING))
		priv->ports[port].flags |= BR_LEARNING;
	if (br_port_flag_is_set(dev, BR_ISOLATED))
		priv->ports[port].flags |= BR_ISOLATED;
	ret = rtl9303_apply_bridge(priv);
	if (ret) {
		priv->ports[port] = old;
		rtl9303_rollback(priv);
	}
	mutex_unlock(&priv->table_lock);
	*tx_fwd_offload = false;
	return ret;
}

static void rtl9303_bridge_leave(struct dsa_switch *ds, int port, struct dsa_bridge bridge)
{
	struct rtl9303 *priv = ds->priv;
	struct rtl9303_fdb_entry *entry, *next;
	bool last = true;
	int vid, p, ret;

	mutex_lock(&priv->table_lock);
	priv->ports[port].bridge = 0;
	priv->ports[port].filtering = false;
	priv->ports[port].vlan_proto = 0;
	priv->ports[port].pvid = 0;
	priv->ports[port].stp = BR_STATE_FORWARDING;
	priv->ports[port].flags = BR_FLOOD | BR_BCAST_FLOOD | BR_MCAST_FLOOD;
	for (vid = 1; vid < VLAN_VID_MASK; vid++) {
		priv->vlans[vid].members &= ~BIT(port);
		priv->vlans[vid].untagged &= ~BIT(port);
	}
	ret = rtl9303_apply_bridge(priv);
	if (ret) {
		dev_err(ds->dev, "bridge leave failed: %d; LAN MAC stop requested\n", ret);
		goto out;
	}
	for (p = 0; p < RTL9303_PORTS; p++)
		if (priv->ports[p].bridge == bridge.num)
			last = false;
	list_for_each_entry_safe(entry, next, &priv->fdb, list) {
		if (entry->bridge != bridge.num || (!last && entry->port != port))
			continue;
		list_del(&entry->list);
		kfree(entry);
	}
out:
	mutex_unlock(&priv->table_lock);
}

static void rtl9303_stp_state_set(struct dsa_switch *ds, int port, u8 state)
{
	struct rtl9303 *priv = ds->priv;
	int ret;

	mutex_lock(&priv->table_lock);
	priv->ports[port].stp = state;
	/* Use isolation for the data path, leaving CPU delivery possible for
	 * BPDUs even on blocked ports. Hardware traps would go to port 28.
	 */
	ret = rtl9303_apply_bridge(priv);
	if (ret)
		dev_err(ds->dev, "STP update failed: %d; LAN MAC stop requested\n", ret);
	mutex_unlock(&priv->table_lock);
}

static int rtl9303_pre_bridge_flags(struct dsa_switch *ds, int port,
				    struct switchdev_brport_flags flags,
				    struct netlink_ext_ack *extack)
{
	/* The bridge silently accepts EOPNOTSUPP as software capability.
	 * Reject policy changes the forwarding chip cannot enforce.
	 */
	if (flags.val & flags.mask & ~RTL9303_BR_FLAGS) {
		NL_SET_ERR_MSG_MOD(extack, "RTL9303 cannot enforce this bridge port flag");
		return -EINVAL;
	}
	if (flags.mask & ~flags.val & (BR_FLOOD | BR_BCAST_FLOOD)) {
		NL_SET_ERR_MSG_MOD(extack, "RTL9303 hardware bridges require unicast and broadcast flooding");
		return -EINVAL;
	}
	return 0;
}

static int rtl9303_bridge_flags(struct dsa_switch *ds, int port,
				struct switchdev_brport_flags flags,
				struct netlink_ext_ack *extack)
{
	struct rtl9303 *priv = ds->priv;
	unsigned long old;
	int ret;

	ret = rtl9303_pre_bridge_flags(ds, port, flags, extack);
	if (ret)
		return ret;
	mutex_lock(&priv->table_lock);
	old = priv->ports[port].flags;
	priv->ports[port].flags = (old & ~flags.mask) | flags.val;
	ret = rtl9303_apply_bridge(priv);
	if (ret) {
		priv->ports[port].flags = old;
		rtl9303_rollback(priv);
	}
	mutex_unlock(&priv->table_lock);
	return ret;
}

static int rtl9303_vlan_filtering(struct dsa_switch *ds, int port, bool filtering,
				  struct netlink_ext_ack *extack)
{
	struct rtl9303 *priv = ds->priv;
	u8 bridge = priv->ports[port].bridge;
	u32 changed = 0;
	int p, ret;

	if (!bridge)
		return 0;
	mutex_lock(&priv->table_lock);
	for (p = 0; p < RTL9303_PORTS; p++) {
		if (priv->ports[p].bridge != bridge || priv->ports[p].filtering == filtering)
			continue;
		priv->ports[p].filtering = filtering;
		changed |= BIT(p);
	}
	ret = changed ? rtl9303_apply_bridge(priv) : 0;
	if (ret) {
		for (p = 0; p < RTL9303_PORTS; p++)
			if (changed & BIT(p))
				priv->ports[p].filtering = !filtering;
		rtl9303_rollback(priv);
	}
	mutex_unlock(&priv->table_lock);
	return ret;
}

static int rtl9303_vlan_protocol(struct dsa_switch *ds, int port, u16 proto,
				 struct netlink_ext_ack *extack)
{
	struct rtl9303 *priv = ds->priv;
	u8 bridge = priv->ports[port].bridge;
	u32 changed = 0;
	u16 old_proto;
	int p, ret;

	if (!bridge)
		return 0;
	mutex_lock(&priv->table_lock);
	old_proto = priv->ports[port].vlan_proto;
	for (p = 0; p < RTL9303_PORTS; p++) {
		if (priv->ports[p].bridge != bridge || priv->ports[p].vlan_proto == proto)
			continue;
		priv->ports[p].vlan_proto = proto;
		changed |= BIT(p);
	}
	ret = changed ? rtl9303_apply_bridge(priv) : 0;
	if (ret) {
		for (p = 0; p < RTL9303_PORTS; p++)
			if (changed & BIT(p))
				priv->ports[p].vlan_proto = old_proto;
		rtl9303_rollback(priv);
	}
	mutex_unlock(&priv->table_lock);
	return ret;
}

static int rtl9303_vlan_update(struct dsa_switch *ds, int port,
			       const struct switchdev_obj_port_vlan *vlan, bool add)
{
	struct dsa_port *dp = dsa_to_port(ds, port);
	struct rtl9303 *priv = ds->priv;
	struct rtl9303_port *state = &priv->ports[port];
	struct rtl9303_vlan *cfg;
	u32 old_members, old_untagged, svl;
	u16 old_pvid;
	int ret;

	/* The CPU link transports bridge VLANs inside its service tag. */
	if (!dp->user || !vlan->vid || vlan->vid >= VLAN_VID_MASK)
		return 0;
	mutex_lock(&priv->table_lock);
	if (!vlan->obj.orig_dev) {
		u16 old_uppers = state->vlan_uppers;

		if (add)
			state->vlan_uppers++;
		else if (state->vlan_uppers)
			state->vlan_uppers--;
		ret = 0;
		if (state->filtering && (!!old_uppers != !!state->vlan_uppers))
			ret = rtl9303_apply_bridge(priv);
		if (ret) {
			state->vlan_uppers = old_uppers;
			rtl9303_rollback(priv);
		}
		goto out;
	}
	ret = 0;
	if (vlan->obj.orig_dev != dp->user || !state->bridge)
		goto out;
	cfg = &priv->vlans[vlan->vid];
	old_members = cfg->members;
	old_untagged = cfg->untagged;
	old_pvid = state->pvid;
	if (add)
		cfg->members |= BIT(port);
	else
		cfg->members &= ~BIT(port);
	if (add && (vlan->flags & BRIDGE_VLAN_INFO_UNTAGGED))
		cfg->untagged |= BIT(port);
	else
		cfg->untagged &= ~BIT(port);
	if (add && (vlan->flags & BRIDGE_VLAN_INFO_PVID))
		state->pvid = vlan->vid;
	else if (state->pvid == vlan->vid)
		state->pvid = 0;
	if (state->filtering && (cfg->members != old_members ||
				 cfg->untagged != old_untagged || state->pvid != old_pvid) &&
	    (priv->vlan_offload || rtl9303_vlan_offload_mask(priv, &svl)))
		ret = rtl9303_apply_bridge(priv);
	if (ret) {
		cfg->members = old_members;
		cfg->untagged = old_untagged;
		state->pvid = old_pvid;
		rtl9303_rollback(priv);
	}
out:
	mutex_unlock(&priv->table_lock);
	return ret;
}

static int rtl9303_vlan_add(struct dsa_switch *ds, int port,
			    const struct switchdev_obj_port_vlan *vlan,
			    struct netlink_ext_ack *extack)
{
	return rtl9303_vlan_update(ds, port, vlan, true);
}

static int rtl9303_vlan_del(struct dsa_switch *ds, int port,
			    const struct switchdev_obj_port_vlan *vlan)
{
	return rtl9303_vlan_update(ds, port, vlan, false);
}

static void rtl9303_fast_age(struct dsa_switch *ds, int port)
{
	struct rtl9303 *priv = ds->priv;
	int ret;

	mutex_lock(&priv->table_lock);
	ret = rtl9303_flush_port(priv, port);
	if (ret) {
		rtl9303_stop(priv);
		dev_err(ds->dev, "FDB flush failed: %d; LAN MAC stop requested\n", ret);
	}
	mutex_unlock(&priv->table_lock);
}

static int rtl9303_ageing_time(struct dsa_switch *ds, unsigned int msec)
{
	struct rtl9303 *priv = ds->priv;

	return regmap_update_bits(priv->map, 0x8fdc, GENMASK(20, 0),
				 min_t(u32, (msec / 100 + 6) / 7, 0x1fffff));
}

/* RTL930x uses two four-way hash buckets. Match the OEM hashIdx_get,
 * including bits 55..59 in BOTH algorithms (some older upstream versions
 * mistakenly used seed << 55 for the second algorithm).
 */
static void rtl9303_hash(u64 seed, u32 algo, u16 bucket[2])
{
	u32 h1 = (seed >> 11) & 0x7ff, h2 = (seed >> 33) & 0x7ff;
	u32 common = ((seed >> 55) & 0x1f) ^ ((seed >> 44) & 0x7ff) ^
		     ((seed >> 22) & 0x7ff) ^ (seed & 0x7ff);
	u32 k0 = common ^ h1 ^ h2;
	u32 k1 = common ^ ((h1 & 0x1f) << 6 | h1 >> 5) ^
		 ((h2 & 0x3f) << 5 | h2 >> 6);

	bucket[0] = algo & BIT(0) ? k1 : k0;
	bucket[1] = (algo & BIT(1) ? k1 : k0) + 2048;
}

static int rtl9303_fdb_find(struct rtl9303 *priv, const unsigned char *addr,
			   u16 fid, bool add, u32 entry[3])
{
	u64 seed = ether_addr_to_u64(addr) | ((u64)fid << 48);
	u32 mac0 = get_unaligned_be32(addr), mac1 = get_unaligned_be16(addr + 4);
	u16 bucket[2];
	u32 algo;
	int i, index, empty = -1, ret;

	ret = regmap_read(priv->map, 0x8fd8, &algo);
	if (ret)
		return ret;
	rtl9303_hash(seed, algo, bucket);
	for (i = 0; i < 8; i++) {
		index = bucket[i / 4] * 4 + i % 4;
		ret = rtl9303_table(priv, 2, 0, index, entry, 3, false);
		if (ret)
			return ret;
		if (!(entry[2] & BIT(31))) {
			if (empty < 0)
				empty = index;
		} else if (entry[0] == mac0 && entry[1] == ((mac1 << 16) | fid)) {
			return index;
		}
	}
	if (algo & BIT(12)) {
		for (i = 0; i < 64; i++) {
			ret = rtl9303_table(priv, 2, 1, i, entry, 3, false);
			if (ret)
				return ret;
			if (!(entry[2] & BIT(31))) {
				if (empty < 0)
					empty = RTL9303_L2_ENTRIES + i;
			} else if (entry[0] == mac0 && entry[1] == ((mac1 << 16) | fid)) {
				return RTL9303_L2_ENTRIES + i;
			}
		}
	}
	/* Search all eight candidates and enabled CAM before using a slot, otherwise
	 * a MAC already in the second bucket could be installed twice.
	 */
	if (!add)
		return -ENOENT;
	if (empty < 0)
		return -ENOSPC;
	memset(entry, 0, 3 * sizeof(*entry));
	return empty;
}

static int rtl9303_fdb_write(struct rtl9303 *priv, int port, const u8 *addr,
			     u16 key, u16 vid, bool add)
{
	u32 entry[3];
	int index;

	index = rtl9303_fdb_find(priv, addr, key, add, entry);
	if (index < 0)
		return !add && index == -ENOENT ? 0 : index;
	if (!add && ((entry[2] >> 20) & 0x3ff) != (u32)port)
		return 0;
	entry[0] = add ? get_unaligned_be32(addr) : 0;
	entry[1] = add ? ((u32)get_unaligned_be16(addr + 4) << 16) | key : 0;
	entry[2] = add ? BIT(31) | (port << 20) | (3 << 17) | BIT(14) | vid : 0;
	return rtl9303_table(priv, 2, index / RTL9303_L2_ENTRIES,
			     index % RTL9303_L2_ENTRIES, entry, 3, true);
}

static u16 rtl9303_fdb_key(struct rtl9303 *priv, const struct rtl9303_fdb_entry *entry,
			   u32 forwarding, u16 *hw_vid)
{
	u32 bridge = 0, members;
	int p;

	*hw_vid = 0;
	for (p = 0; p < RTL9303_PORTS; p++)
		if (priv->ports[p].bridge == entry->bridge)
			bridge |= BIT(p);
	bridge &= forwarding;
	if (!bridge || (entry->port != priv->cpu_port && !(bridge & BIT(entry->port))))
		return 0;

	if (!priv->ports[__ffs(bridge)].filtering)
		return RTL9303_FID_BASE + entry->bridge;
	if (!entry->vid || entry->vid >= VLAN_VID_MASK)
		return 0;
	members = priv->vlans[entry->vid].members & bridge;
	if (!members || (entry->port != priv->cpu_port && !(members & BIT(entry->port))))
		return 0;
	*hw_vid = entry->vid;
	return entry->vid;
}

/* Several Linux VIDs (notably 0 and the default PVID) may refer to
 * one SVL row. Keep the most recently installed surviving destination.
 */
static int rtl9303_fdb_remove(struct rtl9303 *priv, struct rtl9303_fdb_entry *old)
{
	struct rtl9303_fdb_entry *entry;

	if (!old->hw_vid) {
		list_for_each_entry_reverse(entry, &priv->fdb, list) {
			if (entry == old || entry->key != old->key ||
			    !ether_addr_equal(entry->addr, old->addr))
				continue;
			if (entry->port == old->port)
				return 0;
			return rtl9303_fdb_write(priv, entry->port, entry->addr,
						 entry->key, entry->hw_vid, true);
		}
	}
	return rtl9303_fdb_write(priv, old->port, old->addr, old->key, 0, false);
}

/* Hold bridge/host entries across fallback and restore them as soon as
 * their domain can use the hardware again. Remove old keys before adding
 * new ones, since a customer's IVL key can otherwise alias a shared FID.
 */
static int rtl9303_fdb_sync(struct rtl9303 *priv, u32 forwarding)
{
	struct rtl9303_fdb_entry *entry;
	u16 key, vid;
	int ret;

	list_for_each_entry(entry, &priv->fdb, list) {
		key = rtl9303_fdb_key(priv, entry, forwarding, &vid);
		if (!entry->key || (entry->key == key && entry->hw_vid == vid))
			continue;
		ret = rtl9303_fdb_remove(priv, entry);
		if (ret)
			return ret;
		entry->key = 0;
	}
	list_for_each_entry(entry, &priv->fdb, list) {
		key = rtl9303_fdb_key(priv, entry, forwarding, &vid);
		if (!key || entry->key)
			continue;
		ret = rtl9303_fdb_write(priv, entry->port, entry->addr, key, vid, true);
		if (ret)
			return ret;
		entry->key = key;
		entry->hw_vid = vid;
	}
	return 0;
}

static int rtl9303_fdb_update(struct dsa_switch *ds, int port,
			      const unsigned char *addr, u16 vid,
			      struct dsa_db db, bool add)
{
	struct rtl9303 *priv = ds->priv;
	struct rtl9303_fdb_entry *entry, *located = NULL;
	struct rtl9303_fdb_entry desired = {
		.port = port,
		.vid = vid,
	};
	u16 key, hw_vid;
	int ret = 0;

	/* Standalone traffic is deliberately flooded to the external CPU.
	 * There is no hardware bridge FID for DSA_DB_PORT host entries, so
	 * treating these requests as successful avoids rejecting normal host
	 * learning notifications from the software bridge.
	 */
	if (db.type == DSA_DB_PORT)
		return 0;
	if (db.type != DSA_DB_BRIDGE || !db.bridge.num || db.bridge.num > RTL9303_BRIDGES)
		return -EOPNOTSUPP;
	desired.bridge = db.bridge.num;
	guard(mutex)(&priv->table_lock);
	list_for_each_entry(entry, &priv->fdb, list) {
		if (entry->bridge == desired.bridge && entry->vid == vid &&
		    ether_addr_equal(entry->addr, addr)) {
			located = entry;
			break;
		}
	}
	if (!add) {
		if (!located || located->port != port)
			return 0;
		if (located->key)
			ret = rtl9303_fdb_remove(priv, located);
		if (!ret) {
			list_del(&located->list);
			kfree(located);
		}
		return ret;
	}

	key = rtl9303_fdb_key(priv, &desired, priv->tag_data.fwd_mask, &hw_vid);
	if (located && located->key && located->key != key) {
		ret = rtl9303_fdb_remove(priv, located);
		if (ret)
			return ret;
		located->key = 0;
	}
	entry = located ?: kzalloc_obj(*entry);
	if (!entry)
		return -ENOMEM;
	if (key)
		ret = rtl9303_fdb_write(priv, port, addr, key, hw_vid, true);
	if (ret) {
		if (!located)
			kfree(entry);
		return ret;
	}
	ether_addr_copy(entry->addr, addr);
	entry->key = key;
	entry->hw_vid = hw_vid;
	entry->port = port;
	entry->vid = vid;
	entry->bridge = desired.bridge;
	if (located)
		list_move_tail(&entry->list, &priv->fdb);
	else
		list_add_tail(&entry->list, &priv->fdb);
	return 0;
}

static int rtl9303_fdb_add(struct dsa_switch *ds, int port, const unsigned char *addr,
			  u16 vid, struct dsa_db db)
{
	return rtl9303_fdb_update(ds, port, addr, vid, db, true);
}

static int rtl9303_fdb_del(struct dsa_switch *ds, int port, const unsigned char *addr,
			  u16 vid, struct dsa_db db)
{
	return rtl9303_fdb_update(ds, port, addr, vid, db, false);
}

static int rtl9303_fdb_dump(struct dsa_switch *ds, int port,
			   dsa_fdb_dump_cb_t *cb, void *data)
{
	struct rtl9303 *priv = ds->priv;
	unsigned char addr[ETH_ALEN];
	u32 entry[3];
	int i, ret = 0;
	u16 fid;
	bool native;

	mutex_lock(&priv->table_lock);
	if (!priv->bridge_valid || !(priv->tag_data.fwd_mask & BIT(port)))
		goto out;
	native = priv->vlan_offload & BIT(port);
	fid = RTL9303_FID_BASE + priv->ports[port].bridge;
	for (i = 0; i < RTL9303_L2_ENTRIES + 64; i++) {
		u16 key;

		ret = rtl9303_table(priv, 2, i / RTL9303_L2_ENTRIES,
				    i % RTL9303_L2_ENTRIES, entry, 3, false);
		if (ret)
			break;
		if (!(entry[2] & BIT(31)) || (entry[0] & BIT(24)) ||
		    (entry[2] & (BIT(30) | BIT(12))) ||
		    ((entry[2] >> 20) & 0x3ff) != (u32)port)
			continue;
		key = entry[1] & VLAN_VID_MASK;
		if (native ? !(priv->vlans[key].hw_members & BIT(port)) : key != fid)
			continue;
		put_unaligned_be32(entry[0], addr);
		put_unaligned_be16(entry[1] >> 16, addr + 4);
		ret = cb(addr, native ? key : 0, !!(entry[2] & BIT(14)), data);
		if (ret)
			break;
		cond_resched();
	}
out:
	mutex_unlock(&priv->table_lock);
	return ret;
}

/* Clear entries for managed ports and stale service-domain keys. */
static int rtl9303_fdb_reset(struct rtl9303 *priv)
{
	u32 entry[3], mask = priv->user_mask | BIT(priv->cpu_port);
	int engine, i, port, ret;
	u16 fid;
	bool owned;

	for (engine = 0; engine < 2; engine++) {
		for (i = 0; i < (engine ? 64 : RTL9303_L2_ENTRIES); i++) {
			ret = rtl9303_table(priv, 2, engine, i, entry, 3, false);
			if (ret)
				return ret;
			if (!(entry[2] & BIT(31)))
				continue;
			fid = entry[1] & 0xfff;
			owned = fid > RTL9303_FID_BASE && fid <= RTL9303_FID_BASE + RTL9303_BRIDGES;
			if (!owned && (fid & 0xf00) >= RTL9303_VID_BASE)
				owned = ((fid >> 5) & 7) == priv->ds.index &&
					(priv->user_mask & BIT(fid & 31));
			port = (entry[2] >> 20) & 0x3ff;
			if (!owned && !(entry[0] & BIT(24)) &&
			    !(entry[2] & (BIT(30) | BIT(12))) && port < RTL9303_PORTS)
				owned = mask & BIT(port);
			if (!owned)
				continue;
			memset(entry, 0, sizeof(entry));
			ret = rtl9303_table(priv, 2, engine, i, entry, 3, true);
			if (ret)
				return ret;
			cond_resched();
		}
	}
	return 0;
}

static int rtl9303_port_mtu(struct dsa_switch *ds, int port, int mtu)
{
	struct rtl9303 *priv = ds->priv;
	u32 len = mtu + ETH_HLEN + 2 * VLAN_HLEN + ETH_FCS_LEN;

	/* The external CPU path needs room for its private tag as well as
	 * two customer tags.
	 */
	if (port == priv->cpu_port)
		len += VLAN_HLEN;
	if (len > RTL9303_MAX_FRAME)
		return -EINVAL;
	return regmap_update_bits(priv->map, RTL9303_MAC_MAX_LEN(port),
				 GENMASK(27, 0), len | (len << 14));
}

static int rtl9303_port_max_mtu(struct dsa_switch *ds, int port)
{
	return RTL9303_MAX_FRAME - ETH_HLEN - 3 * VLAN_HLEN - ETH_FCS_LEN;
}

static int rtl9303_config_port(struct rtl9303 *priv, int port)
{
	struct regmap *map = priv->map;
	bool cpu = port == priv->cpu_port;
	unsigned int shift = (port % 16) * 2;
	int ret;

	ret = regmap_update_bits(map, RTL9303_MAC_CTRL(port), RTL9303_MAC_RX_TX, 0);
	if (ret)
		return ret;
	/* Recognize the private S-tag only on the CPU link. Customer VLANs
	 * remain opaque, even when a customer sends an 802.1ad frame.
	 */
	ret = regmap_update_bits(map, 0x327c + port * 64, 0xf, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x3280 + port * 64, 0xf,
				 cpu ? BIT(RTL9303_TPID_SLOT) : 0);
	if (ret)
		return ret;
	/* Accept only service-tagged traffic from the CPU; user packets have
	 * no recognized outer tag and receive their own service PVID.
	 */
	ret = regmap_update_bits(map, RTL9303_VLAN_AFT(port), 0xf, cpu ? 7 : 0xb);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x82d8 + port * 4, GENMASK(27, 14),
				 cpu ? 0 : (rtl9303_vid(&priv->ds, port) << 16));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x834c + port * 4, 0xf, 0xf);
	if (ret)
		return ret;
	/* Keep the source service VID on CPU egress, rather than rewriting it
	 * from the learned destination's aggregation VID.
	 */
	ret = regmap_update_bits(map, 0x8e60 + port * 4, 7, 0);
	if (ret)
		return ret;
	/* Keep customer data unchanged; outer tag insertion/removal follows
	 * the VLAN membership/untag table. Force our chosen outer TPID.
	 */
	ret = regmap_update_bits(map, RTL9303_TAG_STATUS(port), 0xff,
				 RTL9303_TAG_C_KEEP_EGRESS | RTL9303_TAG_C_KEEP_INGRESS |
				 (cpu ? FIELD_PREP(RTL9303_TAG_S_MODE, RTL9303_TAG_S_INSERT) : 0));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, RTL9303_EGR_TPID_CTRL(port), 0x3f,
				 (RTL9303_TPID_SLOT << 4) | RTL9303_ITPID_KEEP);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x83c0 + (port / 16) * 4,
				 3 << shift, BIT(shift));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x83c8, BIT(port), BIT(port));
	if (ret)
		return ret;
	/* Start with learning disabled until bridge state is installed. */
	ret = regmap_update_bits(map, 0x8fec + (port / 16) * 4, 3 << shift, 2 << shift);
	if (ret)
		return ret;
	shift = (port % 10) * 3;
	ret = regmap_update_bits(map, 0x8ff4 + (port / 10) * 4, 7 << shift, 0);
	if (ret)
		return ret;
	/* Moving dynamic MACs must relearn without trapping to internal CPU 28.
	 * Static entries stay under bridge/FDB control.
	 */
	ret = regmap_update_bits(map, 0x9000 + (port / 10) * 4, 7 << shift, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x900c, BIT(port), BIT(port));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x9010 + (port / 10) * 4, 7 << shift, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x901c, BIT(port), 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x904c, BIT(port), 0);
	if (ret)
		return ret;
	/* Management traps target the internal CPU (28), which isn't wired
	 * to Linux. Forward these packets through the service VLAN instead.
	 */
	ret = regmap_update_bits(map, 0x9e7c + (port / 10) * 4, 7 << shift, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x9efc + (port / 10) * 4, 7 << shift, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, 0x9f08 + (port / 10) * 4, 7 << shift, 0);
	if (ret)
		return ret;
	ret = rtl9303_port_mtu(&priv->ds, port, ETH_DATA_LEN);
	if (ret)
		return ret;
	ret = rtl9303_isolate(priv, port, cpu ? priv->user_mask : BIT(priv->cpu_port));
	if (ret)
		return ret;
	return rtl9303_stp(priv, port, 0, 3);
}

static int rtl9303_led_init(struct dsa_switch *ds, struct rtl9303 *priv)
{
	struct device_node *node;
	u8 leds_in_set[4] = {};
	u32 set_config[4], mask = 0, mode = 1;
	char set_name[16];
	int ret, set, i;

	node = of_find_compatible_node(NULL, NULL, "realtek,rtl9300-leds");
	if (!node)
		return 0;

	for (set = 0; set < ARRAY_SIZE(leds_in_set); set++) {
		int count, led;

		ret = regmap_write(priv->map, RTL9303_LED_SET0_0 - set * 8, 0);
		if (ret)
			goto out;
		ret = regmap_write(priv->map, RTL9303_LED_SET0_0 - 4 - set * 8, 0);
		if (ret)
			goto out;

		snprintf(set_name, sizeof(set_name), "led_set%d", set);
		count = of_property_count_u32_elems(node, set_name);
		if (count <= 0 || count > ARRAY_SIZE(set_config)) {
			if (count != -EINVAL)
				dev_warn(ds->dev, "%s has invalid LED count %d\n",
					 set_name, count);
			continue;
		}

		ret = of_property_read_u32_array(node, set_name, set_config, count);
		if (ret)
			goto out;
		leds_in_set[set] = count;
		for (i = 0, led = count - 1; led >= 0; led--, i++) {
			unsigned int reg = RTL9303_LED_SET_REG(set, led);
			unsigned int shift = RTL9303_LED_SHIFT(led);
			u32 led_mask = 0xffffU << shift;

			ret = regmap_update_bits(priv->map, reg, led_mask,
					 (set_config[i] & 0xffff) << shift);
			if (ret)
				goto out;
		}
	}

	for (i = 0; i < RTL9303_PORTS; i++) {
		struct rtl9303_port *port = &priv->ports[i];
		unsigned int pos, reg;
		u32 field;

		if (!(priv->user_mask & BIT(i)) || !port->led_valid ||
		    !leds_in_set[port->led_set])
			continue;
		pos = (i << 1) % 32;
		field = 3U << pos;
		ret = regmap_update_bits(priv->map, RTL9303_LED_PORT_NUM(i), field,
					 (leds_in_set[port->led_set] - 1) << pos);
		if (ret)
			goto out;
		reg = RTL9303_LED_PORT_COPR_SET(i);
		ret = regmap_update_bits(priv->map, reg, field,
					 port->led_set << pos);
		if (ret)
			goto out;
		reg = RTL9303_LED_PORT_FIB_SET(i);
		ret = regmap_update_bits(priv->map, reg, field,
					 port->led_set << pos);
		if (ret)
			goto out;
		mask |= BIT(i);
	}
	if (!mask) {
		ret = 0;
		goto out;
	}

	of_property_read_u32(node, "realtek,led-mode", &mode);
	ret = regmap_update_bits(priv->map, RTL9303_LED_GLOBAL, GENMASK(1, 0),
				 mode & GENMASK(1, 0));
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL9303_LED_GLOBAL,
				 RTL9303_LED_ACTIVE_LOW,
				 of_property_read_bool(node, "active-low") ? 0 :
				 RTL9303_LED_ACTIVE_LOW);
	if (ret)
		goto out;
	ret = regmap_write(priv->map, RTL9303_LED_PORT_COPR_MASK, mask);
	if (ret)
		goto out;
	ret = regmap_write(priv->map, RTL9303_LED_PORT_FIB_MASK, mask);
	if (ret)
		goto out;
	ret = regmap_write(priv->map, RTL9303_LED_PORT_COMBO_MASK, mask);
out:
	of_node_put(node);
	return ret;
}

static int rtl9303_setup(struct dsa_switch *ds)
{
	struct rtl9303 *priv = ds->priv;
	struct dsa_port *dp;
	u32 led_set, mask;
	int ret, i;

	if (ds->index > 7)
		return -EINVAL;
	priv->cpu_port = -1;
	dsa_switch_for_each_port(dp, ds) {
		if (dp->index >= RTL9303_PORTS)
			return -EINVAL;
		if (dsa_port_is_cpu(dp)) {
			if (priv->cpu_port >= 0)
				return -EINVAL;
			priv->cpu_port = dp->index;
		} else if (dsa_port_is_user(dp)) {
			priv->user_mask |= BIT(dp->index);
			if (!of_property_read_u32(dp->dn, "led-set", &led_set)) {
				if (led_set >= 4)
					return dev_err_probe(ds->dev, -EINVAL,
						     "port %d has invalid LED set %u\n",
						     dp->index, led_set);
				priv->ports[dp->index].led_set = led_set;
				priv->ports[dp->index].led_valid = true;
			}
		}
	}
	if (priv->cpu_port < 0 || !priv->user_mask)
		return dev_err_probe(ds->dev, -EINVAL, "CPU and user ports are required\n");
	mask = priv->user_mask | BIT(priv->cpu_port);
	ds->fdb_isolation = true;
	ds->assisted_learning_on_cpu_port = true;
	ds->configure_vlan_while_not_filtering = true;
	ds->max_num_bridges = RTL9303_BRIDGES;
	mutex_lock(&priv->table_lock);
	for (i = 0; i < RTL9303_PORTS; i++) {
		if (!(mask & BIT(i)))
			continue;
		ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(i), RTL9303_MAC_RX_TX, 0);
		if (ret)
			goto out;
	}
	ret = regmap_update_bits(priv->map, RTL9303_TAG_TPID(RTL9303_TPID_SLOT),
				 GENMASK(31, 16), (u32)ETH_P_8021AD << 16);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL9303_TAG_TPID(RTL9303_C_TPID_SLOT),
				 GENMASK(15, 0), ETH_P_8021Q);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL9303_TAG_TPID(RTL9303_AD_TPID_SLOT),
				 GENMASK(15, 0), ETH_P_8021AD);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, 0x9064, mask, mask);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, 0x9068, mask, mask);
	if (ret)
		goto out;
	/* RX multicast goes only to Linux for snooping/MDB replication. TX
	 * multicast reaches the sole user member of its directed TX VLAN.
	 * Neither profile enables L3 routing or a management CPU trap.
	 */
	for (i = 0; i < 5; i++) {
		ret = regmap_write(priv->map, 0x9c60 + RTL9303_PROFILE * 20 + i * 4,
				   i < 2 ? 0 : BIT(priv->cpu_port));
		if (ret)
			goto out;
		ret = regmap_write(priv->map, 0x9c60 + RTL9303_TX_PROFILE * 20 + i * 4,
				   i < 2 ? 0 : mask);
		if (ret)
			goto out;
	}
	/* Max learning count, forward on a full table. The OEM register
	 * description places CONSTRT_NUM at bit 3, not bit 2.
	 */
	ret = regmap_update_bits(priv->map, 0x909c, GENMASK(17, 0), 0x7fff << 3);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, 0x8fd8, GENMASK(10, 8), 0);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, 0x8fdc, BIT(25) | BIT(21), 0);
	if (ret)
		goto out;
	for (i = 0; i < RTL9303_PORTS; i++) {
		if (!(mask & BIT(i)))
			continue;
		ret = rtl9303_config_port(priv, i);
		if (ret)
			goto out;
		priv->ports[i].stp = BR_STATE_FORWARDING;
		priv->ports[i].flags = BR_FLOOD | BR_BCAST_FLOOD | BR_MCAST_FLOOD;
		ret = regmap_update_bits(priv->map, 0x90a4 + i * 4,
					 GENMASK(17, 0), 0x7fff << 3);
		if (ret)
			goto out;
		ret = regmap_update_bits(priv->map, 0x8fe0, BIT(i), BIT(i));
		if (ret)
			goto out;
	}
	ret = rtl9303_vlan_reset(priv);
	if (ret)
		goto out;
	ret = rtl9303_fdb_reset(priv);
	if (ret)
		goto out;
	ret = rtl9303_led_init(ds, priv);
	if (ret)
		goto out;
	ret = rtl9303_apply_bridge(priv);
	if (ret)
		goto out;
	ret = rtl9303_ivc_setup(priv);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(priv->cpu_port),
				 RTL9303_MAC_RX_TX, RTL9303_MAC_RX_TX);
out:
	if (ret && priv->cpu_ivc && rtl9303_ivc_release(priv))
		dev_err(ds->dev, "failed to release conduit VLAN conversion\n");
	if (ret)
		for (i = 0; i < RTL9303_PORTS; i++)
			if (mask & BIT(i))
				regmap_update_bits(priv->map, RTL9303_MAC_CTRL(i), RTL9303_MAC_RX_TX, 0);
	mutex_unlock(&priv->table_lock);
	if (!ret) {
		dsa_switch_for_each_user_port(dp, ds)
			rtl9303_update_stats(priv, dp->index);
		schedule_delayed_work(&priv->stats_work, RTL9303_STATS_INTERVAL);
	}
	return ret;
}

static enum dsa_tag_protocol rtl9303_tag_protocol(struct dsa_switch *ds, int port,
						enum dsa_tag_protocol conduit_proto)
{
	return DSA_TAG_PROTO_RTL9303_8021AD;
}

static int rtl9303_fill_pcs(struct phylink_config *config,
			    struct phylink_pcs **pcs, unsigned int count)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);

	return fwnode_phylink_pcs_parse(of_fwnode_handle(dp->dn), pcs, count);
}

static void rtl9303_get_caps(struct dsa_switch *ds, int port,
			     struct phylink_config *config)
{
	struct dsa_port *dp = dsa_to_port(ds, port);
	phy_interface_t interface;
	int ret;

	config->mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE |
		MAC_10 | MAC_100 | MAC_1000FD | MAC_2500FD;
	ret = of_get_phy_mode(dp->dn, &interface);
	if (!ret && (interface == PHY_INTERFACE_MODE_USXGMII ||
		     interface == PHY_INTERFACE_MODE_10GBASER)) {
		config->mac_capabilities |= MAC_5000FD | MAC_10000FD;
		__set_bit(PHY_INTERFACE_MODE_USXGMII, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_10GBASER, config->supported_interfaces);
	} else {
		__set_bit(PHY_INTERFACE_MODE_SGMII, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_2500BASEX, config->supported_interfaces);
	}
	config->num_possible_pcs = fwnode_phylink_pcs_count(of_fwnode_handle(dp->dn));
	if (config->num_possible_pcs) {
		config->fill_available_pcs = rtl9303_fill_pcs;
		bitmap_copy(config->pcs_interfaces, config->supported_interfaces,
			    PHY_INTERFACE_MODE_MAX);
	}
}

static void rtl9303_mac_config(struct phylink_config *config, unsigned int mode,
			       const struct phylink_link_state *state)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct rtl9303 *priv = dp->ds->priv;
	int ret;

	/* The shared Otto PCS provider programs and calibrates the SerDes.  Drop
	 * any stale force mode before an in-band link is negotiated.
	 */
	ret = regmap_write(priv->map, RTL9303_MAC_FORCE(dp->index), 0);
	if (ret)
		dev_err_ratelimited(dp->ds->dev, "port %d MAC configuration failed: %d\n",
				    dp->index, ret);
}

static void rtl9303_mac_link_down(struct phylink_config *config, unsigned int mode,
				  phy_interface_t interface)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct rtl9303 *priv = dp->ds->priv;
	int ret;

	mutex_lock(&priv->table_lock);
	/* The USXGMII PCS reads the MAC link-status mirror.  Forcing this
	 * mirror down would make phylink wait forever for PCS link-up.  Stop
	 * traffic using the RX/TX gates and let in-band status reach the MAC.
	 */
	ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(dp->index),
				 RTL9303_MAC_RX_TX, 0);
	if (!ret)
		ret = regmap_update_bits(priv->map, RTL9303_MAC_FORCE(dp->index),
					 RTL9303_FORCE_EN | RTL9303_FORCE_LINK, 0);
	if (!ret)
		ret = rtl9303_flush_port(priv, dp->index);
	if (ret)
		dev_err_ratelimited(dp->ds->dev, "port %d link-down failed: %d\n", dp->index, ret);
	mutex_unlock(&priv->table_lock);
}

static void rtl9303_mac_link_up(struct phylink_config *config, struct phy_device *phy,
				unsigned int mode, phy_interface_t interface,
				int speed, int duplex, bool tx_pause, bool rx_pause)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct rtl9303 *priv = dp->ds->priv;
	u32 value = RTL9303_FORCE_LINK | RTL9303_FORCE_FC;
	int code, ret;

	if (dp->index == priv->cpu_port || phy)
		value |= RTL9303_FORCE_EN;

	switch (speed) {
	case SPEED_10:
		code = 0;
		break;
	case SPEED_100:
		code = 1;
		break;
	case SPEED_1000:
		code = 2;
		break;
	case SPEED_2500:
		code = 5;
		break;
	case SPEED_5000:
		code = 6;
		break;
	case SPEED_10000:
		code = 4;
		break;
	default:
		return;
	}
	value |= FIELD_PREP(RTL9303_SPEED, code);
	if (duplex == DUPLEX_FULL)
		value |= RTL9303_DUPLEX;
	if (tx_pause)
		value |= RTL9303_TX_PAUSE;
	if (rx_pause)
		value |= RTL9303_RX_PAUSE;
	ret = regmap_update_bits(priv->map, RTL9303_MAC_FORCE(dp->index), GENMASK(9, 0), value);
	if (!ret)
		ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(dp->index),
					 RTL9303_MAC_RX_TX, RTL9303_MAC_RX_TX);
	if (ret)
		dev_err_ratelimited(dp->ds->dev, "port %d link-up failed: %d\n", dp->index, ret);
}

static int rtl9303_port_enable(struct dsa_switch *ds, int port, struct phy_device *phy)
{
	struct rtl9303 *priv = ds->priv;

	int ret;

	mutex_lock(&priv->table_lock);
	if (!priv->bridge_valid) {
		ret = rtl9303_apply_bridge(priv);
		if (ret)
			goto out;
	}
	ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(port),
				 RTL9303_MAC_RX_TX, RTL9303_MAC_RX_TX);
	if (!ret)
		priv->enabled |= BIT(port);
out:
	mutex_unlock(&priv->table_lock);
	return ret;
}

static void rtl9303_port_disable(struct dsa_switch *ds, int port)
{
	struct rtl9303 *priv = ds->priv;
	int ret;

	/* DSA also calls this for every unused port, including MoCA. */
	if (!(priv->user_mask & BIT(port)) && port != priv->cpu_port)
		return;
	mutex_lock(&priv->table_lock);
	priv->enabled &= ~BIT(port);
	ret = regmap_update_bits(priv->map, RTL9303_MAC_CTRL(port), RTL9303_MAC_RX_TX, 0);
	if (!ret)
		ret = rtl9303_flush_port(priv, port);
	if (ret)
		dev_err_ratelimited(ds->dev, "port %d disable failed: %d\n", port, ret);
	mutex_unlock(&priv->table_lock);
}

static const struct phylink_mac_ops rtl9303_mac_ops = {
	.mac_config = rtl9303_mac_config,
	.mac_link_down = rtl9303_mac_link_down,
	.mac_link_up = rtl9303_mac_link_up,
};

static const struct dsa_switch_ops rtl9303_switch_ops = {
	.get_tag_protocol = rtl9303_tag_protocol,
	.port_get_symmetric_vlan = rtl9303_get_symmetric_vlan,
	.setup = rtl9303_setup,
	.teardown = rtl9303_teardown,
	.get_stats64 = rtl9303_get_stats64,
	.port_bridge_join = rtl9303_bridge_join,
	.port_bridge_leave = rtl9303_bridge_leave,
	.port_stp_state_set = rtl9303_stp_state_set,
	.port_pre_bridge_flags = rtl9303_pre_bridge_flags,
	.port_bridge_flags = rtl9303_bridge_flags,
	.port_vlan_filtering = rtl9303_vlan_filtering,
	.port_vlan_protocol = rtl9303_vlan_protocol,
	.port_vlan_add = rtl9303_vlan_add,
	.port_vlan_del = rtl9303_vlan_del,
	.port_fast_age = rtl9303_fast_age,
	.set_ageing_time = rtl9303_ageing_time,
	.port_fdb_add = rtl9303_fdb_add,
	.port_fdb_del = rtl9303_fdb_del,
	.port_fdb_dump = rtl9303_fdb_dump,
	.phylink_get_caps = rtl9303_get_caps,
	.port_enable = rtl9303_port_enable,
	.port_disable = rtl9303_port_disable,
	.port_change_mtu = rtl9303_port_mtu,
	.port_max_mtu = rtl9303_port_max_mtu,
};

static void rtl9303_free_vlans(void *data)
{
	kvfree(data);
}

static int rtl9303_dsa_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *ports;
	struct rtl9303 *priv;
	struct phy_device *phy;
	int ret = 0;

	/* DSA can disable a user port permanently on a missing PHY. Wait for
	 * all three MDIO devices before registering any network interfaces.
	 */
	ports = of_get_child_by_name(dev->of_node, "ethernet-ports");
	if (!ports)
		return -EINVAL;
	for_each_available_child_of_node_scoped(ports, port) {
		struct device_node *phy_np = of_parse_phandle(port, "phy-handle", 0);

		if (!phy_np)
			continue;
		phy = of_phy_find_device(phy_np);
		of_node_put(phy_np);
		if (!phy) {
			ret = -EPROBE_DEFER;
			break;
		}
		put_device(&phy->mdio.dev);
	}
	of_node_put(ports);
	if (ret)
		return dev_err_probe(dev, ret, "waiting for LAN PHYs\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->map = dev_get_regmap(dev->parent, NULL);
	if (!priv->map)
		return -ENODEV;
	priv->vlans = kvcalloc(VLAN_N_VID, sizeof(*priv->vlans), GFP_KERNEL);
	if (!priv->vlans)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, rtl9303_free_vlans, priv->vlans);
	if (ret)
		return ret;
	INIT_LIST_HEAD(&priv->fdb);
	mutex_init(&priv->table_lock);
	for (int port = 0; port < RTL9303_PORTS; port++)
		spin_lock_init(&priv->stats[port].lock);
	INIT_DELAYED_WORK(&priv->stats_work, rtl9303_stats_poll);
	priv->ds.dev = dev;
	priv->ds.priv = priv;
	priv->ds.tagger_data = &priv->tag_data;
	priv->ds.num_ports = RTL9303_PORTS;
	priv->ds.ops = &rtl9303_switch_ops;
	priv->ds.phylink_mac_ops = &rtl9303_mac_ops;
	platform_set_drvdata(pdev, priv);
	return dsa_register_switch(&priv->ds);
}

static void rtl9303_dsa_remove(struct platform_device *pdev)
{
	struct rtl9303 *priv = platform_get_drvdata(pdev);

	dsa_unregister_switch(&priv->ds);
}

static void rtl9303_dsa_shutdown(struct platform_device *pdev)
{
	struct rtl9303 *priv = platform_get_drvdata(pdev);

	rtl9303_teardown(&priv->ds);
	dsa_switch_shutdown(&priv->ds);
}

static struct platform_driver rtl9303_dsa_driver = {
	.driver.name = "rtl9303-dsa",
	.probe = rtl9303_dsa_probe,
	.remove = rtl9303_dsa_remove,
	.shutdown = rtl9303_dsa_shutdown,
};
module_platform_driver(rtl9303_dsa_driver);

MODULE_ALIAS("platform:rtl9303-dsa");
MODULE_DESCRIPTION("RTL9303 external CPU DSA switch");
MODULE_LICENSE("GPL");
