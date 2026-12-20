// SPDX-License-Identifier: GPL-2.0-only
/* Giving the firmware a connection the bridge forwards between a radio and a
 * port.
 *
 * Where no kernel bridge flowtable owns a connection, learn it here. The
 * firmware has no MAC forwarder: it carries a connection as a 5-tuple rule that
 * changes neither addresses nor TTL. So the connection is learned here, from
 * bridge conntrack and the frames the bridge forwards: each direction gives
 * the port it arrives on and the address it is sent to, and once both
 * directions are known the rule is pushed from process context.
 *
 * A pushed connection stops reaching conntrack, so the firmware's traffic
 * reports keep the entry alive. The rule goes when the entry dies, when the
 * firmware reports it idle, when a port leaves the firmware, and when the
 * bridge learns an end station's address on a different port.
 */

#include <linux/cleanup.h>
#include <linux/etherdevice.h>
#include <linux/dsa/8021q.h>
#include <linux/hashtable.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/netfilter.h>
#include <linux/moduleparam.h>
#include <linux/netfilter_bridge.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/dsa.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_helper.h>
#include <net/switchdev.h>

#include "nss_drv.h"

#define NSS_BR_MAX_PRIORITY	15
#define NSS_BR_IDLE		(30 * HZ)
/* ponytail: a memory bound, not the firmware's table size */
#define NSS_BR_MAX		1024

enum nss_br_state {
	NSS_BR_LEARN,
	NSS_BR_READY,		/* both directions known, not yet pushed */
	NSS_BR_PUSHED,
	NSS_BR_SKIP,		/* not offloaded for the life of the entry */
};

enum nss_br_why {
	NSS_BR_PORT,		/* a port the firmware does not own */
	NSS_BR_VLAN,
	NSS_BR_CT,		/* translated or helped */
	NSS_BR_FULL,
	NSS_BR_FIRMWARE,
	NSS_BR_DYING,
	NSS_BR_IDLE_DROP,
	NSS_BR_MOVED,
	NSS_BR_GONE,		/* bridge membership or firmware path changed */
	NSS_BR_POLICY,		/* excluded by the firewall bridge scope */
	NSS_BR_WHY_MAX,
};

static const char *const nss_br_why_name[] = {
	"port", "vlan", "ct", "full", "firmware",
	"dying", "idle", "moved", "gone", "policy",
};

struct nss_br_conn {
	struct hlist_node hnode;
	struct rcu_head rcu;
	struct list_head todo;
	struct list_head gone_node;
	struct nf_conn *ct;
	struct nss_flow_br_dir dir[IP_CT_DIR_MAX];
	int ifindex[IP_CT_DIR_MAX];
	int peer_ifindex;
	int br_ifindex;
	u8 smac[IP_CT_DIR_MAX][ETH_ALEN];
	u8 seen;
	u8 state;
	bool moved;
	bool gone;
	u32 priority;
	u32 timeout;
	unsigned long used;
};

static DEFINE_HASHTABLE(nss_br_tbl, 8);
static DEFINE_SPINLOCK(nss_br_lock);
static struct nss_core *nss_br_core;
static u32 nss_br_n, nss_br_pushed, nss_br_why[NSS_BR_WHY_MAX];

static void nss_br_gc(struct work_struct *work);
static DECLARE_DELAYED_WORK(nss_br_work, nss_br_gc);

/* Serialize external kicks with the last cancellation during core stop. */
static bool nss_br_live;
/* A packet resolving a port across a withdrawal must retry from scratch. */
static u32 nss_br_epoch;
/* Serialises the passes that tend and free entries: the gc, the withdrawal
 * of one port's rules and the stop.
 */
static DEFINE_MUTEX(nss_br_tend_lock);
/* DSA user ports from SWITCHDEV_BRPORT_UNOFFLOADED to their next OFFLOADED
 * or unlink, by ifindex: their bridge number may be on its way to another
 * bridge, so nothing is learned on them.
 */
static DEFINE_XARRAY(nss_br_draining);
/* A port that could not be put in nss_br_draining, by ifindex, 0 for none:
 * until it settles every tag_8021q port drains. Written under rtnl.
 */
static int nss_br_drain_all;

static void nss_br_kick(void)
{
	guard(spinlock_bh)(&nss_br_lock);
	if (nss_br_live)
		mod_delayed_work(system_percpu_wq, &nss_br_work, 0);
}

/* With a firewall bridge selection, let its flowtable own the allowed
 * bridges. The fallback learner must not bypass an explicitly excluded one.
 */
static bool nss_br_enabled = true;

static int nss_br_set_enabled(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);

	if (!ret)
		nss_br_kick();
	return ret;
}

static const struct kernel_param_ops nss_br_enabled_ops = {
	.set = nss_br_set_enabled,
	.get = param_get_bool,
};
module_param_cb(bridge_offload, &nss_br_enabled_ops, &nss_br_enabled, 0600);
MODULE_PARM_DESC(bridge_offload, "Fallback bridge learning; firewall selections use nf_flowtable instead");


static struct nss_br_conn *nss_br_find(const struct nf_conn *ct)
{
	struct nss_br_conn *e;

	hash_for_each_possible_rcu(nss_br_tbl, e, hnode, (unsigned long)ct)
		if (e->ct == ct)
			return e;

	return NULL;
}

static u16 nss_br_dsa_tpid(enum dsa_tag_protocol proto)
{
	switch (proto) {
	case DSA_TAG_PROTO_VSC73XX_8021Q:
	case DSA_TAG_PROTO_QCA_8021Q:
		return ETH_P_8021Q;
	case DSA_TAG_PROTO_QCA_8021AD:
		return ETH_P_8021AD;
	default:
		return 0;
	}
}

/* The device a bridge port stands on, and the tag a VLAN or tag_8021q
 * switch port adds to it. NULL for stacked tags: the rule carries one
 * per side. ERR_PTR(-EAGAIN) for a tag_8021q switch port that its bridge
 * holds but DSA does not offload, or that is draining, on its way into or
 * out of the bridge: its bridge VID is not known until it settles. Sets *sw
 * to the external tag_8021q switch when unwrapped.
 */
static struct net_device *nss_br_real(struct net_device *dev, u16 *vid,
				      u16 *vtpid, struct dsa_switch **sw)
{
	*vid = 0;
	*vtpid = 0;
	*sw = NULL;

	if (is_vlan_dev(dev)) {
		*vid = vlan_dev_vlan_id(dev);
		*vtpid = ntohs(vlan_dev_vlan_proto(dev));
		dev = vlan_dev_real_dev(dev);
		if (is_vlan_dev(dev))
			return NULL;
	}

	if (dsa_user_dev_check(dev)) {
		struct dsa_port *dp = dsa_port_from_netdev(dev);
		const struct dsa_bridge *br;
		struct net_device *conduit;
		u16 tpid;

		if (IS_ERR(dp))
			return NULL;
		if (!dp->ds->tag_8021q_ctx && !dp->ds->ops->port_get_symmetric_vlan)
			return dev;
		if (strcmp(nss_br_core->fw->name, "12.5"))
			return NULL;
		if (*vtpid || !dp->cpu_dp || !dp->cpu_dp->tag_ops)
			return NULL;
		br = READ_ONCE(dp->bridge);
		if (!br || br->dev != netdev_master_upper_dev_get_rcu(dev) ||
		    xa_load(&nss_br_draining, dev->ifindex) ||
		    READ_ONCE(nss_br_drain_all))
			return ERR_PTR(-EAGAIN);
		if (br_vlan_enabled(br->dev) || dsa_port_is_vlan_filtering(dp))
			return NULL;
		conduit = dsa_port_to_conduit(dp);
		if (!conduit)
			return NULL;
		if (dp->ds->ops->port_get_symmetric_vlan) {
			__be16 proto;

			if (dp->ds->ops->port_get_symmetric_vlan(dp->ds, dp->index,
								 &proto, vid) ||
			    !eth_type_vlan(proto) || !*vid || *vid >= VLAN_VID_MASK)
				return NULL;
			*vtpid = ntohs(proto);
		} else {
			tpid = nss_br_dsa_tpid(dp->cpu_dp->tag_ops->proto);
			if (!tpid || !br->tx_fwd_offload || !br->num ||
			    br->num > DSA_TAG_8021Q_MAX_NUM_BRIDGES)
				return NULL;
			*vid = dsa_tag_8021q_bridge_vid(br->num);
			*vtpid = tpid;
		}
		*sw = dp->ds;
		return conduit;
	}

	return dev;
}

/* Why this frame's connection cannot be offloaded, or NSS_BR_WHY_MAX. */
static int nss_br_check(struct sk_buff *skb, const struct nf_conn *ct,
			const struct nf_hook_state *state,
			struct net_device *rin, struct net_device *rout,
			struct nss_flow_br_dir *in)
{
	u32 mtu;

	if (ct->status & IPS_NAT_MASK || nfct_help(ct))
		return NSS_BR_CT;
	/* The bridge has applied the egress port's tagging by now, and the
	 * rule carries no bridge tag.
	 */
	if (skb_vlan_tag_present(skb) || eth_type_vlan(skb->protocol))
		return NSS_BR_VLAN;
	/* A VLAN port is its device with the tag the rule then carries. */
	in->ifnum = nss_flow_ifnum(nss_br_core, rin->ifindex, &in->mtu);
	if (in->ifnum < 0 || rin == rout ||
	    nss_flow_ifnum(nss_br_core, rout->ifindex, &mtu) < 0)
		return NSS_BR_PORT;
	/* A VLAN port can have a smaller MTU than its firmware interface. */
	in->mtu = min(in->mtu, READ_ONCE(state->in->mtu));

	return NSS_BR_WHY_MAX;
}

static unsigned int nss_br_hook(void *priv, struct sk_buff *skb,
				const struct nf_hook_state *state)
{
	struct dsa_switch *sw_in, *sw_out;
	struct nss_flow_br_dir in = {};
	u32 epoch;
	struct net_device *rin, *rout, *br;
	enum ip_conntrack_info ctinfo;
	u16 vid, vtpid;
	struct nss_br_conn *e;
	struct nf_conn *ct;
	bool kick = false;
	int dir, why;
	u8 proto;

	if (!READ_ONCE(nss_br_enabled))
		return NF_ACCEPT;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct || test_bit(IPS_OFFLOAD_BIT, &ct->status) ||
	    !is_unicast_ether_addr(eth_hdr(skb)->h_dest))
		return NF_ACCEPT;

	e = nss_br_find(ct);
	if (e && READ_ONCE(e->state) != NSS_BR_LEARN)
		return NF_ACCEPT;

	/* A single switch owns its local forwarding. A port on a second
	 * switch reaches a different NSS interface through its conduit.
	 */
	epoch = READ_ONCE(nss_br_epoch);
	rin = nss_br_real(state->in, &in.vid, &in.vtpid, &sw_in);
	rout = nss_br_real(state->out, &vid, &vtpid, &sw_out);
	if (IS_ERR_OR_NULL(rin) || IS_ERR_OR_NULL(rout))
		return NF_ACCEPT;
	if (sw_in == sw_out && !nss_dev_is_wifi(rin) && !nss_dev_is_wifi(rout))
		return NF_ACCEPT;
	in.cascaded = !!sw_in;

	/* A UDP sender may fall silent once the reply starts, so its
	 * direction is learned before there is one.
	 */
	proto = nf_ct_protonum(ct);
	if (proto != IPPROTO_UDP &&
	    (proto != IPPROTO_TCP ||
	     READ_ONCE(ct->proto.tcp.state) != TCP_CONNTRACK_ESTABLISHED))
		return NF_ACCEPT;

	br = netdev_master_upper_dev_get_rcu(state->in);
	if (!br || !netif_is_bridge_master(br) ||
	    br != netdev_master_upper_dev_get_rcu(state->out))
		return NF_ACCEPT;

	why = nss_br_check(skb, ct, state, rin, rout, &in);
	dir = CTINFO2DIR(ctinfo);

	spin_lock_bh(&nss_br_lock);
	if (epoch != nss_br_epoch || !nss_br_live)
		goto out;

	e = nss_br_find(ct);
	if (!e) {
		if (nss_br_n >= NSS_BR_MAX) {
			nss_br_why[NSS_BR_FULL]++;
			goto out;
		}
		e = kzalloc(sizeof(*e), GFP_ATOMIC);
		if (!e)
			goto out;
		nf_conntrack_get(&ct->ct_general);
		e->ct = ct;
		hash_add_rcu(nss_br_tbl, &e->hnode, (unsigned long)ct);
		nss_br_n++;
	}

	if (e->state != NSS_BR_LEARN || e->gone)
		goto out;

	if (why != NSS_BR_WHY_MAX) {
		nss_br_why[why]++;
		WRITE_ONCE(e->state, NSS_BR_SKIP);
		goto out;
	}

	/* A reply must return over the same pair of bridge ports. */
	if (e->br_ifindex != br->ifindex ||
	    ((e->seen & BIT(!dir)) &&
	     (e->ifindex[!dir] != state->out->ifindex ||
	      e->peer_ifindex != state->in->ifindex))) {
		e->br_ifindex = br->ifindex;
		e->seen = 0;
	}
	ether_addr_copy(in.dmac, eth_hdr(skb)->h_dest);
	e->dir[dir] = in;
	e->ifindex[dir] = state->in->ifindex;
	e->peer_ifindex = state->out->ifindex;
	ether_addr_copy(e->smac[dir], eth_hdr(skb)->h_source);
	if (dir == IP_CT_DIR_ORIGINAL)
		e->priority = min_t(u32, skb->priority, NSS_BR_MAX_PRIORITY);
	e->seen |= BIT(dir);
	if (e->seen == (BIT(IP_CT_DIR_ORIGINAL) | BIT(IP_CT_DIR_REPLY))) {
		smp_store_release(&e->state, NSS_BR_READY);
		kick = true;
	}

out:
	spin_unlock_bh(&nss_br_lock);

	if (kick)
		nss_br_kick();

	return NF_ACCEPT;
}

static const struct nf_hook_ops nss_br_ops = {
	.hook		= nss_br_hook,
	.pf		= NFPROTO_BRIDGE,
	.hooknum	= NF_BR_FORWARD,
	.priority	= NF_BR_PRI_LAST,
};

/* An end station seen on another port: whatever the firmware still sends to
 * the old one is lost.
 */
static int nss_br_fdb_event(struct notifier_block *nb, unsigned long event,
			    void *ptr)
{
	struct switchdev_notifier_fdb_info *fi = ptr;
	struct net_device *dev = switchdev_notifier_info_to_dev(ptr);
	struct nss_br_conn *e;
	bool kick = false;
	int bkt, d;

	if (event != SWITCHDEV_FDB_ADD_TO_DEVICE || fi->is_local)
		return NOTIFY_DONE;

	spin_lock_bh(&nss_br_lock);
	hash_for_each(nss_br_tbl, bkt, e, hnode) {
		for (d = 0; d < IP_CT_DIR_MAX; d++) {
			if (!(e->seen & BIT(d)) ||
			    e->ifindex[d] == dev->ifindex ||
			    !ether_addr_equal(e->smac[d], fi->addr))
				continue;
			WRITE_ONCE(e->moved, true);
			kick = true;
		}
	}
	spin_unlock_bh(&nss_br_lock);

	if (kick)
		nss_br_kick();

	return NOTIFY_DONE;
}

static struct notifier_block nss_br_nb = {
	.notifier_call = nss_br_fdb_event,
};

static bool nss_br_cascaded_port(struct net_device *dev)
{
	struct dsa_port *dp;

	if (!dsa_user_dev_check(dev))
		return false;
	dp = dsa_port_from_netdev(dev);

	return !IS_ERR(dp) && (dp->ds->tag_8021q_ctx ||
			       dp->ds->ops->port_get_symmetric_vlan);
}

/* A rule names a tag_8021q switch port by its bridge's VID, which comes from
 * the bridge number, and a bridge that gives its number up hands it to the
 * next bridge the switch offloads. The rules of such a port that leaves a
 * bridge, or that DSA stops or starts offloading (a change of DSA conduit does
 * both without leaving, and may take another number), are therefore deleted
 * before the notifier returns, while the caller still holds the rtnl that a
 * join, and with it the reuse of a number, needs. Any other port names no
 * bridge in its rules: its entries are only marked gone, and the gc deletes
 * them outside rtnl. The gc frees every marked entry.
 */
static void nss_br_withdraw_port(struct net_device *dev)
{
	bool now = nss_br_cascaded_port(dev);
	struct nss_br_conn *e;
	LIST_HEAD(gone);
	bool any = false;
	int bkt, d;

	/* No entry is freed while this is held. */
	if (now)
		mutex_lock(&nss_br_tend_lock);
	spin_lock_bh(&nss_br_lock);
	WRITE_ONCE(nss_br_epoch, nss_br_epoch + 1);
	if (nss_br_live) {
		hash_for_each(nss_br_tbl, bkt, e, hnode) {
			for (d = 0; d < IP_CT_DIR_MAX; d++)
				if ((e->seen & BIT(d)) &&
				    e->ifindex[d] == dev->ifindex)
					break;
			if (d == IP_CT_DIR_MAX)
				continue;
			/* Marked by the other port's withdrawal, which left
			 * the delete to the gc, perhaps after rtnl is let go.
			 */
			if (now)
				list_add_tail(&e->gone_node, &gone);
			if (e->gone)
				continue;
			WRITE_ONCE(e->gone, true);
			any = true;
		}
		if (any)
			mod_delayed_work(system_percpu_wq, &nss_br_work, 0);
	}
	spin_unlock_bh(&nss_br_lock);

	if (!now)
		return;

	/* Only a tend, under the same mutex, makes an entry PUSHED. */
	list_for_each_entry(e, &gone, gone_node) {
		if (READ_ONCE(e->state) != NSS_BR_PUSHED)
			continue;
		nss_flow_br_del(e->ct);
		nss_br_why[NSS_BR_GONE]++;
		WRITE_ONCE(e->state, NSS_BR_SKIP);
	}
	mutex_unlock(&nss_br_tend_lock);
}

static void nss_br_drain(struct net_device *dev)
{
	if (xa_is_err(xa_store(&nss_br_draining, dev->ifindex, xa_mk_value(1),
			       GFP_KERNEL)))
		WRITE_ONCE(nss_br_drain_all, dev->ifindex);
}

static void nss_br_settle(struct net_device *dev)
{
	xa_erase(&nss_br_draining, dev->ifindex);
	if (nss_br_drain_all == dev->ifindex)
		WRITE_ONCE(nss_br_drain_all, 0);
}

static int nss_br_netdev_event(struct notifier_block *nb, unsigned long event,
			       void *ptr)
{
	struct netdev_notifier_changeupper_info *info = ptr;
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	if (event == NETDEV_CHANGEUPPER && !info->linking &&
	    netif_is_bridge_master(info->upper_dev)) {
		nss_br_withdraw_port(dev);
		nss_br_settle(dev);
	} else if (event == NETDEV_UNREGISTER || event == NETDEV_DOWN ||
		   event == NETDEV_CHANGEMTU) {
		nss_br_withdraw_port(dev);
		if (event == NETDEV_UNREGISTER)
			nss_br_settle(dev);
	}

	return NOTIFY_DONE;
}

static struct notifier_block nss_br_netdev_nb = {
	.notifier_call = nss_br_netdev_event,
};

/* DSA sends UNOFFLOADED before it gives up the port's bridge number, and
 * OFFLOADED once the port has its bridge, and so its VID, again. A port is
 * drained in between, so that nothing is learned with a VID on its way out.
 */
static int nss_br_brport_event(struct notifier_block *nb, unsigned long event,
			       void *ptr)
{
	struct net_device *dev = switchdev_notifier_info_to_dev(ptr);

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	if (!nss_br_cascaded_port(dev))
		return NOTIFY_DONE;

	if (event == SWITCHDEV_BRPORT_UNOFFLOADED) {
		nss_br_drain(dev);
		nss_br_withdraw_port(dev);
	} else if (event == SWITCHDEV_BRPORT_OFFLOADED) {
		nss_br_withdraw_port(dev);
		nss_br_settle(dev);
	}

	return NOTIFY_DONE;
}

static struct notifier_block nss_br_brport_nb = {
	.notifier_call = nss_br_brport_event,
};

int nss_bridge_init(void)
{
	int ret;

	ret = register_switchdev_blocking_notifier(&nss_br_brport_nb);
	if (ret)
		return ret;

	ret = register_netdevice_notifier(&nss_br_netdev_nb);
	if (ret)
		unregister_switchdev_blocking_notifier(&nss_br_brport_nb);

	return ret;
}

void nss_bridge_exit(void)
{
	unregister_netdevice_notifier(&nss_br_netdev_nb);
	unregister_switchdev_blocking_notifier(&nss_br_brport_nb);
	xa_destroy(&nss_br_draining);
}

static void nss_br_free(struct nss_br_conn *e)
{
	spin_lock_bh(&nss_br_lock);
	hash_del_rcu(&e->hnode);
	nss_br_n--;
	spin_unlock_bh(&nss_br_lock);

	nf_ct_put(e->ct);
	kfree_rcu(e, rcu);
}

static void nss_br_push(struct nss_br_conn *e)
{
	int ret;

	e->timeout = nf_ct_expires(e->ct);
	ret = nss_flow_br_add(e->ct, e->dir, e->priority);
	/* Shared pressure backoff bounds the firmware probes. Keep this
	 * connection in software while GC retries it once per second; an
	 * expired conntrack entry is still removed by the normal lifetime.
	 */
	if (ret == -EAGAIN || ret == -ENOSPC)
		return;
	if (ret) {
		nss_br_why[NSS_BR_FIRMWARE]++;
		WRITE_ONCE(e->state, NSS_BR_SKIP);
		return;
	}

	e->used = jiffies;
	nss_br_pushed++;
	WRITE_ONCE(e->state, NSS_BR_PUSHED);
}

/* Check both before a deferred create and while refreshing a live rule. */
static int nss_br_ports(struct nss_br_conn *e)
{
	bool isolated = false;
	u32 mtu;
	int d;

	for (d = 0; d < IP_CT_DIR_MAX; d++) {
		struct net_device *dev, *real, *br;
		struct dsa_switch *sw;
		u16 vid, vtpid;
		guard(rcu)();

		/* Keep the bridge-port identity for FDB moves, but resolve
		 * its VLAN exactly as at creation before checking the NSS node.
		 */
		dev = dev_get_by_index_rcu(&init_net, e->ifindex[d]);
		if (!dev || !netif_is_bridge_port(dev))
			return NSS_BR_GONE;
		br = netdev_master_upper_dev_get_rcu(dev);
		if (!br || br->ifindex != e->br_ifindex ||
		    !netif_running(dev) || !netif_carrier_ok(dev) ||
		    br_port_get_stp_state(dev) != BR_STATE_FORWARDING ||
		    br_port_flag_is_set(dev, BR_PORT_LOCKED))
			return NSS_BR_GONE;
		if (br_port_flag_is_set(dev, BR_ISOLATED)) {
			if (isolated)
				return NSS_BR_GONE;
			isolated = true;
		}

		real = nss_br_real(dev, &vid, &vtpid, &sw);
		if (IS_ERR_OR_NULL(real) || !!sw != e->dir[d].cascaded ||
		    vid != e->dir[d].vid ||
		    vtpid != e->dir[d].vtpid ||
		    nss_flow_ifnum(nss_br_core, real->ifindex, &mtu) !=
		    e->dir[d].ifnum ||
		    min(mtu, READ_ONCE(dev->mtu)) != e->dir[d].mtu)
			return NSS_BR_GONE;
	}

	return NSS_BR_WHY_MAX;
}

/* Refresh conntrack while the firmware reports traffic. */
static int nss_br_keep(struct nss_br_conn *e)
{
	unsigned long used;
	int why;

	why = nss_br_ports(e);
	if (why != NSS_BR_WHY_MAX)
		return why;

	used = nss_flow_br_used(e->ct);
	if (!used)
		return NSS_BR_GONE;
	if (used != e->used) {
		e->used = used;
		nf_ct_refresh(e->ct, e->timeout);
	}
	if (time_after(jiffies, e->used + NSS_BR_IDLE))
		return NSS_BR_IDLE_DROP;

	return NSS_BR_WHY_MAX;
}

static void nss_br_tend(struct nss_br_conn *e)
{
	u8 state = smp_load_acquire(&e->state);
	int why = NSS_BR_WHY_MAX;

	if (!READ_ONCE(nss_br_enabled))
		why = NSS_BR_POLICY;
	else if (nf_ct_is_dying(e->ct))
		why = NSS_BR_DYING;
	else if (test_bit(IPS_OFFLOAD_BIT, &e->ct->status))
		why = NSS_BR_CT;
	else if (READ_ONCE(e->moved))
		why = NSS_BR_MOVED;
	else if (READ_ONCE(e->gone))
		why = NSS_BR_GONE;
	else if (state == NSS_BR_READY) {
		why = nss_br_ports(e);
		if (why == NSS_BR_WHY_MAX)
			nss_br_push(e);
	} else if (state == NSS_BR_PUSHED)
		why = nss_br_keep(e);

	if (why == NSS_BR_WHY_MAX)
		return;

	if (state == NSS_BR_PUSHED) {
		nss_flow_br_del(e->ct);
		nss_br_why[why]++;
	}
	nss_br_free(e);
}

/* Only this work and the stop path free entries, so the list it collects
 * stays valid after the lock is dropped.
 */
static void nss_br_gc(struct work_struct *work)
{
	struct nss_br_conn *e, *n;
	LIST_HEAD(todo);
	int bkt;

	guard(mutex)(&nss_br_tend_lock);

	spin_lock_bh(&nss_br_lock);
	hash_for_each(nss_br_tbl, bkt, e, hnode)
		list_add_tail(&e->todo, &todo);
	spin_unlock_bh(&nss_br_lock);

	list_for_each_entry_safe(e, n, &todo, todo)
		nss_br_tend(e);

	schedule_delayed_work(&nss_br_work, HZ);
}

/* Bridged offload is optional: without bridge conntrack the core runs
 * without it.
 */
void nss_bridge_start(struct nss_core *core)
{
	int ret;

	if (nss_br_core)
		return;

	ret = nf_ct_netns_get(&init_net, NFPROTO_BRIDGE);
	if (ret) {
		dev_info(core->dev, "no bridge conntrack, bridged offload off: %d\n",
			 ret);
		return;
	}

	nss_br_core = core;
	ret = register_switchdev_notifier(&nss_br_nb);
	if (ret)
		goto put;
	ret = nf_register_net_hook(&init_net, &nss_br_ops);
	if (ret)
		goto unregister;

	spin_lock_bh(&nss_br_lock);
	nss_br_live = true;
	spin_unlock_bh(&nss_br_lock);
	nss_br_kick();

	return;

unregister:
	unregister_switchdev_notifier(&nss_br_nb);
put:
	nss_br_core = NULL;
	nf_ct_netns_put(&init_net, NFPROTO_BRIDGE);
	dev_warn(core->dev, "bridged offload off: %d\n", ret);
}

/* The core is down, so its rules are already gone with it. */
void nss_bridge_stop(void)
{
	struct nss_br_conn *e, *n;
	struct hlist_node *tmp;
	LIST_HEAD(dead);
	int bkt;

	if (!nss_br_core)
		return;

	nf_unregister_net_hook(&init_net, &nss_br_ops);
	unregister_switchdev_notifier(&nss_br_nb);
	spin_lock_bh(&nss_br_lock);
	nss_br_live = false;
	spin_unlock_bh(&nss_br_lock);
	/* The hook dereferences nss_br_core before taking nss_br_lock. */
	synchronize_net();
	cancel_delayed_work_sync(&nss_br_work);

	guard(mutex)(&nss_br_tend_lock);

	spin_lock_bh(&nss_br_lock);
	hash_for_each_safe(nss_br_tbl, bkt, tmp, e, hnode) {
		hash_del_rcu(&e->hnode);
		list_add_tail(&e->todo, &dead);
	}
	nss_br_n = 0;
	spin_unlock_bh(&nss_br_lock);
	list_for_each_entry_safe(e, n, &dead, todo) {
		nf_ct_put(e->ct);
		kfree_rcu(e, rcu);
	}

	nss_br_core = NULL;
	nf_ct_netns_put(&init_net, NFPROTO_BRIDGE);
}

void nss_bridge_print(struct seq_file *s)
{
	u32 cnt[NSS_BR_SKIP + 1] = {};
	struct nss_br_conn *e;
	int bkt, i;

	spin_lock_bh(&nss_br_lock);
	hash_for_each(nss_br_tbl, bkt, e, hnode)
		cnt[e->state]++;
	spin_unlock_bh(&nss_br_lock);

	seq_printf(s, "bridged on %d pushed %u entries %u learn %u ready %u active %u skip %u\n",
		   !!nss_br_core, nss_br_pushed, nss_br_n, cnt[NSS_BR_LEARN],
		   cnt[NSS_BR_READY], cnt[NSS_BR_PUSHED], cnt[NSS_BR_SKIP]);
	seq_puts(s, "bridged rejected");
	for (i = 0; i < NSS_BR_WHY_MAX; i++) {
		if (i == NSS_BR_DYING)
			seq_puts(s, "\nbridged removed");
		seq_printf(s, " %s %u", nss_br_why_name[i], nss_br_why[i]);
	}
	seq_putc(s, '\n');
}
