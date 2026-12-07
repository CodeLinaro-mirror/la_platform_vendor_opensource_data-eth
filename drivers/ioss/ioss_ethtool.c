/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (C) 2007-2009 STMicroelectronics Ltd
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include "ioss_i.h"

static bool enable_ioss_ethtool_ops = true;
module_param(enable_ioss_ethtool_ops, bool, 0444);
MODULE_PARM_DESC(enable_ioss_ethtool_ops,
		 "Enable IOSS ethtool operations (default: true)");

struct ioss_stat_desc {
	const char *name;
	size_t idx;
};

#define IOSS_STAT(_name, _type, _field) \
{ \
	.name = #_name, \
	.idx = offsetof(struct _type, _field) / sizeof(u64), \
}

#define IOSS_CH_STAT(_name, _field) \
	IOSS_STAT(_name, ioss_ch_stats, _field)
#define IOSS_DEV_STAT(_name, _field) \
	IOSS_STAT(_name, ioss_device_stats, _field)
#define IOSS_STATUS_STAT(_name, _field) \
	IOSS_STAT(_name, ioss_channel_status, _field)
#define IOSS_HW_STAT(_name, _field) \
	IOSS_STAT(_name, ioss_channel_stats, _field)

static const struct ioss_stat_desc ioss_tx_ch_stats[] = {
	IOSS_CH_STAT(ioss_tx,               tx_xmit),
	IOSS_CH_STAT(ioss_tx_ipa,           tx_ipa),
	IOSS_CH_STAT(ioss_tx_ipa_cb,        tx_ipa_cb),
	IOSS_CH_STAT(ioss_tx_wm_stop,       tx_wm_stop),
	IOSS_CH_STAT(ioss_tx_wm_wake,       tx_wm_wake),
	IOSS_CH_STAT(ioss_tx_gso_tcp,       tx_gso_tcp),
	IOSS_CH_STAT(ioss_tx_gso_udp,       tx_gso_udp),
	IOSS_CH_STAT(ioss_tx_ipa_err,       tx_ipa_err),
	IOSS_CH_STAT(ioss_tx_ipa_nospace,   tx_ipa_nospace),
	IOSS_CH_STAT(ioss_tx_ipa_is_ready,  tx_ipa_is_ready),
	IOSS_CH_STAT(ioss_tx_wm_space_used, tx_wm_space_used),
	IOSS_CH_STAT(ioss_tx_wm_space_free, tx_wm_space_free),
	IOSS_CH_STAT(ioss_tx_net_lock_bh,   tx_net_lock_bh),
};

static const struct ioss_stat_desc ioss_rx_ch_stats[] = {
	IOSS_CH_STAT(ioss_rx_ipa_cb,      rx_ipa_cb),
	IOSS_CH_STAT(ioss_rx_exp_packets, rx_exp_packets),
	IOSS_CH_STAT(ioss_rx_exp_bytes,   rx_exp_bytes),
	IOSS_CH_STAT(ioss_rx_exp_drops,   rx_exp_drops),
	IOSS_CH_STAT(ioss_rx_net_err,     rx_net_err),
};

static const struct ioss_stat_desc ioss_ch_status_stats[] = {
	IOSS_STATUS_STAT(ioss_head_ptr, head_ptr),
	IOSS_STATUS_STAT(ioss_tail_ptr, tail_ptr),
};

static const struct ioss_stat_desc ioss_ch_hw_stats[] = {
	IOSS_HW_STAT(ioss_overflow_errors,  overflow_error),
	IOSS_HW_STAT(ioss_underflow_errors, underflow_error),
	IOSS_HW_STAT(ioss_desc_unavail,     desc_unavail),
};

static const struct ioss_stat_desc ioss_exp_dev_stats[] = {
	IOSS_DEV_STAT(ioss_exp_rx_packets, exp_rx_packets),
	IOSS_DEV_STAT(ioss_exp_rx_bytes,   exp_rx_bytes),
	IOSS_DEV_STAT(ioss_exp_rx_drops,   exp_rx_drops),
};

static const struct ioss_stat_desc ioss_rx_dev_stats[] = {
	IOSS_DEV_STAT(ioss_emac_rx_packets, emac_rx_packets),
	IOSS_DEV_STAT(ioss_emac_rx_bytes, emac_rx_bytes),
	IOSS_DEV_STAT(ioss_emac_rx_errors, emac_rx_errors),
	IOSS_DEV_STAT(ioss_emac_rx_drops, emac_rx_drops),
	IOSS_DEV_STAT(ioss_emac_rx_pause_frames, emac_rx_pause_frames),
};

static const struct ioss_stat_desc ioss_tx_dev_stats[] = {
	IOSS_DEV_STAT(ioss_emac_tx_packets, emac_tx_packets),
	IOSS_DEV_STAT(ioss_emac_tx_bytes, emac_tx_bytes),
	IOSS_DEV_STAT(ioss_emac_tx_errors, emac_tx_errors),
	IOSS_DEV_STAT(ioss_emac_tx_drops, emac_tx_drops),
	IOSS_DEV_STAT(ioss_emac_tx_pause_frames, emac_tx_pause_frames),
};

static void ioss_fill_strings(u8 **p, const struct ioss_stat_desc *descs,
			      int n, const char *prefix, int queue)
{
	int i;

	for (i = 0; i < n; i++, *p += ETH_GSTRING_LEN) {
		if (queue >= 0) {
			if (prefix[0] && !strncmp(descs[i].name, "ioss_", 5))
				snprintf(*p, ETH_GSTRING_LEN, "ioss_%s%s[%d]",
					 prefix, descs[i].name + 5, queue);
			else
				snprintf(*p, ETH_GSTRING_LEN, "%s%s[%d]",
					 prefix, descs[i].name, queue);
		} else {
			if (prefix[0] && !strncmp(descs[i].name, "ioss_", 5))
				snprintf(*p, ETH_GSTRING_LEN, "ioss_%s%s",
					 prefix, descs[i].name + 5);
			else
				snprintf(*p, ETH_GSTRING_LEN, "%s%s",
					 prefix, descs[i].name);
		}
	}
}

static void ioss_fill_stats(u64 **p, const void *stats,
			    const struct ioss_stat_desc *descs, int n)
{
	const u64 *base = stats;
	int i;

	for (i = 0; i < n; i++)
		*(*p)++ = base[descs[i].idx];
}

static int ioss_dev_stat_count(void)
{
	return ARRAY_SIZE(ioss_exp_dev_stats) +
	       ARRAY_SIZE(ioss_rx_dev_stats) +
	       ARRAY_SIZE(ioss_tx_dev_stats);
}

static int ioss_ch_stat_count(struct ioss_channel *ch)
{
	int count = ARRAY_SIZE(ioss_ch_status_stats) +
		    ARRAY_SIZE(ioss_ch_hw_stats);

	if (ch->direction == IOSS_CH_DIR_TX)
		return count + ARRAY_SIZE(ioss_tx_ch_stats);
	if (ch->direction == IOSS_CH_DIR_RX)
		return count + ARRAY_SIZE(ioss_rx_ch_stats);

	return count;
}

static void ioss_fill_ch_counter_strings(u8 **p, struct ioss_channel *ch)
{
	if (ch->direction == IOSS_CH_DIR_TX)
		ioss_fill_strings(p, ioss_tx_ch_stats,
				  ARRAY_SIZE(ioss_tx_ch_stats), "", ch->queue_number);
	else if (ch->direction == IOSS_CH_DIR_RX)
		ioss_fill_strings(p, ioss_rx_ch_stats,
				  ARRAY_SIZE(ioss_rx_ch_stats), "", ch->queue_number);
}

static void ioss_fill_ch_detail_strings(u8 **p, struct ioss_channel *ch)
{
	const char *prefix;

	prefix = ch->direction == IOSS_CH_DIR_RX ? "rx_" : "tx_";

	ioss_fill_strings(p, ioss_ch_status_stats,
			  ARRAY_SIZE(ioss_ch_status_stats), prefix, ch->queue_number);
	ioss_fill_strings(p, ioss_ch_hw_stats,
			  ARRAY_SIZE(ioss_ch_hw_stats), prefix, ch->queue_number);
}

static void ioss_fill_ch_counter_stats(u64 **p, struct ioss_channel *ch,
					struct ioss_iface_priv *ifp)
{
	if (ch->direction == IOSS_CH_DIR_TX) {
		u64 space_used = ch->stats.tx_ipa - ch->stats.tx_ipa_cb;
		u64 stop_wm = ifp ? ifp->ipa_config.offload_max_pkts : 0;

		ch->stats.tx_wm_space_used = space_used;
		ch->stats.tx_wm_space_free =
			stop_wm > space_used ? stop_wm - space_used : 0;

		ioss_fill_stats(p, &ch->stats, ioss_tx_ch_stats,
				ARRAY_SIZE(ioss_tx_ch_stats));
	} else if (ch->direction == IOSS_CH_DIR_RX) {
		ioss_fill_stats(p, &ch->stats, ioss_rx_ch_stats,
				ARRAY_SIZE(ioss_rx_ch_stats));
	}
}

static void ioss_fill_ch_detail_stats(u64 **p, struct ioss_device *idev,
				      struct ioss_channel *ch,
				      const struct ioss_ethtool_stats *real_stats)
{
	struct ioss_channel_status status;
	struct ioss_channel_stats ch_stats;

	memset(&status, 0, sizeof(status));
	memset(&ch_stats, 0, sizeof(ch_stats));

	if (!ioss_dev_op(idev, get_channel_status_ethtool,
			 ch, &status, real_stats))
		ioss_fill_stats(p, &status, ioss_ch_status_stats,
				ARRAY_SIZE(ioss_ch_status_stats));
	else
		*p += ARRAY_SIZE(ioss_ch_status_stats);

	if (!ioss_dev_op(idev, get_channel_statistics_ethtool,
			 ch, &ch_stats, real_stats))
		ioss_fill_stats(p, &ch_stats, ioss_ch_hw_stats,
				ARRAY_SIZE(ioss_ch_hw_stats));
	else
		*p += ARRAY_SIZE(ioss_ch_hw_stats);
}

static void ioss_collect_exp_stats(struct ioss_device *idev,
				   struct ioss_device_stats *stats)
{
	struct ioss_interface *iface = &idev->interface;
	struct ioss_channel *ch;

	ioss_for_each_valid_channel(ch, iface) {
		if (ch->direction != IOSS_CH_DIR_RX)
			continue;

		stats->exp_rx_packets += ch->stats.rx_exp_packets;
		stats->exp_rx_bytes += ch->stats.rx_exp_bytes;
		stats->exp_rx_drops += ch->stats.rx_exp_drops;
	}
}

static void ioss_fill_device_stats(u64 **p, struct ioss_device *idev,
				   const struct ioss_ethtool_stats *real_stats)
{
	struct ioss_device_stats stats;

	memset(&stats, 0, sizeof(stats));

	ioss_dev_op(idev, get_device_statistics_ethtool, idev, &stats, real_stats);

	ioss_collect_exp_stats(idev, &stats);

	ioss_fill_stats(p, &stats, ioss_exp_dev_stats,
			ARRAY_SIZE(ioss_exp_dev_stats));
	ioss_fill_stats(p, &stats, ioss_rx_dev_stats,
			ARRAY_SIZE(ioss_rx_dev_stats));
	ioss_fill_stats(p, &stats, ioss_tx_dev_stats,
			ARRAY_SIZE(ioss_tx_dev_stats));
}

static int ioss_ethtool_get_sset_count(struct net_device *ndev, int sset)
{
	struct ioss_interface *iface = ioss_netdev_to_iface(ndev);
	struct ioss_device *idev = ioss_iface_dev(iface);
	const struct ethtool_ops *real_ops;
	struct ioss_channel *ch;
	int ioss_count = 0;
	int real_count = 0;

	real_ops = iface->ethtool_ops_real;

	if (sset == ETH_SS_STATS) {
		mutex_lock(&idev->refresh_lock);
		ioss_count = ioss_dev_stat_count();
		ioss_for_each_valid_channel(ch, iface)
			ioss_count += ioss_ch_stat_count(ch);
		iface->ethtool_stat_count = ioss_count;
		mutex_unlock(&idev->refresh_lock);
	}

	if (real_ops && real_ops->get_sset_count) {
		real_count = real_ops->get_sset_count(ndev, sset);
		if (real_count < 0)
			real_count = 0;
	}

	return ioss_count + real_count;
}

static void ioss_ethtool_get_strings(struct net_device *ndev, u32 sset, u8 *data)
{
	struct ioss_interface *iface = ioss_netdev_to_iface(ndev);
	struct ioss_device *idev = ioss_iface_dev(iface);
	const struct ethtool_ops *real_ops;
	struct ioss_channel *ch;
	u8 *p = data;
	int real_count = 0;
	int remaining = 0;
	int dev_count = ioss_dev_stat_count();

	real_ops = iface->ethtool_ops_real;

	if (real_ops) {
		if (sset == ETH_SS_STATS && real_ops->get_sset_count) {
			real_count = real_ops->get_sset_count(ndev, ETH_SS_STATS);
			if (real_count < 0)
				real_count = 0;
		}
		if (real_ops->get_strings)
			real_ops->get_strings(ndev, sset, p);
		p += real_count * ETH_GSTRING_LEN;
	}

	if (sset != ETH_SS_STATS)
		return;

	mutex_lock(&idev->refresh_lock);

	remaining = iface->ethtool_stat_count;
	memset(p, 0, remaining * ETH_GSTRING_LEN);

	if (remaining >= dev_count) {
		ioss_fill_strings(&p, ioss_exp_dev_stats,
				  ARRAY_SIZE(ioss_exp_dev_stats), "", -1);
		ioss_fill_strings(&p, ioss_rx_dev_stats,
				  ARRAY_SIZE(ioss_rx_dev_stats), "", -1);
		ioss_fill_strings(&p, ioss_tx_dev_stats,
				  ARRAY_SIZE(ioss_tx_dev_stats), "", -1);
		remaining -= dev_count;
	}

	ioss_for_each_valid_channel(ch, iface) {
		int ch_count = ioss_ch_stat_count(ch);

		if (remaining < ch_count)
			break;

		ioss_fill_ch_detail_strings(&p, ch);
		ioss_fill_ch_counter_strings(&p, ch);
		remaining -= ch_count;
	}

	mutex_unlock(&idev->refresh_lock);
}

static void ioss_ethtool_get_stats(struct net_device *ndev, struct ethtool_stats *stats, u64 *data)
{
	struct ioss_interface *iface = ioss_netdev_to_iface(ndev);
	struct ioss_device *idev = ioss_iface_dev(iface);
	const struct ethtool_ops *real_ops;
	struct ioss_iface_priv *ifp;
	struct ioss_channel *ch;
	struct ioss_ethtool_stats real_stats = { 0 };
	u64 *p = data;
	int real_count = 0;
	int remaining = 0;
	int dev_count = ioss_dev_stat_count();

	real_ops = iface->ethtool_ops_real;
	ifp = iface->ioss_priv;
	real_stats.data = data;

	if (real_ops) {
		if (real_ops->get_sset_count) {
			real_count = real_ops->get_sset_count(ndev, ETH_SS_STATS);
			if (real_count < 0)
				real_count = 0;
		}
		if (real_ops->get_ethtool_stats) {
			real_ops->get_ethtool_stats(ndev, stats, p);
			real_stats.count = real_count;
		}
		p += real_count;
	}

	mutex_lock(&idev->refresh_lock);

	remaining = iface->ethtool_stat_count;
	memset(p, 0, remaining * sizeof(u64));

	if (remaining >= dev_count) {
		ioss_fill_device_stats(&p, idev, &real_stats);
		remaining -= dev_count;
	}

	ioss_for_each_valid_channel(ch, iface) {
		int ch_count = ioss_ch_stat_count(ch);

		if (remaining < ch_count)
			break;

		ioss_fill_ch_detail_stats(&p, idev, ch, &real_stats);
		ioss_fill_ch_counter_stats(&p, ch, ifp);
		remaining -= ch_count;
	}

	mutex_unlock(&idev->refresh_lock);
}

void ioss_ethtool_hijack_stats(struct ioss_interface *iface)
{
	struct net_device *ndev = ioss_iface_to_netdev(iface);

	iface->ethtool_ops_real = ndev->ethtool_ops;
	if (!enable_ioss_ethtool_ops)
		return;

	if (iface->ethtool_ops_real)
		iface->ethtool_ops = *iface->ethtool_ops_real;
	else
		memset(&iface->ethtool_ops, 0, sizeof(iface->ethtool_ops));

	iface->ethtool_ops.get_sset_count    = ioss_ethtool_get_sset_count;
	iface->ethtool_ops.get_strings       = ioss_ethtool_get_strings;
	iface->ethtool_ops.get_ethtool_stats = ioss_ethtool_get_stats;

	ndev->ethtool_ops = &iface->ethtool_ops;
}

void ioss_ethtool_restore_stats(struct ioss_interface *iface)
{
	struct net_device *ndev = ioss_iface_to_netdev(iface);

	ndev->ethtool_ops = iface->ethtool_ops_real;
	iface->ethtool_ops_real = NULL;
}
