/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * Copyright (c) 2021 The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/module.h>
#include <linux/ethtool.h>
#include <linux/ktime.h>
#include "stmmac_ioss.h"

static uint stats_refresh_ms = 10;
module_param(stats_refresh_ms, uint, 0644);
MODULE_PARM_DESC(stats_refresh_ms, "Minimum interval in milliseconds between statistics updates");

int stmmac_ioss_stats_init(struct ioss_device *idev)
{
	struct stmmac_ioss_device *stmmac_dev = idev->private;
	const struct ethtool_ops *ops;

	if (!stmmac_dev)
		return -ENODEV;

	ops = idev->net_dev->ethtool_ops;

	if (!ops || !ops->get_sset_count || !ops->get_strings || !ops->get_ethtool_stats) {
		stmmac_dev->stats_count = 0;
		ioss_dev_err(idev, "Ethtool ops for stats not available");
		return 0;
	}

	stmmac_dev->stats_count = ops->get_sset_count(idev->net_dev, ETH_SS_STATS);
	if (stmmac_dev->stats_count <= 0) {
		ioss_dev_err(idev, "No ethtool stats available");
		stmmac_dev->stats_count = 0;
		return 0;
	}

	stmmac_dev->stats_data = kcalloc(stmmac_dev->stats_count, sizeof(u64), GFP_KERNEL);
	if (!stmmac_dev->stats_data)
		goto err;

	stmmac_dev->stats_strings = kcalloc(stmmac_dev->stats_count, ETH_GSTRING_LEN, GFP_KERNEL);
	if (!stmmac_dev->stats_strings)
		goto err_free_data;

	ops->get_strings(idev->net_dev, ETH_SS_STATS, stmmac_dev->stats_strings);

	return 0;

err_free_data:
	kfree(stmmac_dev->stats_data);
	stmmac_dev->stats_data = NULL;
err:
	stmmac_dev->stats_count = 0;
	return -ENOMEM;
}

void stmmac_ioss_stats_deinit(struct ioss_device *idev)
{
	struct stmmac_ioss_device *stmmac_dev = idev->private;

	if (!stmmac_dev)
		return;

	kfree(stmmac_dev->stats_strings);
	kfree(stmmac_dev->stats_data);
	stmmac_dev->stats_strings = NULL;
	stmmac_dev->stats_data = NULL;
	stmmac_dev->stats_count = 0;
}

static u64 get_stats_data(const char *name, u64 data[], const u8 *strings_data, int scount)
{
	int i = 0;
	const char (*strings)[ETH_GSTRING_LEN] = (typeof(strings))strings_data;

	for (i = 0; i < scount; i++) {
		if (strcmp(name, strings[i]) == 0)
			return data[i];
	}

	return 0;
}

static void update_ethtool_stats(struct ioss_device *idev)
{
	struct stmmac_ioss_device *stmmac_dev = idev->private;
	const struct ethtool_ops *ops;
	ktime_t now, elapsed;
	int stats_count;

	if (!stmmac_dev || !stmmac_dev->stats_count)
		return;

	ops = idev->net_dev->ethtool_ops;

	now = ktime_get();
	elapsed = ktime_sub(now, stmmac_dev->stats_last_update);

	if (ktime_to_ms(elapsed) < stats_refresh_ms)
		return;

	stats_count = ops->get_sset_count(idev->net_dev, ETH_SS_STATS);
	if (stats_count != stmmac_dev->stats_count) {
		stmmac_ioss_stats_deinit(idev);
		if (stmmac_ioss_stats_init(idev) || !stmmac_dev->stats_count)
			return;
	}

	ops->get_ethtool_stats(idev->net_dev, NULL, stmmac_dev->stats_data);

	stmmac_dev->stats_last_update = now;
}

static int stmmac_ioss_get_stats_snapshot(struct ioss_device *idev,
					  const struct ioss_ethtool_stats *estats,
					  struct stmmac_ioss_device **stmmac_dev,
					  u64 **stats_data)
{
	*stmmac_dev = idev->private;

	if (!*stmmac_dev)
		return -ENODEV;

	if (estats) {
		if (!estats->data || estats->count != (*stmmac_dev)->stats_count)
			return -EINVAL;
		*stats_data = estats->data;
	} else {
		update_ethtool_stats(idev);
		*stats_data = (*stmmac_dev)->stats_data;
	}

	return 0;
}

static void stmmac_ioss_fill_device_statistics(struct stmmac_ioss_device *stmmac_dev,
					       struct ioss_device_stats *statistics,
					       u64 *stats_data)
{
	statistics->emac_rx_packets =
		get_stats_data("mmc_rx_framecount_gb", stats_data,
			       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	statistics->emac_tx_packets =
		get_stats_data("mmc_tx_framecount_gb", stats_data,
			       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	statistics->emac_rx_bytes =
		get_stats_data("mmc_rx_octetcount_gb", stats_data,
			       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	statistics->emac_tx_bytes =
		get_stats_data("mmc_tx_octetcount_gb", stats_data,
			       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	statistics->emac_rx_drops =
		get_stats_data("mmc_rx_fifo_overflow", stats_data,
			       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	statistics->emac_rx_pause_frames =
		get_stats_data("mmc_rx_pause_frames", stats_data,
			       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	statistics->emac_tx_pause_frames =
		get_stats_data("mmc_tx_pause_frame", stats_data,
			       stmmac_dev->stats_strings, stmmac_dev->stats_count);
}

static void stmmac_ioss_fill_channel_statistics(struct ioss_channel *ch,
						struct stmmac_ioss_device *stmmac_dev,
						struct ioss_channel_stats *statistics,
						u64 *stats_data)
{
	char stat_name[ETH_GSTRING_LEN];

	if (ch->direction == IOSS_CH_DIR_RX) {
		snprintf(stat_name, sizeof(stat_name), "rx_buf_unav_irq[%d]", ch->id);
		statistics->desc_unavail =
			get_stats_data(stat_name, stats_data,
				       stmmac_dev->stats_strings, stmmac_dev->stats_count);

		statistics->overflow_error =
			get_stats_data("mmc_rx_fifo_overflow", stats_data,
				       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	} else {
		statistics->underflow_error =
			get_stats_data("tx_underflow", stats_data,
				       stmmac_dev->stats_strings, stmmac_dev->stats_count);
	}
}

static void stmmac_ioss_fill_channel_status(struct ioss_channel *ch,
					    struct stmmac_ioss_device *stmmac_dev,
					    struct ioss_channel_status *status,
					    u64 *stats_data)
{
	struct stmmac_api_channel *stmmac_ch = ch->private;
	char stat_name[ETH_GSTRING_LEN];

	status->head_ptr = stmmac_ch->ring_base_dma_addr;

	if (ch->direction == IOSS_CH_DIR_RX) {
		snprintf(stat_name, sizeof(stat_name), "rx_desc_tail_lptr[%d]", ch->id);
		status->tail_ptr = get_stats_data(stat_name, stats_data,
						  stmmac_dev->stats_strings,
						  stmmac_dev->stats_count);
	} else {
		snprintf(stat_name, sizeof(stat_name), "tx_desc_tail_lptr[%d]", ch->id);
		status->tail_ptr = get_stats_data(stat_name, stats_data,
						  stmmac_dev->stats_strings,
						  stmmac_dev->stats_count);
	}
}

static int __stmmac_ioss_device_statistics(struct ioss_device *idev,
					   struct ioss_device_stats *statistics,
					   const struct ioss_ethtool_stats *estats)
{
	struct stmmac_ioss_device *stmmac_dev;
	u64 *stats_data;
	int rc;

	rc = stmmac_ioss_get_stats_snapshot(idev, estats, &stmmac_dev, &stats_data);
	if (rc)
		return rc;

	stmmac_ioss_fill_device_statistics(stmmac_dev, statistics,
					   stats_data);

	return 0;
}

int stmmac_ioss_device_statistics(struct ioss_device *idev,
				  struct ioss_device_stats *statistics)
{
	return __stmmac_ioss_device_statistics(idev, statistics, NULL);
}

int stmmac_ioss_device_statistics_ethtool(struct ioss_device *idev,
					  struct ioss_device_stats *statistics,
					  const struct ioss_ethtool_stats *estats)
{
	return __stmmac_ioss_device_statistics(idev, statistics, estats);
}

static int __stmmac_ioss_channel_statistics(struct ioss_channel *ch,
					    struct ioss_channel_stats *statistics,
					    const struct ioss_ethtool_stats *estats)
{
	struct ioss_device *idev = ioss_ch_dev(ch);
	struct stmmac_ioss_device *stmmac_dev;
	u64 *stats_data;
	int rc;

	rc = stmmac_ioss_get_stats_snapshot(idev, estats, &stmmac_dev, &stats_data);
	if (rc)
		return rc;

	stmmac_ioss_fill_channel_statistics(ch, stmmac_dev, statistics, stats_data);

	return 0;
}

int stmmac_ioss_channel_statistics(struct ioss_channel *ch,
				   struct ioss_channel_stats *statistics)
{
	return __stmmac_ioss_channel_statistics(ch, statistics, NULL);
}

int stmmac_ioss_channel_statistics_ethtool(struct ioss_channel *ch,
					   struct ioss_channel_stats *statistics,
					   const struct ioss_ethtool_stats *estats)
{
	return __stmmac_ioss_channel_statistics(ch, statistics, estats);
}

static int __stmmac_ioss_channel_status(struct ioss_channel *ch,
					struct ioss_channel_status *status,
					const struct ioss_ethtool_stats *estats)
{
	struct ioss_device *idev = ioss_ch_dev(ch);
	struct stmmac_ioss_device *stmmac_dev;
	u64 *stats_data;
	int rc;

	rc = stmmac_ioss_get_stats_snapshot(idev, estats, &stmmac_dev, &stats_data);
	if (rc)
		return rc;

	stmmac_ioss_fill_channel_status(ch, stmmac_dev, status, stats_data);

	return 0;
}

int stmmac_ioss_channel_status(struct ioss_channel *ch,
			       struct ioss_channel_status *status)
{
	return __stmmac_ioss_channel_status(ch, status, NULL);
}

int stmmac_ioss_channel_status_ethtool(struct ioss_channel *ch,
				       struct ioss_channel_status *status,
				       const struct ioss_ethtool_stats *estats)
{
	return __stmmac_ioss_channel_status(ch, status, estats);
}

int stmmac_ioss_get_mmc_counter_value(struct ioss_device *idev,
				      struct ioss_device_stats *statistics)
{
	u64 *data;
	u8 *strings;
	int strings_count = 0;
	struct ethtool_stats stats;
	struct ioss_interface *iface = &idev->interface;
	const struct ethtool_ops *ops = iface->ethtool_ops_real;

	ioss_dev_dbg(idev, "Enter");

	if (!ops || !ops->get_sset_count ||
	    !ops->get_ethtool_stats || !ops->get_strings)
		return -EOPNOTSUPP;

	strings_count = ops->get_sset_count(idev->net_dev, ETH_SS_STATS);

	data = kcalloc(strings_count, sizeof(u64), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	strings = kcalloc(strings_count, ETH_GSTRING_LEN, GFP_KERNEL);
	if (!strings) {
		kfree_sensitive(data);
		return -ENOMEM;
	}

	memset(&stats, 0, sizeof(stats));
	stats.n_stats = strings_count;

	ops->get_ethtool_stats(idev->net_dev, &stats, data);

	ops->get_strings(idev->net_dev, ETH_SS_STATS, strings);

	statistics->emac_rx_packets =
		get_stats_data("mmc_rx_framecount_gb", data, strings, strings_count);
	statistics->emac_tx_packets =
		get_stats_data("mmc_tx_framecount_gb", data, strings, strings_count);
	statistics->emac_rx_bytes =
		get_stats_data("mmc_rx_octetcount_gb", data, strings, strings_count);
	statistics->emac_tx_bytes =
		get_stats_data("mmc_tx_octetcount_gb", data, strings, strings_count);
	statistics->emac_rx_pause_frames =
		get_stats_data("mmc_rx_pause_frames", data, strings, strings_count);
	statistics->emac_tx_pause_frames =
		get_stats_data("mmc_tx_pause_frame", data, strings, strings_count);
	statistics->emac_rx_drops =
		get_stats_data("mmc_rx_discard_frames_gb", data, strings, strings_count);
	statistics->emac_rx_multicast_packets =
		get_stats_data("mmc_rx_multicastframe_g", data, strings, strings_count);
	statistics->emac_tx_errors =
		get_stats_data("mmc_tx_underflow_error", data, strings, strings_count);
	statistics->emac_rx_errors =
		get_stats_data("mmc_rx_length_error", data, strings, strings_count) +
		get_stats_data("mmc_rx_crc_error", data, strings, strings_count) +
		get_stats_data("mmc_rx_align_error", data, strings, strings_count) +
		get_stats_data("mmc_rx_run_error", data, strings, strings_count) +
		get_stats_data("mmc_rx_jabber_error", data, strings, strings_count) +
		get_stats_data("mmc_rx_watchdog_error", data, strings, strings_count) +
		get_stats_data("mmc_rx_packet_assembly_err_cntr", data, strings, strings_count) +
		get_stats_data("mmc_rx_packet_smd_err_cntr", data, strings, strings_count) +
		get_stats_data("mmc_rx_fifo_overflow", data, strings, strings_count);

	kfree_sensitive(data);
	kfree_sensitive(strings);

	return 0;
}
