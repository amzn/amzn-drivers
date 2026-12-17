// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/stat.h>
#include <linux/sysfs.h>

#include "ena_com.h"
#include "ena_netdev.h"
#ifdef ENA_PHC_SUPPORT
#include "ena_phc.h"
#endif /* ENA_PHC_SUPPORT */
#include "ena_sysfs.h"

static ssize_t ena_store_rx_copybreak(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t len)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev);
	unsigned long rx_copybreak;
	int rc;

	rc = kstrtoul(buf, 10, &rx_copybreak);
	if (rc < 0)
		goto exit;

	rtnl_lock();
	rc = ena_set_rx_copybreak(adapter, rx_copybreak);
	if (rc)
		goto unlock;
	rtnl_unlock();

	return len;
unlock:
	rtnl_unlock();
exit:
	return rc;
}

#define ENA_RX_COPYBREAK_STR_MAX_LEN 7

static ssize_t ena_show_rx_copybreak(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev);

	return snprintf(buf, ENA_RX_COPYBREAK_STR_MAX_LEN, "%d\n",
			adapter->rx_copybreak);
}

static DEVICE_ATTR(rx_copybreak, S_IRUGO | S_IWUSR, ena_show_rx_copybreak,
		   ena_store_rx_copybreak);
#ifdef ENA_PHC_SUPPORT
/* Max PHC error bound string size takes into account max u32 value, null and new line characters */
#define ENA_PHC_ERROR_BOUND_STR_MAX_LEN 12

static ssize_t ena_show_phc_error_bound(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev);
	u32 error_bound_nsec = 0;
	int rc;

	rc = ena_phc_get_error_bound(adapter, &error_bound_nsec);
	if (rc != 0)
		return rc;

	return snprintf(buf, ENA_PHC_ERROR_BOUND_STR_MAX_LEN, "%u\n", error_bound_nsec);
}

static DEVICE_ATTR(phc_error_bound, S_IRUGO, ena_show_phc_error_bound, NULL);
#endif /* ENA_PHC_SUPPORT */

static ssize_t ena_large_llq_set(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t len)
{
	enum ena_llq_header_size_policy_t new_llq_hdr_size_policy;
	struct ena_adapter *adapter = dev_get_drvdata(dev);
	unsigned long large_llq_enabled;
	int rc;

	rc = kstrtoul(buf, 10, &large_llq_enabled);
	if (rc < 0)
		return rc;

	if (large_llq_enabled != 0 && large_llq_enabled != 1)
		return -EINVAL;

	rtnl_lock();
	new_llq_hdr_size_policy = large_llq_enabled ?
				  ENA_LLQ_HEADER_SIZE_POLICY_LARGE :
				  ENA_LLQ_HEADER_SIZE_POLICY_NORMAL;
	if (adapter->llq_hdr_size_policy == new_llq_hdr_size_policy)
		goto unlock;

	adapter->llq_hdr_size_policy = new_llq_hdr_size_policy;

	rc = ena_destroy_device(adapter, false);
	rc |= ena_restore_device(adapter);
	if (rc)
		netif_err(adapter, ifdown, adapter->netdev,
			  "Reset attempt failed. Can not reset the device\n");
unlock:
	rtnl_unlock();

	return rc ? rc : len;
}

#define ENA_LARGE_LLQ_STR_MAX_LEN 3

static ssize_t ena_large_llq_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev);
	bool large_llq_enabled;

	large_llq_enabled =
		adapter->llq_hdr_size_policy == ENA_LLQ_HEADER_SIZE_POLICY_LARGE;

	return snprintf(buf, ENA_LARGE_LLQ_STR_MAX_LEN, "%d\n",
			large_llq_enabled);
}

static DEVICE_ATTR(large_llq_header, S_IRUGO | S_IWUSR, ena_large_llq_show,
		   ena_large_llq_set);

/* Enough to cover each print string and the value */
#define ENA_HW_PACKET_TIMESTAMPING_MAX_LEN 32
static ssize_t ena_hw_packet_timestamping_show(struct device *dev,
					       struct device_attribute *attr,
					       char *buf)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev);
	struct hw_timestamp_state *hwpt_state = &adapter->hw_ts_state;
	int rc = 0, write_rc;

	/* HW configuration */
	write_rc = snprintf(buf,
			    ENA_HW_PACKET_TIMESTAMPING_MAX_LEN,
			    "HW TX support: %u\n",
			    hwpt_state->hw_tx_supported);
	buf += write_rc;
	rc += write_rc;
	write_rc = snprintf(buf,
			    ENA_HW_PACKET_TIMESTAMPING_MAX_LEN,
			    "HW RX support: %u\n",
			    hwpt_state->hw_rx_supported);
	buf += write_rc;
	rc += write_rc;

	/* User configuration */
	write_rc = snprintf(buf,
			    ENA_HW_PACKET_TIMESTAMPING_MAX_LEN,
			    "TX configuration: %u\n",
			    hwpt_state->ts_cfg.tx_type == HWTSTAMP_TX_ON);
	buf += write_rc;
	rc += write_rc;
	write_rc = snprintf(buf,
			    ENA_HW_PACKET_TIMESTAMPING_MAX_LEN,
			    "RX configuration: %u\n",
			    hwpt_state->ts_cfg.rx_filter == HWTSTAMP_FILTER_ALL);
	buf += write_rc;
	rc += write_rc;

	return rc;
}

static DEVICE_ATTR(hw_packet_timestamping_state, S_IRUGO,
		   ena_hw_packet_timestamping_show, NULL);

#define ENA_LLQ_POLICY_MODE_STR_MAX_LEN 3

static ssize_t ena_show_tx_llq_placement_policy(struct device *dev,
						struct device_attribute *attr,
						char *buf)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev);
	int llq_policy;

	if (!ena_dev_is_llq(adapter->ena_dev))
		return -EOPNOTSUPP;

	if (adapter->ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_HOST_LLQ)
		llq_policy = FORCE_LLQ_POLICY_MODE_HOST_LLQ;
	else
		llq_policy = FORCE_LLQ_POLICY_MODE_DEVICE_LLQ;

	return snprintf(buf, ENA_LLQ_POLICY_MODE_STR_MAX_LEN, "%d\n",
			llq_policy);
}

static ssize_t ena_set_tx_llq_placement_policy(struct device *dev,
					       struct device_attribute *attr,
					       const char *buf,
					       size_t len)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev);
	enum ena_admin_placement_policy_type new_policy;
	unsigned long new_llq_policy;
	bool policy_changed;
	int rc;

	rc = kstrtoul(buf, 10, &new_llq_policy);
	if (rc < 0)
		return rc;

	rtnl_lock();

	if (!ena_dev_is_llq(adapter->ena_dev)) {
		netif_err(adapter, drv, adapter->netdev,
			  "TX LLQ placement policy is not configurable: device does not support LLQ mode\n");
		rc = -EOPNOTSUPP;
		goto unlock;
	}

	switch (new_llq_policy) {
	case FORCE_LLQ_POLICY_MODE_HOST_LLQ:
		if (!ena_com_host_llq_mode_supported(adapter->ena_dev)) {
			netif_err(adapter, drv, adapter->netdev,
				  "Host LLQ policy is not supported by the device\n");
			rc = -EOPNOTSUPP;
			goto unlock;
		}
		new_policy = ENA_ADMIN_PLACEMENT_POLICY_HOST_LLQ;
		break;
	case FORCE_LLQ_POLICY_MODE_DEVICE_LLQ:
		if (!ena_com_device_llq_mode_supported(adapter->ena_dev)) {
			netif_err(adapter, drv, adapter->netdev,
				  "Device LLQ policy is not supported by the device\n");
			rc = -EOPNOTSUPP;
			goto unlock;
		}
		new_policy = ENA_ADMIN_PLACEMENT_POLICY_DEVICE_LLQ;
		break;
	case FORCE_LLQ_POLICY_MODE_AUTO:
		/* Clear a previously forced policy */
		new_policy = ENA_ADMIN_PLACEMENT_POLICY_INVALID;
		break;
	default:
		netif_err(adapter, drv, adapter->netdev,
			  "Undefined TX LLQ placement policy %lu (expected 0 - Host LLQ, 1 - Device LLQ, 2 - default policy)\n",
			  new_llq_policy);
		rc = -EINVAL;
		goto unlock;
	}

	if (new_llq_policy == FORCE_LLQ_POLICY_MODE_AUTO)
		policy_changed = adapter->requested_placement_policy !=
				 ENA_ADMIN_PLACEMENT_POLICY_INVALID;
	else
		policy_changed = adapter->ena_dev->tx_mem_queue_type != new_policy;

	if (!policy_changed)
		goto unlock;

	adapter->requested_placement_policy = new_policy;

	rc = ena_destroy_device(adapter, false);
	rc |= ena_restore_device(adapter);
	if (rc)
		netif_err(adapter, ifdown, adapter->netdev,
			  "Reset attempt failed. Can not reset the device\n");

unlock:
	rtnl_unlock();

	return rc ? rc : len;
}

static DEVICE_ATTR(tx_llq_placement_policy, S_IRUGO | S_IWUSR,
		   ena_show_tx_llq_placement_policy,
		   ena_set_tx_llq_placement_policy);

/******************************************************************************
 *****************************************************************************/
int ena_sysfs_init(struct device *dev)
{

	if (device_create_file(dev, &dev_attr_rx_copybreak))
		dev_err(dev, "Failed to create rx_copybreak sysfs entry");

#ifdef ENA_PHC_SUPPORT
	if (ena_phc_is_active(dev_get_drvdata(dev)))
		if (device_create_file(dev, &dev_attr_phc_error_bound))
			dev_err(dev, "Failed to create phc_error_bound sysfs entry");

#endif /* ENA_PHC_SUPPORT */

	if (device_create_file(dev, &dev_attr_large_llq_header))
		dev_err(dev, "Failed to create large_llq_header sysfs entry");

	if (device_create_file(dev, &dev_attr_hw_packet_timestamping_state))
		dev_err(dev, "Failed to create hw_packet_timestamping_state sysfs entry");

	if (device_create_file(dev, &dev_attr_tx_llq_placement_policy))
		dev_err(dev, "Failed to create tx_llq_placement_policy sysfs entry");

	return 0;
}

/******************************************************************************
 *****************************************************************************/
void ena_sysfs_terminate(struct device *dev)
{
	device_remove_file(dev, &dev_attr_rx_copybreak);
#ifdef ENA_PHC_SUPPORT
	device_remove_file(dev, &dev_attr_phc_error_bound);
#endif /* ENA_PHC_SUPPORT */
	device_remove_file(dev, &dev_attr_large_llq_header);
	device_remove_file(dev, &dev_attr_hw_packet_timestamping_state);
	device_remove_file(dev, &dev_attr_tx_llq_placement_policy);
}
