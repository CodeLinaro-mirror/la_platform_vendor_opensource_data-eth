/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2022-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */

#include <linux/sysfs.h>

#include "ioss_i.h"

static size_t fill_ch_ipa_config(char *buf, size_t buflen, const char *cfg, const char *active_cfg)
{
	size_t len = 0;

	if (active_cfg && !strcmp(cfg, active_cfg))
		len += scnprintf(buf + len, buflen - len, "[%s]", cfg);
	else
		len += scnprintf(buf + len, buflen - len, " %s ", cfg);

	return len;
}

static size_t fill_ch_entry(char *buf, size_t buflen, struct ioss_channel *ch, bool valid)
{
	int i;
	size_t len = 0;

	len += scnprintf(buf + len, buflen - len, "%15s", ch->name);
	len += scnprintf(buf + len, buflen - len, "%4s", ioss_ch_dir_name(ch->direction));
	len += scnprintf(buf + len, buflen - len, "  %18s", ioss_traffic_name(ch->traffic_type));
	len += scnprintf(buf + len, buflen - len, " %5s", valid ? "Y" : "N");

	if (ch->allocated) {
		if (ch->enabled)
			len += scnprintf(buf + len, buflen - len, "%4d* ", ch->id);
		else
			len += scnprintf(buf + len, buflen - len, "%4d  ", ch->id);
	} else {
		len += scnprintf(buf + len, buflen - len, "%4s  ", "--");
	}

	if (!ch->num_ipa_configs)
		len += fill_ch_ipa_config(buf + len, buflen - len, "--", ch->iface->ipa_config);
	else
		len += fill_ch_ipa_config(buf + len, buflen - len, ch->ipa_configs[0], ch->iface->ipa_config);

	len += scnprintf(buf + len, buflen - len, "\n");

	if (ch->num_ipa_configs < 2)
		return len;

	for (i = 1; i < ch->num_ipa_configs; i++) {
		len += scnprintf(buf + len, buflen - len, "%51s", "");
		len += fill_ch_ipa_config(buf + len, buflen - len, ch->ipa_configs[i], ch->iface->ipa_config);
		len += scnprintf(buf + len, buflen - len, "\n");
	}

	return len;
}

static ssize_t sysfs_read_idev_channels(struct device *dev, struct device_attribute *attr, char *user_buf)
{
	char *buf;
	size_t len = 0;
	const size_t BUF_LEN = 2048;
	struct ioss_channel *ch;

	struct device *parent = kobj_to_dev(dev->kobj.parent);
	struct net_device *netdev=NULL;
	struct ioss_device *idev = NULL;
	struct ioss_interface *iface = NULL;
	const char *heading =
			"           NAME DIR             TRAFFIC VALID  ID   IPA CONFIGS";

	netdev = to_net_dev(parent);
	if (!netdev) {
		pr_err("netdev is NULL\n");
		return -EINVAL;
	}

	iface = ioss_netdev_to_iface(netdev);
	if (!iface)
		return -EINVAL;

	idev = ioss_iface_dev(iface);
	if(!idev)
		return -EINVAL;

	buf = kmalloc(BUF_LEN, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	len += scnprintf(buf + len, BUF_LEN - len, "%s\n", heading);

	list_for_each_entry(ch, &idev->interface.valid_channels, node)
		len += fill_ch_entry(buf + len, BUF_LEN - len, ch, true);

	list_for_each_entry(ch, &idev->interface.invalid_channels, node)
		len += fill_ch_entry(buf + len, BUF_LEN - len, ch, false);

	memcpy(user_buf, buf, len);
	kfree(buf);

	return len;
}
DEVICE_ATTR(channels, 0644, sysfs_read_idev_channels,  NULL);

static struct ioss_channel *ioss_sysfs_get_channel(struct device *dev,
						    struct ioss_device **idev_out)
{
	char *dir, *ch_name;
	struct ioss_channel *ch = NULL, *ch_tmp;
	struct device *parent = kobj_to_dev(dev->kobj.parent->parent);
	struct net_device *netdev;
	struct ioss_device *idev;
	struct ioss_interface *iface;
	int id = 0;

	ch_name = kstrdup(kobject_name(&dev->kobj), GFP_KERNEL);
	if (!ch_name)
		return ERR_PTR(-ENOMEM);

	dir = strsep(&ch_name, "-");

	netdev = to_net_dev(parent);
	if (!netdev) {
		pr_err("netdev is NULL\n");
		kfree(dir);
		return ERR_PTR(-EINVAL);
	}

	iface = ioss_netdev_to_iface(netdev);
	if (!iface) {
		kfree(dir);
		return ERR_PTR(-EINVAL);
	}

	idev = ioss_iface_dev(iface);
	if (!idev) {
		kfree(dir);
		return ERR_PTR(-EINVAL);
	}

	if (idev_out)
		*idev_out = idev;

	if (ch_name)
		sscanf(ch_name, "%d", &id);

	ioss_for_each_valid_channel(ch_tmp, iface) {
		char *dir_tmp = (ch_tmp->direction == IOSS_CH_DIR_RX) ? "rx" : "tx";
		if (!strncmp(dir_tmp, dir, 2) && ch_tmp->id == id) {
			ch = ch_tmp;
			break;
		}
	}

	kfree(dir);

	if (!ch) {
		ioss_dev_err(idev, "Failed to get channel");
		return ERR_PTR(-EFAULT);
	}

	return ch;
}

static ssize_t sysfs_read_ch_stat(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, NULL);

	if (IS_ERR(ch))
		return PTR_ERR(ch);

	return scnprintf(buf, PAGE_SIZE, "%d %d %u %u %llu %u %u\n",
			 ch->queue_number, ch->enabled ? 1 : 0,
			 ch->config.ring_size, ch->event.mod_count_max,
			 (u64)ch->event.mod_usecs_max * 1000ULL,
			 ch->tcm_desc_bytes, ch->tcm_buff_bytes);
}
DEVICE_ATTR(ch_stat, 0644, sysfs_read_ch_stat, NULL);

static ssize_t tcm_buf_en_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, NULL);

	return scnprintf(buf, PAGE_SIZE, "%d\n", ch->tcm_buf_en ? 1 : 0);
}

static ssize_t tcm_buf_en_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct ioss_device *idev;
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, &idev);
	bool new_value;
	int ret;

	ret = kstrtobool(buf, &new_value);
	if (ret)
		return ret;

	ch->tcm_buf_en = new_value;
	ch->pending_user_cfg = true;
	ioss_dev_cfg(idev, "Updated %s-%d tcm_buf_en to %d",
		     ioss_ch_dir_s(ch), ch->id, new_value ? 1 : 0);

	return count;
}
DEVICE_ATTR_RW(tcm_buf_en);

static ssize_t tcm_desc_en_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, NULL);

	return scnprintf(buf, PAGE_SIZE, "%d\n", ch->tcm_desc_en ? 1 : 0);
}

static ssize_t tcm_desc_en_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct ioss_device *idev;
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, &idev);
	bool new_value;
	int ret;

	ret = kstrtobool(buf, &new_value);
	if (ret)
		return ret;

	ch->tcm_desc_en = new_value;
	ch->pending_user_cfg = true;
	ioss_dev_cfg(idev, "Updated %s-%d tcm_desc_en to %d",
		     ioss_ch_dir_s(ch), ch->id, new_value ? 1 : 0);

	return count;
}
DEVICE_ATTR_RW(tcm_desc_en);

static ssize_t default_ring_size_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, NULL);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ch->default_config.ring_size);
}

static ssize_t default_ring_size_store(struct device *dev, struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct ioss_device *idev;
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, &idev);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	ch->default_config.ring_size = val;
	ch->pending_user_cfg = true;
	ioss_dev_cfg(idev, "Updated %s-%d default_ring_size to %u",
		     ioss_ch_dir_s(ch), ch->id, val);

	return count;
}
DEVICE_ATTR_RW(default_ring_size);

static ssize_t tcm_ring_size_min_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, NULL);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ch->tcm_ring_size_min);
}

static ssize_t tcm_ring_size_min_store(struct device *dev, struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct ioss_device *idev;
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, &idev);
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	ch->tcm_ring_size_min = val;
	ch->pending_user_cfg = true;
	ioss_dev_cfg(idev, "Updated %s-%d tcm_ring_size_min to %u",
		     ioss_ch_dir_s(ch), ch->id, val);

	return count;
}
DEVICE_ATTR_RW(tcm_ring_size_min);

static ssize_t tcm_ring_size_max_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, NULL);

	return scnprintf(buf, PAGE_SIZE, "%u\n", ch->tcm_ring_size_max);
}

static ssize_t tcm_ring_size_max_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct ioss_device *idev;
	struct ioss_channel *ch = ioss_sysfs_get_channel(dev, &idev);
	u32 new_ring_size;
	int ret;

	ret = kstrtou32(buf, 0, &new_ring_size);
	if (ret)
		return ret;

	ch->tcm_ring_size_max = new_ring_size;
	ch->pending_user_cfg = true;
	ioss_dev_cfg(idev, "Updated %s-%d tcm_ring_size_max to %u",
		     ioss_ch_dir_s(ch), ch->id, new_ring_size);

	return count;
}
DEVICE_ATTR_RW(tcm_ring_size_max);

int ioss_sysfs_add_idev(struct ioss_device *idev)
{
	int ret;

	if (!idev)
		return -EINVAL;

	idev->kobj = kobject_create_and_add("ioss", &idev->net_dev->dev.kobj);
	if (!idev->kobj) {
		ioss_log_err(NULL, "Failed to create root  sysfs directory for IOSS");
		return -EFAULT;
	}

	ret = sysfs_create_file(idev->kobj, &dev_attr_channels.attr);
	if (ret) {
		ioss_dev_err(idev, "Failed to create sysfs file for %s", idev->net_dev->name);
		goto err_sysfs;
	}

	return 0;

err_sysfs:
	kobject_del(idev->kobj);
	kobject_put(idev->kobj);
	return -EFAULT;
}

void ioss_sysfs_remove_idev(struct ioss_device *idev)
{
	if (idev->kobj) {
		kobject_del(idev->kobj);
		kobject_put(idev->kobj);
	}
}

int ioss_sysfs_add_channel(struct ioss_channel *ch)
{
	char dir_name[32];
	struct ioss_device *idev = ioss_ch_dev(ch);
	int ret;

	snprintf(dir_name, sizeof(dir_name), "%s-%d",
		 ((ch->direction == IOSS_CH_DIR_RX) ? "rx" : "tx"), ch->id);

	ch->kobj = kobject_create_and_add(dir_name, idev->kobj);
	if (!ch->kobj) {
		ioss_dev_err(idev, "Failed to create %s sysfs directory", dir_name);
		return -EFAULT;
	}

	ret = sysfs_create_file(ch->kobj, &dev_attr_ch_stat.attr);
	if (ret) {
		ioss_dev_err(idev, "Failed to create stats sysfs file for %s", dir_name);
		goto err_sysfs;
	}

	ret = sysfs_create_file(ch->kobj, &dev_attr_tcm_ring_size_max.attr);
	if (ret) {
		ioss_dev_err(idev, "Failed to create tcm_ring_size_max sysfs file for %s", dir_name);
		goto err_sysfs;
	}

	ret = sysfs_create_file(ch->kobj, &dev_attr_tcm_buf_en.attr);
	if (ret) {
		ioss_dev_err(idev, "Failed to create tcm_buf_en sysfs file for %s", dir_name);
		goto err_sysfs;
	}

	ret = sysfs_create_file(ch->kobj, &dev_attr_tcm_desc_en.attr);
	if (ret) {
		ioss_dev_err(idev, "Failed to create tcm_desc_en sysfs file for %s", dir_name);
		goto err_sysfs;
	}

	ret = sysfs_create_file(ch->kobj, &dev_attr_default_ring_size.attr);
	if (ret) {
		ioss_dev_err(idev, "Failed to create default_ring_size sysfs file for %s", dir_name);
		goto err_sysfs;
	}

	ret = sysfs_create_file(ch->kobj, &dev_attr_tcm_ring_size_min.attr);
	if (ret) {
		ioss_dev_err(idev, "Failed to create tcm_ring_size_min sysfs file for %s", dir_name);
		goto err_sysfs;
	}

	return 0;

err_sysfs:
	kobject_del(ch->kobj);
	kobject_put(ch->kobj);
	return -EFAULT;
}

void ioss_sysfs_remove_channel(struct ioss_channel *ch)
{
	if (ch->kobj) {
		kobject_del(ch->kobj);
		kobject_put(ch->kobj);
	}
}
