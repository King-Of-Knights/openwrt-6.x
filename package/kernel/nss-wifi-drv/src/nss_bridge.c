// SPDX-License-Identifier: GPL-2.0-only
/* Giving the firmware a connection the bridge forwards between a radio and a
 * port.
 *
 * The kernel has no flow table for bridged traffic, and the firmware has no
 * MAC forwarder: it carries a bridged connection as a 5-tuple rule that
 * changes neither addresses nor TTL. So the connection is learned here, from
 * bridge conntrack and the frames the bridge forwards: each direction gives
 * the port it arrives on and the address it is sent to, and once both
 * directions are known the rule is pushed from process context.
 *
 * A pushed connection stops reaching conntrack, so the firmware's traffic
 * reports keep the entry alive. The rule goes when the entry dies, when the
 * firmware reports it idle, when a port leaves the firmware, and when the
 * bridge learns an end station's address on a different port.
 *
 * Bridge conntrack tracks what the bridge forwards in a zone of its own. In
 * the zone routing uses, a connection the bridge forwards and that comes
 * back to be routed (a gateway on the LAN that sends it back to this box's
 * address) would find the entry the bridge confirmed, and NAT would never
 * bind.
 */

#include <linux/etherdevice.h>
#include <linux/hashtable.h>
#include <linux/if_bridge.h>
#include <linux/dsa/8021q.h>
#include <linux/if_vlan.h>
#include <linux/netfilter.h>
#include <linux/netfilter_bridge.h>
#include <linux/netfilter_ipv4.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_helper.h>
#include <net/netfilter/nf_conntrack_zones.h>
#include <net/dsa.h>
#include <net/switchdev.h>

#include "nss_drv.h"

#define NSS_BR_MAX_PRIORITY	15
#define NSS_BR_IDLE		(30 * HZ)
/* ponytail: a memory bound, not the firmware's table size */
#define NSS_BR_MAX		1024
/* Without zones every bridged connection lands in the zone routing uses. */
#if !IS_ENABLED(CONFIG_NF_CONNTRACK_ZONES)
#error "bridged offload needs CONFIG_NF_CONNTRACK_ZONES"
#endif
#define NSS_BR_ZONE		U16_MAX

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
	NSS_BR_GONE,		/* a port left the firmware */
	NSS_BR_WHY_MAX,
};

static const char *const nss_br_why_name[] = {
	"port", "vlan", "ct", "full", "firmware",
	"dying", "idle", "moved", "gone",
};

struct nss_br_conn {
	struct hlist_node hnode;
	struct rcu_head rcu;
	struct list_head todo;
	struct nf_conn *ct;
	struct nss_flow_br_dir dir[IP_CT_DIR_MAX];
	int ifindex[IP_CT_DIR_MAX];
	int br_ifindex[IP_CT_DIR_MAX];
	u8 smac[IP_CT_DIR_MAX][ETH_ALEN];
	u8 seen;
	u8 state;
	bool moved;
	bool gone;
	struct list_head gone_node;
	u32 priority;
	u32 timeout;
	unsigned long used;
};

static DEFINE_HASHTABLE(nss_br_tbl, 8);
static DEFINE_SPINLOCK(nss_br_lock);
static struct nss_core *nss_br_core;
static struct nf_conn *nss_br_tmpl;
static u32 nss_br_n, nss_br_pushed, nss_br_why[NSS_BR_WHY_MAX];
/* Under nss_br_lock: between start and stop, when the gc may be queued. */
static bool nss_br_live;

static void nss_br_gc(struct work_struct *work);
static DECLARE_DELAYED_WORK(nss_br_work, nss_br_gc);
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
	if (sw)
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

		if (IS_ERR(dp) || !dp->ds->tag_8021q_ctx)
			return dev;
		if (*vtpid || !dp->cpu_dp || !dp->cpu_dp->tag_ops)
			return NULL;
		tpid = nss_br_dsa_tpid(dp->cpu_dp->tag_ops->proto);
		if (!tpid)
			return NULL;
		br = READ_ONCE(dp->bridge);
		if (!br || !br->tx_fwd_offload ||
		    xa_load(&nss_br_draining, dev->ifindex) ||
		    READ_ONCE(nss_br_drain_all))
			return ERR_PTR(-EAGAIN);
		if (dsa_port_is_vlan_filtering(dp))
			return NULL;
		conduit = dsa_port_to_conduit(dp);
		if (!conduit)
			return NULL;
		*vid = dsa_tag_8021q_bridge_vid(br->num);
		*vtpid = tpid;
		if (sw)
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
	if (skb_vlan_tag_present(skb))
		return NSS_BR_VLAN;
	/* A VLAN port is its device with the tag the rule then carries. */
	if (!rin || !rout)
		return NSS_BR_VLAN;
	in->ifnum = nss_flow_ifnum(nss_br_core, rin->ifindex, &in->mtu);
	if (in->ifnum < 0 || nss_flow_ifnum(nss_br_core, rout->ifindex, &mtu) < 0)
		return NSS_BR_PORT;
	/* The bridge forwards no more than the port takes, and a VLAN port
	 * may take less than the device under it.
	 */
	in->mtu = min(in->mtu, state->in->mtu);

	return NSS_BR_WHY_MAX;
}

static unsigned int nss_br_hook(void *priv, struct sk_buff *skb,
				const struct nf_hook_state *state)
{
	struct dsa_switch *sw_in = NULL, *sw_out = NULL;
	struct nss_flow_br_dir in = {};
	struct net_device *rin, *rout, *master;
	enum ip_conntrack_info ctinfo;
	u16 vid, vtpid;
	struct nss_br_conn *e;
	struct nf_conn *ct;
	bool kick = false;
	int dir, why;
	u8 proto;

	ct = nf_ct_get(skb, &ctinfo);
	if (!ct || !is_unicast_ether_addr(eth_hdr(skb)->h_dest))
		return NF_ACCEPT;

	e = nss_br_find(ct);
	if (e && READ_ONCE(e->state) != NSS_BR_LEARN)
		return NF_ACCEPT;

	rin = nss_br_real(state->in, &in.vid, &in.vtpid, &sw_in);
	rout = nss_br_real(state->out, &vid, &vtpid, &sw_out);
	if (IS_ERR(rin) || IS_ERR(rout))
		return NF_ACCEPT;

	/* Wired to wired is the switch's; a VLAN port is as wireless as the
	 * device under it.
	 */
	if ((!rin || !rin->ieee80211_ptr) &&
	    (!rout || !rout->ieee80211_ptr) &&
	    sw_in == sw_out)
		return NF_ACCEPT;

	/* A UDP sender may fall silent once the reply starts, so its
	 * direction is learned before there is one.
	 */
	proto = nf_ct_protonum(ct);
	if (proto != IPPROTO_UDP &&
	    (proto != IPPROTO_TCP ||
	     READ_ONCE(ct->proto.tcp.state) != TCP_CONNTRACK_ESTABLISHED))
		return NF_ACCEPT;

	why = nss_br_check(skb, ct, state, rin, rout, &in);
	dir = CTINFO2DIR(ctinfo);

	spin_lock_bh(&nss_br_lock);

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

	if (e->state != NSS_BR_LEARN)
		goto out;

	if (why != NSS_BR_WHY_MAX) {
		nss_br_why[why]++;
		WRITE_ONCE(e->state, NSS_BR_SKIP);
		goto out;
	}

	ether_addr_copy(in.dmac, eth_hdr(skb)->h_dest);
	e->dir[dir] = in;
	e->ifindex[dir] = state->in->ifindex;
	master = netdev_master_upper_dev_get_rcu(state->in);
	e->br_ifindex[dir] = master ? master->ifindex : 0;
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
		mod_delayed_work(system_dfl_wq, &nss_br_work, 0);

	return NF_ACCEPT;
}

/* A frame not addressed to the bridge itself goes to bridge conntrack with
 * the zone the bridge tracks in, as "ct zone set" would. A frame addressed to
 * it is routed or delivered, and stays in the zone routing uses; so does a
 * frame for the host that the bridge does not forward, whose entry the bridge
 * drops unconfirmed before the IP stack tracks it again.
 */
static unsigned int nss_br_zone_hook(void *priv, struct sk_buff *skb,
				     const struct nf_hook_state *state)
{
	if (skb->pkt_type == PACKET_HOST || skb_nfct(skb))
		return NF_ACCEPT;
	if (skb->protocol != htons(ETH_P_IP) &&
	    skb->protocol != htons(ETH_P_IPV6))
		return NF_ACCEPT;

	nf_conntrack_get(&nss_br_tmpl->ct_general);
	nf_ct_set(skb, nss_br_tmpl, IP_CT_NEW);

	return NF_ACCEPT;
}

static const struct nf_hook_ops nss_br_ops[] = {
	{
		.hook		= nss_br_zone_hook,
		.pf		= NFPROTO_BRIDGE,
		.hooknum	= NF_BR_PRE_ROUTING,
		.priority	= NF_IP_PRI_CONNTRACK - 1,
	},
	{
		.hook		= nss_br_hook,
		.pf		= NFPROTO_BRIDGE,
		.hooknum	= NF_BR_FORWARD,
		.priority	= NF_BR_PRI_LAST,
	},
};

/* As xt_CT's: marked confirmed so that a frame bridge conntrack does not
 * track is not confirmed with it.
 */
static struct nf_conn *nss_br_tmpl_alloc(void)
{
	struct nf_conntrack_zone zone;
	struct nf_conn *tmpl;

	nf_ct_zone_init(&zone, NSS_BR_ZONE, NF_CT_DEFAULT_ZONE_DIR, 0);
	tmpl = nf_ct_tmpl_alloc(&init_net, &zone, GFP_KERNEL);
	if (tmpl)
		__set_bit(IPS_CONFIRMED_BIT, &tmpl->status);

	return tmpl;
}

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
		mod_delayed_work(system_dfl_wq, &nss_br_work, 0);

	return NOTIFY_DONE;
}

static struct notifier_block nss_br_nb = {
	.notifier_call = nss_br_fdb_event,
};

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
	e->timeout = nf_ct_expires(e->ct);
	if (nss_flow_br_add(e->ct, e->dir, e->priority)) {
		nss_br_why[NSS_BR_FIRMWARE]++;
		WRITE_ONCE(e->state, NSS_BR_SKIP);
		return;
	}

	e->used = jiffies;
	nss_br_pushed++;
	WRITE_ONCE(e->state, NSS_BR_PUSHED);
}

/* Whether the bridge port a direction entered by is still a port of the same
 * bridge and stands on the device, tag and MTU its rule was built with: a VLAN
 * port is resolved as nss_br_check() did, as the firmware knows only the
 * device under it.
 */
static bool nss_br_port_same(const struct nss_br_conn *e, int d)
{
	const struct nss_flow_br_dir *dir = &e->dir[d];
	struct net_device *port, *master, *dev = NULL;
	u32 port_mtu = 0, mtu;
	int real = 0;
	u16 vid, vtpid;

	rcu_read_lock();
	port = dev_get_by_index_rcu(&init_net, e->ifindex[d]);
	master = port ? netdev_master_upper_dev_get_rcu(port) : NULL;
	if (master && netif_is_bridge_port(port) &&
	    master->ifindex == e->br_ifindex[d]) {
		dev = nss_br_real(port, &vid, &vtpid, NULL);
		if (IS_ERR(dev))
			dev = NULL;
		port_mtu = port->mtu;
	}
	if (dev && vid == dir->vid && vtpid == dir->vtpid)
		real = dev->ifindex;
	rcu_read_unlock();

	return real && nss_flow_ifnum(nss_br_core, real, &mtu) == dir->ifnum &&
	       min(mtu, port_mtu) == dir->mtu;
}

/* What one pushed connection needs: a refreshed entry while the firmware
 * reports traffic, or the reason it goes.
 */
static bool nss_br_ports_same(const struct nss_br_conn *e)
{
	int d;

	for (d = 0; d < IP_CT_DIR_MAX; d++)
		if (!nss_br_port_same(e, d))
			return false;

	return true;
}

static int nss_br_keep(struct nss_br_conn *e)
{
	unsigned long used;

	if (!nss_br_ports_same(e))
		return NSS_BR_GONE;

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

	if (nf_ct_is_dying(e->ct))
		why = NSS_BR_DYING;
	else if (READ_ONCE(e->moved))
		why = NSS_BR_MOVED;
	else if (READ_ONCE(e->gone))
		why = NSS_BR_GONE;
	else if (state == NSS_BR_READY && !nss_br_ports_same(e))
		why = NSS_BR_GONE;
	else if (state == NSS_BR_READY)
		nss_br_push(e);
	else if (state == NSS_BR_PUSHED)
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
 * stays valid after the lock is dropped. Each entry is tended under
 * nss_br_tend_lock, which a port's withdrawal takes under rtnl, so that waits
 * for one entry rather than for the pass.
 */
static void nss_br_gc(struct work_struct *work)
{
	struct nss_br_conn *e, *n;
	LIST_HEAD(todo);
	int bkt;

	spin_lock_bh(&nss_br_lock);
	hash_for_each(nss_br_tbl, bkt, e, hnode)
		list_add_tail(&e->todo, &todo);
	spin_unlock_bh(&nss_br_lock);

	list_for_each_entry_safe(e, n, &todo, todo) {
		mutex_lock(&nss_br_tend_lock);
		nss_br_tend(e);
		mutex_unlock(&nss_br_tend_lock);
	}

	queue_delayed_work(system_dfl_wq, &nss_br_work, HZ);
}

static bool nss_br_tag_8021q_port(struct net_device *dev)
{
	struct dsa_port *dp;

	if (!dsa_user_dev_check(dev))
		return false;
	dp = dsa_port_from_netdev(dev);

	return !IS_ERR(dp) && dp->ds->tag_8021q_ctx;
}

/* Whether a direction of @e enters by the bridge port @ifindex or by the
 * firmware's interface @if_num. No port is 0 and no interface is -1.
 */
static bool nss_br_uses(const struct nss_br_conn *e, int ifindex, int if_num)
{
	int d;

	for (d = 0; d < IP_CT_DIR_MAX; d++)
		if ((e->seen & BIT(d)) &&
		    (e->ifindex[d] == ifindex || e->dir[d].ifnum == if_num))
			return true;

	return false;
}

/* Mark every entry over a port or an interface gone, for the gc to delete its
 * rule and free it. With @now the rules are deleted before this returns.
 */
static void nss_br_withdraw(int ifindex, int if_num, bool now)
{
	struct nss_br_conn *e;
	LIST_HEAD(gone);
	bool any = false;
	int bkt;

	/* No entry is freed while this is held. */
	if (now)
		mutex_lock(&nss_br_tend_lock);
	spin_lock_bh(&nss_br_lock);
	if (nss_br_live) {
		hash_for_each(nss_br_tbl, bkt, e, hnode) {
			if (!nss_br_uses(e, ifindex, if_num))
				continue;
			/* Even one marked before: that withdrawal may have
			 * left the delete to the gc.
			 */
			if (now)
				list_add_tail(&e->gone_node, &gone);
			if (e->gone)
				continue;
			WRITE_ONCE(e->gone, true);
			any = true;
		}
		if (any)
			mod_delayed_work(system_dfl_wq, &nss_br_work, 0);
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

/* A rule names a tag_8021q switch port by its bridge's VID, which comes from
 * the bridge number, and a bridge that gives its number up hands it to the
 * next bridge the switch offloads. The rules of such a port that leaves a
 * bridge, or that DSA stops or starts offloading (a change of DSA conduit does
 * both without leaving, and may take another number), are therefore deleted
 * before the notifier returns, while the caller still holds the rtnl that a
 * join, and with it the reuse of a number, needs. Any other port names no
 * bridge in its rules, and the gc deletes them outside rtnl.
 */
static void nss_br_withdraw_port(struct net_device *dev)
{
	nss_br_withdraw(dev->ifindex, -1, nss_br_tag_8021q_port(dev));
}

/**
 * nss_bridge_withdraw - delete every bridged rule over a firmware interface
 * @if_num: the interface, which no lookup finds any more
 *
 * A ready entry has its interfaces checked and is pushed under one hold of
 * nss_br_tend_lock, which this takes. May sleep.
 */
void nss_bridge_withdraw(int if_num)
{
	nss_br_withdraw(0, if_num, true);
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
	} else if (event == NETDEV_UNREGISTER) {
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

	nss_br_tmpl = nss_br_tmpl_alloc();
	if (!nss_br_tmpl) {
		ret = -ENOMEM;
		goto put;
	}

	nss_br_core = core;
	/* Live before the hooks, which may queue the gc themselves. */
	spin_lock_bh(&nss_br_lock);
	nss_br_live = true;
	spin_unlock_bh(&nss_br_lock);
	ret = nf_register_net_hooks(&init_net, nss_br_ops,
				    ARRAY_SIZE(nss_br_ops));
	if (ret)
		goto free;
	ret = register_switchdev_notifier(&nss_br_nb);
	if (ret)
		goto unhook;

	queue_delayed_work(system_dfl_wq, &nss_br_work, HZ);

	return;

unhook:
	nf_unregister_net_hooks(&init_net, nss_br_ops, ARRAY_SIZE(nss_br_ops));
free:
	spin_lock_bh(&nss_br_lock);
	nss_br_live = false;
	spin_unlock_bh(&nss_br_lock);
	cancel_delayed_work_sync(&nss_br_work);
	nss_br_core = NULL;
	nf_ct_put(nss_br_tmpl);
	nss_br_tmpl = NULL;
put:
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

	nf_unregister_net_hooks(&init_net, nss_br_ops, ARRAY_SIZE(nss_br_ops));
	unregister_switchdev_notifier(&nss_br_nb);
	spin_lock_bh(&nss_br_lock);
	nss_br_live = false;
	spin_unlock_bh(&nss_br_lock);
	cancel_delayed_work_sync(&nss_br_work);

	/* Unlinked under the lock the debugfs reader walks the table with. */
	mutex_lock(&nss_br_tend_lock);
	spin_lock_bh(&nss_br_lock);
	hash_for_each_safe(nss_br_tbl, bkt, tmp, e, hnode) {
		hash_del(&e->hnode);
		list_add_tail(&e->todo, &dead);
	}
	nss_br_n = 0;
	spin_unlock_bh(&nss_br_lock);
	mutex_unlock(&nss_br_tend_lock);

	list_for_each_entry_safe(e, n, &dead, todo) {
		nf_ct_put(e->ct);
		kfree(e);
	}

	nss_br_core = NULL;
	/* Frames still holding the template keep it until they are freed. */
	nf_ct_put(nss_br_tmpl);
	nss_br_tmpl = NULL;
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
