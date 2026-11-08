/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/inet.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/slab.h>
#include <net/ipv6.h>
#include "eth_qos.h"
#include "eth_qos_mgr.h"
#include <linux/msm/ioss.h>
#include "stmmac_api.h"
#include "dwxgmac2.h"

#define ETH_QOS_PFC_PAUSE_TIME		256
#define ETH_QOS_PFC_PLT	0x3	/* Pause Low Threshold: minus-144 slot times, per IEEE 802.3 */

enum eth_qos_filter_type {
	ETH_QOS_FILTER_NONE = 0,
	ETH_QOS_FILTER_PCP,
	ETH_QOS_FILTER_SW_TX_PCP,
	ETH_QOS_FILTER_VLAN,
	ETH_QOS_FILTER_L3L4,
	ETH_QOS_FILTER_CBS,
};

enum eth_qos_q_ch_status {
	ETH_QOS_Q_CH_NONE = 0,
	ETH_QOS_Q_CH_DMA,
	ETH_QOS_Q_CH_PCP,
	ETH_QOS_Q_CH_TX,
};

struct eth_qos_vlan_entry {
	bool used;
	bool hw_path;
	u16 vlanid;
	u32 queue;
	u32 ch;
};

struct eth_qos_pcp_entry {
	bool used;
	bool hw_path;
	u8 pcp;
	u32 queue;
	u32 ch;
};

struct eth_qos_l3l4_entry {
	bool used;
	bool hw_path;
	u32 queue;
	u32 ch;
	u32 sip;
	u32 dip;
	u32 sipv6[4];
	u32 dipv6[4];
	u16 sport;
	u16 dport;
	u8 protocol;
};

struct eth_qos_q_ch_entry {
	struct list_head list;
	enum eth_qos_q_ch_status status;
	bool hw_path;
	u32 queue;
	u32 channel;
};

struct eth_qos_tx_pcp_entry {
	bool used;
	u8 pcp;
	u32 queue;
	u32 ch;
};

struct eth_qos_cbs_entry {
	bool used;
	bool hw_path;
	/*
	 * TC created with no bandwidth: only the queue -> ETC mapping (and, on
	 * the HW path, the IOSS TC bitmap) is programmed, with no credit-based
	 * shaper. The idleslope/sendslope/hicredit/locredit fields below are
	 * unused and left zero for such an entry.
	 */
	bool no_bw;
	u32 tc;
	u32 etc;
	u32 queue;
	u32 ch;
	int idleslope;
	int sendslope;
	int hicredit;
	int locredit;
};

struct eth_qos_hid_entry {
	struct list_head list;
	u32 hid;
	u32 queue;
	u32 tc;
	u32 etc;
	u32 ch;
	bool hw_path;
	enum eth_qos_filter_type type;
	union {
		struct {
			u8 pcp;
		} pcp;
		struct {
			u16 vlanid;
			u32 idx;
		} vlan;
		struct {
			u32 idx;
		} l3l4;
		struct {
			bool hw_path;
			bool no_bw;	/* mapping only, no shaper */
		} cbs;
	} u;
};

struct eth_qos_mgr_ctx {
	struct list_head list;
	struct net_device *ndev;
	struct mutex lock;
	u32 max_rx_queues;
	u32 max_tx_queues;
	struct {
		u32 max_l3l4_filters;
		u32 max_vlan_filters;
		u32 ra_users;
		struct eth_qos_l3l4_entry *l3l4_table;
		struct eth_qos_vlan_entry *vlan_table;
		struct eth_qos_pcp_entry pcp_table[8];
		struct list_head q_ch_status_list;
	} rx;
	struct {
		struct eth_qos_tx_pcp_entry pcp_table[8];
		struct eth_qos_cbs_entry *cbs_table;
		struct list_head q_ch_status_list;
	} tx;
	struct list_head hid_table;
	bool module_ref;	/* holds a THIS_MODULE ref while hid_table is non-empty */
};

static LIST_HEAD(eth_qos_mgr_list);
static DEFINE_MUTEX(eth_qos_mgr_list_lock);

/*
 * Locking rules:
 * - eth_qos_mgr_list_lock protects eth_qos_mgr_list and ctx lifetime.
 * - ctx->lock serializes per-netdev QoS tables and hardware programming.
 * - When both locks are needed, always acquire eth_qos_mgr_list_lock first,
 *   then ctx->lock.
 * - *_ctx_locked() helpers return with ctx->lock held; callers must unlock it.
 *   This closes the find/unlock/use race with eth_qos_mgr_release(), which
 *   removes a ctx from the list while holding both locks before freeing it.
 */

/* Basic helpers and filter/channel type helpers. */
static void eth_qos_mgr_convert_ip_addr(struct sockaddr_storage *addr, u32 *ipv4_addr,
					u32 *ipv6_addr)
{
	if (addr->ss_family == AF_INET && ipv4_addr)
		*ipv4_addr = ntohl(((struct sockaddr_in *)addr)->sin_addr.s_addr);
	else if (addr->ss_family == AF_INET6 && ipv6_addr)
		memcpy(ipv6_addr, &((struct sockaddr_in6 *)addr)->sin6_addr,
		       sizeof(struct in6_addr));
}

static bool eth_qos_mgr_is_dma_type(enum eth_qos_filter_type type)
{
	return type == ETH_QOS_FILTER_VLAN || type == ETH_QOS_FILTER_L3L4;
}

static bool eth_qos_mgr_ipv6_addr_any(const u32 *addr)
{
	struct in6_addr in6;

	memcpy(&in6, addr, sizeof(in6));
	return ipv6_addr_any(&in6);
}

static void eth_qos_mgr_update_ch_entry(struct eth_qos_q_ch_entry *entry,
					enum eth_qos_q_ch_status status,
					bool hw_path, u32 queue, u32 channel)
{
	entry->status = status;
	entry->hw_path = hw_path;
	entry->queue = queue;
	entry->channel = channel;
}

static struct eth_qos_q_ch_entry *eth_qos_mgr_find_q_ch_entry(struct list_head *head,
							  u32 queue, u32 ch)
{
	struct eth_qos_q_ch_entry *entry;

	list_for_each_entry(entry, head, list) {
		if (entry->queue == queue && entry->channel == ch)
			return entry;
	}

	return NULL;
}

static struct eth_qos_q_ch_entry *eth_qos_mgr_get_or_create_q_ch_entry(struct list_head *head,
								     u32 queue, u32 ch)
{
	struct eth_qos_q_ch_entry *entry;

	entry = eth_qos_mgr_find_q_ch_entry(head, queue, ch);
	if (entry)
		return entry;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return NULL;

	INIT_LIST_HEAD(&entry->list);
	entry->queue = queue;
	entry->channel = ch;
	list_add_tail(&entry->list, head);

	return entry;
}

static void eth_qos_mgr_del_q_ch_entry(struct eth_qos_q_ch_entry *entry)
{
	if (!entry)
		return;

	list_del(&entry->list);
	kfree(entry);
}

static enum eth_qos_q_ch_status
eth_qos_mgr_get_rx_q_ch_status(enum eth_qos_filter_type type)
{
	if (eth_qos_mgr_is_dma_type(type))
		return ETH_QOS_Q_CH_DMA;
	if (type == ETH_QOS_FILTER_PCP)
		return ETH_QOS_Q_CH_PCP;

	return ETH_QOS_Q_CH_NONE;
}

static enum eth_qos_q_ch_status
eth_qos_mgr_get_tx_q_ch_status(enum eth_qos_filter_type type, bool hw_path)
{
	if (type == ETH_QOS_FILTER_SW_TX_PCP || type == ETH_QOS_FILTER_CBS)
		return ETH_QOS_Q_CH_TX;

	return ETH_QOS_Q_CH_NONE;
}

/* Context lookup, allocation, and lifecycle helpers. */
static struct eth_qos_mgr_ctx *eth_qos_mgr_find_ctx(struct net_device *ndev)
{
	struct eth_qos_mgr_ctx *ctx;

	list_for_each_entry(ctx, &eth_qos_mgr_list, list) {
		if (ctx->ndev == ndev)
			return ctx;
	}

	return NULL;
}

static struct eth_qos_hid_entry *eth_qos_mgr_find_hid(struct eth_qos_mgr_ctx *ctx, u32 hid)
{
	struct eth_qos_hid_entry *entry;

	list_for_each_entry(entry, &ctx->hid_table, list) {
		if (entry->hid == hid)
			return entry;
	}

	return NULL;
}

static void eth_qos_mgr_init_q_ch_status_table(struct eth_qos_mgr_ctx *ctx)
{
	if (!ctx)
		return;

	INIT_LIST_HEAD(&ctx->rx.q_ch_status_list);
	INIT_LIST_HEAD(&ctx->tx.q_ch_status_list);
}

static void eth_qos_mgr_free_ctx(struct eth_qos_mgr_ctx *ctx)
{
	struct eth_qos_hid_entry *entry, *tmp;
	struct eth_qos_q_ch_entry *ch_entry, *ch_tmp;
	bool module_ref;

	if (!ctx)
		return;

	list_for_each_entry_safe(entry, tmp, &ctx->hid_table, list) {
		list_del(&entry->list);
		kfree(entry);
	}

	list_for_each_entry_safe(ch_entry, ch_tmp, &ctx->tx.q_ch_status_list, list)
		eth_qos_mgr_del_q_ch_entry(ch_entry);

	list_for_each_entry_safe(ch_entry, ch_tmp, &ctx->rx.q_ch_status_list, list)
		eth_qos_mgr_del_q_ch_entry(ch_entry);

	kfree(ctx->tx.cbs_table);
	kfree(ctx->rx.l3l4_table);
	kfree(ctx->rx.vlan_table);
	module_ref = ctx->module_ref;
	kfree(ctx);

	if (module_ref)
		module_put(THIS_MODULE);
}

static struct eth_qos_mgr_ctx *eth_qos_mgr_get_existing_ctx_locked(struct net_device *ndev)
{
	struct eth_qos_mgr_ctx *ctx;

	mutex_lock(&eth_qos_mgr_list_lock);
	ctx = eth_qos_mgr_find_ctx(ndev);
	if (ctx)
		mutex_lock(&ctx->lock);
	mutex_unlock(&eth_qos_mgr_list_lock);

	return ctx;
}

#if STMMAC_API_VER >= 3
static int eth_qos_mgr_config_cbs(struct net_device *ndev, bool enable, int send_slope,
				  int idle_slope, int high_credit, int low_credit,
				  u32 queue, u32 etc)
{
	return stmmac_api_config_cbs(ndev, enable, send_slope, idle_slope,
				     high_credit, low_credit, queue, etc);
}

static int eth_qos_mgr_set_q2tc_map(struct net_device *ndev, u32 queue, u32 etc)
{
	return stmmac_api_set_q2tc_map(ndev, queue, etc);
}
#else
static int eth_qos_mgr_config_cbs(struct net_device *ndev, bool enable, int send_slope,
				  int idle_slope, int high_credit, int low_credit,
				  u32 queue, u32 etc)
{
	if (etc)
		eth_qos_log_err(&ndev->dev,
				"CBS ETC mapping requires STMMAC_API_VER >= 3 (cur=%d); queue=%u etc=%u ignored",
				STMMAC_API_VER, queue, etc);
	return stmmac_api_config_cbs(ndev, enable, send_slope, idle_slope,
				     high_credit, low_credit, queue);
}

/*
 * Standalone queue->ETC mapping arrived with STMMAC_API_VER 3 alongside the
 * ETC-aware config_cbs(). Without it a no-BW TC cannot be programmed at all,
 * so fail explicitly rather than silently installing nothing.
 */
static int eth_qos_mgr_set_q2tc_map(struct net_device *ndev, u32 queue, u32 etc)
{
	eth_qos_log_err(&ndev->dev,
			"no-BW TC requires STMMAC_API_VER >= 3 (cur=%d); queue=%u etc=%u unsupported",
			STMMAC_API_VER, queue, etc);
	return -EOPNOTSUPP;
}
#endif

static struct eth_qos_mgr_ctx *eth_qos_mgr_get_or_create_ctx_locked(struct net_device *ndev)
{
	struct stmmac_api_hw_caps caps;
	struct eth_qos_mgr_ctx *ctx;
	int ret;

	mutex_lock(&eth_qos_mgr_list_lock);

	ctx = eth_qos_mgr_find_ctx(ndev);
	if (ctx) {
		mutex_lock(&ctx->lock);
		mutex_unlock(&eth_qos_mgr_list_lock);
		return ctx;
	}

	ret = stmmac_api_get_hw_caps(ndev, &caps);
	if (ret) {
		mutex_unlock(&eth_qos_mgr_list_lock);
		return ERR_PTR(ret);
	}

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		mutex_unlock(&eth_qos_mgr_list_lock);
		return ERR_PTR(-ENOMEM);
	}

	INIT_LIST_HEAD(&ctx->hid_table);

	ctx->rx.l3l4_table = kcalloc(caps.l3l4_filters, sizeof(*ctx->rx.l3l4_table), GFP_KERNEL);
	ctx->rx.vlan_table = kcalloc(caps.vlan_filters, sizeof(*ctx->rx.vlan_table), GFP_KERNEL);
	ctx->tx.cbs_table = kcalloc(caps.tx_queues, sizeof(*ctx->tx.cbs_table), GFP_KERNEL);
	if (!ctx->rx.l3l4_table || !ctx->rx.vlan_table || !ctx->tx.cbs_table) {
		mutex_unlock(&eth_qos_mgr_list_lock);
		eth_qos_mgr_free_ctx(ctx);
		return ERR_PTR(-ENOMEM);
	}

	ctx->ndev = ndev;
	ctx->max_rx_queues = caps.rx_queues;
	ctx->max_tx_queues = caps.tx_queues;
	ctx->rx.max_l3l4_filters = caps.l3l4_filters;
	ctx->rx.max_vlan_filters = caps.vlan_filters;
	mutex_init(&ctx->lock);
	eth_qos_mgr_init_q_ch_status_table(ctx);
	list_add_tail(&ctx->list, &eth_qos_mgr_list);
	mutex_lock(&ctx->lock);
	mutex_unlock(&eth_qos_mgr_list_lock);

	return ctx;
}

static struct eth_qos_mgr_ctx *eth_qos_mgr_detach_ctx(struct net_device *ndev)
{
	struct eth_qos_mgr_ctx *ctx;

	mutex_lock(&eth_qos_mgr_list_lock);
	ctx = eth_qos_mgr_find_ctx(ndev);
	if (ctx) {
		mutex_lock(&ctx->lock);
		list_del(&ctx->list);
	}
	mutex_unlock(&eth_qos_mgr_list_lock);

	return ctx;
}

/* Drop the module ref once hid_table is empty; call after every removal. */
static void eth_qos_mgr_put_module_ref(struct eth_qos_mgr_ctx *ctx)
{
	if (ctx->module_ref && list_empty(&ctx->hid_table)) {
		module_put(THIS_MODULE);
		ctx->module_ref = false;
	}
}

static struct eth_qos_hid_entry *eth_qos_mgr_alloc_hid(struct eth_qos_mgr_ctx *ctx, u32 hid,
						       enum eth_qos_filter_type type)
{
	struct eth_qos_hid_entry *entry;

	if (eth_qos_mgr_find_hid(ctx, hid))
		return ERR_PTR(-EEXIST);

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return ERR_PTR(-ENOMEM);

	/* Pin eth_qos while any TC/filter is configured on this interface */
	if (!ctx->module_ref) {
		if (!try_module_get(THIS_MODULE)) {
			kfree(entry);
			return ERR_PTR(-ENODEV);
		}
		ctx->module_ref = true;
	}

	entry->hid = hid;
	entry->type = type;
	list_add_tail(&entry->list, &ctx->hid_table);

	return entry;
}

/* Return the index of an available L3/L4 filter entry */
static int eth_qos_mgr_get_l3l4_idx(struct eth_qos_mgr_ctx *ctx)
{
	u32 idx;

	for (idx = 0; idx < ctx->rx.max_l3l4_filters; idx++) {
		if (!ctx->rx.l3l4_table[idx].used)
			return idx;
	}

	return -ENOSPC;
}

/* Return the index of an available VLAN filter entry */
static int eth_qos_mgr_get_vlan_idx(struct eth_qos_mgr_ctx *ctx)
{
	u32 idx;

	for (idx = 0; idx < ctx->rx.max_vlan_filters; idx++) {
		if (!ctx->rx.vlan_table[idx].used)
			return idx;
	}

	return -ENOSPC;
}

static int eth_qos_mgr_validate_rx_queue(struct eth_qos_mgr_ctx *ctx, u32 queue)
{
	if (queue >= ctx->max_rx_queues)
		return -EINVAL;

	return 0;
}

static int eth_qos_mgr_validate_tx_queue(struct eth_qos_mgr_ctx *ctx, u32 queue)
{
	if (queue >= ctx->max_tx_queues)
		return -EINVAL;

	return 0;
}

static int eth_qos_mgr_validate_rx_q_ch_status(struct eth_qos_mgr_ctx *ctx, u32 ch,
						  enum eth_qos_filter_type type)
{
	if (ch >= ctx->max_rx_queues)
		return -EINVAL;

	return 0;
}

static int eth_qos_mgr_validate_tx_q_ch_status(struct eth_qos_mgr_ctx *ctx, u32 queue,
					       u32 ch, enum eth_qos_filter_type type)
{
	struct eth_qos_q_ch_entry *entry;

	if (ch >= ctx->max_tx_queues)
		return -EINVAL;

	if (type != ETH_QOS_FILTER_CBS)
		return 0;

	entry = eth_qos_mgr_find_q_ch_entry(&ctx->tx.q_ch_status_list, queue, ch);
	if (entry && entry->status == ETH_QOS_Q_CH_TX)
		return -EEXIST;

	return 0;
}

static bool eth_qos_mgr_rx_pcp_in_use(struct eth_qos_mgr_ctx *ctx)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(ctx->rx.pcp_table); i++) {
		if (ctx->rx.pcp_table[i].used)
			return true;
	}

	return false;
}

static bool eth_qos_mgr_rx_pcp_in_use_except(struct eth_qos_mgr_ctx *ctx, u32 pcp)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(ctx->rx.pcp_table); i++) {
		if (i != pcp && ctx->rx.pcp_table[i].used)
			return true;
	}

	return false;
}

static bool eth_qos_mgr_rx_pcp_queue_in_use_except(struct eth_qos_mgr_ctx *ctx,
						   u32 queue, u32 pcp)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(ctx->rx.pcp_table); i++) {
		if (i != pcp && ctx->rx.pcp_table[i].used &&
		    ctx->rx.pcp_table[i].queue == queue)
			return true;
	}

	return false;
}

static int eth_qos_mgr_validate_l3l4_input(u16 sport, u16 dport, const char *proto,
					   const char *sip, const char *dip,
					   const char *sipv6, const char *dipv6)
{
	bool have_l3 = sip || dip || sipv6 || dipv6;
	bool have_l4 = sport || dport || proto;

	if (!have_l3 && !have_l4)
		return -EINVAL;

	if (have_l3 && have_l4)
		return -EINVAL;

	return 0;
}

/* RX/TX channel state update helpers. */
static void eth_qos_mgr_set_rx_q_ch_status(struct eth_qos_mgr_ctx *ctx, u32 queue,
					      u32 ch, enum eth_qos_filter_type type,
					      bool hw_path)
{
	struct eth_qos_q_ch_entry *entry;

	if (ch >= ctx->max_rx_queues)
		return;

	entry = eth_qos_mgr_get_or_create_q_ch_entry(&ctx->rx.q_ch_status_list, queue, ch);
	if (!entry)
		return;

	eth_qos_mgr_update_ch_entry(entry, eth_qos_mgr_get_rx_q_ch_status(type),
				    hw_path, queue, ch);
}

static void eth_qos_mgr_refresh_rx_q_ch_status(struct eth_qos_mgr_ctx *ctx, u32 queue, u32 ch)
{
	struct eth_qos_hid_entry *entry;
	struct eth_qos_q_ch_entry *ch_entry;
	enum eth_qos_q_ch_status status = ETH_QOS_Q_CH_NONE;
	bool hw_path = false;

	if (ch >= ctx->max_rx_queues)
		return;

	list_for_each_entry(entry, &ctx->hid_table, list) {
		if (entry->queue != queue || entry->ch != ch)
			continue;

		status = eth_qos_mgr_get_rx_q_ch_status(entry->type);
		hw_path = entry->hw_path;
	}

	ch_entry = eth_qos_mgr_find_q_ch_entry(&ctx->rx.q_ch_status_list, queue, ch);
	if (status == ETH_QOS_Q_CH_NONE) {
		eth_qos_mgr_del_q_ch_entry(ch_entry);
		return;
	}

	if (!ch_entry)
		ch_entry = eth_qos_mgr_get_or_create_q_ch_entry(&ctx->rx.q_ch_status_list,
							      queue, ch);
	if (!ch_entry)
		return;

	eth_qos_mgr_update_ch_entry(ch_entry, status, hw_path, queue, ch);
}

static bool eth_qos_mgr_rx_queue_in_use_by_other_filters(struct eth_qos_mgr_ctx *ctx,
							 u32 queue, u32 hid)
{
	struct eth_qos_hid_entry *entry;

	list_for_each_entry(entry, &ctx->hid_table, list) {
		if (entry->hid == hid)
			continue;

		if (entry->queue != queue)
			continue;

		if (entry->type == ETH_QOS_FILTER_VLAN ||
		    entry->type == ETH_QOS_FILTER_L3L4)
			return true;
	}

	return false;
}

static void eth_qos_mgr_revert_default_rx_mapping(struct net_device *ndev, u32 queue)
{
	stmmac_api_queue_dma_map(ndev, queue, queue);
}

static int eth_qos_mgr_clear_tx_ipa_tc_bmap(struct net_device *ndev, u32 ch)
{
	struct ioss_interface *iface;
	struct ioss_device *idev;

	iface = ioss_netdev_to_iface(ndev);
	if (!iface)
		return -ENODEV;

	idev = ioss_iface_dev(iface);
	if (!idev)
		return -ENODEV;

	return ioss_ipa_set_tc_bmap(idev, false, ch, 0);
}

static void eth_qos_mgr_set_tx_q_ch_status(struct eth_qos_mgr_ctx *ctx, u32 queue, u32 ch,
					      enum eth_qos_filter_type type,
					      bool hw_path)
{
	struct eth_qos_q_ch_entry *entry;

	if (ch >= ctx->max_tx_queues)
		return;

	entry = eth_qos_mgr_get_or_create_q_ch_entry(&ctx->tx.q_ch_status_list, queue, ch);
	if (!entry)
		return;

	eth_qos_mgr_update_ch_entry(entry,
				    eth_qos_mgr_get_tx_q_ch_status(type, hw_path),
				    hw_path, queue, ch);
}

static void eth_qos_mgr_refresh_tx_q_ch_status(struct eth_qos_mgr_ctx *ctx, u32 queue, u32 ch)
{
	struct eth_qos_hid_entry *entry;
	struct eth_qos_q_ch_entry *ch_entry;
	enum eth_qos_q_ch_status status = ETH_QOS_Q_CH_NONE;
	bool hw_path = false;

	if (ch >= ctx->max_tx_queues)
		return;

	list_for_each_entry(entry, &ctx->hid_table, list) {
		if (entry->queue != queue || entry->ch != ch)
			continue;

		hw_path = entry->type == ETH_QOS_FILTER_CBS ?
			  entry->u.cbs.hw_path : entry->hw_path;
		status = eth_qos_mgr_get_tx_q_ch_status(entry->type, hw_path);
	}

	ch_entry = eth_qos_mgr_find_q_ch_entry(&ctx->tx.q_ch_status_list, queue, ch);
	if (status == ETH_QOS_Q_CH_NONE) {
		eth_qos_mgr_del_q_ch_entry(ch_entry);
		return;
	}

	if (!ch_entry)
		ch_entry = eth_qos_mgr_get_or_create_q_ch_entry(&ctx->tx.q_ch_status_list,
							      queue, ch);
	if (!ch_entry)
		return;

	eth_qos_mgr_update_ch_entry(ch_entry, status, hw_path, queue, ch);
}

/* Internal state cleanup helpers. */
static void eth_qos_mgr_clear_rx_ctx(struct eth_qos_mgr_ctx *ctx)
{
	struct eth_qos_hid_entry *entry;
	struct eth_qos_hid_entry *tmp;
	u32 i;

	for (i = 0; i < ctx->rx.max_vlan_filters; i++)
		memset(&ctx->rx.vlan_table[i], 0, sizeof(ctx->rx.vlan_table[i]));

	for (i = 0; i < ctx->rx.max_l3l4_filters; i++)
		memset(&ctx->rx.l3l4_table[i], 0, sizeof(ctx->rx.l3l4_table[i]));

	for (i = 0; i < ARRAY_SIZE(ctx->rx.pcp_table); i++)
		memset(&ctx->rx.pcp_table[i], 0, sizeof(ctx->rx.pcp_table[i]));

	while (!list_empty(&ctx->rx.q_ch_status_list))
		eth_qos_mgr_del_q_ch_entry(list_first_entry(&ctx->rx.q_ch_status_list,
						       struct eth_qos_q_ch_entry, list));

	list_for_each_entry_safe(entry, tmp, &ctx->hid_table, list) {
		if (entry->type == ETH_QOS_FILTER_SW_TX_PCP || entry->type == ETH_QOS_FILTER_CBS)
			continue;

		list_del(&entry->list);
		kfree(entry);
	}
	eth_qos_mgr_put_module_ref(ctx);

	ctx->rx.ra_users = 0;
}

/*
 * Best-effort: a failing HW step is recorded in fail_ret and the remaining
 * entries are still cleared, and the RX SW context is always reset so no
 * stale filter/hid/channel state survives a partial HW failure.
 */
static int eth_qos_mgr_clear_rx_hw(struct eth_qos_mgr_ctx *ctx)
{
	u32 i;
	int ret;
	int fail_ret = 0;

	for (i = 0; i < ctx->rx.max_vlan_filters; i++) {
		if (!ctx->rx.vlan_table[i].used)
			continue;

		ret = stmmac_api_del_hw_vlan_rx_fltr(ctx->ndev, ctx->rx.vlan_table[i].vlanid);
		if (ret) {
			eth_qos_log_err(&ctx->ndev->dev, "failed to delete VLAN filter for VLAN ID %u: ret=%d",
					ctx->rx.vlan_table[i].vlanid, ret);
			fail_ret = ret;
			continue;
		}
		eth_qos_mgr_revert_default_rx_mapping(ctx->ndev, ctx->rx.vlan_table[i].queue);
		eth_qos_log_cfg(&ctx->ndev->dev, "eth_qos_mgr: cleared VLAN filter idx=%u vlanid=%u queue=%u",
				i, ctx->rx.vlan_table[i].vlanid, ctx->rx.vlan_table[i].queue);
	}

	for (i = 0; i < ctx->rx.max_l3l4_filters; i++) {
		if (!ctx->rx.l3l4_table[i].used)
			continue;
		ret = stmmac_api_config_l3_filter_with_route_mask(ctx->ndev, i, false,
							    false, false, false,
							    0, NULL, 0, 0);
		if (ret) {
			eth_qos_log_err(&ctx->ndev->dev, "failed to config L3 filter for index %u: ret=%d", i, ret);
			fail_ret = ret;
			continue;
		}

		ret = stmmac_api_config_l4_filter_with_route(ctx->ndev, i, false,
							     false, false, false, false, 0, 0, 0);
		if (ret) {
			eth_qos_log_err(&ctx->ndev->dev, "failed to config L4 filter for index %u: ret=%d", i, ret);
			fail_ret = ret;
			continue;
		}

		eth_qos_mgr_revert_default_rx_mapping(ctx->ndev, ctx->rx.l3l4_table[i].queue);
		eth_qos_log_cfg(&ctx->ndev->dev, "eth_qos_mgr: cleared L3/L4 filter idx=%u queue=%u",
				i, ctx->rx.l3l4_table[i].queue);
	}

	for (i = 0; i < ARRAY_SIZE(ctx->rx.pcp_table); i++) {
		if (!ctx->rx.pcp_table[i].used)
			continue;
		ret = stmmac_api_config_pcp(ctx->ndev, BIT(ctx->rx.pcp_table[i].pcp),
					    ctx->rx.pcp_table[i].queue, true);
		if (ret) {
			eth_qos_log_err(&ctx->ndev->dev, "failed to config PCP for index %u: ret=%d", i, ret);
			fail_ret = ret;
			continue;
		}

		ret = stmmac_api_tx_pfc_configure(ctx->ndev, 0, 0, false,
						  ctx->rx.pcp_table[i].queue);
		if (ret) {
			eth_qos_log_err(&ctx->ndev->dev,
					"failed to clear PFC TX flow control for PCP index %u: ret=%d",
					i, ret);
			fail_ret = ret;
			continue;
		}

		eth_qos_mgr_revert_default_rx_mapping(ctx->ndev, ctx->rx.pcp_table[i].queue);
		eth_qos_log_cfg(&ctx->ndev->dev,
				"eth_qos_mgr: cleared PCP filter pcp=%u queue=%u and PFC TX flow control",
				i, ctx->rx.pcp_table[i].queue);
	}

	ret = stmmac_api_rx_pfc_configure(ctx->ndev, false);
	if (ret) {
		eth_qos_log_err(&ctx->ndev->dev, "failed to disable PFC: ret=%d", ret);
		fail_ret = ret;
	} else {
		eth_qos_log_cfg(&ctx->ndev->dev, "eth_qos_mgr: disabled PFC");
	}

	ctx->rx.ra_users = 0;
	ret = stmmac_api_set_ra_mode(ctx->ndev, false);
	if (ret) {
		eth_qos_log_err(&ctx->ndev->dev, "failed to set RA mode: ret=%d", ret);
		fail_ret = ret;
	} else {
		eth_qos_log_cfg(&ctx->ndev->dev, "eth_qos_mgr: disabled RA mode");
	}

	eth_qos_mgr_clear_rx_ctx(ctx);

	return fail_ret;
}

static void eth_qos_mgr_clear_tx_ctx(struct eth_qos_mgr_ctx *ctx)
{
	struct eth_qos_hid_entry *entry;
	struct eth_qos_hid_entry *tmp;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(ctx->tx.pcp_table); i++)
		memset(&ctx->tx.pcp_table[i], 0, sizeof(ctx->tx.pcp_table[i]));

	for (i = 0; i < ctx->max_tx_queues; i++)
		memset(&ctx->tx.cbs_table[i], 0, sizeof(ctx->tx.cbs_table[i]));

	while (!list_empty(&ctx->tx.q_ch_status_list))
		eth_qos_mgr_del_q_ch_entry(list_first_entry(&ctx->tx.q_ch_status_list,
						       struct eth_qos_q_ch_entry, list));

	list_for_each_entry_safe(entry, tmp, &ctx->hid_table, list) {
		if (entry->type != ETH_QOS_FILTER_SW_TX_PCP && entry->type != ETH_QOS_FILTER_CBS)
			continue;

		list_del(&entry->list);
		kfree(entry);
	}
	eth_qos_mgr_put_module_ref(ctx);
}

static int eth_qos_mgr_clear_tx_hw(struct eth_qos_mgr_ctx *ctx)
{
	u32 i;
	int ret;
	int fail_ret = 0;

	/*
	 * Queue 0 is not AVB capable so it never holds a CBS shaper, but it can
	 * hold a no-BW TC (mapping only), so the scan starts at 0 and skips
	 * the shaper reset for such entries.
	 */
	for (i = 0; i < ctx->max_tx_queues; i++) {
		if (!ctx->tx.cbs_table[i].used)
			continue;
		if (ctx->tx.cbs_table[i].no_bw) {
			ret = eth_qos_mgr_set_q2tc_map(ctx->ndev, i, i);
			if (ret) {
				eth_qos_log_err(&ctx->ndev->dev,
						"failed to revert Q2TC map for index %u: ret=%d",
						i, ret);
				fail_ret = ret;
			}
		} else {
			ret = eth_qos_mgr_config_cbs(ctx->ndev, false, 0, 0, 0, 0, i,
						     ctx->tx.cbs_table[i].etc);
			if (ret) {
				eth_qos_log_err(&ctx->ndev->dev, "failed to config CBS for index %u: ret=%d", i, ret);
				fail_ret = ret;
			}
		}

		if (ctx->tx.cbs_table[i].used && ctx->tx.cbs_table[i].hw_path) {
			ret = eth_qos_mgr_clear_tx_ipa_tc_bmap(ctx->ndev,
							       ctx->tx.cbs_table[i].ch);
			if (ret) {
				eth_qos_log_err(&ctx->ndev->dev,
						"failed to clear IOSS TC bitmap for CBS index %u ch=%u: ret=%d",
						i, ctx->tx.cbs_table[i].ch, ret);
				fail_ret = ret;
			} else {
				eth_qos_log_cfg(&ctx->ndev->dev,
						"eth_qos_mgr: cleared IOSS TC bitmap for CBS index=%u tc=%u ch=%u",
						i, ctx->tx.cbs_table[i].tc, ctx->tx.cbs_table[i].ch);
			}
		}
	}

	eth_qos_mgr_clear_tx_ctx(ctx);

	return fail_ret;
}

/* Debug/dump formatting helpers. */
#define ETH_QOS_MGR_DUMP_RULE \
	"--------------------------------------------------------------------------------\n"

static const struct {
	enum eth_qos_filter_type type;
	const char *label;
} eth_qos_mgr_usage[] = {
	{ ETH_QOS_FILTER_CBS,       "CBS TCs" },
	{ ETH_QOS_FILTER_SW_TX_PCP, "TX PCP Filters" },
	{ ETH_QOS_FILTER_VLAN,      "RX VLAN Filters" },
	{ ETH_QOS_FILTER_L3L4,      "RX L3/L4 Filters" },
	{ ETH_QOS_FILTER_PCP,       "RX PCP Filters" },
};

static const char *eth_qos_mgr_filter_type_str(enum eth_qos_filter_type type)
{
	switch (type) {
	case ETH_QOS_FILTER_PCP:
		return "pcp";
	case ETH_QOS_FILTER_SW_TX_PCP:
		return "tx_pcp";
	case ETH_QOS_FILTER_VLAN:
		return "vlan";
	case ETH_QOS_FILTER_L3L4:
		return "l3l4";
	case ETH_QOS_FILTER_CBS:
		return "cbs";
	default:
		return "none";
	}
}

static const char *eth_qos_mgr_path_str(bool hw_path)
{
	return hw_path ? "HW" : "SW";
}

static ssize_t eth_qos_mgr_dump_section(char *buf, size_t buf_sz, ssize_t len,
					const char *title, const char *hdr)
{
	return len + scnprintf(buf + len, buf_sz - len,
			       "\n%s:\n%s\n" ETH_QOS_MGR_DUMP_RULE,
			       title, hdr);
}

static ssize_t eth_qos_mgr_dump_none(char *buf, size_t buf_sz, ssize_t len, u32 rows)
{
	if (!rows)
		len += scnprintf(buf + len, buf_sz - len, "(none)\n");

	return len;
}

static ssize_t eth_qos_mgr_dump_summary(struct eth_qos_mgr_ctx *ctx, char *buf,
					size_t buf_sz, ssize_t len)
{
	struct eth_qos_hid_entry *entry;
	u32 i, count;

	len += scnprintf(buf + len, buf_sz - len,
			 "Capabilities:\n"
			 "  %-19s: %u\n  %-19s: %u\n"
			 "\nResource Usage:\n",
			 "L3/L4 Filters", ctx->rx.max_l3l4_filters,
			 "VLAN Filters", ctx->rx.max_vlan_filters);

	for (i = 0; i < ARRAY_SIZE(eth_qos_mgr_usage); i++) {
		count = 0;
		list_for_each_entry(entry, &ctx->hid_table, list)
			count += entry->type == eth_qos_mgr_usage[i].type;

		len += scnprintf(buf + len, buf_sz - len, "  %-19s: %u\n",
				 eth_qos_mgr_usage[i].label, count);
	}

	return len;
}

static ssize_t eth_qos_mgr_dump_pcp_table(struct eth_qos_mgr_ctx *ctx, char *buf,
					  size_t buf_sz, ssize_t len, const char *title,
					  enum eth_qos_filter_type type)
{
	struct eth_qos_hid_entry *entry;
	u32 rows = 0;

	len = eth_qos_mgr_dump_section(buf, buf_sz, len, title,
				       "HID  Queue  Ch  Path  PCP");

	list_for_each_entry(entry, &ctx->hid_table, list) {
		if (entry->type != type)
			continue;

		len += scnprintf(buf + len, buf_sz - len, "%-5u%-7u%-4u%-6s%u\n",
				 entry->hid, entry->queue, entry->ch,
				 eth_qos_mgr_path_str(entry->hw_path), entry->u.pcp.pcp);
		rows++;
	}

	return eth_qos_mgr_dump_none(buf, buf_sz, len, rows);
}

static ssize_t eth_qos_mgr_dump_l3l4_fields(struct eth_qos_l3l4_entry *l3l4, char *buf,
					    size_t buf_sz, ssize_t len)
{
	const char *proto = l3l4->protocol == IPPROTO_TCP ? "tcp" :
			    l3l4->protocol == IPPROTO_UDP ? "udp" : NULL;
	const char *sep = "";

	if (proto) {
		len += scnprintf(buf + len, buf_sz - len, "%sproto=%s", sep, proto);
		sep = " ";
	}
	if (l3l4->sip) {
		len += scnprintf(buf + len, buf_sz - len, "%ssip=%pI4h", sep, &l3l4->sip);
		sep = " ";
	}
	if (l3l4->dip) {
		len += scnprintf(buf + len, buf_sz - len, "%sdip=%pI4h", sep, &l3l4->dip);
		sep = " ";
	}
	if (!eth_qos_mgr_ipv6_addr_any(l3l4->sipv6)) {
		len += scnprintf(buf + len, buf_sz - len, "%ssipv6=%pI6c", sep, l3l4->sipv6);
		sep = " ";
	}
	if (!eth_qos_mgr_ipv6_addr_any(l3l4->dipv6)) {
		len += scnprintf(buf + len, buf_sz - len, "%sdipv6=%pI6c", sep, l3l4->dipv6);
		sep = " ";
	}
	if (l3l4->sport) {
		len += scnprintf(buf + len, buf_sz - len, "%ssport=%u", sep, l3l4->sport);
		sep = " ";
	}
	if (l3l4->dport)
		len += scnprintf(buf + len, buf_sz - len, "%sdport=%u", sep, l3l4->dport);

	return len;
}

static ssize_t eth_qos_mgr_dump_dma_table(struct eth_qos_mgr_ctx *ctx, char *buf,
					  size_t buf_sz, ssize_t len)
{
	struct eth_qos_hid_entry *entry;
	u32 rows = 0;

	len = eth_qos_mgr_dump_section(buf, buf_sz, len, "RX DMA Filters",
				       "HID  Queue  Ch  Path  Idx  Type  Filters");

	list_for_each_entry(entry, &ctx->hid_table, list) {
		bool vlan = entry->type == ETH_QOS_FILTER_VLAN;
		u32 idx = vlan ? entry->u.vlan.idx : entry->u.l3l4.idx;

		if (!eth_qos_mgr_is_dma_type(entry->type))
			continue;

		len += scnprintf(buf + len, buf_sz - len, "%-5u%-7u%-4u%-6s%-5u%-6s",
				 entry->hid, entry->queue, entry->ch,
				 eth_qos_mgr_path_str(entry->hw_path), idx, vlan ? "VLAN" : "L3L4");
		if (vlan)
			len += scnprintf(buf + len, buf_sz - len, "vid=%u", entry->u.vlan.vlanid);
		else if (idx < ctx->rx.max_l3l4_filters)
			len = eth_qos_mgr_dump_l3l4_fields(&ctx->rx.l3l4_table[idx], buf,
							   buf_sz, len);
		len += scnprintf(buf + len, buf_sz - len, "\n");
		rows++;
	}

	return eth_qos_mgr_dump_none(buf, buf_sz, len, rows);
}

static ssize_t eth_qos_mgr_dump_tc_table(struct eth_qos_mgr_ctx *ctx, char *buf,
					 size_t buf_sz, ssize_t len)
{
	struct eth_qos_hid_entry *entry;
	u32 rows = 0;

	len = eth_qos_mgr_dump_section(buf, buf_sz, len, "Traffic Shaping TCs",
				       "HID  TC  HWPrio  Queue  Ch  Path  Type  IdleSlope  SendSlope  HiCredit  LoCredit");

	list_for_each_entry(entry, &ctx->hid_table, list) {
		struct eth_qos_cbs_entry *cbs;

		if (entry->type != ETH_QOS_FILTER_CBS || entry->queue >= ctx->max_tx_queues)
			continue;

		cbs = &ctx->tx.cbs_table[entry->queue];
		len += scnprintf(buf + len, buf_sz - len, "%-5u%-4u%-8u%-7u%-4u%-6s",
				 entry->hid, entry->tc, entry->etc, entry->queue, entry->ch,
				 eth_qos_mgr_path_str(entry->hw_path));
		if (cbs->no_bw)
			len += scnprintf(buf + len, buf_sz - len, "%-6s%-11s%-11s%-10s%s\n",
					 "NoBW", "-", "-", "-", "-");
		else
			len += scnprintf(buf + len, buf_sz - len, "%-6s%-11d%-11d%-10d%d\n",
					 "CBS", cbs->idleslope, cbs->sendslope,
					 cbs->hicredit, cbs->locredit);
		rows++;
	}

	return eth_qos_mgr_dump_none(buf, buf_sz, len, rows);
}

/* Public QoS programming APIs. */
int eth_qos_mgr_add_vlan(struct net_device *ndev, u32 hid, u32 queue, u32 ch,
			 bool hw_path, u16 vlanid)
{
	struct eth_qos_mgr_ctx *ctx;
	struct eth_qos_hid_entry *entry;
	int idx;
	int ret;

	ctx = eth_qos_mgr_get_or_create_ctx_locked(ndev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	/* Validate software-visible RX resources before touching hardware state. */
	ret = eth_qos_mgr_validate_rx_queue(ctx, queue);
	if (ret)
		goto out_unlock;

	ret = eth_qos_mgr_validate_rx_q_ch_status(ctx, ch, ETH_QOS_FILTER_VLAN);
	if (ret)
		goto out_unlock;

	entry = eth_qos_mgr_alloc_hid(ctx, hid, ETH_QOS_FILTER_VLAN);
	if (IS_ERR(entry)) {
		ret = PTR_ERR(entry);
		goto out_unlock;
	}

	idx = eth_qos_mgr_get_vlan_idx(ctx);
	if (idx < 0) {
		ret = idx;
		goto err_free_entry;
	}

	/*
	 * Program the stmmac VLAN routing path and ensure the target queue
	 * is dynamically mapped before the filter is enabled.
	 */
	if (!ctx->rx.ra_users) {
		ret = stmmac_api_set_ra_mode(ndev, true);
		if (ret)
			goto err_free_entry;
	}
	stmmac_api_queue_dma_map_dynamic(ndev, queue);
	ret = stmmac_api_add_hw_vlan_rx_routing_fltr(ndev, vlanid, ch);
	if (ret)
		goto err_disable_ra;

	/* Update the manager tables only after hardware programming succeeds. */
	ctx->rx.vlan_table[idx].used = true;
	ctx->rx.vlan_table[idx].hw_path = hw_path;
	ctx->rx.vlan_table[idx].vlanid = vlanid;
	ctx->rx.vlan_table[idx].queue = queue;
	ctx->rx.vlan_table[idx].ch = ch;

	ctx->rx.ra_users++;
	entry->queue = queue;
	entry->ch = ch;
	entry->hw_path = hw_path;
	entry->u.vlan.vlanid = vlanid;
	entry->u.vlan.idx = idx;
	eth_qos_mgr_set_rx_q_ch_status(ctx, queue, ch, entry->type, hw_path);
	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: added VLAN hid=%u vlanid=%u queue=%u ch=%u path=%s",
			hid, vlanid, queue, ch, hw_path ? "hw" : "sw");
	ret = 0;
	goto out_unlock;

err_disable_ra:
	if (!ctx->rx.ra_users)
		stmmac_api_set_ra_mode(ndev, false);
err_free_entry:
	list_del(&entry->list);
	kfree(entry);
	eth_qos_mgr_put_module_ref(ctx);
out_unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

int eth_qos_mgr_add_l3l4(struct net_device *ndev, u32 hid, u32 queue, u32 ch,
			 bool hw_path, u16 sport, u16 dport, const char *proto,
			 const char *sip, const char *dip,
			 const char *sipv6, const char *dipv6)
{
	struct eth_qos_mgr_ctx *ctx;
	struct eth_qos_hid_entry *entry;
	struct sockaddr_storage address;
	u32 ipv6_addr[4];
	u32 sip_addr = 0, dip_addr = 0;
	int idx;
	int ret;

	ctx = eth_qos_mgr_get_or_create_ctx_locked(ndev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	/* Validate queue/channel ownership and reject mixed L3/L4 input forms. */
	ret = eth_qos_mgr_validate_rx_queue(ctx, queue);
	if (ret)
		goto out_unlock;

	ret = eth_qos_mgr_validate_rx_q_ch_status(ctx, ch, ETH_QOS_FILTER_L3L4);
	if (ret)
		goto out_unlock;

	ret = eth_qos_mgr_validate_l3l4_input(sport, dport, proto, sip, dip,
					      sipv6, dipv6);
	if (ret)
		goto out_unlock;

	entry = eth_qos_mgr_alloc_hid(ctx, hid, ETH_QOS_FILTER_L3L4);
	if (IS_ERR(entry)) {
		ret = PTR_ERR(entry);
		goto out_unlock;
	}

	idx = eth_qos_mgr_get_l3l4_idx(ctx);
	if (idx < 0) {
		ret = idx;
		goto err_free_entry;
	}

	/*
	 * Prepare the stmmac routing path first, then program each requested
	 * L3/L4 match field into the allocated classifier slot.
	 */
	if (!ctx->rx.ra_users) {
		ret = stmmac_api_set_ra_mode(ndev, true);
		if (ret)
			goto err_free_entry;
	}
	stmmac_api_queue_dma_map_dynamic(ndev, queue);

	if (sip) {
		inet_pton_with_scope(&init_net, AF_UNSPEC, sip, NULL, &address);
		eth_qos_mgr_convert_ip_addr(&address, &sip_addr, NULL);
		ret = stmmac_api_config_l3_filter_with_route_mask(ndev, idx, true, false, true, false,
							    sip_addr, NULL, 32, ch);
		if (ret)
			goto err_disable_filters;
	}

	if (dip) {
		inet_pton_with_scope(&init_net, AF_UNSPEC, dip, NULL, &address);
		eth_qos_mgr_convert_ip_addr(&address, &dip_addr, NULL);
		ret = stmmac_api_config_l3_filter_with_route_mask(ndev, idx, true, false, false, false,
							    dip_addr, NULL, 32, ch);
		if (ret)
			goto err_disable_filters;
	}

	if (sipv6) {
		inet_pton_with_scope(&init_net, AF_UNSPEC, sipv6, NULL, &address);
		eth_qos_mgr_convert_ip_addr(&address, NULL, ipv6_addr);
		ret = stmmac_api_config_l3_filter_with_route_mask(ndev, idx, true, true, true, false,
							    0, ipv6_addr, 128, ch);
		if (ret)
			goto err_disable_filters;
	}

	if (dipv6) {
		inet_pton_with_scope(&init_net, AF_UNSPEC, dipv6, NULL, &address);
		eth_qos_mgr_convert_ip_addr(&address, NULL, ipv6_addr);
		ret = stmmac_api_config_l3_filter_with_route_mask(ndev, idx, true, true, false, false,
							    0, ipv6_addr, 128, ch);
		if (ret)
			goto err_disable_filters;
	}

	if ((sport || dport) && proto && (!strcmp(proto, "tcp") || !strcmp(proto, "TCP"))) {
		ret = stmmac_api_config_l4_filter_with_route(ndev, idx, true, false,
							     sport != 0, dport != 0, false,
							     sport, dport, ch);
		if (ret)
			goto err_disable_filters;
	} else if ((sport || dport) && proto && (!strcmp(proto, "udp") || !strcmp(proto, "UDP"))) {
		ret = stmmac_api_config_l4_filter_with_route(ndev, idx, true, true,
							     sport != 0, dport != 0, false,
							     sport, dport, ch);
		if (ret)
			goto err_disable_filters;
	}

	/* Mirror the active filter programming in the software tracking table. */
	ctx->rx.l3l4_table[idx].used = true;
	ctx->rx.l3l4_table[idx].hw_path = hw_path;
	ctx->rx.l3l4_table[idx].queue = queue;
	ctx->rx.l3l4_table[idx].ch = ch;
	ctx->rx.l3l4_table[idx].sip = sip_addr;
	ctx->rx.l3l4_table[idx].dip = dip_addr;
	ctx->rx.l3l4_table[idx].sport = sport;
	ctx->rx.l3l4_table[idx].dport = dport;
	if (sipv6)
		memcpy(ctx->rx.l3l4_table[idx].sipv6, ipv6_addr,
		       sizeof(ctx->rx.l3l4_table[idx].sipv6));
	if (dipv6)
		memcpy(ctx->rx.l3l4_table[idx].dipv6, ipv6_addr,
		       sizeof(ctx->rx.l3l4_table[idx].dipv6));
	if (proto && (!strcmp(proto, "tcp") || !strcmp(proto, "TCP")))
		ctx->rx.l3l4_table[idx].protocol = IPPROTO_TCP;
	else if (proto && (!strcmp(proto, "udp") || !strcmp(proto, "UDP")))
		ctx->rx.l3l4_table[idx].protocol = IPPROTO_UDP;

	ctx->rx.ra_users++;
	entry->queue = queue;
	entry->ch = ch;
	entry->hw_path = hw_path;
	entry->u.l3l4.idx = idx;
	eth_qos_mgr_set_rx_q_ch_status(ctx, queue, ch, entry->type, hw_path);
	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: added L3/L4 hid=%u idx=%d queue=%u ch=%u path=%s",
			hid, idx, queue, ch, hw_path ? "hw" : "sw");
	ret = 0;
	goto out_unlock;

err_disable_filters:
	stmmac_api_config_l3_filter_with_route_mask(ndev, idx, false, false, false, false, 0, NULL, 0, 0);
	stmmac_api_config_l4_filter_with_route(ndev, idx, false, false, false, false, false, 0, 0, 0);
	if (!ctx->rx.ra_users)
		stmmac_api_set_ra_mode(ndev, false);
err_free_entry:
	list_del(&entry->list);
	kfree(entry);
	eth_qos_mgr_put_module_ref(ctx);
out_unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

int eth_qos_mgr_add_pcp(struct net_device *ndev, u32 hid, u8 pcp, u32 queue, u32 ch,
			bool hw_path)
{
	struct eth_qos_mgr_ctx *ctx;
	struct eth_qos_hid_entry *entry;
	int ret;

	ctx = eth_qos_mgr_get_or_create_ctx_locked(ndev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	/* Validate the requested RX queue/channel before programming PCP routing. */
	ret = eth_qos_mgr_validate_rx_queue(ctx, queue);
	if (ret)
		goto out_unlock;

	ret = eth_qos_mgr_validate_rx_q_ch_status(ctx, ch, ETH_QOS_FILTER_PCP);
	if (ret)
		goto out_unlock;

	entry = eth_qos_mgr_alloc_hid(ctx, hid, ETH_QOS_FILTER_PCP);
	if (IS_ERR(entry)) {
		ret = PTR_ERR(entry);
		goto out_unlock;
	}

	/* Push the PCP-to-queue/channel mapping down to stmmac hardware. */
	if (!ctx->rx.ra_users) {
		ret = stmmac_api_set_ra_mode(ndev, true);
		if (ret)
			goto err_free_entry;
	}
	ret = stmmac_api_config_pcp(ndev, BIT(pcp), queue, false);
	if (ret)
		goto err_disable_ra;

	ret = stmmac_api_rx_pfc_configure(ndev, true);
	if (ret)
		goto err_clear_pcp;
	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: enabled PFC for PCP hid=%u pcp=%u queue=%u",
			hid, pcp, queue);

	ret = stmmac_api_tx_pfc_configure(ndev, ETH_QOS_PFC_PAUSE_TIME,
					  ETH_QOS_PFC_PLT,
					  true, queue);
	if (ret)
		goto err_disable_pfc;
	eth_qos_log_cfg(&ndev->dev,
			"eth_qos_mgr: configured PFC TX flow control for PCP hid=%u pcp=%u queue=%u pause=%u plt=0x%x",
			hid, pcp, queue, ETH_QOS_PFC_PAUSE_TIME, ETH_QOS_PFC_PLT);

	stmmac_api_queue_dma_map(ndev, queue, ch);

	/* Record the programmed PCP route in the manager tables. */
	ctx->rx.pcp_table[pcp].used = true;
	ctx->rx.pcp_table[pcp].hw_path = hw_path;
	ctx->rx.pcp_table[pcp].pcp = pcp;
	ctx->rx.pcp_table[pcp].queue = queue;
	ctx->rx.pcp_table[pcp].ch = ch;

	ctx->rx.ra_users++;
	entry->queue = queue;
	entry->ch = ch;
	entry->hw_path = hw_path;
	entry->u.pcp.pcp = pcp;
	eth_qos_mgr_set_rx_q_ch_status(ctx, queue, ch, entry->type, hw_path);
	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: added PCP hid=%u pcp=%u queue=%u ch=%u path=%s",
			hid, pcp, queue, ch, hw_path ? "hw" : "sw");
	ret = 0;
	goto out_unlock;

err_disable_pfc:
	if (!eth_qos_mgr_rx_pcp_in_use(ctx))
		stmmac_api_rx_pfc_configure(ndev, false);
err_clear_pcp:
	stmmac_api_config_pcp(ndev, BIT(pcp), queue, true);
err_disable_ra:
	if (!ctx->rx.ra_users)
		stmmac_api_set_ra_mode(ndev, false);
err_free_entry:
	list_del(&entry->list);
	kfree(entry);
	eth_qos_mgr_put_module_ref(ctx);
out_unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

int eth_qos_mgr_add_tx_pcp(struct net_device *ndev, u32 hid, u8 pcp, u32 queue, u32 ch)
{
	struct eth_qos_mgr_ctx *ctx;
	struct eth_qos_hid_entry *entry;
	int ret;

	ctx = eth_qos_mgr_get_or_create_ctx_locked(ndev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	/* Validate the TX queue/channel pair used for egress PCP selection. */
	ret = eth_qos_mgr_validate_tx_queue(ctx, queue);
	if (ret)
		goto out_unlock;

	entry = eth_qos_mgr_alloc_hid(ctx, hid, ETH_QOS_FILTER_SW_TX_PCP);
	if (IS_ERR(entry)) {
		ret = PTR_ERR(entry);
		goto out_unlock;
	}

	ret = eth_qos_mgr_validate_tx_queue(ctx, ch);
	if (ret)
		goto err_free_entry;

	/* Program the PCP mapping in stmmac before exposing it in software. */
	// TODO: stmmac currently lacks a dedicated API for TX PCP routing

	/* Update the TX PCP table and HID tracking after successful programming. */
	ctx->tx.pcp_table[pcp].used = true;
	ctx->tx.pcp_table[pcp].pcp = pcp;
	ctx->tx.pcp_table[pcp].queue = queue;
	ctx->tx.pcp_table[pcp].ch = ch;

	entry->queue = queue;
	entry->ch = ch;
	entry->u.pcp.pcp = pcp;
	eth_qos_mgr_set_tx_q_ch_status(ctx, queue, ch, entry->type, false);
	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: added TX PCP hid=%u pcp=%u queue=%u ch=%u",
			hid, pcp, queue, ch);
	ret = 0;
	goto out_unlock;

err_free_entry:
	list_del(&entry->list);
	kfree(entry);
	eth_qos_mgr_put_module_ref(ctx);
out_unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

/*
 * eth_qos_mgr_add_cbs - add a DL traffic class, shaped or unshaped
 *
 * Programs the queue -> ETC mapping and, on the hardware path, the IOSS TC
 * bitmap. Whether a credit-based shaper is installed on top depends on the
 * four shaper parameters:
 *
 *   - non-zero: a CBS shaper is programmed with them, as normal.
 *   - ALL ZERO: no shaper is installed; only the mapping is programmed. This
 *     is how the QoS manager asks for a traffic class that is classified to a
 *     queue/ETC but not rate limited, reusing this same entry point and the
 *     same "config cbs" sysfs command rather than a separate one.
 *
 * All-zero must never be handed to the shaper: tc_setup_cbs() derives
 * portTransmitRate from idleslope-sendslope and rejects zero outright, and
 * dwxgmac2_config_cbs() would write the zeros and still set XGMAC_CBS --
 * arming a shaper that never accrues credit, which starves the queue instead
 * of leaving it unshaped. Hence the separate mapping-only call below.
 *
 * Unlike CBS, the mapping-only path has no queue restriction: tc_setup_cbs()
 * rejects queue 0 as not AVB capable, but a plain Q2TC mapping has no such
 * limit, so queue 0 is accepted for an unshaped traffic class.
 */
int eth_qos_mgr_add_cbs(struct net_device *ndev, u32 hid, u32 tc, u32 etc, u32 queue, u32 ch,
			bool hw_path, int sendslope, int idleslope,
			int hicredit, int locredit)
{
	struct eth_qos_mgr_ctx *ctx;
	struct eth_qos_hid_entry *entry;
	struct ioss_interface *iface;
	struct ioss_device *idev;
	bool no_bw;
	int ret;

	/* All-zero shaper parameters mean "map the queue, install no shaper". */
	no_bw = !idleslope && !sendslope && !hicredit && !locredit;

	ctx = eth_qos_mgr_get_or_create_ctx_locked(ndev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	/* Validate the TX queue/channel resources before programming. */
	ret = eth_qos_mgr_validate_tx_queue(ctx, queue);
	if (ret)
		goto out_unlock;

	ret = eth_qos_mgr_validate_tx_q_ch_status(ctx, queue, ch, ETH_QOS_FILTER_CBS);
	if (ret)
		goto out_unlock;

	entry = eth_qos_mgr_alloc_hid(ctx, hid, ETH_QOS_FILTER_CBS);
	if (IS_ERR(entry)) {
		ret = PTR_ERR(entry);
		goto out_unlock;
	}

	/*
	 * Program the queue first -- with a shaper, or mapping-only when no
	 * bandwidth was supplied. When the flow uses the hardware path, also
	 * mirror the traffic-class mapping into IOSS.
	 */
	if (no_bw)
		ret = eth_qos_mgr_set_q2tc_map(ndev, queue, etc);
	else
		ret = eth_qos_mgr_config_cbs(ndev, true, sendslope, idleslope,
					     hicredit, locredit, queue, etc);
	if (ret)
		goto err_free_entry;

	if (no_bw)
		eth_qos_log_cfg(&ndev->dev,
				"eth_qos_mgr: configured no-BW TC hid=%u queue=%u ch=%u tc=%u etc=%u",
				hid, queue, ch, tc, etc);
	else
		eth_qos_log_cfg(&ndev->dev,
				"eth_qos_mgr: configured CBS hid=%u queue=%u ch=%u tc=%u idle=%d send=%d hi=%d lo=%d",
				hid, queue, ch, tc, idleslope, sendslope, hicredit, locredit);

	if (hw_path) {
		iface = ioss_netdev_to_iface(ndev);
		if (!iface) {
			ret = -ENODEV;
			goto err_unprogram;
		}

		idev = ioss_iface_dev(iface);
		if (!idev) {
			ret = -ENODEV;
			goto err_unprogram;
		}

		ret = ioss_ipa_set_tc_bmap(idev, false, ch, BIT(tc));
		if (ret)
			goto err_unprogram;
		eth_qos_log_cfg(&ndev->dev,
				"eth_qos_mgr: configured IOSS TC bitmap hid=%u tc=%u ch=%u",
				hid, tc, ch);
	}


	/* Persist the configuration so it can be dumped/replayed later. */
	ctx->tx.cbs_table[queue].used = true;
	ctx->tx.cbs_table[queue].hw_path = hw_path;
	ctx->tx.cbs_table[queue].no_bw = no_bw;
	ctx->tx.cbs_table[queue].tc = tc;
	ctx->tx.cbs_table[queue].etc = etc;
	ctx->tx.cbs_table[queue].queue = queue;
	ctx->tx.cbs_table[queue].ch = ch;
	ctx->tx.cbs_table[queue].idleslope = idleslope;
	ctx->tx.cbs_table[queue].sendslope = sendslope;
	ctx->tx.cbs_table[queue].hicredit = hicredit;
	ctx->tx.cbs_table[queue].locredit = locredit;

	entry->queue = queue;
	entry->tc = tc;
	entry->etc = etc;
	entry->ch = ch;
	entry->hw_path = hw_path;
	entry->u.cbs.hw_path = hw_path;
	entry->u.cbs.no_bw = no_bw;
	eth_qos_mgr_set_tx_q_ch_status(ctx, queue, ch, entry->type, hw_path);

	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: added %s hid=%u queue=%u ch=%u tc=%u path=%s",
			no_bw ? "no-BW TC" : "CBS",
			hid, queue, ch, tc, hw_path ? "hw" : "sw");

	ret = 0;
	goto out_unlock;

err_unprogram:
	/*
	 * Undo the programming above. For an unshaped TC that means reverting
	 * to the identity Q2TC mapping (what stmmac itself uses when CBS is
	 * disabled); for a shaped one, disabling the shaper.
	 */
	if (no_bw)
		eth_qos_mgr_set_q2tc_map(ndev, queue, queue);
	else
		eth_qos_mgr_config_cbs(ndev, false, 0, 0, 0, 0, queue, etc);
err_free_entry:
	list_del(&entry->list);
	kfree(entry);
	eth_qos_mgr_put_module_ref(ctx);
out_unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

int eth_qos_mgr_del(struct net_device *ndev, u32 hid)
{
	struct eth_qos_mgr_ctx *ctx;
	struct eth_qos_hid_entry *entry;
	int ret = -ENOENT;
	u32 ch = 0;

	ctx = eth_qos_mgr_get_or_create_ctx_locked(ndev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	entry = eth_qos_mgr_find_hid(ctx, hid);
	if (!entry)
		goto out_unlock;

	ch = entry->ch;

	switch (entry->type) {
	case ETH_QOS_FILTER_PCP:
		/* Clear the hardware PCP route, then drop the cached RX table entry. */
		ret = stmmac_api_config_pcp(ndev, BIT(entry->u.pcp.pcp),
					    entry->queue, true);
		if (!ret) {
			if (!eth_qos_mgr_rx_pcp_queue_in_use_except(ctx, entry->queue,
								    entry->u.pcp.pcp)) {
				ret = stmmac_api_tx_pfc_configure(ndev, 0, 0, false, entry->queue);
				if (!ret)
					eth_qos_log_cfg(&ndev->dev,
							"eth_qos_mgr: cleared PFC TX flow control for PCP hid=%u queue=%u",
							entry->hid, entry->queue);
			}

			if (!ret && !eth_qos_mgr_rx_pcp_in_use_except(ctx, entry->u.pcp.pcp)) {
				ret = stmmac_api_rx_pfc_configure(ndev, false);
				if (!ret)
					eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: disabled PFC");
			}

			if (!ret) {
				memset(&ctx->rx.pcp_table[entry->u.pcp.pcp], 0,
				       sizeof(ctx->rx.pcp_table[entry->u.pcp.pcp]));
				if (!eth_qos_mgr_rx_queue_in_use_by_other_filters(ctx, entry->queue,
										  entry->hid))
					eth_qos_mgr_revert_default_rx_mapping(ndev, entry->queue);
				if (ctx->rx.ra_users)
					ctx->rx.ra_users--;
			}
		}
		break;
	case ETH_QOS_FILTER_SW_TX_PCP:
		/*
		 * No dedicated TX PCP clear API exists today, so only the software
		 * bookkeeping is removed and channel status is recomputed below.
		 */
		if (!ret)
			memset(&ctx->tx.pcp_table[entry->u.pcp.pcp], 0,
			       sizeof(ctx->tx.pcp_table[entry->u.pcp.pcp]));
		break;
	case ETH_QOS_FILTER_VLAN:
		ret = stmmac_api_del_hw_vlan_rx_fltr(ndev, entry->u.vlan.vlanid);
		if (!ret) {
			if (!eth_qos_mgr_rx_queue_in_use_by_other_filters(ctx, entry->queue,
									  entry->hid))
				eth_qos_mgr_revert_default_rx_mapping(ndev, entry->queue);
			memset(&ctx->rx.vlan_table[entry->u.vlan.idx], 0,
			       sizeof(ctx->rx.vlan_table[entry->u.vlan.idx]));
			if (ctx->rx.ra_users)
				ctx->rx.ra_users--;
		}
		break;
	case ETH_QOS_FILTER_L3L4:
		/* Disable both L3 and L4 classifier state before clearing the table slot. */
		ret = stmmac_api_config_l3_filter_with_route_mask(ndev, entry->u.l3l4.idx, false,
							    false, false, false, 0, NULL, 0, 0);
		if (!ret)
			ret = stmmac_api_config_l4_filter_with_route(ndev, entry->u.l3l4.idx,
								     false, false, false,
								     false, false, 0, 0, 0);
		if (!ret) {
			if (!eth_qos_mgr_rx_queue_in_use_by_other_filters(ctx, entry->queue,
									  entry->hid))
				eth_qos_mgr_revert_default_rx_mapping(ndev, entry->queue);
			memset(&ctx->rx.l3l4_table[entry->u.l3l4.idx], 0,
			       sizeof(ctx->rx.l3l4_table[entry->u.l3l4.idx]));
			if (ctx->rx.ra_users)
				ctx->rx.ra_users--;
		}
		break;
	case ETH_QOS_FILTER_CBS:
		/*
		 * Reset the programming, then clear the cached profile. A no-BW
		 * TC never installed a shaper, so only its queue -> ETC mapping
		 * is reverted to identity; calling config_cbs(enable=false)
		 * would also work (tc_setup_cbs() skips rate validation when
		 * disabling) but would touch a shaper that was never programmed.
		 */
		if (entry->u.cbs.no_bw)
			ret = eth_qos_mgr_set_q2tc_map(ndev, entry->queue,
						       entry->queue);
		else
			ret = eth_qos_mgr_config_cbs(ndev, false, 0, 0, 0, 0,
						     entry->queue, entry->etc);
		eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: deleting %s filter with hid=%u on queue=%u ch=%u ret=%d\n",
			    entry->u.cbs.no_bw ? "no-BW TC" : "CBS",
			    entry->hid, entry->queue, entry->ch, ret);
		if (!ret && entry->u.cbs.hw_path) {
			int bmap_ret = eth_qos_mgr_clear_tx_ipa_tc_bmap(ndev, entry->ch);

			/*
			 * The queue programming is already reverted, so drop the
			 * entry even if IOSS could not clear its bitmap. Keeping
			 * a half-deleted entry would make every later add on
			 * this queue/ch fail with -EEXIST.
			 */
			if (bmap_ret)
				eth_qos_log_err(&ndev->dev,
						"eth_qos_mgr: failed to clear IOSS TC bitmap hid=%u tc=%u ch=%u ret=%d, deleting anyway",
						entry->hid, entry->tc, entry->ch, bmap_ret);
			else
				eth_qos_log_cfg(&ndev->dev,
						"eth_qos_mgr: cleared IOSS TC bitmap hid=%u tc=%u ch=%u",
						entry->hid, entry->tc, entry->ch);
		}
		if (!ret)
			memset(&ctx->tx.cbs_table[entry->queue], 0,
			       sizeof(ctx->tx.cbs_table[entry->queue]));
		break;
	default:
		ret = -EINVAL;
		break;
	}

	if (!ctx->rx.ra_users)
		stmmac_api_set_ra_mode(ndev, false);

	if (ret)
		goto out_unlock;

	list_del(&entry->list);

	if (entry->type == ETH_QOS_FILTER_SW_TX_PCP || entry->type == ETH_QOS_FILTER_CBS)
		eth_qos_mgr_refresh_tx_q_ch_status(ctx, entry->queue, ch);
	else
		eth_qos_mgr_refresh_rx_q_ch_status(ctx, entry->queue, ch);

	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: deleted %s hid=%u queue=%u ch=%u",
			eth_qos_mgr_filter_type_str(entry->type), entry->hid,
			entry->queue, ch);

	kfree(entry);
	eth_qos_mgr_put_module_ref(ctx);


out_unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

int eth_qos_mgr_clear_rx_sw(struct net_device *ndev)
{
	struct eth_qos_mgr_ctx *ctx;

	ctx = eth_qos_mgr_get_existing_ctx_locked(ndev);
	if (!ctx)
		return 0;

	eth_qos_mgr_clear_rx_ctx(ctx);
	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: cleared RX software state for %s", ndev->name);
	mutex_unlock(&ctx->lock);

	return 0;
}

int eth_qos_mgr_clear_all(struct net_device *ndev)
{
	struct eth_qos_mgr_ctx *ctx;
	int ret, rx_ret, tx_ret;

	ctx = eth_qos_mgr_get_existing_ctx_locked(ndev);
	if (!ctx)
		return 0;

	rx_ret = eth_qos_mgr_clear_rx_hw(ctx);
	if (rx_ret) {
		eth_qos_log_err(&ndev->dev, "eth_qos_mgr: failed to clear RX QoS state for %s: %d",
			    ndev->name, rx_ret);
	}
	tx_ret = eth_qos_mgr_clear_tx_hw(ctx);
	if (tx_ret) {
		eth_qos_log_err(&ndev->dev, "eth_qos_mgr: failed to clear TX QoS state for %s: %d",
			    ndev->name, tx_ret);
	}
	if (!rx_ret && !tx_ret)
		eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: cleared all QoS state for %s", ndev->name);
	mutex_unlock(&ctx->lock);

	ret = rx_ret ? rx_ret : tx_ret;
	return ret;
}

/* Replays UL QoS filters since only UL filters are erased during suspend */
int eth_qos_mgr_replay(struct net_device *ndev)
{
	struct eth_qos_mgr_ctx *ctx;
	struct eth_qos_hid_entry *entry;
	int ret = 0;

	ctx = eth_qos_mgr_get_existing_ctx_locked(ndev);
	if (!ctx)
		return 0;

	ctx->rx.ra_users = 0;

	list_for_each_entry(entry, &ctx->hid_table, list) {
		switch (entry->type) {
		case ETH_QOS_FILTER_PCP:
			if (!ctx->rx.ra_users) {
				ret = stmmac_api_set_ra_mode(ndev, true);
				if (ret)
					goto out_unlock;
			}
			ret = stmmac_api_config_pcp(ndev, BIT(entry->u.pcp.pcp),
						    entry->queue, false);
			if (ret)
				goto out_unlock;

			ret = stmmac_api_rx_pfc_configure(ndev, true);
			if (ret)
				goto out_unlock;

			ret = stmmac_api_tx_pfc_configure(ndev, ETH_QOS_PFC_PAUSE_TIME,
							  ETH_QOS_PFC_PLT,
							  true, entry->queue);
			if (ret) {
				stmmac_api_rx_pfc_configure(ndev, false);
				goto out_unlock;
			}

			stmmac_api_queue_dma_map(ndev, entry->queue, entry->ch);
			ctx->rx.ra_users++;
			break;
		case ETH_QOS_FILTER_VLAN:
			if (!ctx->rx.ra_users) {
				ret = stmmac_api_set_ra_mode(ndev, true);
				if (ret)
					goto out_unlock;
			}
			stmmac_api_queue_dma_map_dynamic(ndev, entry->queue);
			ret = stmmac_api_add_hw_vlan_rx_routing_fltr(ndev,
								     entry->u.vlan.vlanid,
								     entry->ch);
			if (ret)
				goto out_unlock;
			ctx->rx.ra_users++;
			break;
		case ETH_QOS_FILTER_L3L4: {
			struct eth_qos_l3l4_entry *l3l4;

			if (entry->u.l3l4.idx >= ctx->rx.max_l3l4_filters) {
				ret = -EINVAL;
				goto out_unlock;
			}
			l3l4 = &ctx->rx.l3l4_table[entry->u.l3l4.idx];

			if (!ctx->rx.ra_users) {
				ret = stmmac_api_set_ra_mode(ndev, true);
				if (ret)
					goto out_unlock;
			}
			stmmac_api_queue_dma_map_dynamic(ndev, entry->queue);

			if (l3l4->sip) {
				ret = stmmac_api_config_l3_filter_with_route_mask(ndev,
									    entry->u.l3l4.idx,
									    true, false,
									    true, false,
									    l3l4->sip, NULL,
									    32, entry->ch);
				if (ret)
					goto out_unlock;
			}

			if (l3l4->dip) {
				ret = stmmac_api_config_l3_filter_with_route_mask(ndev,
									    entry->u.l3l4.idx,
									    true, false,
									    false, false,
									    l3l4->dip, NULL,
									    32, entry->ch);
				if (ret)
					goto out_unlock;
			}

			if (!eth_qos_mgr_ipv6_addr_any(l3l4->sipv6)) {
				ret = stmmac_api_config_l3_filter_with_route_mask(ndev,
									    entry->u.l3l4.idx,
									    true, true,
									    true, false,
									    0, l3l4->sipv6,
									    128, entry->ch);
				if (ret)
					goto out_unlock;
			}

			if (!eth_qos_mgr_ipv6_addr_any(l3l4->dipv6)) {
				ret = stmmac_api_config_l3_filter_with_route_mask(ndev,
									    entry->u.l3l4.idx,
									    true, true,
									    false, false,
									    0, l3l4->dipv6,
									    128, entry->ch);
				if (ret)
					goto out_unlock;
			}

			if ((l3l4->sport || l3l4->dport) && l3l4->protocol == IPPROTO_TCP) {
				ret = stmmac_api_config_l4_filter_with_route(ndev,
									     entry->u.l3l4.idx,
									     true, false,
									     l3l4->sport != 0,
									     l3l4->dport != 0,
									     false,
									     l3l4->sport,
									     l3l4->dport,
									     entry->ch);
				if (ret)
					goto out_unlock;
			} else if ((l3l4->sport || l3l4->dport) &&
				   l3l4->protocol == IPPROTO_UDP) {
				ret = stmmac_api_config_l4_filter_with_route(ndev,
									     entry->u.l3l4.idx,
									     true, true,
									     l3l4->sport != 0,
									     l3l4->dport != 0,
									     false,
									     l3l4->sport,
									     l3l4->dport,
									     entry->ch);
				if (ret)
					goto out_unlock;
			}

			ctx->rx.ra_users++;
			break;
		}
		case ETH_QOS_FILTER_CBS:
		case ETH_QOS_FILTER_SW_TX_PCP:
		case ETH_QOS_FILTER_NONE:
		default:
			break;
		}
	}

out_unlock:
	if (!ret)
		eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: replayed QoS state for %s", ndev->name);
	mutex_unlock(&ctx->lock);
	return ret;
}

void eth_qos_mgr_release(struct net_device *ndev)
{
	struct eth_qos_mgr_ctx *ctx;
	int ret;

	ctx = eth_qos_mgr_detach_ctx(ndev);
	if (!ctx)
		return;

	ret = eth_qos_mgr_clear_rx_hw(ctx);
	if (ret)
		eth_qos_log_err(&ndev->dev, "eth_qos_mgr: failed to clear RX QoS state for %s during release: %d",
			    ndev->name, ret);

	ret = eth_qos_mgr_clear_tx_hw(ctx);
	if (ret)
		eth_qos_log_err(&ndev->dev, "eth_qos_mgr: failed to clear TX QoS state for %s during release: %d",
			    ndev->name, ret);
	eth_qos_log_cfg(&ndev->dev, "eth_qos_mgr: released QoS manager context for %s", ndev->name);
	mutex_unlock(&ctx->lock);

	eth_qos_mgr_free_ctx(ctx);
}

ssize_t eth_qos_mgr_dump(struct net_device *ndev, char *buf, size_t buf_sz)
{
	struct eth_qos_mgr_ctx *ctx;
	ssize_t len = 0;

	if (!buf || !buf_sz)
		return -EINVAL;

	ctx = eth_qos_mgr_get_or_create_ctx_locked(ndev);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	len = eth_qos_mgr_dump_summary(ctx, buf, buf_sz, len);
	len = eth_qos_mgr_dump_tc_table(ctx, buf, buf_sz, len);
	len = eth_qos_mgr_dump_pcp_table(ctx, buf, buf_sz, len, "TX PCP Filters",
					 ETH_QOS_FILTER_SW_TX_PCP);
	len = eth_qos_mgr_dump_dma_table(ctx, buf, buf_sz, len);
	len = eth_qos_mgr_dump_pcp_table(ctx, buf, buf_sz, len, "RX PCP Filters",
					 ETH_QOS_FILTER_PCP);

	mutex_unlock(&ctx->lock);

	return min_t(ssize_t, len, buf_sz);
}
