/* SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 */

#include "ioss_i.h"
#include <linux/cdev.h>
#include <linux/version.h>

/* Wake lock duration to allow the device to settle after a resume */
#define IOSS_RESUME_SETTLE_MS 5000

#define MAX_IOSS_DEVICES 10
#define MAX_IOSS_DRIVERS 10
#define IOSS_RADIO_GID 1001

struct ioss_device *ioss_devices[MAX_IOSS_DEVICES];
struct ioss_driver *ioss_drivers[MAX_IOSS_DRIVERS];


static struct class *emac_ipa_class;
static dev_t emac_ipa_dev_num;
static struct cdev *emac_ipa_cdev;
static struct device *emac_ipa_dev;


static int ioss_panic_notifier(struct notifier_block *nb,
		unsigned long event, void *ptr)
{
	int rc;
	struct ioss_device *idev =
			container_of(nb, struct ioss_device, panic_nb);

	ioss_dev_log(idev, "Panic notifier called for device");

	rc = ioss_dev_op(idev, save_regs, idev, NULL, NULL);
	if (rc)
		ioss_dev_err(idev, "save_regs() failed with error %d", rc);
	else
		ioss_dev_cfg(idev, "Panic notifier completed for device");

	return NOTIFY_DONE;
}

static int ioss_register_panic_notifier(struct ioss_device *idev)
{
	idev->panic_nb.notifier_call = ioss_panic_notifier;

	return atomic_notifier_chain_register(
			&panic_notifier_list, &idev->panic_nb);
}

static void ioss_unregister_panic_notifier(struct ioss_device *idev)
{
	atomic_notifier_chain_unregister(&panic_notifier_list, &idev->panic_nb);
	idev->panic_nb.notifier_call = NULL;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
static int ioss_bus_match(struct device *dev, struct device_driver *drv)
#else
static int ioss_bus_match(struct device *dev, const struct device_driver *drv)
#endif
{
	struct device *real_dev = dev->parent;
	struct ioss_driver *idrv = to_ioss_driver(drv);
	struct ioss_device *idev = to_ioss_device(dev);
	int rc;

	if (dev->type != &ioss_idev_type)
		return false;

	ioss_dev_dbg(idev, "Matching against %s", idrv->name);

	/* If a match function is provided by the IOSS driver, use that for
	 * matching the device driver with the IOSS driver. Otherwise use a
	 * simple name matching against the IOSS driver name.
	 */
	rc = idrv->match ?
			idrv->match(real_dev) :
			!strcmp(idrv->name, real_dev->driver->name);

	ioss_dev_dbg(idev, "Matching against %s, rc = %d, real_dev->driver->name =%s", idrv->name, rc, real_dev->driver->name);

	return rc;
}

static ssize_t show_suspend_ipa_offload(struct device *dev,
		struct device_attribute *attr, char *user_buf)
{
	struct net_device *net_dev = NULL;
	struct ioss_interface *iface = NULL;
	struct ioss_device *idev = NULL;

	if (!dev)
		return -EINVAL;

	net_dev = to_net_dev(dev);
	if (!net_dev)
		return -EINVAL;

	iface = ioss_netdev_to_iface(net_dev);
	if (!iface)
		return -EINVAL;

	idev = ioss_iface_dev(iface);
	if(!idev)
		return -EINVAL;

	return snprintf(user_buf, PAGE_SIZE, "%d\n", idev->dev.offline);
}

static ssize_t store_suspend_ipa_offload(struct device *dev,
		struct device_attribute *attr, const char *user_buf, size_t size)
{
	struct net_device *net_dev = NULL;
	struct ioss_interface *iface = NULL;
	struct ioss_device *idev = NULL;
	bool input;

	if (!dev)
		return -EINVAL;

	net_dev = to_net_dev(dev);
	if (!net_dev)
		return -EINVAL;

	iface = ioss_netdev_to_iface(net_dev);
	if (!iface)
		return -EINVAL;

	idev = ioss_iface_dev(iface);
	if (!idev)
		return -EINVAL;

	if (kstrtobool(user_buf, &input) < 0)
		return -EINVAL;

	idev->dev.offline = input;

	ioss_iface_queue_refresh(iface, true);

	ioss_dev_log(idev, "Device Offline set to %d", idev->dev.offline);

	return size;
}

static ssize_t show_disable_ioss_auto_resume(struct device *dev,
		struct device_attribute *attr, char *user_buf)
{
	struct net_device *net_dev = NULL;
	struct ioss_interface *iface = NULL;

	if (!dev)
		return -EINVAL;

	net_dev = to_net_dev(dev);
	if (!net_dev)
		return -EINVAL;

	iface = ioss_netdev_to_iface(net_dev);
	if (!iface)
		return -EINVAL;

	return snprintf(user_buf, PAGE_SIZE, "%d\n", iface->disable_ioss_auto_resume);
}

static ssize_t store_disable_ioss_auto_resume(struct device *dev,
		struct device_attribute *attr, const char *user_buf, size_t size)
{
	struct net_device *net_dev = NULL;
	struct ioss_interface *iface = NULL;
	struct ioss_device *idev = NULL;
	bool input;

	if (!dev)
		return -EINVAL;

	net_dev = to_net_dev(dev);
	if (!net_dev)
		return -EINVAL;

	iface = ioss_netdev_to_iface(net_dev);
	if (!iface)
		return -EINVAL;

	idev = ioss_iface_dev(iface);
	if (!idev)
		return -EINVAL;

	if (kstrtobool(user_buf, &input) < 0)
		return -EINVAL;

	iface->disable_ioss_auto_resume = input;
	ioss_dev_log(idev, "disable_ioss_auto_resume set to: %d", iface->disable_ioss_auto_resume);
	return size;
}

static DEVICE_ATTR(suspend_ipa_offload, S_IWUSR | S_IWGRP | S_IRUGO,
		show_suspend_ipa_offload, store_suspend_ipa_offload);

static DEVICE_ATTR(disable_ioss_auto_resume, S_IWUSR | S_IRUGO,
		show_disable_ioss_auto_resume, store_disable_ioss_auto_resume);

static struct ioss_device *api_managed_kobj_to_idev(struct kobject *kobj)
{
	struct device *dev = container_of(kobj->parent, struct device, kobj);
	struct net_device *net_dev = to_net_dev(dev);
	struct ioss_interface *iface;

	if (!net_dev)
		return NULL;

	iface = ioss_netdev_to_iface(net_dev);
	if (!iface)
		return NULL;

	return ioss_iface_dev(iface);
}

static ssize_t rx_show(struct kobject *kobj, struct kobj_attribute *attr,
		       char *buf)
{
	struct ioss_device *idev = api_managed_kobj_to_idev(kobj);

	if (!idev)
		return -EINVAL;

	return snprintf(buf, PAGE_SIZE, "0x%x\n", idev->rx_api_managed_mask);
}

static struct kobj_attribute rx_attr = __ATTR_RO(rx);

static ssize_t tx_show(struct kobject *kobj, struct kobj_attribute *attr,
		       char *buf)
{
	struct ioss_device *idev = api_managed_kobj_to_idev(kobj);

	if (!idev)
		return -EINVAL;

	return snprintf(buf, PAGE_SIZE, "0x%x\n", idev->tx_api_managed_mask);
}

static struct kobj_attribute tx_attr = __ATTR_RO(tx);

/**
 * ioss_set_api_managed_mask - update the api_managed/rx or /tx subnode
 * @idev: ioss device whose mask should be updated
 * @dir:  IOSS_CH_DIR_RX to update the rx subnode, IOSS_CH_DIR_TX for tx
 * @mask: new bitmask value (bit N set = channel N is API-managed)
 *
 * Stores @mask in idev->rx_api_managed_mask or idev->tx_api_managed_mask
 * depending on @dir.
 */
void ioss_set_api_managed_mask(struct ioss_device *idev,
				enum ioss_channel_dir dir, u32 mask)
{
	if (!idev || !idev->api_managed_kobj)
		return;

	if (dir == IOSS_CH_DIR_RX) {
		idev->rx_api_managed_mask = mask;
		ioss_dev_log(idev, "api_managed/rx updated: 0x%x\n", mask);
	} else {
		idev->tx_api_managed_mask = mask;
		ioss_dev_log(idev, "api_managed/tx updated: 0x%x\n", mask);
	}
}
EXPORT_SYMBOL_GPL(ioss_set_api_managed_mask);

static int ioss_bus_probe(struct device *dev)
{
	int rc;
	struct ioss_device *idev = to_ioss_device(dev);
	struct ioss_interface *iface = &idev->interface;

	ioss_dev_log(idev, "Initializing device for offload");

	device_init_wakeup(dev, true);

	rc = ioss_net_link_device(idev);
	if (rc) {
		ioss_dev_err(idev, "Failed to link to net device");
		return rc;
	}

	ioss_pci_hijack_pm_ops(idev);

	rc = ioss_register_panic_notifier(idev);
	if (rc) {
		ioss_dev_err(idev, "Failed to register panic notifier");
		goto err_notifier;
	}

	rc = ioss_dev_op(idev, open_device, idev);
	if (rc) {
		ioss_dev_err(idev, "Failed to open device");
		goto err_open;
	}

	rc = ioss_net_watch_device(idev);
	if (rc) {
		ioss_dev_err(idev, "Failed to watch net device");
		goto err_watch;
	}

	rc = ioss_sysfs_add_idev(idev);
	if (rc) {
		ioss_dev_err(idev, "Unable to add idev to sysfs");
		goto err_add_sysfs;
	}

	rc = sysfs_create_file(&idev->net_dev->dev.kobj,
				&dev_attr_suspend_ipa_offload.attr);
	if (rc) {
		ioss_dev_err(idev, "unable to create suspend_ipa_offload node");
		goto err_create_sysfs;
	}

	rc = sysfs_file_change_owner(&idev->net_dev->dev.kobj,
				     "suspend_ipa_offload", GLOBAL_ROOT_UID,
				     KGIDT_INIT(IOSS_RADIO_GID));
	if (rc) {
		ioss_dev_err(idev,
			     "unable to change owner of suspend_ipa_offload node");
		goto err_create_sysfs;
	}

	rc = sysfs_create_file(&idev->net_dev->dev.kobj,
				&dev_attr_disable_ioss_auto_resume.attr);
	if (rc) {
		ioss_dev_err(idev, "unable to create disable_ioss_auto_resume node");
		goto err_create_sysfs;
	}

	idev->api_managed_kobj = kobject_create_and_add("api_managed",
							 &idev->net_dev->dev.kobj);
	if (!idev->api_managed_kobj) {
		rc = -ENOMEM;
		ioss_dev_err(idev, "unable to create api_managed kobject");
		goto err_api_managed_kobj;
	}

	rc = sysfs_create_file(idev->api_managed_kobj, &rx_attr.attr);
	if (rc) {
		ioss_dev_err(idev, "unable to create api_managed/rx node");
		goto err_rx_attr;
	}

	rc = sysfs_create_file(idev->api_managed_kobj, &tx_attr.attr);
	if (rc) {
		ioss_dev_err(idev, "unable to create api_managed/tx node");
		goto err_tx_attr;
	}

	/* Emit a fresh "change" uevent so that udev rules are rerun after the new
	 * sysfs node are created.
	 */
	kobject_uevent(&idev->net_dev->dev.kobj, KOBJ_CHANGE);

	if (iface->auto_resume_disabled) {
		ioss_dev_cfg(idev, "creating dev char device for auto platform\n");

		rc = alloc_chrdev_region(&emac_ipa_dev_num, 0, 1, "emac_ipa");
		if (rc) {
			ioss_dev_err(idev, "alloc_chrdev_region error for node %s\n",
				  "emac_ipa");
			goto err_chrdev;
		}

		emac_ipa_cdev = cdev_alloc();
		if (!emac_ipa_cdev) {
			rc = -ENOMEM;
			ioss_dev_err(idev, "failed to alloc emac_ipa cdev\n");
			goto fail_alloc_emac_ipa_cdev;
		}

		cdev_init(emac_ipa_cdev,NULL);

		rc = cdev_add(emac_ipa_cdev,emac_ipa_dev_num,1);
		if (rc < 0) {
			ioss_dev_err(idev, "emac_ipa cdev_add err=%d\n", -rc);
			goto emac_ipa_cdev_add_fail;
		}

		emac_ipa_class = class_create("emac_ipa");
		if (!emac_ipa_class) {
			rc= -ENODEV;
			ioss_dev_err(idev, "failed to create emac_ipa class\n");
			goto fail_create_emac_ipa_class;
		}

		emac_ipa_dev = device_create(emac_ipa_class, NULL,
				emac_ipa_dev_num, NULL, "emac_ipa");
		if (!emac_ipa_dev) {
			rc = -EINVAL;
			ioss_dev_err(idev, "failed to create emac_ipa device\n");
			goto fail_create_emac_ipa_device;
		}
	}

	return 0;

fail_create_emac_ipa_device:
	class_destroy(emac_ipa_class);
fail_create_emac_ipa_class:
	cdev_del(emac_ipa_cdev);
emac_ipa_cdev_add_fail:
fail_alloc_emac_ipa_cdev:
	unregister_chrdev_region(emac_ipa_dev_num, 1);
err_chrdev:
	sysfs_remove_file(idev->api_managed_kobj, &tx_attr.attr);
err_tx_attr:
	sysfs_remove_file(idev->api_managed_kobj, &rx_attr.attr);
err_rx_attr:
	kobject_put(idev->api_managed_kobj);
	idev->api_managed_kobj = NULL;
err_api_managed_kobj:
	sysfs_remove_file(&idev->net_dev->dev.kobj,
			&dev_attr_suspend_ipa_offload.attr);
	sysfs_remove_file(&idev->net_dev->dev.kobj,
			&dev_attr_disable_ioss_auto_resume.attr);
err_create_sysfs:
	ioss_sysfs_remove_idev(idev);
err_add_sysfs:
	ioss_net_unwatch_device(idev);
err_watch:
	ioss_dev_op(idev, close_device, idev);
err_open:
	ioss_unregister_panic_notifier(idev);
err_notifier:
	ioss_pci_restore_pm_ops(idev);

	return rc;
}

static void ioss_bus_remove(struct device *dev)
{
	int rc;
	struct ioss_device *idev = to_ioss_device(dev);
	struct ioss_interface *iface = &idev->interface;

	ioss_dev_log(idev, "De-initializing device");

	if (idev->api_managed_kobj) {
		sysfs_remove_file(idev->api_managed_kobj, &tx_attr.attr);
		sysfs_remove_file(idev->api_managed_kobj, &rx_attr.attr);
		kobject_put(idev->api_managed_kobj);
		idev->api_managed_kobj = NULL;
	}

	sysfs_remove_file(&idev->net_dev->dev.kobj,
			&dev_attr_suspend_ipa_offload.attr);
	sysfs_remove_file(&idev->net_dev->dev.kobj,
			&dev_attr_disable_ioss_auto_resume.attr);

	if(emac_ipa_cdev && iface->auto_resume_disabled)
	{
		device_destroy(emac_ipa_class, emac_ipa_dev_num);
		class_destroy(emac_ipa_class);
		cdev_del(emac_ipa_cdev);
		unregister_chrdev_region(emac_ipa_dev_num, 1);
	}

	rc = ioss_net_unwatch_device(idev);
	if (rc) {
		ioss_dev_err(idev, "Failed to unwatch device");
	}

	rc = ioss_dev_op(idev, close_device, idev);
	if (rc) {
		ioss_dev_err(idev, "Failed to close device");
	}

	ioss_sysfs_remove_idev(idev);

	ioss_unregister_panic_notifier(idev);
	ioss_pci_restore_pm_ops(idev);
	device_init_wakeup(dev, false);
}

static int __ioss_bus_suspend_idev(struct device *dev, pm_message_t state)
{
	struct ioss_device *idev = to_ioss_device(dev);

	ioss_dev_log(idev, "Suspending device");

	return 0;
}

static int __ioss_bus_resume_idev(struct device *dev)
{
	bool need_refresh = false;
	bool was_suspended = true;
	struct ioss_device *idev = to_ioss_device(dev);
	struct ioss_interface *iface = &idev->interface;

	ioss_dev_log(idev, "Resuming device");

	if (iface->disable_ioss_auto_resume) {
		ioss_dev_log(idev, "Skipping Resume of IPA");
		return 0;
	}

	if (iface->auto_resume_disabled) {
		ioss_dev_log(idev, "Auto resume of device disabled let eth PM call IOSS enable");
		return 0;
	}

	if (dev->offline) {
		dev->offline = 0;
		need_refresh = true;
	}

	if (iface->state == IOSS_IF_ST_ONLINE)
		was_suspended = false;

	if (need_refresh)
		ioss_iface_queue_refresh(iface, false);

	if (was_suspended)
		pm_wakeup_dev_event(dev, IOSS_RESUME_SETTLE_MS, false);

	return 0;
}

static int __ioss_bus_online_idev(struct device *dev)
{
	struct ioss_device *idev = to_ioss_device(dev);
	struct ioss_interface *iface = &idev->interface;

	dev->offline = 0;

	ioss_iface_queue_refresh(iface, true);

	ioss_dev_log(idev, "Online device");

	return 0;
}

static int __ioss_bus_offline_idev(struct device *dev)
{
	struct ioss_device *idev = to_ioss_device(dev);
	struct ioss_interface *iface = &idev->interface;

	dev->offline = 1;

	ioss_iface_queue_refresh(iface, true);

	ioss_dev_log(idev, "Offline device");

	return 0;
}

static int ioss_bus_suspend(struct device *dev, pm_message_t state)
{
	if (dev->type == &ioss_idev_type)
		return __ioss_bus_suspend_idev(dev, state);

	return 0;
}

static int ioss_bus_resume(struct device *dev)
{
	if (dev->type == &ioss_idev_type)
		return __ioss_bus_resume_idev(dev);

	return 0;
}

static int ioss_bus_online(struct device *dev)
{
	if (dev->type == &ioss_idev_type)
		return __ioss_bus_online_idev(dev);

	return 0;
}

static int ioss_bus_offline(struct device *dev)
{
	if (dev->type == &ioss_idev_type)
		return __ioss_bus_offline_idev(dev);

	return 0;
}

struct device_type ioss_idev_type = {
	.name = "ioss_device",
};
EXPORT_SYMBOL_GPL(ioss_idev_type);

static void ioss_iface_release(struct device *dev)
{
}

struct device_type ioss_iface_type = {
	.name = "ioss_interface",
	.release = ioss_iface_release,
};
EXPORT_SYMBOL_GPL(ioss_iface_type);

struct bus_type ioss_bus = {
	.name = "ioss",
	.match = ioss_bus_match,
	.probe = ioss_bus_probe,
	.remove = ioss_bus_remove,
	.suspend = ioss_bus_suspend,
	.resume = ioss_bus_resume,
	.online = ioss_bus_online,
	.offline = ioss_bus_offline,
};
EXPORT_SYMBOL_GPL(ioss_bus);

int ioss_bus_register_driver(struct ioss_driver *idrv)
{
	int i, rc;
	struct ioss_driver **idrv_list_entry = NULL;

	for (i = 0; i < ARRAY_SIZE(ioss_drivers); i++) {
		if (!ioss_drivers[i]) {
			idrv_list_entry = &ioss_drivers[i];
			break;
		}
	}

	if (!idrv_list_entry) {
		ioss_log_cfg(NULL,
			"No space to add %s to ioss_drivers[]", idrv->name);
		return -ENOSPC;
	}

	/* Add to driver list before registering the driver with kernel so that
	 * this is accessible from crashdumps.
	 */
	*idrv_list_entry = idrv;

	idrv->drv.name = idrv->name;
	idrv->drv.bus = &ioss_bus;

	mutex_init(&idrv->pm_lock);
	refcount_set(&idrv->pm_refcnt, 0);

	/* Init drv */
	/* Register driver */

	rc = driver_register(&idrv->drv);
	if (rc) {
		ioss_log_err(NULL, "Failed to register driver %s", idrv->name);
		*idrv_list_entry = NULL;
		return rc;
	}

	return 0;
}

void ioss_bus_unregister_driver(struct ioss_driver *idrv)
{
	int i;

	driver_unregister(&idrv->drv);

	mutex_destroy(&idrv->pm_lock);

	for (i = 0; i < ARRAY_SIZE(ioss_drivers); i++) {
		if (ioss_drivers[i] == idrv) {
			ioss_drivers[i] = NULL;
			break;
		}
	}
}

struct ioss_device *ioss_bus_alloc_idev(struct ioss *ioss, struct device *dev)
{
	int i;
	struct ioss_device *idev;
	struct ioss_device **idev_list_entry = NULL;

	for (i = 0; i < ARRAY_SIZE(ioss_devices); i++) {
		if (!ioss_devices[i]) {
			idev_list_entry = &ioss_devices[i];
			break;
		}
	}

	if (!idev_list_entry) {
		ioss_log_err(NULL,
			"No space to add %s to ioss_devices[]", dev_name(dev));
		return NULL;
	}

	if (!dev->driver || !dev->driver->pm) {
		return NULL;
	}

	idev = kzalloc(sizeof(*idev), GFP_KERNEL);
	if (!idev) {
		ioss_log_err(NULL, "Failed to alloc ioss device");
		return NULL;
	}

	*idev_list_entry = idev;

	idev->root = ioss;

	INIT_LIST_HEAD(&idev->interface.valid_channels);
	INIT_LIST_HEAD(&idev->interface.invalid_channels);

	idev->dev.parent = dev;
	idev->dev.bus = &ioss_bus;
	idev->dev.type = &ioss_idev_type;

	idev->rx_api_managed_mask = 0x0;
	idev->tx_api_managed_mask = 0x0;

	mutex_init(&idev->refresh_lock);

	return idev;
}

bool ioss_bus_ipa_connected(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ioss_devices); i++) {
		if (ioss_devices[i] &&
		    ioss_devices[i]->interface.state == IOSS_IF_ST_ONLINE)
			return true;
	}

	return false;
}

void ioss_bus_free_idev(struct ioss_device *idev)
{
	int i;
	struct ioss_channel *ch, *tmp_ch;
	struct ioss_interface *iface = &idev->interface;

	/* Free channels */
	list_for_each_entry_safe(ch, tmp_ch, &iface->valid_channels, node) {
		list_del(&ch->node);
		kfree(ch->ipa_configs);
		kfree_sensitive(ch->ioss_priv);
		kfree_sensitive(ch);
	}

	list_for_each_entry_safe(ch, tmp_ch, &iface->invalid_channels, node) {
		list_del(&ch->node);
		kfree(ch->ipa_configs);
		kfree_sensitive(ch->ioss_priv);
		kfree_sensitive(ch);
	}

	kfree_sensitive(iface->ioss_priv);

	if (iface->dev.kobj.state_initialized)
		put_device(&iface->dev);

	for (i = 0; i < ARRAY_SIZE(ioss_devices); i++) {
		if (ioss_devices[i] == idev) {
			ioss_devices[i] = NULL;
			break;
		}
	}

	mutex_destroy(&idev->refresh_lock);

	kfree_sensitive(idev);
}

int ioss_bus_register_idev(struct ioss_device *idev)
{
	if (ioss_of_parse(idev)) {
		return -EINVAL;
	}

	return device_register(&idev->dev);
}

void ioss_bus_unregister_idev(struct ioss_device *idev)
{
	device_unregister(&idev->dev);
}

int ioss_bus_register_iface(struct ioss_interface *iface,
		struct net_device *net_dev)
{
	struct ioss_device *idev = ioss_iface_dev(iface);

	if (!iface->dev.kobj.state_initialized)
		device_initialize(&iface->dev);

	dev_hold(net_dev);

	iface->dev.parent = &net_dev->dev;
	iface->dev.bus = &ioss_bus;
	iface->dev.type = &ioss_iface_type;

	dev_set_name(&iface->dev, "%s-%s",
			dev_name(&idev->dev), net_dev->name);

	return device_add(&iface->dev);
}

void ioss_bus_unregister_iface(struct ioss_interface *iface)
{
	struct net_device *net_dev = ioss_iface_to_netdev(iface);

	device_del(&iface->dev);
	iface->dev.parent = NULL;
	dev_put(net_dev);
}
