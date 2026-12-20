// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#ifndef ENA_NETIF_ENABLE_CPU_RMAP
#ifdef CONFIG_RFS_ACCEL
#include <linux/cpu_rmap.h>
#endif /* CONFIG_RFS_ACCEL */
#endif /* ENA_NETIF_ENABLE_CPU_RMAP */
#include <linux/ethtool.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/numa.h>
#include <linux/pci.h>
#include <linux/utsname.h>
#include <linux/version.h>
#include <linux/vmalloc.h>
#if defined(CONFIG_NET_RX_BUSY_POLL) && (LINUX_VERSION_CODE < KERNEL_VERSION(4,5,0))
#include <net/busy_poll.h>
#endif
#include <net/ip.h>

#include "ena_netdev.h"
#include "ena_ethtool.h"
#include "ena_pci_id_tbl.h"
#include "ena_sysfs.h"
#include "ena_xdp.h"
#ifdef ENA_LPC_SUPPORT

#include "ena_lpc.h"
#endif /* ENA_LPC_SUPPORT */

#include "ena_phc.h"

#ifdef ENA_HAVE_NETDEV_QUEUE_STATS
#include <net/netdev_queues.h>

#endif /* ENA_HAVE_NETDEV_QUEUE_STATS */
#include "ena_devlink.h"

#include "ena_debugfs.h"

#include "ena_debug.h"

static char driver_info[] = DEVICE_NAME " v" DRV_MODULE_GENERATION "\n";

MODULE_AUTHOR("Amazon.com, Inc. or its affiliates");
MODULE_DESCRIPTION(DEVICE_NAME);
MODULE_LICENSE("GPL");
MODULE_VERSION(DRV_MODULE_GENERATION);

#ifdef ENA_PAGE_POOL_SUPPORT
#define ENA_PAGECOUNT_MAX_BIAS LONG_MAX

#endif /* ENA_PAGE_POOL_SUPPORT */
/* Time in jiffies before concluding the transmitter is hung. */
#define TX_TIMEOUT  (5 * HZ)

#define ENA_MAX_RINGS min_t(unsigned int, ENA_MAX_NUM_IO_QUEUES, num_possible_cpus())

#define DEFAULT_MSG_ENABLE (NETIF_MSG_DRV | NETIF_MSG_PROBE | NETIF_MSG_IFUP | \
		NETIF_MSG_IFDOWN | NETIF_MSG_TX_ERR | NETIF_MSG_RX_ERR)

#define ENA_HIGH_LOW_TO_U64(high, low) ((((u64)(high)) << 32) | (low))

static int debug = -1;
module_param(debug, int, 0444);
MODULE_PARM_DESC(debug, "Debug level (-1=default,0=none,...,16=all)");

static int rx_queue_size = ENA_DEFAULT_RING_SIZE;
module_param(rx_queue_size, int, 0444);
MODULE_PARM_DESC(rx_queue_size, "Rx queue size. The size should be a power of 2. Depending on instance type, max value can be up to 16K\n");

#define FORCE_LARGE_LLQ_HEADER_UNINIT_VALUE 0xFFFF
static int force_large_llq_header = FORCE_LARGE_LLQ_HEADER_UNINIT_VALUE;
module_param(force_large_llq_header, int, 0444);
MODULE_PARM_DESC(force_large_llq_header, "Increases maximum supported header size in LLQ mode to 224 bytes, while reducing the maximum TX queue size by half.\n");

static int num_io_queues = ENA_MAX_NUM_IO_QUEUES;
module_param(num_io_queues, int, 0444);
MODULE_PARM_DESC(num_io_queues, "Sets number of RX/TX queues to allocate to device. The maximum value depends on the device and number of online CPUs.\n");

static int enable_bql = 0;
module_param(enable_bql, int, 0444);
MODULE_PARM_DESC(enable_bql, "Enable BQL.\n");

static int enable_frag_bypass = 0;
module_param(enable_frag_bypass, int, 0444);
MODULE_PARM_DESC(enable_frag_bypass, "Enable fragment bypass.\n");

#ifdef ENA_LPC_SUPPORT
static int lpc_size = ENA_LPC_MULTIPLIER_NOT_CONFIGURED;
module_param(lpc_size, int, 0444);
MODULE_PARM_DESC(lpc_size, "Each local page cache (lpc) holds N * 1024 pages. This parameter sets N which is rounded up to a multiplier of 2. If zero, the page cache is disabled. Max: 32\n");

#endif /* ENA_LPC_SUPPORT */
#ifdef ENA_PHC_SUPPORT
static int phc_enable = 0;
module_param(phc_enable, uint, 0444);
MODULE_PARM_DESC(phc_enable, "Enable PHC.\n");

#endif /* ENA_PHC_SUPPORT */
static int force_llq_policy_mode = FORCE_LLQ_POLICY_MODE_AUTO;
module_param(force_llq_policy_mode, int, 0444);
MODULE_PARM_DESC(force_llq_policy_mode, "Force TX LLQ placement policy, if supported. 0 - Host LLQ, 1 - Device LLQ, 2 - default (Device LLQ if supported, otherwise Host LLQ)\n");

static struct ena_aenq_handlers aenq_handlers;

static struct workqueue_struct *ena_wq;

MODULE_DEVICE_TABLE(pci, ena_pci_tbl);

static int ena_rss_init_default(struct ena_adapter *adapter);
static void check_for_admin_com_state(struct ena_adapter *adapter);
int ena_configure_hw_timestamping(struct ena_adapter *adapter);
static void ena_set_dev_offloads(struct ena_com_dev_get_features_ctx *feat,
				 struct ena_adapter *adapter);

static void ena_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
	enum ena_regs_reset_reason_types reset_reason = ENA_REGS_RESET_OS_NETDEV_WD;
	struct ena_adapter *adapter = netdev_priv(dev);
	unsigned int time_since_last_napi, threshold;
	unsigned long jiffies_since_last_intr;
	struct ena_ring *tx_ring;
	int napi_scheduled;

	if (txqueue >= adapter->num_io_queues) {
		netdev_err(dev, "TX timeout on invalid queue %u\n", txqueue);
		goto schedule_reset;
	}

	threshold = jiffies_to_usecs(dev->watchdog_timeo);
	tx_ring = &adapter->tx_ring[txqueue];

	time_since_last_napi = jiffies_to_usecs(jiffies - tx_ring->tx_stats.last_napi_jiffies);
	napi_scheduled = !!(tx_ring->napi->state & NAPIF_STATE_SCHED);

	jiffies_since_last_intr = jiffies - READ_ONCE(adapter->ena_napi[txqueue].last_intr_jiffies);

	netdev_err(dev,
		   "TX q %d is paused for too long (threshold %u). usecs since napi %u. napi scheduled: %d. napi CPU: %d. msecs since interrupt: %u\n",
		   txqueue,
		   threshold,
		   time_since_last_napi,
		   napi_scheduled,
		   adapter->rx_ring[txqueue].cpu,
		   jiffies_to_msecs(jiffies_since_last_intr));

	if (threshold < time_since_last_napi && napi_scheduled) {
		netdev_err(dev,
			   "napi handler hasn't been called for a long time but is scheduled\n");
		reset_reason = ENA_REGS_RESET_SUSPECTED_POLL_STARVATION;
	}

schedule_reset:
	ena_reset_device_record_qid(adapter, reset_reason, txqueue);
	ena_increase_stat(&adapter->dev_stats.tx_timeout, 1, &adapter->syncp);
}

#ifndef HAVE_NDO_TX_TIMEOUT_STUCK_QUEUE_PARAMETER
/* This function is called by the kernel's watchdog and indicates that the queue
 * has been closed longer than dev->watchdog_timeo value allows.
 * In older kernels the called function doesn't contain the id of the queue
 * that's been closed for too long. This helper function retrieves this
 * information
 */
static void ena_find_and_timeout_queue(struct net_device *dev)
{
	struct ena_adapter *adapter = netdev_priv(dev);
	unsigned long trans_start;
	struct netdev_queue *txq;
	unsigned int i;

	for (i = 0; i < dev->num_tx_queues; i++) {
		txq = netdev_get_tx_queue(dev, i);
		trans_start = txq->trans_start;
		if (netif_xmit_stopped(txq) &&
			time_after(jiffies, (trans_start + dev->watchdog_timeo))) {
			ena_tx_timeout(dev, i);
			return;
		}
	}

	netdev_warn(dev, "timeout was called, but no offending queue was found\n");

	ena_reset_device_record_qid(adapter, ENA_REGS_RESET_OS_NETDEV_WD,
				    ENA_MAX_NUM_IO_QUEUES);
	ena_increase_stat(&adapter->dev_stats.tx_timeout, 1, &adapter->syncp);
}

#endif
static void update_rx_ring_mtu(struct ena_adapter *adapter, int mtu)
{
	int i;

	for (i = 0; i < adapter->num_io_queues; i++)
		adapter->rx_ring[i].mtu = mtu;
}

static int ena_change_mtu(struct net_device *dev, int new_mtu)
{
	struct ena_adapter *adapter = netdev_priv(dev);
	int ret;

#ifndef HAVE_MTU_MIN_MAX_IN_NET_DEVICE
	if ((new_mtu > adapter->max_mtu) || (new_mtu < ENA_MIN_MTU)) {
		netif_err(adapter, drv, dev,
			  "Invalid MTU setting. new_mtu: %d max mtu: %d min mtu: %d\n",
			  new_mtu, adapter->max_mtu, ENA_MIN_MTU);
		return -EINVAL;
	}
#endif
	ret = ena_com_set_dev_mtu(adapter->ena_dev, new_mtu);
	if (!ret) {
		netif_dbg(adapter, drv, dev, "Set MTU to %d\n", new_mtu);
		update_rx_ring_mtu(adapter, new_mtu);
		WRITE_ONCE(dev->mtu, new_mtu);
	} else {
		netif_err(adapter, drv, dev, "Failed to set MTU to %d\n",
			  new_mtu);
	}

	return ret;
}

int ena_xmit_common(struct ena_adapter *adapter,
		    struct ena_ring *ring,
		    struct ena_tx_buffer *tx_info,
		    struct ena_com_tx_ctx *ena_tx_ctx,
		    u16 next_to_use,
		    u32 bytes)
{
	struct ena_com_io_sq *ena_com_io_sq = ring->ena_com_io_sq;
	u16 ring_size = ring->ring_size;
	struct netdev_queue *txq;
	int rc, nb_hw_desc;

	txq = netdev_get_tx_queue(ring->netdev, ring->qid);
	if (unlikely(ena_com_is_doorbell_needed(ena_com_io_sq, ena_tx_ctx))) {
		netif_dbg(adapter, tx_queued, adapter->netdev,
			  "llq tx max burst size of queue %d achieved, writing doorbell to send burst\n",
			  ring->qid);
		ena_ring_tx_doorbell(ring);
	}

	/* prepare the packet's descriptors to dma engine */
	rc = ena_com_prepare_tx(ena_com_io_sq, ena_tx_ctx, &nb_hw_desc);

	/* In case there isn't enough space in the queue for the packet,
	 * we simply drop it. All other failure reasons of
	 * ena_com_prepare_tx() are fatal and therefore require a device reset.
	 */
	if (unlikely(rc)) {
		netif_err(adapter, tx_queued, adapter->netdev,
			  "Failed to prepare tx bufs\n");
		ena_increase_stat(&ring->tx_stats.prepare_ctx_err, 1, &ring->syncp);
		if (rc != -ENOMEM)
			ena_reset_device(adapter, ENA_REGS_RESET_DRIVER_INVALID_STATE);
		return rc;
	}

	if (ring->enable_bql)
		netdev_tx_sent_queue(txq, bytes);

	tx_info->tx_descs = nb_hw_desc;
	tx_info->total_tx_size = bytes;
	tx_info->tx_sent_jiffies = jiffies;
	tx_info->timed_out = false;

	ring->next_to_use = ENA_TX_RING_IDX_NEXT(next_to_use, ring_size);
	return 0;
}

#ifndef ENA_NETIF_ENABLE_CPU_RMAP
static int ena_init_rx_cpu_rmap(struct ena_adapter *adapter)
{
#ifdef CONFIG_RFS_ACCEL
	int rc;
	u32 i;

	adapter->netdev->rx_cpu_rmap = alloc_irq_cpu_rmap(adapter->num_io_queues);
	if (!adapter->netdev->rx_cpu_rmap)
		return -ENOMEM;
	for (i = 0; i < adapter->num_io_queues; i++) {
		int irq_idx = ENA_IO_IRQ_IDX(i);

		rc = irq_cpu_rmap_add(adapter->netdev->rx_cpu_rmap,
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
				      adapter->msix_entries[irq_idx].vector);
#else
				      pci_irq_vector(adapter->pdev, irq_idx));
#endif
		if (rc) {
			free_irq_cpu_rmap(adapter->netdev->rx_cpu_rmap);
			adapter->netdev->rx_cpu_rmap = NULL;
			return rc;
		}
	}
#endif /* CONFIG_RFS_ACCEL */
	return 0;
}

#endif /* ENA_NETIF_ENABLE_CPU_RMAP */
static void ena_init_io_rings_common(struct ena_adapter *adapter,
				     struct ena_ring *ring, u16 qid)
{
	ring->qid = qid;
	ring->pdev = adapter->pdev;
	ring->dev = &adapter->pdev->dev;
	ring->netdev = adapter->netdev;
	ring->napi = &adapter->ena_napi[qid].napi;
	ring->adapter = adapter;
	ring->ena_dev = adapter->ena_dev;
	ring->per_napi_packets = 0;
	ring->cpu = 0;
	ring->numa_node = 0;
	ring->no_interrupt_event_cnt = 0;
	u64_stats_init(&ring->syncp);
	ring->last_checked_last_napi_jiffies = jiffies;
	ring->last_checked_is_cq_empty = true;
}

void ena_init_io_rings(struct ena_adapter *adapter, int count)
{
	u32 tx_interval, rx_interval;
	struct ena_com_dev *ena_dev;
	struct ena_ring *txr, *rxr;
	int i;

	ena_dev = adapter->ena_dev;

	for (i = 0; i < count; i++) {
		txr = &adapter->tx_ring[i];
		rxr = &adapter->rx_ring[i];

		/* TX common ring state */
		ena_init_io_rings_common(adapter, txr, i);

		/* TX specific ring state */
		txr->ring_size = adapter->requested_tx_ring_size;
		txr->tx_max_header_size = ena_dev->tx_max_header_size;
		txr->tx_mem_queue_type = ena_dev->tx_mem_queue_type;
		txr->sgl_size = adapter->max_tx_sgl_size;
		txr->enable_bql = enable_bql;
		tx_interval =
			ena_com_get_nonadaptive_moderation_interval_tx(ena_dev);
		WRITE_ONCE(txr->prev_interrupt_interval, tx_interval);
		WRITE_ONCE(txr->interrupt_interval, tx_interval);
		txr->disable_meta_caching = adapter->disable_meta_caching;

		/* RX common ring state */
		ena_init_io_rings_common(adapter, rxr, i);

		/* RX specific ring state */
		rxr->ring_size = adapter->requested_rx_ring_size;
		rxr->rx_copybreak = adapter->rx_copybreak;
		rxr->sgl_size = adapter->max_rx_sgl_size;
		rx_interval =
			ena_com_get_nonadaptive_moderation_interval_rx(ena_dev);
		WRITE_ONCE(rxr->prev_interrupt_interval, rx_interval);
		WRITE_ONCE(rxr->interrupt_interval, rx_interval);
		rxr->empty_rx_queue = 0;
		rxr->rx_headroom = NET_SKB_PAD;
		adapter->ena_napi[i].dim.mode = DIM_CQ_PERIOD_MODE_START_FROM_EQE;
	}
}

/* ena_setup_tx_resources - allocate I/O Tx resources (Descriptors)
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Return 0 on success, negative on failure
 */
static int ena_setup_tx_resources(struct ena_adapter *adapter, int qid)
{
	struct ena_irq *ena_irq = &adapter->irq_tbl[ENA_IO_IRQ_IDX(qid)];
	struct ena_ring *tx_ring = &adapter->tx_ring[qid];
	int size, i, node;

	if (tx_ring->tx_buffer_info) {
		netif_err(adapter, ifup,
			  adapter->netdev, "tx_buffer_info info is not NULL");
		return -EEXIST;
	}

	size = sizeof(struct ena_tx_buffer) * tx_ring->ring_size;
	node = cpu_to_node(ena_irq->cpu);

	tx_ring->tx_buffer_info = vzalloc_node(size, node);
	if (!tx_ring->tx_buffer_info) {
		tx_ring->tx_buffer_info = vzalloc(size);
		if (!tx_ring->tx_buffer_info)
			goto err_tx_buffer_info;
	}

	size = sizeof(u16) * tx_ring->ring_size;
	tx_ring->free_ids = vzalloc_node(size, node);
	if (!tx_ring->free_ids) {
		tx_ring->free_ids = vzalloc(size);
		if (!tx_ring->free_ids)
			goto err_tx_free_ids;
	}

	size = tx_ring->tx_max_header_size;
	tx_ring->push_buf_intermediate_buf = vzalloc_node(size, node);
	if (!tx_ring->push_buf_intermediate_buf) {
		tx_ring->push_buf_intermediate_buf = vzalloc(size);
		if (!tx_ring->push_buf_intermediate_buf)
			goto err_push_buf_intermediate_buf;
	}

	/* Req id ring for TX out of order completions */
	for (i = 0; i < tx_ring->ring_size; i++)
		tx_ring->free_ids[i] = i;

	/* Initialize pending timed-out packets counter to 0 since we're setting
	 * up fresh TX resources and there can't be any timed-out packets yet
	 */
	atomic64_set(&tx_ring->tx_stats.pending_timedout_pkts, 0);
	tx_ring->next_to_use = 0;
	tx_ring->next_to_clean = 0;
	return 0;

err_push_buf_intermediate_buf:
	vfree(tx_ring->free_ids);
	tx_ring->free_ids = NULL;
err_tx_free_ids:
	vfree(tx_ring->tx_buffer_info);
	tx_ring->tx_buffer_info = NULL;
err_tx_buffer_info:
	return -ENOMEM;
}

/* ena_free_tx_resources - Free I/O Tx Resources per Queue
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Free all transmit software resources
 */
static void ena_free_tx_resources(struct ena_adapter *adapter, int qid)
{
	struct ena_ring *tx_ring = &adapter->tx_ring[qid];

	vfree(tx_ring->tx_buffer_info);
	tx_ring->tx_buffer_info = NULL;

	vfree(tx_ring->free_ids);
	tx_ring->free_ids = NULL;

	vfree(tx_ring->push_buf_intermediate_buf);
	tx_ring->push_buf_intermediate_buf = NULL;
}

static int ena_setup_all_tx_resources(struct ena_adapter *adapter)
{
	int i, rc = 0;

	for (i = 0; i < adapter->num_io_queues; i++) {
		rc = ena_setup_tx_resources(adapter, i);
		if (rc)
			goto err_setup_tx;
	}

	return 0;

err_setup_tx:

	netif_err(adapter, ifup, adapter->netdev,
		  "Tx queue %d: allocation failed\n", i);

	/* rewind the index freeing the rings as we go */
	while (i--)
		ena_free_tx_resources(adapter, i);
	return rc;
}

/* ena_free_all_io_tx_resources - Free I/O Tx Resources for All Queues
 * @adapter: board private structure
 *
 * Free all transmit software resources
 */
static void ena_free_all_io_tx_resources(struct ena_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_io_queues; i++)
		ena_free_tx_resources(adapter, i);
}

/* ena_setup_rx_resources - allocate I/O Rx resources (Descriptors)
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Returns 0 on success, negative on failure
 */
static int ena_setup_rx_resources(struct ena_adapter *adapter,
				  u32 qid)
{
	struct ena_irq *ena_irq = &adapter->irq_tbl[ENA_IO_IRQ_IDX(qid)];
	struct ena_ring *rx_ring = &adapter->rx_ring[qid];
	int size, node, i;

	if (rx_ring->rx_buffer_info) {
		netif_err(adapter, ifup, adapter->netdev,
			  "rx_buffer_info is not NULL");
		return -EEXIST;
	}

	size = sizeof(struct ena_rx_buffer) * rx_ring->ring_size;
	node = cpu_to_node(ena_irq->cpu);

	rx_ring->rx_buffer_info = vzalloc_node(size, node);
	if (!rx_ring->rx_buffer_info) {
		rx_ring->rx_buffer_info = vzalloc(size);
		if (!rx_ring->rx_buffer_info)
			return -ENOMEM;
	}

	size = sizeof(u16) * rx_ring->ring_size;
	rx_ring->free_ids = vzalloc_node(size, node);
	if (!rx_ring->free_ids) {
		rx_ring->free_ids = vzalloc(size);
		if (!rx_ring->free_ids) {
			vfree(rx_ring->rx_buffer_info);
			rx_ring->rx_buffer_info = NULL;
			return -ENOMEM;
		}
	}

	/* Req id ring for receiving RX pkts out of order */
	for (i = 0; i < rx_ring->ring_size; i++)
		rx_ring->free_ids[i] = i;

#ifdef ENA_BUSY_POLL_SUPPORT
	ena_bp_init_lock(rx_ring);
#endif
	rx_ring->next_to_clean = 0;
	rx_ring->next_to_use = 0;
	rx_ring->cpu = ena_irq->cpu;
	rx_ring->numa_node = node;

	return 0;
}

/* ena_free_rx_resources - Free I/O Rx Resources
 * @adapter: network interface device structure
 * @qid: queue index
 *
 * Free all receive software resources
 */
static void ena_free_rx_resources(struct ena_adapter *adapter,
				  u32 qid)
{
	struct ena_ring *rx_ring = &adapter->rx_ring[qid];

#ifdef ENA_PAGE_POOL_SUPPORT
	page_pool_destroy(rx_ring->page_pool);
	rx_ring->page_pool = NULL;

#endif /* ENA_PAGE_POOL_SUPPORT */
	vfree(rx_ring->rx_buffer_info);
	rx_ring->rx_buffer_info = NULL;

	vfree(rx_ring->free_ids);
	rx_ring->free_ids = NULL;
}

/* ena_setup_all_rx_resources - allocate I/O Rx queues resources for all queues
 * @adapter: board private structure
 *
 * Return 0 on success, negative on failure
 */
static int ena_setup_all_rx_resources(struct ena_adapter *adapter)
{
	int i, rc = 0;

	for (i = 0; i < adapter->num_io_queues; i++) {
		rc = ena_setup_rx_resources(adapter, i);
		if (rc)
			goto err_setup_rx;
	}

	return 0;

err_setup_rx:

	netif_err(adapter, ifup, adapter->netdev,
		  "Rx queue %d: allocation failed\n", i);

	/* rewind the index freeing the rings as we go */
	while (i--)
		ena_free_rx_resources(adapter, i);
	return rc;
}

/* ena_free_all_io_rx_resources - Free I/O Rx Resources for All Queues
 * @adapter: board private structure
 *
 * Free all receive software resources
 */
static void ena_free_all_io_rx_resources(struct ena_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_io_queues; i++)
		ena_free_rx_resources(adapter, i);
}

#ifndef ENA_LPC_SUPPORT
static struct page *ena_alloc_map_page(struct ena_ring *rx_ring,
				       dma_addr_t *dma)
#else
struct page *ena_alloc_map_page(struct ena_ring *rx_ring,
				dma_addr_t *dma)
#endif /* ENA_LPC_SUPPORT */
{
	struct page *page;

	/* This would allocate the page on the same NUMA node the executing code
	 * is running on.
	 */
#ifdef ENA_PAGE_POOL_SUPPORT
	page = page_pool_dev_alloc_pages(rx_ring->page_pool);
#else
	page = dev_alloc_page();
#endif /* ENA_PAGE_POOL_SUPPORT */
	if (!page) {
		ena_increase_stat(&rx_ring->rx_stats.page_alloc_fail, 1, &rx_ring->syncp);
		return ERR_PTR(-ENOSPC);
	}

	/* To enable NIC-side port-mirroring, AKA SPAN port,
	 * we make the buffer readable from the nic as well
	 */
#ifdef ENA_PAGE_POOL_SUPPORT
	*dma = page_pool_get_dma_addr(page);
#else
	*dma = dma_map_page(rx_ring->dev, page, 0, ENA_PAGE_SIZE,
			    DMA_BIDIRECTIONAL);
	if (unlikely(dma_mapping_error(rx_ring->dev, *dma))) {
		ena_increase_stat(&rx_ring->rx_stats.dma_mapping_err, 1,
				  &rx_ring->syncp);
		__free_page(page);
		return ERR_PTR(-EIO);
	}
#endif /* ENA_PAGE_POOL_SUPPORT */

	return page;
}

static int ena_alloc_rx_buffer(struct ena_ring *rx_ring,
			       struct ena_rx_buffer *rx_info)
{
	int headroom = rx_ring->rx_headroom;
	struct ena_com_buf *ena_buf;
	struct page *page;
	dma_addr_t dma;
	int tailroom;

	/* restore page offset value in case it has been changed by device */
	rx_info->buf_offset = headroom;

	/* if previous allocated page is not used */
	if (unlikely(rx_info->page))
		return 0;
#ifdef ENA_AF_XDP_SUPPORT

	if (unlikely(ENA_IS_XSK_RING(rx_ring))) {
		struct xdp_buff *xdp;

		xdp = xsk_buff_alloc(rx_ring->xsk_pool);
		if (!xdp)
			return -ENOMEM;

		ena_buf = &rx_info->ena_buf;
		/* returned dma contains XDP_PACKET_HEADROOM and pool's headroom */
		ena_buf->paddr = xsk_buff_xdp_get_dma(xdp);
		ena_buf->len = xsk_pool_get_rx_frame_size(rx_ring->xsk_pool);

		rx_info->xdp = xdp;

		return 0;
	}
#endif /* ENA_AF_XDP_SUPPORT */

	/* We handle DMA here */
#ifdef ENA_LPC_SUPPORT
	page = ena_lpc_get_page(rx_ring, &dma, &rx_info->is_lpc_page);
#else
	page = ena_alloc_map_page(rx_ring, &dma);
#endif /* ENA_LPC_SUPPORT */
	if (IS_ERR(page))
		return PTR_ERR(page);

	netif_dbg(rx_ring->adapter, rx_status, rx_ring->netdev,
		  "Allocate page %p, rx_info %p\n", page, rx_info);

	tailroom = SKB_DATA_ALIGN(sizeof(struct skb_shared_info));

#ifdef ENA_PAGE_POOL_SUPPORT
	if (!ena_xdp_present_ring(rx_ring)) {
		page_pool_fragment_page(page, ENA_PAGECOUNT_MAX_BIAS);
		rx_info->pagecnt_bias = ENA_PAGECOUNT_MAX_BIAS - 1;
	} else {
		/* For XDP, DRB is not used so we don't frag the page */
		rx_info->pagecnt_bias = 1;
	}

#endif /* ENA_PAGE_POOL_SUPPORT */
	rx_info->page = page;
	rx_info->dma_addr = dma;
	rx_info->page_offset = 0;
	ena_buf = &rx_info->ena_buf;
	ena_buf->paddr = dma + headroom;
	ena_buf->len = ENA_PAGE_SIZE - headroom - tailroom;

	return 0;
}

void ena_unmap_rx_buff_attrs(struct ena_ring *rx_ring,
			     struct ena_rx_buffer *rx_info,
			     unsigned long attrs)
{
#ifdef ENA_LPC_SUPPORT
	/* LPC pages are unmapped at cache destruction */
	if (rx_info->is_lpc_page)
		return;

#endif /* ENA_LPC_SUPPORT */
	ena_dma_unmap_page_attrs(rx_ring->dev, rx_info->dma_addr, ENA_PAGE_SIZE,
				 DMA_BIDIRECTIONAL, attrs);
}

static void ena_free_rx_page(struct ena_ring *rx_ring,
#ifdef ENA_PAGE_POOL_SUPPORT
			     bool allow_direct,
#endif /* ENA_PAGE_POOL_SUPPORT */
			     struct ena_rx_buffer *rx_info)
{
	struct page *page = rx_info->page;

	if (unlikely(!page)) {
		netif_warn(rx_ring->adapter, rx_err, rx_ring->netdev,
			   "Trying to free unallocated buffer\n");
		return;
	}

#ifdef ENA_PAGE_POOL_SUPPORT
	page_pool_unref_page(page, rx_info->pagecnt_bias);
	page_pool_put_full_page(rx_ring->page_pool, page, allow_direct);
#else
	/* The page pool mechanism unmaps page when the page is freed from
	 * the pool.
	 */
	ena_unmap_rx_buff_attrs(rx_ring, rx_info, 0);

	__free_page(page);
#endif /* ENA_PAGE_POOL_SUPPORT */
	rx_info->page = NULL;
}

#ifdef ENA_AF_XDP_SUPPORT
int ena_refill_rx_bufs(struct ena_ring *rx_ring, u32 num)
#else
static int ena_refill_rx_bufs(struct ena_ring *rx_ring, u32 num)
#endif /* ENA_AF_XDP_SUPPORT */
{
	u16 next_to_use, req_id;
	int rc;
	u32 i;

	next_to_use = rx_ring->next_to_use;
#ifdef ENA_PAGE_POOL_SUPPORT
	if (rx_ring->page_pool)
		page_pool_nid_changed(rx_ring->page_pool, numa_mem_id());

#endif /* ENA_PAGE_POOL_SUPPORT */
	for (i = 0; i < num; i++) {
		struct ena_rx_buffer *rx_info;

		req_id = rx_ring->free_ids[next_to_use];

		rx_info = &rx_ring->rx_buffer_info[req_id];

		rc = ena_alloc_rx_buffer(rx_ring, rx_info);
		if (unlikely(rc < 0)) {
#ifdef ENA_AF_XDP_SUPPORT
			if (ENA_IS_XSK_RING(rx_ring))
				break;

#endif /* ENA_AF_XDP_SUPPORT */
			netif_warn(rx_ring->adapter, rx_err, rx_ring->netdev,
				   "Failed to allocate buffer for rx queue %d\n",
				   rx_ring->qid);
			break;
		}
		rc = ena_com_add_single_rx_desc(rx_ring->ena_com_io_sq,
						&rx_info->ena_buf,
						req_id);
		if (unlikely(rc)) {
			netif_warn(rx_ring->adapter, rx_status, rx_ring->netdev,
				   "Failed to add buffer for rx queue %d\n",
				   rx_ring->qid);
			break;
		}
		next_to_use = ENA_RX_RING_IDX_NEXT(next_to_use,
						   rx_ring->ring_size);
	}

	if (unlikely(i < num)) {
		ena_increase_stat(&rx_ring->rx_stats.refil_partial, 1,
				  &rx_ring->syncp);
#ifdef ENA_AF_XDP_SUPPORT
		if (ENA_IS_XSK_RING(rx_ring))
			goto ring_doorbell;

#endif /* ENA_AF_XDP_SUPPORT */
		netif_warn(rx_ring->adapter, rx_err, rx_ring->netdev,
			   "Refilled rx qid %d with only %d buffers (from %d)\n",
			   rx_ring->qid, i, num);
	}

#ifdef ENA_AF_XDP_SUPPORT
ring_doorbell:
#endif /* ENA_AF_XDP_SUPPORT */
	/* ena_com_write_rx_sq_doorbell issues a wmb() */
	if (likely(i))
		ena_com_write_rx_sq_doorbell(rx_ring->ena_com_io_sq);

	rx_ring->next_to_use = next_to_use;

	return i;
}

static void ena_free_rx_bufs(struct ena_adapter *adapter,
			     u32 qid)
{
	struct ena_ring *rx_ring = &adapter->rx_ring[qid];
	u32 i;

#ifdef ENA_AF_XDP_SUPPORT
	if (ENA_IS_XSK_RING(rx_ring)) {
		ena_xdp_free_rx_bufs_zc(rx_ring);
		return;
	}

#endif /* ENA_AF_XDP_SUPPORT */
	for (i = 0; i < rx_ring->ring_size; i++) {
		struct ena_rx_buffer *rx_info = &rx_ring->rx_buffer_info[i];

		if (rx_info->page)
#ifdef ENA_PAGE_POOL_SUPPORT
			ena_free_rx_page(rx_ring, false, rx_info);
#else
			ena_free_rx_page(rx_ring, rx_info);
#endif /* ENA_PAGE_POOL_SUPPORT */
	}
}

/* ena_refill_all_rx_bufs - allocate all queues Rx buffers
 * @adapter: board private structure
 */
static void ena_refill_all_rx_bufs(struct ena_adapter *adapter)
{
	struct ena_ring *rx_ring;
	int i, rc, bufs_num;

	for (i = 0; i < adapter->num_io_queues; i++) {
		rx_ring = &adapter->rx_ring[i];
		bufs_num = rx_ring->ring_size - 1;
		rc = ena_refill_rx_bufs(rx_ring, bufs_num);

		if (unlikely(rc != bufs_num))
			netif_warn(rx_ring->adapter, rx_status, rx_ring->netdev,
				   "Refilling Queue %d failed. allocated %d buffers from: %d\n",
				   i, rc, bufs_num);
	}
}

static void ena_free_all_rx_bufs(struct ena_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_io_queues; i++)
		ena_free_rx_bufs(adapter, i);
}

void ena_unmap_tx_buff(struct ena_ring *tx_ring,
		       struct ena_tx_buffer *tx_info)
{
	struct ena_com_buf *ena_buf;
	u32 cnt;
	int i;

	ena_buf = tx_info->bufs;
	cnt = tx_info->num_of_bufs;

	if (unlikely(!cnt))
		return;

	if (tx_info->map_linear_data) {
		dma_unmap_single(tx_ring->dev,
				 dma_unmap_addr(ena_buf, paddr),
				 dma_unmap_len(ena_buf, len),
				 DMA_TO_DEVICE);
		ena_buf++;
		cnt--;
	}

	/* unmap remaining mapped pages */
	for (i = 0; i < cnt; i++) {
		dma_unmap_page(tx_ring->dev, dma_unmap_addr(ena_buf, paddr),
			       dma_unmap_len(ena_buf, len), DMA_TO_DEVICE);
		ena_buf++;
	}
}

/* ena_free_tx_bufs - Free Tx Buffers per Queue
 * @tx_ring: TX ring for which buffers be freed
 */
static void ena_free_tx_bufs(struct ena_ring *tx_ring)
{
	unsigned long longest_jiffies_since_submitted = 0;
	u32 i, uncompleted_pkts = 0;
#ifdef ENA_AF_XDP_SUPPORT
	int xsk_frames = 0;
	bool is_xsk_ring;

	is_xsk_ring = ENA_IS_XSK_RING(tx_ring);
#endif /* ENA_AF_XDP_SUPPORT */

	for (i = 0; i < tx_ring->ring_size; i++) {
		struct ena_tx_buffer *tx_info = &tx_ring->tx_buffer_info[i];
		unsigned long jiffies_since_submitted;

		if (!tx_info->total_tx_size)
			continue;

		jiffies_since_submitted = jiffies - tx_info->tx_sent_jiffies;
		if (jiffies_since_submitted > longest_jiffies_since_submitted)
			longest_jiffies_since_submitted = jiffies_since_submitted;

		netif_dbg(tx_ring->adapter, ifdown, tx_ring->netdev,
			 "Free uncompleted tx pkt qid %d, idx 0x%x, %u msecs since submission\n",
			 tx_ring->qid, i, jiffies_to_msecs(jiffies_since_submitted));

		uncompleted_pkts++;

		if (tx_info->skb) {
#ifdef ENA_SUPPORT_BUILD_AND_CONSUME_SKB
			napi_consume_skb(tx_info->skb, 0);
#else
			dev_kfree_skb_any(tx_info->skb);
#endif /* ENA_SUPPORT_BUILD_AND_CONSUME_SKB */
			ena_unmap_tx_buff(tx_ring, tx_info);
#ifdef ENA_XDP_SUPPORT
		} else if (tx_info->xdpf) {
			xdp_return_frame(tx_info->xdpf);
			ena_unmap_tx_buff(tx_ring, tx_info);
#endif /* ENA_XDP_SUPPORT*/
#ifdef ENA_AF_XDP_SUPPORT
		} else if (is_xsk_ring) {
			xsk_frames++;
#endif /* ENA_AF_XDP_SUPPORT */
		}
	}

	netdev_tx_reset_queue(netdev_get_tx_queue(tx_ring->netdev,
						  tx_ring->qid));

#ifdef ENA_AF_XDP_SUPPORT
	if (xsk_frames)
		xsk_tx_completed(tx_ring->xsk_pool, xsk_frames);

#endif /* ENA_AF_XDP_SUPPORT */
	if (uncompleted_pkts)
		netif_info(tx_ring->adapter, ifdown, tx_ring->netdev,
			   "Freed %u uncompleted tx pkts, qid %d, longest msecs since submission %u\n",
			   uncompleted_pkts,
			   tx_ring->qid,
			   jiffies_to_msecs(longest_jiffies_since_submitted));
}

static void ena_free_all_tx_bufs(struct ena_adapter *adapter)
{
	struct ena_ring *tx_ring;
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		tx_ring = &adapter->tx_ring[i];
		ena_free_tx_bufs(tx_ring);
	}
}

static void ena_destroy_all_tx_queues(struct ena_adapter *adapter)
{
	u16 ena_qid;
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		ena_qid = ENA_IO_TXQ_IDX(i);
		ena_com_destroy_io_queue(adapter->ena_dev, ena_qid);
	}
}

static void ena_destroy_all_rx_queues(struct ena_adapter *adapter)
{
	u16 ena_qid;
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		ena_qid = ENA_IO_RXQ_IDX(i);
		cancel_work_sync(&adapter->ena_napi[i].dim.work);
		ena_xdp_unregister_rxq_info(&adapter->rx_ring[i]);
		ena_com_destroy_io_queue(adapter->ena_dev, ena_qid);
	}
}

static void ena_destroy_all_io_queues(struct ena_adapter *adapter)
{
	ena_destroy_all_tx_queues(adapter);
	ena_destroy_all_rx_queues(adapter);
}

void ena_get_and_dump_head_rx_cdesc(struct ena_com_io_cq *io_cq)
{
	struct ena_eth_io_rx_cdesc_ext *cdesc;

	cdesc = ena_com_get_next_rx_cdesc(io_cq);
	ena_com_dump_single_rx_cdesc(io_cq, cdesc);
}

void ena_get_and_dump_head_tx_cdesc(struct ena_com_io_cq *io_cq)
{
	struct ena_eth_io_tx_cdesc_ext *cdesc;
	u16 target_cdesc_idx;

	target_cdesc_idx = io_cq->head & (io_cq->q_depth - 1);
	cdesc = ena_com_tx_cdesc_idx_to_ptr(io_cq, target_cdesc_idx);
	ena_com_dump_single_tx_cdesc(io_cq, cdesc);
}

int handle_invalid_req_id(struct ena_ring *ring, u16 req_id,
			  struct ena_tx_buffer *tx_info)
{
	struct ena_adapter *adapter = ring->adapter;
	char *queue_type = "regular";

#ifdef ENA_AF_XDP_SUPPORT
	if (ENA_IS_XSK_RING(ring))
		queue_type = "ZC queue";

#endif
	if (tx_info)
		netif_err(adapter,
			  tx_err,
			  ring->netdev,
			  "req id %u doesn't correspond to a packet. qid %u queue type: %s",
			  req_id, ring->qid, queue_type);
	else
		netif_err(adapter,
			  tx_err,
			  ring->netdev,
			  "Invalid req_id %u in qid %u, queue type: %s\n",
			  req_id, ring->qid, queue_type);

	ena_get_and_dump_head_tx_cdesc(ring->ena_com_io_cq);
	ena_increase_stat(&ring->tx_stats.bad_req_id, 1, &ring->syncp);
	ena_reset_device_record_qid(adapter, ENA_REGS_RESET_INV_TX_REQ_ID,
				    ring->qid);

	return -EFAULT;
}

int validate_tx_req_id(struct ena_ring *tx_ring, u16 req_id)
{
	struct ena_tx_buffer *tx_info;

	tx_info = &tx_ring->tx_buffer_info[req_id];
	if (likely(tx_info->total_tx_size))
		return 0;

	return handle_invalid_req_id(tx_ring, req_id, tx_info);
}

static int ena_clean_tx_irq(struct ena_ring *tx_ring, u32 budget)
{
	struct skb_shared_hwtstamps tx_hw_timestamp = {};
	int rc, tx_pkts = 0, missed_tx = 0;
	u32 total_done = 0, tx_bytes = 0;
	u16 req_id, next_to_clean;
	struct netdev_queue *txq;
	u64 hw_timestamp = 0;
	bool above_thresh;

	next_to_clean = tx_ring->next_to_clean;
	txq = netdev_get_tx_queue(tx_ring->netdev, tx_ring->qid);

	while (tx_pkts < budget) {
		struct ena_tx_buffer *tx_info;
		struct sk_buff *skb;

		rc = ena_com_tx_comp_metadata_get(tx_ring->ena_com_io_cq,
						  &req_id,
						  &hw_timestamp);
		if (rc) {
			handle_tx_comp_poll_error(tx_ring, req_id, rc);
			break;
		}

		/* validate that the request id points to a valid skb/xdp_frame */
		rc = validate_tx_req_id(tx_ring, req_id);
		if (unlikely(rc))
			break;

		tx_info = &tx_ring->tx_buffer_info[req_id];
		skb = tx_info->skb;

		if (skb) {
			netif_dbg(tx_ring->adapter, tx_done, tx_ring->netdev,
				  "tx_poll: q %d skb %p completed\n",
				  tx_ring->qid, skb);
			/* prefetch skb_end_pointer() to speedup skb_shinfo(skb) */
			prefetch(&skb->end);
			tx_info->skb = NULL;
			if (unlikely(skb_shinfo(skb)->tx_flags & SKBTX_IN_PROGRESS)) {
				tx_hw_timestamp.hwtstamp = ns_to_ktime(hw_timestamp);
				skb_tstamp_tx(skb, &tx_hw_timestamp);
			}

#ifdef ENA_SUPPORT_BUILD_AND_CONSUME_SKB
			napi_consume_skb(skb, budget);
#else
			dev_kfree_skb(skb);
#endif /* ENA_SUPPORT_BUILD_AND_CONSUME_SKB */
#ifdef ENA_XDP_SUPPORT
		} else {
			struct xdp_frame *xdpf;

			xdpf = tx_info->xdpf;
			netif_dbg(tx_ring->adapter, tx_done, tx_ring->netdev,
				  "tx_poll: q %d xdpf %p completed\n",
				  tx_ring->qid, xdpf);
			tx_info->xdpf = NULL;
			xdp_return_frame(xdpf);
#endif /* ENA_XDP_SUPPORT */
		}

		ena_unmap_tx_buff(tx_ring, tx_info);
		/* The pending_timedout_pkts counter is incremented for each
		 * timed out packet. Therefore in tx cleanup routine we need to
		 * count those timed out pkts, to maintain accurate statistics
		 * of currently pending timed out packets.
		 */
		if (unlikely(tx_info->timed_out))
			missed_tx++;

		tx_info->tx_sent_jiffies = 0;

		tx_bytes += tx_info->total_tx_size;
		tx_info->total_tx_size = 0;

		tx_pkts++;
		total_done += tx_info->tx_descs;

		tx_ring->free_ids[next_to_clean] = req_id;
		next_to_clean = ENA_TX_RING_IDX_NEXT(next_to_clean,
						     tx_ring->ring_size);
	}

	atomic64_sub(missed_tx, &tx_ring->tx_stats.pending_timedout_pkts);
	tx_ring->next_to_clean = next_to_clean;
	ena_com_comp_ack(tx_ring->ena_com_io_sq, total_done);

	if (tx_ring->enable_bql)
		netdev_tx_completed_queue(txq, tx_pkts, tx_bytes);

	netif_dbg(tx_ring->adapter, tx_done, tx_ring->netdev,
		  "tx_poll: q %d done. total pkts: %d\n",
		  tx_ring->qid, tx_pkts);

	/* need to make the rings circular update visible to
	 * ena_start_xmit() before checking for netif_queue_stopped().
	 */
	smp_mb();

	above_thresh = ena_com_sq_have_enough_space(tx_ring->ena_com_io_sq,
						    ENA_TX_WAKEUP_THRESH);
	if (unlikely(netif_tx_queue_stopped(txq) && above_thresh)) {
		__netif_tx_lock(txq, smp_processor_id());
		above_thresh =
			ena_com_sq_have_enough_space(tx_ring->ena_com_io_sq,
						     ENA_TX_WAKEUP_THRESH);
		if (netif_tx_queue_stopped(txq) && above_thresh &&
		    test_bit(ENA_FLAG_DEV_UP, &tx_ring->adapter->flags)) {
			netif_tx_wake_queue(txq);
			ena_increase_stat(&tx_ring->tx_stats.queue_wakeup, 1,
					  &tx_ring->syncp);
		}
		__netif_tx_unlock(txq);
	}

	return tx_pkts;
}

struct sk_buff *ena_alloc_skb(struct ena_ring *rx_ring, void *first_frag, u16 len)
{
	struct sk_buff *skb;

	if (!first_frag)
		skb = napi_alloc_skb(rx_ring->napi, len);
	else
#ifdef ENA_SUPPORT_BUILD_AND_CONSUME_SKB
		skb = napi_build_skb(first_frag, len);
#else
		skb = build_skb(first_frag, len);
#endif /* ENA_SUPPORT_BUILD_AND_CONSUME_SKB */

	if (unlikely(!skb)) {
		ena_increase_stat(&rx_ring->rx_stats.skb_alloc_fail, 1,
				  &rx_ring->syncp);

		netif_dbg(rx_ring->adapter, rx_err, rx_ring->netdev,
			  "Failed to allocate skb. first_frag %s\n",
			  first_frag ? "provided" : "not provided");
	}

	return skb;
}

static bool ena_try_rx_buf_page_reuse(struct ena_rx_buffer *rx_info, u16 buf_len,
				      u16 len, int pkt_offset)
{
	struct ena_com_buf *ena_buf = &rx_info->ena_buf;

	/* Don't reuse a page allocated from the emergency (pfmemalloc)
	 * reserves. The stack drops skbs built on such pages for regular
	 * sockets, so keeping the page in the ring would drop every packet
	 * placed in it, even after the memory pressure is gone.
	 */
	if (unlikely(page_is_pfmemalloc(rx_info->page)))
		return false;

	/* More than ENA_MIN_RX_BUF_SIZE left in the reused buffer
	 * for data + headroom + tailroom.
	 */
	if (SKB_DATA_ALIGN(len + pkt_offset) + ENA_MIN_RX_BUF_SIZE <= ena_buf->len) {
#ifdef ENA_PAGE_POOL_SUPPORT
		rx_info->pagecnt_bias--;
#else
		page_ref_inc(rx_info->page);
#endif /* ENA_PAGE_POOL_SUPPORT */
		rx_info->page_offset += buf_len;
		ena_buf->paddr += buf_len;
		ena_buf->len -= buf_len;
		return true;
	}

	return false;
}

static void ena_restore_rx_buf_state(struct ena_rx_buffer *rx_info, u16 buf_len)
{
#ifdef ENA_PAGE_POOL_SUPPORT
	rx_info->pagecnt_bias++;
#else
	page_ref_dec(rx_info->page);
#endif /* ENA_PAGE_POOL_SUPPORT */
	rx_info->page_offset -= buf_len;
	rx_info->ena_buf.paddr -= buf_len;
	rx_info->ena_buf.len += buf_len;
}

#ifdef ENA_XDP_MB_SUPPORT
static void ena_xdp_add_rx_frag(struct skb_shared_info *sh_info,
				struct xdp_buff *xdp,
				struct page *page,
				u32 buf_offset,
				int len)
{
	skb_frag_t *frag = &sh_info->frags[sh_info->nr_frags];

	skb_frag_fill_page_desc(frag, page, buf_offset, len);

	if (page_is_pfmemalloc(page))
		xdp_buff_set_frag_pfmemalloc(xdp);

	sh_info->nr_frags++;
	sh_info->xdp_frags_size += len;
}

#endif /* ENA_XDP_MB_SUPPORT */
void ena_fill_rx_frags(struct ena_ring *rx_ring,
		       u32 descs,
		       struct ena_com_rx_buf_info *ena_bufs,
		       struct skb_shared_info *sh_info,
#ifdef ENA_XDP_MB_SUPPORT
		       struct xdp_buff *xdp,
#endif /* ENA_XDP_MB_SUPPORT */
		       struct sk_buff *skb)
{
	int tailroom = SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	int buf_offset, pkt_offset, len;
	struct ena_rx_buffer *rx_info;
	dma_addr_t pre_reuse_paddr;
	struct page *rx_info_page;
	u16 req_id, buf;

	for (buf = 1; buf < descs; ++buf) {
		len = ena_bufs[buf].len;
		req_id = ena_bufs[buf].req_id;

		rx_info = &rx_ring->rx_buffer_info[req_id];

		/* rx_info->buf_offset includes rx_ring->rx_headroom */
		buf_offset = rx_info->buf_offset;
		pkt_offset = buf_offset - rx_ring->rx_headroom;

		pre_reuse_paddr = dma_unmap_addr(&rx_info->ena_buf, paddr);

		dma_sync_single_for_cpu(rx_ring->dev,
					pre_reuse_paddr + pkt_offset,
					len,
					DMA_FROM_DEVICE);

		rx_info_page = rx_info->page;

		if (skb) {
			u16 buf_len = SKB_DATA_ALIGN(len + buf_offset + tailroom);
			int page_offset = rx_info->page_offset;
			bool reuse_rx_buf_page;

			reuse_rx_buf_page = ena_try_rx_buf_page_reuse(rx_info,
								      buf_len,
								      len,
								      pkt_offset);
			if (!reuse_rx_buf_page) {
				/* Make sure buf_len represents the actual size used
				 * by the buffer as expected from skb->truesize
				 */
				buf_len = ENA_PAGE_SIZE - page_offset;
#ifdef ENA_PAGE_POOL_SUPPORT
				page_pool_unref_page(rx_info->page,
						     rx_info->pagecnt_bias);
#else
				/* The page pool mechanism unmaps page
				 * when the page is freed from the pool.
				 */
				ena_unmap_rx_buff_attrs(rx_ring,
							rx_info,
							ENA_DMA_ATTR_SKIP_CPU_SYNC);
#endif /* ENA_PAGE_POOL_SUPPORT */
				rx_info->page = NULL;
			}

			skb_add_rx_frag(skb, skb_shinfo(skb)->nr_frags, rx_info_page,
					page_offset + buf_offset, len, buf_len);

			netif_dbg(rx_ring->adapter, rx_status, rx_ring->netdev,
				  "RX skb updated. len %d. data_len %d\n",
				  skb->len, skb->data_len);
#ifdef ENA_XDP_MB_SUPPORT
		} else {
			ena_xdp_add_rx_frag(sh_info, xdp, rx_info_page, buf_offset, len);

			netif_dbg(rx_ring->adapter, rx_status, rx_ring->netdev,
				  "RX xdp updated. linear len %ld. frags len %d\n",
				  xdp->data_end - xdp->data,
				  xdp_get_shared_info_from_buff(xdp)->xdp_frags_size);
#endif /* ENA_XDP_MB_SUPPORT */
		}
	}
}

struct sk_buff *ena_rx_skb_copybreak(struct ena_ring *rx_ring,
				     struct ena_rx_buffer *rx_info,
				     u16 len, u8 meta_len, int pkt_offset,
				     void *buf_data_addr)
{
	u16 len_with_meta = len + meta_len;
	struct sk_buff *skb;

	skb = ena_alloc_skb(rx_ring, NULL, len_with_meta);
	if (unlikely(!skb))
		return NULL;

	skb_copy_to_linear_data(skb, buf_data_addr - meta_len, len_with_meta);
	dma_sync_single_for_device(rx_ring->dev,
				   dma_unmap_addr(&rx_info->ena_buf, paddr) + pkt_offset,
				   len, DMA_FROM_DEVICE);

	skb_put(skb, len_with_meta);

	if (meta_len) {
		skb_metadata_set(skb, meta_len);
		__skb_pull(skb, meta_len);
	}

	netif_dbg(rx_ring->adapter, rx_status, rx_ring->netdev,
		  "RX allocated small packet. len %d.\n", skb->len);
#ifdef ENA_BUSY_POLL_SUPPORT
	skb_mark_napi_id(skb, rx_ring->napi);
#endif

	if (!dev_page_is_reusable(rx_info->page))
#ifdef ENA_PAGE_POOL_SUPPORT
		ena_free_rx_page(rx_ring, true, rx_info);
#else
		ena_free_rx_page(rx_ring, rx_info);
#endif /* ENA_PAGE_POOL_SUPPORT */

	return skb;
}

static struct sk_buff *ena_rx_skb(struct ena_ring *rx_ring, u32 descs)
{
	int tailroom = SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	struct ena_com_rx_buf_info *ena_bufs = rx_ring->ena_bufs;
	int page_offset, pkt_offset, buf_offset;
	u16 buf_len, len, req_id, buf = 0;
	struct ena_rx_buffer *rx_info;
	struct ena_adapter *adapter;
	bool reuse_rx_buf_page;
	struct sk_buff *skb;
	void *buf_addr;

	len = ena_bufs[buf].len;
	req_id = ena_bufs[buf].req_id;

	rx_info = &rx_ring->rx_buffer_info[req_id];

	if (unlikely(!rx_info->page)) {
		adapter = rx_ring->adapter;
		netif_err(adapter, rx_err, rx_ring->netdev,
			  "SKB: Page is NULL. qid %u req_id %u\n",
			  rx_ring->qid, req_id);
		ena_increase_stat(&rx_ring->rx_stats.bad_req_id, 1, &rx_ring->syncp);
		ena_reset_device_record_qid(adapter, ENA_REGS_RESET_INV_RX_REQ_ID,
					    rx_ring->qid);
		return NULL;
	}

	netif_dbg(rx_ring->adapter, rx_status, rx_ring->netdev,
		  "rx_info %p page %p\n",
		  rx_info, rx_info->page);

	buf_offset = rx_info->buf_offset;
	pkt_offset = buf_offset - rx_ring->rx_headroom;
	page_offset = rx_info->page_offset;
	buf_addr = page_address(rx_info->page) + page_offset;

	if ((len <= rx_ring->rx_copybreak) && likely(descs == 1))
		return ena_rx_skb_copybreak(rx_ring, rx_info, len, 0, pkt_offset,
					    buf_addr + buf_offset);

	buf_len = SKB_DATA_ALIGN(len + buf_offset + tailroom);

	reuse_rx_buf_page = ena_try_rx_buf_page_reuse(rx_info, buf_len, len, pkt_offset);

	if (!reuse_rx_buf_page) {
		/* Make sure buf_len represents the actual size used
		 * by the buffer as expected from skb->truesize
		 */
		buf_len = ENA_PAGE_SIZE - page_offset;
	}

	skb = ena_alloc_skb(rx_ring, buf_addr, buf_len);
	if (unlikely(!skb)) {
		if (reuse_rx_buf_page)
			/* Restore the values from before the changes in
			 * ena_try_rx_buf_page_reuse()
			 */
			ena_restore_rx_buf_state(rx_info, buf_len);
		return NULL;
	}

	/* Populate skb's linear part */
	skb_reserve(skb, buf_offset);
	skb_put(skb, len);

	netif_dbg(rx_ring->adapter, rx_status, rx_ring->netdev,
		  "RX skb created. len %d.\n",
		  skb->len);

	if (!reuse_rx_buf_page) {
#ifdef ENA_PAGE_POOL_SUPPORT
		page_pool_unref_page(rx_info->page, rx_info->pagecnt_bias);
#else
		/* The page pool mechanism unmaps page when the page is freed
		 * from the pool.
		 */
		ena_unmap_rx_buff_attrs(rx_ring, rx_info, ENA_DMA_ATTR_SKIP_CPU_SYNC);
#endif /* ENA_PAGE_POOL_SUPPORT */
		rx_info->page = NULL;
	}

	ena_fill_rx_frags(rx_ring, descs, ena_bufs, skb_shinfo(skb),
#ifdef ENA_XDP_MB_SUPPORT
			  NULL, skb);
#else
			  skb);
#endif /* ENA_XDP_MB_SUPPORT */

#ifdef ENA_BUSY_POLL_SUPPORT
	skb_mark_napi_id(skb, rx_ring->napi);

#endif
#ifdef ENA_PAGE_POOL_SUPPORT
	skb_mark_for_recycle(skb);

#endif /* ENA_PAGE_POOL_SUPPORT */
	return skb;
}

/* ena_rx_checksum - indicate in skb if hw indicated a good cksum
 * @adapter: structure containing adapter specific data
 * @ena_rx_ctx: received packet context/metadata
 * @skb: skb currently being received and modified
 */
#ifdef ENA_AF_XDP_SUPPORT
void ena_rx_checksum(struct ena_ring *rx_ring,
		     struct ena_com_rx_ctx *ena_rx_ctx,
		     struct sk_buff *skb)
#else
static void ena_rx_checksum(struct ena_ring *rx_ring,
			    struct ena_com_rx_ctx *ena_rx_ctx,
			    struct sk_buff *skb)
#endif /* ENA_AF_XDP_SUPPORT */
{
	/* Rx csum disabled */
	if (unlikely(!(rx_ring->netdev->features & NETIF_F_RXCSUM))) {
		skb->ip_summed = CHECKSUM_NONE;
		return;
	}

	/* For fragmented packets the checksum isn't valid */
	if (ena_rx_ctx->frag) {
		skb->ip_summed = CHECKSUM_NONE;
		return;
	}

	/* if IP and error */
	if (unlikely((ena_rx_ctx->l3_proto == ENA_ETH_IO_L3_PROTO_IPV4) &&
		     (ena_rx_ctx->l3_csum_err))) {
		/* ipv4 checksum error */
		skb->ip_summed = CHECKSUM_NONE;
		ena_increase_stat(&rx_ring->rx_stats.csum_bad, 1,
				  &rx_ring->syncp);
		netif_dbg(rx_ring->adapter, rx_err, rx_ring->netdev,
			  "RX IPv4 header checksum error\n");
		return;
	}

	/* if TCP/UDP */
	if (likely((ena_rx_ctx->l4_proto == ENA_ETH_IO_L4_PROTO_TCP) ||
		   (ena_rx_ctx->l4_proto == ENA_ETH_IO_L4_PROTO_UDP))) {
		if (unlikely(ena_rx_ctx->l4_csum_err)) {
			/* TCP/UDP checksum error */
			ena_increase_stat(&rx_ring->rx_stats.csum_bad, 1,
					  &rx_ring->syncp);
			netif_dbg(rx_ring->adapter, rx_err, rx_ring->netdev,
				  "RX L4 checksum error\n");
			skb->ip_summed = CHECKSUM_NONE;
			return;
		}

		if (likely(ena_rx_ctx->l4_csum_checked)) {
			skb->ip_summed = CHECKSUM_UNNECESSARY;
			ena_increase_stat(&rx_ring->rx_stats.csum_good, 1,
					  &rx_ring->syncp);
		} else {
			ena_increase_stat(&rx_ring->rx_stats.csum_unchecked, 1,
					  &rx_ring->syncp);
			skb->ip_summed = CHECKSUM_NONE;
		}
	} else {
		skb->ip_summed = CHECKSUM_NONE;
		return;
	}

}

#ifdef ENA_AF_XDP_SUPPORT
void ena_set_rx_hash(struct ena_ring *rx_ring,
		     struct ena_com_rx_ctx *ena_rx_ctx,
		     struct sk_buff *skb)
#else
static void ena_set_rx_hash(struct ena_ring *rx_ring,
			    struct ena_com_rx_ctx *ena_rx_ctx,
			    struct sk_buff *skb)
#endif /* ENA_AF_XDP_SUPPORT */
{
	enum pkt_hash_types hash_type;

	if (ena_is_rx_hash_valid(ena_rx_ctx))
		hash_type = PKT_HASH_TYPE_L4;
	else
		hash_type = PKT_HASH_TYPE_NONE;

	skb_set_hash(skb, ena_rx_ctx->hash, hash_type);
}

/* ena_clean_rx_irq - Cleanup RX irq
 * @rx_ring: RX ring to clean
 * @napi: napi handler
 * @budget: how many packets driver is allowed to clean
 *
 * Returns the number of cleaned buffers.
 */
static int ena_clean_rx_irq(struct ena_ring *rx_ring, struct napi_struct *napi,
			    u32 budget)
{
	int refill_threshold, refill_required, rx_copybreak_pkt = 0;
	struct ena_adapter *adapter = rx_ring->adapter;
	u16 next_to_clean = rx_ring->next_to_clean;
	struct ena_com_rx_ctx ena_rx_ctx;
	struct ena_rx_buffer *rx_info;
	int i, rc = 0, total_len = 0;
#ifdef ENA_XDP_SUPPORT
	struct ena_xdp_buff ena_xdp;
#endif /* ENA_XDP_SUPPORT */
	u32 res_budget, work_done;
#ifdef ENA_XDP_SUPPORT
	struct bpf_prog *xdp_prog;
	struct xdp_buff *xdp;
#endif /* ENA_XDP_SUPPORT */
	struct sk_buff *skb;
#ifdef ENA_XDP_SUPPORT
	int xdp_flags = 0;
	int xdp_verdict;
#endif /* ENA_XDP_SUPPORT */
	u8 pkt_offset;

	netif_dbg(adapter, rx_status, rx_ring->netdev,
		  "%s qid %d\n", __func__, rx_ring->qid);
	res_budget = budget;
#ifdef ENA_XDP_SUPPORT
	xdp_prog = READ_ONCE(rx_ring->xdp_bpf_prog);
	ena_xdp.adapter = adapter;
	xdp = &ena_xdp.xdp_buff;
	xdp_init_buff(xdp, ENA_PAGE_SIZE, &rx_ring->xdp_rxq);
	ena_xdp_buff_fill(xdp, &ena_rx_ctx);
#endif /* ENA_XDP_SUPPORT */

	do {
#ifdef ENA_XDP_SUPPORT
		xdp_verdict = ENA_XDP_PASS;
		skb = NULL;
#endif /* ENA_XDP_SUPPORT */
		ena_rx_ctx.ena_bufs = rx_ring->ena_bufs;
		ena_rx_ctx.max_bufs = rx_ring->sgl_size;
		ena_rx_ctx.descs = 0;
		ena_rx_ctx.pkt_offset = 0;
		rc = ena_com_rx_pkt(rx_ring->ena_com_io_cq,
				    rx_ring->ena_com_io_sq,
				    &ena_rx_ctx);
		if (unlikely(rc))
			goto error;

		if (unlikely(ena_rx_ctx.descs == 0))
			break;

		for (i = 0; i < ena_rx_ctx.descs; i++) {
			int req_id = rx_ring->ena_bufs[i].req_id;

			rx_ring->free_ids[next_to_clean] = req_id;
			next_to_clean = ENA_RX_RING_IDX_NEXT(next_to_clean,
							     rx_ring->ring_size);
		}

		/* First descriptor might have an offset set by the device */
		rx_info = &rx_ring->rx_buffer_info[rx_ring->ena_bufs[0].req_id];
		pkt_offset = ena_rx_ctx.pkt_offset;
		rx_info->buf_offset += pkt_offset;

		netif_dbg(adapter, rx_status, rx_ring->netdev,
			  "rx_poll: q %d got packet from ena. descs #: %d l3 proto %d l4 proto %d hash: %x\n",
			  rx_ring->qid, ena_rx_ctx.descs, ena_rx_ctx.l3_proto,
			  ena_rx_ctx.l4_proto, ena_rx_ctx.hash);

		dma_sync_single_for_cpu(rx_ring->dev,
					dma_unmap_addr(&rx_info->ena_buf, paddr) + pkt_offset,
					rx_ring->ena_bufs[0].len,
					DMA_FROM_DEVICE);
#ifdef ENA_XDP_SUPPORT
		if (!!xdp_prog) {
			int xdp_len = 0;
			u8 nr_frags;

			xdp_verdict = ena_rx_xdp(rx_ring, xdp,
						 ena_rx_ctx.descs,
						 &xdp_len,
						 &nr_frags,
						 xdp_prog);

			if (xdp_verdict == ENA_XDP_PASS) {
				skb = ena_rx_skb_after_xdp_pass(rx_ring, rx_info,
								&ena_rx_ctx, xdp,
								nr_frags, xdp_len);
			} else {
				/* Packets were passed for transmission, unmap them
				 * from the RX side.
				 */
				if (xdp_verdict & (ENA_XDP_FORWARDED | ENA_XDP_DROP))
					ena_rx_release_packet_buffers(rx_ring, 0, nr_frags);

				total_len += xdp_len;
				xdp_flags |= xdp_verdict;
				res_budget--;
				continue;
			}
		} else {
			skb = ena_rx_skb(rx_ring, ena_rx_ctx.descs);
		}
#else
		skb = ena_rx_skb(rx_ring, ena_rx_ctx.descs);
#endif /* ENA_XDP_SUPPORT */

		if (unlikely(!skb))
			break;

		if ((skb->len <= rx_ring->rx_copybreak) &&
		    likely(ena_rx_ctx.descs == 1))
			rx_copybreak_pkt++;

		total_len += skb->len;

		skb->protocol = eth_type_trans(skb, rx_ring->netdev);

		ena_rx_checksum(rx_ring, &ena_rx_ctx, skb);

		ena_set_rx_hash(rx_ring, &ena_rx_ctx, skb);

		skb_record_rx_queue(skb, rx_ring->qid);

		if (unlikely(ena_hw_rx_timestamp_requested(adapter)))
			skb_hwtstamps(skb)->hwtstamp = ns_to_ktime(ena_rx_ctx.timestamp);

#ifdef ENA_BUSY_POLL_SUPPORT
		if (ena_bp_busy_polling(rx_ring))
			netif_receive_skb(skb);
		else
			napi_gro_receive(napi, skb);
#else
		napi_gro_receive(napi, skb);
#endif /* ENA_BUSY_POLL_SUPPORT */

		res_budget--;
	} while (likely(res_budget));

	work_done = budget - res_budget;
	rx_ring->per_napi_packets += work_done;
	u64_stats_update_begin(&rx_ring->syncp);
	rx_ring->rx_stats.bytes += total_len;
	rx_ring->rx_stats.cnt += work_done;
	rx_ring->rx_stats.rx_copybreak_pkt += rx_copybreak_pkt;
	u64_stats_update_end(&rx_ring->syncp);

	rx_ring->next_to_clean = next_to_clean;

	refill_required = ena_com_free_q_entries(rx_ring->ena_com_io_sq);
	refill_threshold =
		min_t(int, rx_ring->ring_size / ENA_RX_REFILL_THRESH_DIVIDER,
		      ENA_RX_REFILL_THRESH_PACKET);

	/* Optimization, try to batch new rx buffers */
	if (refill_required > refill_threshold)
		ena_refill_rx_bufs(rx_ring, refill_required);

#ifdef ENA_XDP_SUPPORT
	if (xdp_flags & ENA_XDP_REDIRECT)
		xdp_do_flush();
	if (xdp_flags & ENA_XDP_TX)
		ena_ring_tx_doorbell_locked(adapter, rx_ring->qid);
#endif

	return work_done;

error:
	work_done = budget - res_budget;
	u64_stats_update_begin(&rx_ring->syncp);
	rx_ring->rx_stats.bytes += total_len;
	rx_ring->rx_stats.cnt += work_done;
	rx_ring->rx_stats.rx_copybreak_pkt += rx_copybreak_pkt;
	u64_stats_update_end(&rx_ring->syncp);
#ifdef ENA_XDP_SUPPORT
	if (xdp_flags & ENA_XDP_REDIRECT)
		xdp_do_flush();
	if (xdp_flags & ENA_XDP_TX)
		ena_ring_tx_doorbell_locked(adapter, rx_ring->qid);

#endif
	if (rc == -ENOSPC) {
		ena_increase_stat(&rx_ring->rx_stats.bad_desc_num, 1, &rx_ring->syncp);
		ena_reset_device(adapter, ENA_REGS_RESET_TOO_MANY_RX_DESCS);
	} else if (rc == -EFAULT) {
		ena_get_and_dump_head_rx_cdesc(rx_ring->ena_com_io_cq);
		ena_reset_device_record_qid(adapter,
					    ENA_REGS_RESET_RX_DESCRIPTOR_MALFORMED,
					    rx_ring->qid);
	} else {
		ena_increase_stat(&rx_ring->rx_stats.bad_req_id, 1,
				  &rx_ring->syncp);
		ena_get_and_dump_head_rx_cdesc(rx_ring->ena_com_io_cq);
		ena_reset_device_record_qid(adapter,
					    ENA_REGS_RESET_INV_RX_REQ_ID,
					    rx_ring->qid);
	}
	return 0;
}

static void ena_dim_work(struct work_struct *w)
{
	struct dim *dim = container_of(w, struct dim, work);
	struct dim_cq_moder cur_moder =
		net_dim_get_rx_moderation(dim->mode, dim->profile_ix);
	struct ena_napi *ena_napi = container_of(dim, struct ena_napi, dim);

	WRITE_ONCE(ena_napi->rx_ring->interrupt_interval, cur_moder.usec);

	dim->state = DIM_START_MEASURE;
}

void ena_adjust_adaptive_rx_intr_moderation(struct ena_napi *ena_napi)
{
	struct ena_ring *rx_ring = ena_napi->rx_ring;
	struct dim_sample dim_sample;

	if (!rx_ring->per_napi_packets)
		return;

	rx_ring->non_empty_napi_events++;

	dim_update_sample(rx_ring->non_empty_napi_events,
			  rx_ring->rx_stats.cnt,
			  rx_ring->rx_stats.bytes,
			  &dim_sample);

#ifdef ENA_NET_DIM_SAMPLE_PARAM_BY_REF
	net_dim(&ena_napi->dim, &dim_sample);
#else
	net_dim(&ena_napi->dim, dim_sample);
#endif /* ENA_NET_DIM_SAMPLE_PARAM_BY_REF */

	rx_ring->per_napi_packets = 0;
}

void ena_unmask_interrupt(struct ena_ring *tx_ring,
			  struct ena_ring *rx_ring,
			  bool lost_interrupt)
{
	bool tx_interval_changed, rx_interval_changed;
	struct ena_eth_io_intr_reg intr_reg;
	bool no_moderation_update = true;
	u32 rx_interval, tx_interval;

	tx_interval = READ_ONCE(tx_ring->interrupt_interval);
	tx_interval_changed = READ_ONCE(tx_ring->prev_interrupt_interval) != tx_interval;
	if (tx_interval_changed) {
		WRITE_ONCE(tx_ring->prev_interrupt_interval, tx_interval);
		no_moderation_update = false;
	}

	rx_interval = READ_ONCE(rx_ring->interrupt_interval);
	rx_interval_changed = READ_ONCE(rx_ring->prev_interrupt_interval) != rx_interval;
	if (rx_interval_changed) {
		WRITE_ONCE(rx_ring->prev_interrupt_interval, rx_interval);
		no_moderation_update = false;
	}

	/* Update intr register: rx intr delay,
	 * tx intr delay and interrupt unmask
	 */
	ena_com_update_intr_reg(&intr_reg,
				rx_interval,
				tx_interval,
				true,
				no_moderation_update,
				lost_interrupt);

	ena_increase_stat(&tx_ring->tx_stats.unmask_interrupt, 1,
			  &tx_ring->syncp);

	/* It is a shared MSI-X.
	 * Tx and Rx CQ have pointer to it.
	 * So we use one of them to reach the intr reg
	 */
	ena_com_unmask_intr(tx_ring->ena_com_io_cq, &intr_reg);
}

void ena_update_ring_numa_node(struct ena_ring *rx_ring)
{
	int cpu = get_cpu();
	int numa_node;

	if (likely(rx_ring->cpu == cpu))
		goto out;

	rx_ring->cpu = cpu;

	numa_node = cpu_to_node(cpu);

	if (likely(rx_ring->numa_node == numa_node))
		goto out;

	put_cpu();

	if (numa_node != NUMA_NO_NODE) {
		ena_com_update_numa_node(rx_ring->ena_com_io_cq, numa_node);
		rx_ring->numa_node = numa_node;
	}

	return;
out:
	put_cpu();
}

static int ena_io_poll(struct napi_struct *napi, int budget)
{
	int tx_work_done, tx_budget, ret, rx_work_done = 0, napi_comp_call = 0;
	struct ena_napi *ena_napi = container_of(napi, struct ena_napi, napi);
	struct ena_ring *tx_ring, *rx_ring;
	bool aff_change;

	tx_ring = ena_napi->tx_ring;
	rx_ring = ena_napi->rx_ring;

	WRITE_ONCE(tx_ring->tx_stats.last_napi_jiffies, jiffies);

	tx_budget = tx_ring->ring_size / ENA_TX_POLL_BUDGET_DIVIDER;

	if (!test_bit(ENA_FLAG_DEV_UP, &tx_ring->adapter->flags) ||
	    test_bit(ENA_FLAG_TRIGGER_RESET, &tx_ring->adapter->flags)) {
		napi_complete_done(napi, 0);
		return 0;
	}

#ifdef ENA_BUSY_POLL_SUPPORT
	if (!ena_bp_lock_napi(rx_ring))
		return budget;

#endif /* ENA_BUSY_POLL_SUPPORT */
#ifdef ENA_HAVE_NAPI_STATE_BUSY_POLL
	if (napi->state & NAPIF_STATE_IN_BUSY_POLL)
		ena_increase_stat(&rx_ring->rx_stats.bp_invocations_cnt,
				  1, &rx_ring->syncp);

#endif /* ENA_HAVE_NAPI_STATE_BUSY_POLL */
	tx_work_done = ena_clean_tx_irq(tx_ring, tx_budget);
	/* On netpoll the budget is zero and the handler should only clean the
	 * tx completions.
	 */
	if (likely(budget))
		rx_work_done = ena_clean_rx_irq(rx_ring, napi, budget);

	aff_change = budget && !ena_napi_no_affinity_change(ena_napi);

	/* If the device is about to reset or down, avoid unmask
	 * the interrupt and return 0 so NAPI won't reschedule
	 */
	if (unlikely(!test_bit(ENA_FLAG_DEV_UP, &tx_ring->adapter->flags) ||
		     test_bit(ENA_FLAG_TRIGGER_RESET, &tx_ring->adapter->flags))) {
		napi_complete_done(napi, 0);
		ret = 0;

	/* NAPI must not be completed when budget is 0 */
	} else if (unlikely(!budget)) {
		ret = 0;

	/* Complete NAPI if all work is done, or if work is left but
	 * this CPU is not the CPU of the queue's interrupt.
	 */
	} else if (((budget > rx_work_done) && (tx_budget > tx_work_done)) ||
		   unlikely(aff_change)) {
		napi_comp_call = 1;

		/* The return value must be less than budget after completing.
		 * On budget, the NAPI core assumes NAPI is still scheduled and
		 * adds it back to this CPU's poll list.
		 */
		if (rx_work_done == budget)
			rx_work_done--;

		/* Update numa and unmask the interrupt only when schedule
		 * from the interrupt context (vs from sk_busy_loop)
		 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 10, 0)
		if (napi_complete_done(napi, rx_work_done) &&
		    READ_ONCE(ena_napi->interrupts_masked)) {
#else
		napi_complete_done(napi, rx_work_done);
		if (READ_ONCE(ena_napi->interrupts_masked)) {
#endif
			smp_rmb(); /* make sure interrupts_masked is read */
			WRITE_ONCE(ena_napi->interrupts_masked, false);
			/* We apply adaptive moderation on Rx path only.
			 * Tx uses static interrupt moderation.
			 */
			if (ena_com_get_adaptive_moderation_enabled(rx_ring->ena_dev))
				ena_adjust_adaptive_rx_intr_moderation(ena_napi);

			/* Don't update the NUMA node from a CPU that is not
			 * the CPU of the queue's interrupt
			 */
			if (likely(!aff_change))
				ena_update_ring_numa_node(rx_ring);
			ena_unmask_interrupt(tx_ring, rx_ring, false);
		}

		ret = rx_work_done;
	} else {
		ret = budget;
	}

	u64_stats_update_begin(&tx_ring->syncp);
	tx_ring->tx_stats.napi_comp += napi_comp_call;
	tx_ring->tx_stats.tx_poll++;
	u64_stats_update_end(&tx_ring->syncp);

#ifdef ENA_BUSY_POLL_SUPPORT
	ena_bp_unlock_napi(rx_ring);
#endif
	return ret;
}

static irqreturn_t ena_intr_msix_mgmnt(int irq, void *data)
{
	struct ena_adapter *adapter = (struct ena_adapter *)data;

	ena_com_admin_q_comp_intr_handler(adapter->ena_dev);

	/* Don't call the aenq handler before probe is done */
	if (likely(test_bit(ENA_FLAG_DEVICE_RUNNING, &adapter->flags)))
		ena_com_aenq_intr_handler(adapter->ena_dev, data);

	return IRQ_HANDLED;
}

/* ena_intr_msix_io - MSI-X Interrupt Handler for Tx/Rx
 * @irq: interrupt number
 * @data: pointer to a network interface private napi device structure
 */
static irqreturn_t ena_intr_msix_io(int irq, void *data)
{
	struct ena_napi *ena_napi = data;

	/* Used to check HW health */
	WRITE_ONCE(ena_napi->last_intr_jiffies, jiffies);

	WRITE_ONCE(ena_napi->interrupts_masked, true);
	smp_wmb(); /* write interrupts_masked before calling napi */

	napi_schedule_irqoff(&ena_napi->napi);

	return IRQ_HANDLED;
}

/* Reserve a single MSI-X vector for management (admin + aenq).
 * plus reserve one vector for each potential io queue.
 * the number of potential io queues is the minimum of what the device
 * supports and the number of vCPUs.
 */
static int ena_enable_msix(struct ena_adapter *adapter)
{
	int msix_vecs, irq_cnt;
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
	int i;
#endif

	if (test_bit(ENA_FLAG_MSIX_ENABLED, &adapter->flags)) {
		netif_err(adapter, probe, adapter->netdev,
			  "Error, MSI-X is already enabled\n");
		return -EPERM;
	}

	/* Reserved the max msix vectors we might need */
	msix_vecs = ENA_MAX_MSIX_VEC(adapter->max_num_io_queues);
	netif_dbg(adapter, probe, adapter->netdev,
		  "Trying to enable MSI-X, vectors %d\n", msix_vecs);

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
	adapter->msix_entries = vzalloc(msix_vecs * sizeof(struct msix_entry));

	if (!adapter->msix_entries)
		return -ENOMEM;

	for (i = 0; i < msix_vecs; i++)
		adapter->msix_entries[i].entry = i;

	irq_cnt = pci_enable_msix_range(adapter->pdev, adapter->msix_entries,
					ENA_MIN_MSIX_VEC, msix_vecs);
#else
	irq_cnt = pci_alloc_irq_vectors(adapter->pdev, ENA_MIN_MSIX_VEC,
					msix_vecs, PCI_IRQ_MSIX);
#endif

	if (irq_cnt < 0) {
		netif_err(adapter, probe, adapter->netdev,
			  "Failed to enable MSI-X. irq_cnt %d\n", irq_cnt);
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
		vfree(adapter->msix_entries);
		adapter->msix_entries = NULL;
#endif
		return -ENOSPC;
	}

	if (irq_cnt != msix_vecs) {
		netif_notice(adapter, probe, adapter->netdev,
			     "Enable only %d MSI-X (out of %d), reduce the number of queues\n",
			     irq_cnt, msix_vecs);
		adapter->num_io_queues = irq_cnt - ENA_ADMIN_MSIX_VEC;
	}

#ifndef ENA_NETIF_ENABLE_CPU_RMAP
	if (ena_init_rx_cpu_rmap(adapter))
#else
	if (netif_enable_cpu_rmap(adapter->netdev, adapter->num_io_queues))
#endif /* ENA_NETIF_ENABLE_CPU_RMAP */
		netif_warn(adapter, probe, adapter->netdev,
			   "Failed to map IRQs to CPUs\n");

	adapter->msix_vecs = irq_cnt;
	set_bit(ENA_FLAG_MSIX_ENABLED, &adapter->flags);

	return 0;
}

static void ena_setup_mgmnt_intr(struct ena_adapter *adapter)
{
	u32 cpu;

	snprintf(adapter->irq_tbl[ENA_MGMNT_IRQ_IDX].name,
		 ENA_IRQNAME_SIZE, "ena-mgmnt@pci:%s",
		 pci_name(adapter->pdev));
	adapter->irq_tbl[ENA_MGMNT_IRQ_IDX].handler =
		ena_intr_msix_mgmnt;
	adapter->irq_tbl[ENA_MGMNT_IRQ_IDX].data = adapter;
	adapter->irq_tbl[ENA_MGMNT_IRQ_IDX].vector =
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
		adapter->msix_entries[ENA_MGMNT_IRQ_IDX].vector;
#else
		pci_irq_vector(adapter->pdev, ENA_MGMNT_IRQ_IDX);
#endif
	cpu = cpumask_first(cpu_online_mask);
	cpumask_set_cpu(cpu,
			&adapter->irq_tbl[ENA_MGMNT_IRQ_IDX].affinity_hint_mask);
}

static void ena_setup_io_intr(struct ena_adapter *adapter)
{
	const struct cpumask *affinity = cpu_online_mask;
	int irq_idx, i, cpu, node;
	struct net_device *netdev;

	netdev = adapter->netdev;
	node = dev_to_node(adapter->ena_dev->dmadev);

	if (node != NUMA_NO_NODE)
		affinity = cpumask_of_node(node);

	for (i = 0; i < adapter->num_io_queues; i++) {
		irq_idx = ENA_IO_IRQ_IDX(i);
		cpu = cpumask_local_spread(i, node);
		snprintf(adapter->irq_tbl[irq_idx].name, ENA_IRQNAME_SIZE,
			 "%s-Tx-Rx-%d", netdev->name, i);
		adapter->irq_tbl[irq_idx].handler = ena_intr_msix_io;
		adapter->irq_tbl[irq_idx].data = &adapter->ena_napi[i];
		adapter->irq_tbl[irq_idx].vector =
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
			adapter->msix_entries[irq_idx].vector;
#else
			pci_irq_vector(adapter->pdev, irq_idx);
#endif
		adapter->irq_tbl[irq_idx].cpu = cpu;

		cpumask_copy(&adapter->irq_tbl[irq_idx].affinity_hint_mask, affinity);
	}
}

static int ena_request_mgmnt_irq(struct ena_adapter *adapter)
{
	unsigned long flags = 0;
	struct ena_irq *irq;
	int rc;

	irq = &adapter->irq_tbl[ENA_MGMNT_IRQ_IDX];
	rc = request_irq(irq->vector, irq->handler, flags, irq->name,
			 irq->data);
	if (rc) {
		netif_err(adapter, probe, adapter->netdev,
			  "Failed to request admin irq\n");
		return rc;
	}

	netif_dbg(adapter, probe, adapter->netdev,
		  "Set affinity hint of mgmnt irq.to 0x%lx (irq vector: %d)\n",
		  irq->affinity_hint_mask.bits[0], irq->vector);

	irq_update_affinity_hint(irq->vector, &irq->affinity_hint_mask);

	return rc;
}

static int ena_request_io_irq(struct ena_adapter *adapter)
{
	u32 io_queue_count = adapter->num_io_queues;
	unsigned long flags = 0;
	struct ena_irq *irq;
	int rc = 0, i, k;

	if (!test_bit(ENA_FLAG_MSIX_ENABLED, &adapter->flags)) {
		netif_err(adapter, ifup, adapter->netdev,
			  "Failed to request I/O IRQ: MSI-X is not enabled\n");
		return -EINVAL;
	}

	for (i = ENA_IO_IRQ_FIRST_IDX; i < ENA_MAX_MSIX_VEC(io_queue_count); i++) {
		irq = &adapter->irq_tbl[i];
		rc = request_irq(irq->vector, irq->handler, flags, irq->name,
				 irq->data);
		if (rc) {
			netif_err(adapter, ifup, adapter->netdev,
				  "Failed to request I/O IRQ. index %d rc %d\n",
				   i, rc);
			goto err;
		}

		netif_dbg(adapter, ifup, adapter->netdev,
			  "Set affinity hint of irq. index %d to 0x%lx (irq vector: %d)\n",
			  i, irq->affinity_hint_mask.bits[0], irq->vector);

		irq_update_affinity_hint(irq->vector, &irq->affinity_hint_mask);
	}

	return rc;

err:
	for (k = ENA_IO_IRQ_FIRST_IDX; k < i; k++) {
		irq = &adapter->irq_tbl[k];
		free_irq(irq->vector, irq->data);
	}

	return rc;
}

static void ena_free_mgmnt_irq(struct ena_adapter *adapter)
{
	struct ena_irq *irq;

	irq = &adapter->irq_tbl[ENA_MGMNT_IRQ_IDX];
	synchronize_irq(irq->vector);
	irq_update_affinity_hint(irq->vector, NULL);
	free_irq(irq->vector, irq->data);
}

static void ena_free_io_irq(struct ena_adapter *adapter)
{
	u32 io_queue_count = adapter->num_io_queues;
	struct ena_irq *irq;
	int i;

	for (i = 0; i < io_queue_count; i++)
		adapter->ena_napi[i].aff_mask = NULL;

#ifndef ENA_NETIF_ENABLE_CPU_RMAP
#ifdef CONFIG_RFS_ACCEL
	if (adapter->msix_vecs >= 1) {
		free_irq_cpu_rmap(adapter->netdev->rx_cpu_rmap);
		adapter->netdev->rx_cpu_rmap = NULL;
	}
#endif /* CONFIG_RFS_ACCEL */

#endif /* ENA_NETIF_ENABLE_CPU_RMAP */
	for (i = ENA_IO_IRQ_FIRST_IDX; i < ENA_MAX_MSIX_VEC(io_queue_count); i++) {
#ifdef ENA_NETIF_ENABLE_CPU_RMAP
		struct ena_napi *ena_napi;
#endif /* ENA_NETIF_ENABLE_CPU_RMAP */

		irq = &adapter->irq_tbl[i];
		irq_update_affinity_hint(irq->vector, NULL);
#ifdef ENA_NETIF_ENABLE_CPU_RMAP
		ena_napi = irq->data;
		netif_napi_set_irq(&ena_napi->napi, -1);
#endif /* ENA_NETIF_ENABLE_CPU_RMAP */
		free_irq(irq->vector, irq->data);
	}
}

static void ena_disable_msix(struct ena_adapter *adapter)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0)
	if (test_and_clear_bit(ENA_FLAG_MSIX_ENABLED, &adapter->flags))
		pci_disable_msix(adapter->pdev);

	if (adapter->msix_entries)
		vfree(adapter->msix_entries);
	adapter->msix_entries = NULL;
#else
	if (test_and_clear_bit(ENA_FLAG_MSIX_ENABLED, &adapter->flags))
		pci_free_irq_vectors(adapter->pdev);
#endif
}

static void ena_disable_io_intr_sync(struct ena_adapter *adapter)
{
	u32 io_queue_count = adapter->num_io_queues;
	int i;

	if (!netif_running(adapter->netdev))
		return;

	for (i = ENA_IO_IRQ_FIRST_IDX; i < ENA_MAX_MSIX_VEC(io_queue_count); i++)
		synchronize_irq(adapter->irq_tbl[i].vector);
}

static void ena_del_napi(struct ena_adapter *adapter)
{
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
#ifdef ENA_BUSY_POLL_SUPPORT
		napi_hash_del(&adapter->ena_napi[i].napi);
#endif /* ENA_BUSY_POLL_SUPPORT */
		netif_napi_del(&adapter->ena_napi[i].napi);
	}
#ifdef ENA_BUSY_POLL_SUPPORT

	/* Wait until all uses of napi struct complete */
	synchronize_net();
#endif /* ENA_BUSY_POLL_SUPPORT */
}

static void ena_init_napi(struct ena_adapter *adapter)
{
	int (*napi_handler)(struct napi_struct *napi, int budget);
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		struct ena_napi *napi = &adapter->ena_napi[i];
		struct ena_ring *rx_ring, *tx_ring;

		memset(napi, 0, sizeof(*napi));

		rx_ring = &adapter->rx_ring[i];
		tx_ring = &adapter->tx_ring[i];

		napi_handler = ena_io_poll;
#ifdef ENA_AF_XDP_SUPPORT
		if (ENA_IS_XSK_RING(rx_ring))
			napi_handler = ena_af_xdp_io_poll;
#endif /* ENA_AF_XDP_SUPPORT */

		ena_netif_napi_add(adapter->netdev, &napi->napi, napi_handler, i);

#ifdef ENA_BUSY_POLL_SUPPORT
		napi_hash_add(&adapter->ena_napi[i].napi);

#endif /* ENA_BUSY_POLL_SUPPORT */
		napi->rx_ring = rx_ring;
		napi->tx_ring = tx_ring;
		napi->qid = i;
		napi->lost_interrupt_unmask_handled = false;
	}
}

#ifdef ENA_BUSY_POLL_SUPPORT
static void ena_napi_disable(struct ena_adapter *adapter)
{
	struct ena_ring *rx_ring;
	int i, timeout;

	for (i = 0; i < adapter->num_io_queues; i++) {
		napi_disable(&adapter->ena_napi[i].napi);

		rx_ring = &adapter->rx_ring[i];
		timeout = 1000;
		while (!ena_bp_disable(rx_ring)) {
			netif_info(adapter, ifdown, adapter->netdev,
				   "Rx queue %d locked\n", i);
			usleep_range(1000, 2000);
			timeout--;

			if (!timeout) {
				WARN(!ena_bp_disable(rx_ring),
				     "Unable to disable busy poll at ring %d\n", i);
				break;
			}
		}
	}
}
#else
static void ena_napi_disable(struct ena_adapter *adapter)
{
	struct napi_struct *napi;
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		napi = &adapter->ena_napi[i].napi;
#ifdef ENA_NAPI_IRQ_AND_QUEUE_ASSOC
		netif_queue_set_napi(adapter->netdev, i,
				     NETDEV_QUEUE_TYPE_TX, NULL);
		netif_queue_set_napi(adapter->netdev, i,
				     NETDEV_QUEUE_TYPE_RX, NULL);
#endif /* ENA_NAPI_IRQ_AND_QUEUE_ASSOC */
		napi_disable(napi);
	}
}
#endif

static void ena_napi_enable(struct ena_adapter *adapter)
{
	struct napi_struct *napi;
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		napi = &adapter->ena_napi[i].napi;
		napi_enable(napi);
#ifdef ENA_NAPI_IRQ_AND_QUEUE_ASSOC
		netif_queue_set_napi(adapter->netdev, i,
				     NETDEV_QUEUE_TYPE_RX, napi);
		netif_queue_set_napi(adapter->netdev, i,
				     NETDEV_QUEUE_TYPE_TX, napi);
#endif /* ENA_NAPI_IRQ_AND_QUEUE_ASSOC */
	}
}

/* Configure the Rx forwarding */
static int ena_rss_configure(struct ena_adapter *adapter)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	int rc;

	/* In case the RSS table wasn't initialized by probe */
	if (!ena_dev->rss.tbl_log_size) {
		rc = ena_rss_init_default(adapter);
		if (unlikely(rc && (rc != -EOPNOTSUPP))) {
			netif_err(adapter, ifup, adapter->netdev, "Failed to init RSS rc: %d\n", rc);
			return rc;
		}
	}

	/* Set indirect table */
	rc = ena_com_indirect_table_set(ena_dev);
	if (unlikely(rc && rc != -EOPNOTSUPP))
		return rc;

	/* Configure hash function (if supported) */
	rc = ena_com_set_hash_function(ena_dev);
	if (unlikely(rc && (rc != -EOPNOTSUPP)))
		return rc;

	/* Configure hash inputs (if supported) */
	rc = ena_com_set_hash_ctrl(ena_dev);
	if (unlikely(rc && (rc != -EOPNOTSUPP)))
		return rc;

	return 0;
}

/* Configure the Rx Flow Steering rules */
static int ena_flow_steering_restore(struct ena_adapter *adapter, u16 flow_steering_max_entries)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	int rc = 0;

	/* In case the flow steering table wasn't initialized by probe */
	if (!ena_dev->flow_steering.tbl_size) {
		rc = ena_com_flow_steering_init(ena_dev, flow_steering_max_entries);
		if (rc && (rc != -EOPNOTSUPP)) {
			netif_err(adapter, ifup, adapter->netdev,
				  "Failed to init Flow steering rules rc: %d\n", rc);
			return rc;
		}

		/* No need to go further to rules restore if table just initialized */
		return 0;
	}

	return ena_com_flow_steering_restore_device_rules(ena_dev);
}

static int ena_up_complete(struct ena_adapter *adapter)
{
	int rc;

	rc = ena_rss_configure(adapter);
	if (unlikely(rc))
		return rc;

	ena_change_mtu(adapter->netdev, adapter->netdev->mtu);

	ena_refill_all_rx_bufs(adapter);

	/* enable transmits */
	netif_tx_start_all_queues(adapter->netdev);

	ena_napi_enable(adapter);

	return 0;
}

static int ena_create_io_tx_queue(struct ena_adapter *adapter, int qid)
{
	struct ena_com_create_io_ctx ctx;
	struct ena_com_dev *ena_dev;
	struct ena_ring *tx_ring;
	u32 msix_vector;
	u16 ena_qid;
	int rc;

	ena_dev = adapter->ena_dev;

	tx_ring = &adapter->tx_ring[qid];
	msix_vector = ENA_IO_IRQ_IDX(qid);
	ena_qid = ENA_IO_TXQ_IDX(qid);

	memset(&ctx, 0x0, sizeof(ctx));

	ctx.direction = ENA_COM_IO_QUEUE_DIRECTION_TX;
	ctx.qid = ena_qid;
	ctx.mem_queue_type = ena_dev->tx_mem_queue_type;
	ctx.msix_vector = msix_vector;
	ctx.queue_size = tx_ring->ring_size;
	ctx.use_extended_cdesc = ena_dev->use_extended_tx_cdesc;

	rc = ena_com_create_io_queue(ena_dev, &ctx);
	if (unlikely(rc)) {
		netif_err(adapter, ifup, adapter->netdev,
			  "Failed to create I/O TX queue num %d rc: %d\n",
			  qid, rc);
		return rc;
	}

	rc = ena_com_get_io_handlers(ena_dev, ena_qid,
				     &tx_ring->ena_com_io_sq,
				     &tx_ring->ena_com_io_cq);
	if (unlikely(rc)) {
		netif_err(adapter, ifup, adapter->netdev,
			  "Failed to get TX queue handlers. TX queue num %d rc: %d\n",
			  qid, rc);
		ena_com_destroy_io_queue(ena_dev, ena_qid);
		return rc;
	}

	/* A new device queue has no interrupt delays. Make
	 * prev_interrupt_interval differ from interrupt_interval, so that
	 * the first unmask writes them.
	 */
	WRITE_ONCE(tx_ring->prev_interrupt_interval,
		   ~READ_ONCE(tx_ring->interrupt_interval));

	return rc;
}

static int ena_create_all_io_tx_queues(struct ena_adapter *adapter)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	int rc, i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		rc = ena_create_io_tx_queue(adapter, i);
		if (unlikely(rc))
			goto create_err;
	}

	return 0;

create_err:
	while (i--)
		ena_com_destroy_io_queue(ena_dev, ENA_IO_TXQ_IDX(i));

	return rc;
}

static int ena_create_io_rx_queue(struct ena_adapter *adapter, int qid)
{
	struct ena_com_dev *ena_dev;
	struct ena_com_create_io_ctx ctx;
	struct ena_ring *rx_ring;
	u32 msix_vector;
	u16 ena_qid;
	int rc;

	ena_dev = adapter->ena_dev;

	rx_ring = &adapter->rx_ring[qid];
	msix_vector = ENA_IO_IRQ_IDX(qid);
	ena_qid = ENA_IO_RXQ_IDX(qid);

	memset(&ctx, 0x0, sizeof(ctx));

	ctx.qid = ena_qid;
	ctx.direction = ENA_COM_IO_QUEUE_DIRECTION_RX;
	ctx.mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
	ctx.msix_vector = msix_vector;
	ctx.queue_size = rx_ring->ring_size;
	ctx.use_extended_cdesc = ena_dev->use_extended_rx_cdesc;

	rc = ena_com_create_io_queue(ena_dev, &ctx);
	if (unlikely(rc)) {
		netif_err(adapter, ifup, adapter->netdev,
			  "Failed to create I/O RX queue num %d rc: %d\n",
			  qid, rc);
		return rc;
	}

	rc = ena_com_get_io_handlers(ena_dev, ena_qid,
				     &rx_ring->ena_com_io_sq,
				     &rx_ring->ena_com_io_cq);
	if (unlikely(rc)) {
		netif_err(adapter, ifup, adapter->netdev,
			  "Failed to get RX queue handlers. RX queue num %d rc: %d\n",
			  qid, rc);
		goto err;
	}

	ena_com_update_numa_node(rx_ring->ena_com_io_cq, rx_ring->numa_node);

	/* A new device queue has no interrupt delays. Make
	 * prev_interrupt_interval differ from interrupt_interval, so that
	 * the first unmask writes them.
	 */
	WRITE_ONCE(rx_ring->prev_interrupt_interval,
		   ~READ_ONCE(rx_ring->interrupt_interval));

	return rc;
err:
	ena_com_destroy_io_queue(ena_dev, ena_qid);
	return rc;
}

static int ena_create_all_io_rx_queues(struct ena_adapter *adapter)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	int rc, i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		rc = ena_create_io_rx_queue(adapter, i);
		if (unlikely(rc))
			goto create_err;
		INIT_WORK(&adapter->ena_napi[i].dim.work, ena_dim_work);

		ena_xdp_register_rxq_info(&adapter->rx_ring[i]);
	}

	return 0;

create_err:
	while (i--) {
		ena_xdp_unregister_rxq_info(&adapter->rx_ring[i]);
		cancel_work_sync(&adapter->ena_napi[i].dim.work);
		ena_com_destroy_io_queue(ena_dev, ENA_IO_RXQ_IDX(i));
	}

	return rc;
}

static void set_io_rings_size(struct ena_adapter *adapter,
			      int new_tx_size,
			      int new_rx_size)
{
	int i;

	for (i = 0; i < adapter->num_io_queues; i++) {
		adapter->tx_ring[i].ring_size = new_tx_size;
		adapter->rx_ring[i].ring_size = new_rx_size;
	}
}

#ifdef ENA_PAGE_POOL_SUPPORT
static int ena_create_page_pool(struct ena_adapter *adapter)
{
	struct page_pool_params pp_params = {};
	struct ena_ring *rx_ring;
	int rc, i;

	pp_params.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV;
	pp_params.dma_dir = DMA_BIDIRECTIONAL;
	pp_params.max_len = ENA_PAGE_SIZE;
	pp_params.order = 0;
	pp_params.netdev = adapter->netdev;
	pp_params.dev = &adapter->pdev->dev;
	pp_params.nid = NUMA_NO_NODE;
	for (i = 0; i < adapter->num_io_queues; i++) {
		rx_ring = &adapter->rx_ring[i];
#ifdef ENA_AF_XDP_SUPPORT
		/* For AF XDP rings we use buffers allocated from UMEM */
		if (unlikely(ENA_IS_XSK_RING(rx_ring)))
			continue;

#endif /* ENA_AF_XDP_SUPPORT */
		pp_params.pool_size = rx_ring->ring_size;
		pp_params.napi = rx_ring->napi;
		rx_ring->page_pool = page_pool_create(&pp_params);
		if (IS_ERR(rx_ring->page_pool)) {
			rc = PTR_ERR(rx_ring->page_pool);
			rx_ring->page_pool = NULL;
			netif_err(adapter, ifup, adapter->netdev,
				  "Failed to initialize Page Pool on qid %d. Error code %d.\n",
				  rx_ring->qid, rc);
			return rc;
		}
	}

	return 0;
}

#endif /* ENA_PAGE_POOL_SUPPORT */
static const char *ena_tx_placement_str(struct ena_adapter *adapter)
{
	switch (adapter->ena_dev->tx_mem_queue_type) {
	case ENA_ADMIN_PLACEMENT_POLICY_HOST:
		return "Host";
	case ENA_ADMIN_PLACEMENT_POLICY_HOST_LLQ:
		return "Host LLQ";
	case ENA_ADMIN_PLACEMENT_POLICY_DEVICE_LLQ:
		return "Device LLQ";
	default:
		return "Unknown";
	}
}

/* This function allows queue allocation to backoff when the system is
 * low on memory. If there is not enough memory to allocate io queues
 * the driver will try to allocate smaller queues.
 *
 * The backoff algorithm is as follows:
 *  1. Try to allocate TX and RX and if successful.
 *  1.1. return success
 *
 *  2. Divide by 2 the size of the larger of RX and TX queues (or both if
 *     their size is the same). RX is not reduced below ENA_MIN_RX_RING_SIZE,
 *     so once RX is at its minimum only TX is divided.
 *
 *  3. If TX is smaller than ENA_MIN_TX_RING_SIZE
 *  3.1. return failure.
 *  4. else
 *  4.1. go back to 1.
 */
static int create_queues_with_size_backoff(struct ena_adapter *adapter)
{
	int rc, cur_rx_ring_size, cur_tx_ring_size;
	int new_rx_ring_size, new_tx_ring_size;

	/* current queue sizes might be set to smaller than the requested
	 * ones due to past queue allocation failures.
	 */
	set_io_rings_size(adapter, adapter->requested_tx_ring_size,
			  adapter->requested_rx_ring_size);

	while (1) {
		rc = ena_setup_all_tx_resources(adapter);
		if (rc)
			goto err_setup_tx;

		rc = ena_create_all_io_tx_queues(adapter);
		if (rc)
			goto err_create_tx_queues;

		rc = ena_setup_all_rx_resources(adapter);
		if (rc)
			goto err_setup_rx;

#ifdef ENA_PAGE_POOL_SUPPORT
		rc = ena_create_page_pool(adapter);
		if (rc)
			goto err_create_rx_queues;

#endif /* ENA_PAGE_POOL_SUPPORT */
		rc = ena_create_all_io_rx_queues(adapter);
		if (rc)
			goto err_create_rx_queues;

#ifdef ENA_LPC_SUPPORT
		rc = ena_create_page_caches(adapter);
		if (rc) /* Cache memory is freed in case of failure */
			goto err_create_rx_queues;

#endif /* ENA_LPC_SUPPORT */
		return 0;

err_create_rx_queues:
		ena_free_all_io_rx_resources(adapter);
err_setup_rx:
		ena_destroy_all_tx_queues(adapter);
err_create_tx_queues:
		ena_free_all_io_tx_resources(adapter);
err_setup_tx:
		if (rc != -ENOMEM) {
			netif_err(adapter, ifup, adapter->netdev,
				  "Queue creation failed with error code %d\n",
				  rc);
			return rc;
		}

		cur_tx_ring_size = adapter->tx_ring[0].ring_size;
		cur_rx_ring_size = adapter->rx_ring[0].ring_size;

		netif_err(adapter, ifup, adapter->netdev,
			  "Not enough memory to create queues with sizes TX=%d, RX=%d, TX placement: %s\n",
			  cur_tx_ring_size, cur_rx_ring_size,
			  ena_tx_placement_str(adapter));

		new_tx_ring_size = cur_tx_ring_size;
		new_rx_ring_size = cur_rx_ring_size;

		/* Halve the larger queue, or both if they are the same size.
		 * RX does not go below ENA_MIN_RX_RING_SIZE, so once RX is at
		 * its minimum, only TX is halved.
		 */
		if (cur_rx_ring_size <= cur_tx_ring_size)
			new_tx_ring_size = cur_tx_ring_size / 2;
		if (cur_rx_ring_size >= cur_tx_ring_size)
			new_rx_ring_size = cur_rx_ring_size / 2;

		if (new_rx_ring_size < ENA_MIN_RX_RING_SIZE) {
			new_rx_ring_size = cur_rx_ring_size;
			new_tx_ring_size = cur_tx_ring_size / 2;
		}

		if (new_tx_ring_size < ENA_MIN_TX_RING_SIZE) {
			netif_err(adapter, ifup, adapter->netdev,
				  "Queue creation failed with the smallest possible queue sizes TX=%d, RX=%d, TX placement: %s. Not retrying with smaller queues\n",
				  cur_tx_ring_size, cur_rx_ring_size,
				  ena_tx_placement_str(adapter));
			return rc;
		}

		netif_err(adapter, ifup, adapter->netdev,
			  "Retrying queue creation with sizes TX=%d, RX=%d\n",
			  new_tx_ring_size,
			  new_rx_ring_size);

		set_io_rings_size(adapter, new_tx_ring_size,
				  new_rx_ring_size);
	}
}

#ifdef ENA_NAPI_IRQ_AND_QUEUE_ASSOC
static void ena_associate_irq_and_napi(struct ena_adapter *adapter)
{
	struct ena_irq *irq;
	int irq_idx, i;

	/* Note that the mgmnt IRQ does not have a NAPI,
	 * so care must be taken to correctly map IRQs to NAPIs.
	 */
	for (i = 0; i < adapter->num_io_queues; i++) {
		irq_idx = ENA_IO_IRQ_IDX(i);
		irq = &adapter->irq_tbl[irq_idx];
		netif_napi_set_irq(&adapter->ena_napi[i].napi, irq->vector);
	}
}

#endif
static void ena_accumulate_synced_stats(u64 *dst, u64 *src, int len,
					struct u64_stats_sync *syncp)
{
	unsigned int start;
	u64 val;
	int i;

	for (i = 0; i < len; i++) {
		do {
			start = ena_u64_stats_fetch_begin(syncp);
			val = src[i];
		} while (ena_u64_stats_fetch_retry(syncp, start));

		u64_stats_update_begin(syncp);
		dst[i] += val;
		u64_stats_update_end(syncp);
	}
}

static void ena_save_persistent_stats(struct ena_adapter *adapter)
{
	int len;

	len = sizeof(struct ena_keep_alive_stats) / sizeof(u64);
	ena_accumulate_synced_stats((u64 *)&adapter->persistent_ka_stats,
				    (u64 *)&adapter->dev_stats.ka_stats,
				    len, &adapter->syncp);
	memset(&adapter->dev_stats.ka_stats, 0,
	       sizeof(adapter->dev_stats.ka_stats));
}

int ena_up(struct ena_adapter *adapter)
{
	int rc, i;

	netif_dbg(adapter, ifup, adapter->netdev, "%s\n", __func__);

	ena_setup_io_intr(adapter);

	/* napi poll functions should be initialized before running
	 * request_irq(), to handle a rare condition where there is a pending
	 * interrupt, causing the ISR to fire immediately while the poll
	 * function wasn't set yet, causing a null dereference
	 */
	ena_init_napi(adapter);

	/* If the device stopped supporting interrupt moderation, need
	 * to disable adaptive interrupt moderation.
	 */
	if (!ena_com_interrupt_moderation_supported(adapter->ena_dev))
		ena_com_disable_adaptive_moderation(adapter->ena_dev);

	rc = ena_request_io_irq(adapter);
	if (rc)
		goto err_req_irq;

	for (i = 0; i < adapter->num_io_queues; i++) {
		u32 vector = adapter->irq_tbl[ENA_IO_IRQ_IDX(i)].vector;

		adapter->ena_napi[i].aff_mask =
			irq_get_effective_affinity_mask(vector);
	}

#ifdef ENA_NAPI_IRQ_AND_QUEUE_ASSOC
	ena_associate_irq_and_napi(adapter);

#endif
	rc = create_queues_with_size_backoff(adapter);
	if (rc)
		goto err_create_queues_with_backoff;

	if (enable_frag_bypass) {
		if (enable_bql) {
			netif_warn(adapter, drv, adapter->netdev,
				   "Setting enable_bql and enable_frag_bypass together is not allowed. Enabling BQL only\n");
			enable_frag_bypass = 0;
		} else {
			rc = ena_com_set_frag_bypass(adapter->ena_dev, true);
			if (rc)
				netif_warn(adapter, drv, adapter->netdev,
					   "Cannot set frag bypass rc: %d\n", rc);
		}
	}

	rc = ena_up_complete(adapter);
	if (unlikely(rc))
		goto err_up;

	if (test_bit(ENA_FLAG_LINK_UP, &adapter->flags))
		netif_carrier_on(adapter->netdev);

	ena_increase_stat(&adapter->dev_stats.interface_up, 1,
			  &adapter->syncp);

	set_bit(ENA_FLAG_DEV_UP, &adapter->flags);

	/* Enable completion queues interrupt */
	for (i = 0; i < adapter->num_io_queues; i++)
		ena_unmask_interrupt(&adapter->tx_ring[i],
				     &adapter->rx_ring[i],
				     false);

	/* schedule napi in case we had pending packets
	 * from the last time we disable napi
	 */
	for (i = 0; i < adapter->num_io_queues; i++)
		napi_schedule(&adapter->ena_napi[i].napi);

	return rc;

err_up:
#ifdef ENA_LPC_SUPPORT
	ena_free_page_caches(adapter);
#endif /* ENA_LPC_SUPPORT */
	ena_destroy_all_tx_queues(adapter);
	ena_free_all_io_tx_resources(adapter);
	ena_destroy_all_rx_queues(adapter);
	ena_free_all_io_rx_resources(adapter);
err_create_queues_with_backoff:
	ena_free_io_irq(adapter);
err_req_irq:
	ena_del_napi(adapter);

	return rc;
}

void ena_down(struct ena_adapter *adapter)
{
	netif_dbg(adapter, ifdown, adapter->netdev, "%s\n", __func__);

	clear_bit(ENA_FLAG_DEV_UP, &adapter->flags);

	ena_increase_stat(&adapter->dev_stats.interface_down, 1,
			  &adapter->syncp);

	netif_carrier_off(adapter->netdev);
	netif_tx_disable(adapter->netdev);

	/* After this point the napi handler won't enable the tx queue */
	ena_napi_disable(adapter);

	if (test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags)) {
		struct ena_com_dev *ena_dev = adapter->ena_dev;
		int rc;

		/* This memory barrier ensures reset_reason is read after reset flag,
		 * to comply with write order of these two in ena_reset_device()
		 * and make sure up to date value of reset_reason is read
		 */
		smp_rmb();

		ena_save_persistent_stats(adapter);
		ena_write_to_debug_area(adapter);
		rc = ena_com_dev_reset(ena_dev, ena_get_reset_reason(adapter));
		if (rc)
			netif_err(adapter, ifdown, adapter->netdev,
				  "Device reset failed\n");
		/* stop submitting admin commands on a device that was reset */
		ena_com_set_admin_running_state(ena_dev, false);
	}

	ena_destroy_all_io_queues(adapter);

	ena_disable_io_intr_sync(adapter);
	ena_free_io_irq(adapter);
	ena_del_napi(adapter);

	ena_free_all_tx_bufs(adapter);
	ena_free_all_rx_bufs(adapter);
#ifdef ENA_LPC_SUPPORT
	ena_free_all_cache_pages(adapter);
	ena_free_page_caches(adapter);
#endif /* ENA_LPC_SUPPORT */
	ena_free_all_io_tx_resources(adapter);
	ena_free_all_io_rx_resources(adapter);
}

static int ena_set_real_num_io_queues(struct net_device *netdev)
{
	struct ena_adapter *adapter = netdev_priv(netdev);
	int rc;

	/* Notify the stack of the actual queue counts. */
	rc = netif_set_real_num_tx_queues(netdev, adapter->num_io_queues);
	if (rc) {
		netif_err(adapter, ifup, netdev, "Can't set num tx queues\n");
		return rc;
	}

	rc = netif_set_real_num_rx_queues(netdev, adapter->num_io_queues);
	if (rc) {
		netif_err(adapter, ifup, netdev, "Can't set num rx queues\n");
		return rc;
	}

	return 0;
}

/* ena_open - Called when a network interface is made active
 * @netdev: network interface device structure
 *
 * Returns 0 on success, negative value on failure
 *
 * The open entry point is called when a network interface is made
 * active by the system (IFF_UP).  At this point all resources needed
 * for transmit and receive operations are allocated, the interrupt
 * handler is registered with the OS, the watchdog timer is started,
 * and the stack is notified that the interface is ready.
 */
static int ena_open(struct net_device *netdev)
{
	struct ena_adapter *adapter = netdev_priv(netdev);
	int rc;

	rc = ena_set_real_num_io_queues(netdev);
	if (rc)
		return rc;

	return ena_up(adapter);
}

/* ena_close - Disables a network interface
 * @netdev: network interface device structure
 *
 * Returns 0, this is not allowed to fail
 *
 * The close entry point is called when an interface is de-activated
 * by the OS.  The hardware is still under the drivers control, but
 * needs to be disabled.  A global MAC reset is issued to stop the
 * hardware, and all transmit and receive resources are freed.
 */
static int ena_close(struct net_device *netdev)
{
	struct ena_adapter *adapter = netdev_priv(netdev);
	int rc;

	netif_dbg(adapter, ifdown, netdev, "%s\n", __func__);

	if (!test_bit(ENA_FLAG_DEVICE_RUNNING, &adapter->flags))
		return 0;

	if (test_bit(ENA_FLAG_DEV_UP, &adapter->flags))
		ena_down(adapter);

	/* Check for device status and issue reset if needed*/
	check_for_admin_com_state(adapter);
	if (unlikely(test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags))) {
		netif_err(adapter, ifdown, adapter->netdev,
			  "Destroy failure, restarting device\n");

		ena_dump_stats_to_log(adapter);
		/* rtnl lock already obtained in dev_ioctl() layer */
		rc = ena_destroy_device(adapter, false);
		rc |= ena_restore_device(adapter);
		if (rc)
			netif_err(adapter, ifdown, adapter->netdev,
				  "Reset attempt failed. Can not reset the device\n");
	}

	return 0;
}

#ifdef ENA_LPC_SUPPORT
int ena_set_lpc_state(struct ena_adapter *adapter, bool enabled)
{
	/* In XDP, lpc_size might be positive even with LPC disabled, use cache
	 * pointer instead.
	 */
	struct ena_page_cache *page_cache = adapter->rx_ring->page_cache;

	/* Exit early if LPC state doesn't change */
	if (enabled == !!page_cache)
		return 0;

	/* If previously disabled via a module parameter (or not set),
	 * override the configuration with a default value.
	 */
	if (!adapter->configured_lpc_size ||
	    (adapter->configured_lpc_size == ENA_LPC_MULTIPLIER_NOT_CONFIGURED))
		adapter->configured_lpc_size = ENA_LPC_DEFAULT_MULTIPLIER;

	if (enabled && !ena_is_lpc_supported(adapter, adapter->rx_ring, true))
		return -EOPNOTSUPP;

	adapter->used_lpc_size = enabled ? adapter->configured_lpc_size : 0;

	/* rtnl lock is already obtained in dev_ioctl() layer, so it's safe to
	 * re-initialize IO resources.
	 */
	if (test_bit(ENA_FLAG_DEV_UP, &adapter->flags)) {
		ena_close(adapter->netdev);
		ena_up(adapter);
	}

	return 0;
}

#endif /* ENA_LPC_SUPPORT */
int ena_update_queue_params(struct ena_adapter *adapter,
			    u32 new_tx_size,
			    u32 new_rx_size,
			    u32 new_llq_header_len)
{
	bool dev_was_up, large_llq_changed = false;
	int rc = 0;

	dev_was_up = test_bit(ENA_FLAG_DEV_UP, &adapter->flags);
	ena_close(adapter->netdev);
	adapter->requested_tx_ring_size = new_tx_size;
	adapter->requested_rx_ring_size = new_rx_size;
	ena_init_io_rings(adapter, adapter->num_io_queues);

#ifdef ENA_LARGE_LLQ_ETHTOOL
	large_llq_changed = ena_dev_is_llq(adapter->ena_dev) &&
		(new_llq_header_len != adapter->ena_dev->tx_max_header_size);

#endif /* ENA_LARGE_LLQ_ETHTOOL */
	/* a check that the configuration is valid is done by caller */
	if (large_llq_changed) {
		bool large_llq_requested = new_llq_header_len == ENA_LLQ_LARGE_HEADER;

		adapter->llq_hdr_size_policy = large_llq_requested ?
					       ENA_LLQ_HEADER_SIZE_POLICY_LARGE :
					       ENA_LLQ_HEADER_SIZE_POLICY_NORMAL;

		rc = ena_destroy_device(adapter, false);
		rc |= ena_restore_device(adapter);
		if (rc)
			netif_err(adapter, ifdown, adapter->netdev,
				  "Reset attempt failed. Can not reset the device\n");
	}

	return dev_was_up && !rc ? ena_up(adapter) : rc;
}

int ena_set_rx_copybreak(struct ena_adapter *adapter, u32 rx_copybreak)
{
	struct ena_ring *rx_ring;
	int i;

	if (rx_copybreak > min_t(u16, adapter->netdev->mtu, ENA_PAGE_SIZE))
		return -EINVAL;

	adapter->rx_copybreak = rx_copybreak;

	for (i = 0; i < adapter->num_io_queues; i++) {
		rx_ring = &adapter->rx_ring[i];
		rx_ring->rx_copybreak = rx_copybreak;
	}

	return 0;
}

int ena_update_queue_count(struct ena_adapter *adapter, u32 new_channel_count)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
#ifdef ENA_XDP_SUPPORT
	int prev_channel_count;
#endif /* ENA_XDP_SUPPORT */
	bool dev_was_up;
	int rc;

	dev_was_up = test_bit(ENA_FLAG_DEV_UP, &adapter->flags);
	ena_close(adapter->netdev);
#ifdef ENA_XDP_SUPPORT
	prev_channel_count = adapter->num_io_queues;
#endif /* ENA_XDP_SUPPORT */
	adapter->num_io_queues = new_channel_count;
#ifdef ENA_XDP_SUPPORT
	if (ena_xdp_present(adapter)) {
		if (prev_channel_count > new_channel_count)
			ena_xdp_exchange_program_rx_in_range(adapter,
							     NULL,
							     new_channel_count,
							     prev_channel_count);
		else
			ena_xdp_exchange_program_rx_in_range(adapter,
							     adapter->xdp_bpf_prog,
							     prev_channel_count,
							     new_channel_count);
	}
#endif /* ENA_XDP_SUPPORT */

	/* Destroy and reconfigure RSS components to reflect the queue count
	 * update.
	 */
	ena_com_rss_destroy(ena_dev);

	ena_init_io_rings(adapter, adapter->num_io_queues);

	if (dev_was_up)
		return ena_open(adapter->netdev);

	/* In case the device was up, rss reconfiguration will happen through
	 * ena_open flow.
	 */
	rc = ena_rss_configure(adapter);
	if (unlikely(rc))
		return rc;

	return ena_set_real_num_io_queues(adapter->netdev);
}

static void ena_tx_csum(struct ena_com_tx_ctx *ena_tx_ctx,
			struct sk_buff *skb,
			bool disable_meta_caching)
{
	struct ena_com_tx_meta *ena_meta = &ena_tx_ctx->ena_meta;
	u32 mss = skb_shinfo(skb)->gso_size;
	u8 l4_protocol = 0;

	if ((skb->ip_summed == CHECKSUM_PARTIAL) || mss) {
		ena_tx_ctx->l4_csum_enable = 1;
		if (mss) {
			ena_tx_ctx->tso_enable = 1;
			ena_meta->l4_hdr_len = tcp_hdr(skb)->doff;
			ena_tx_ctx->l4_csum_partial = 0;
		} else {
			ena_tx_ctx->tso_enable = 0;
			ena_meta->l4_hdr_len = 0;
			ena_tx_ctx->l4_csum_partial = 1;
		}

		switch (ip_hdr(skb)->version) {
		case IPVERSION:
			ena_tx_ctx->l3_proto = ENA_ETH_IO_L3_PROTO_IPV4;
			if (ip_hdr(skb)->frag_off & htons(IP_DF))
				ena_tx_ctx->df = 1;
			if (mss)
				ena_tx_ctx->l3_csum_enable = 1;
			l4_protocol = ip_hdr(skb)->protocol;
			break;
		case 6:
			ena_tx_ctx->l3_proto = ENA_ETH_IO_L3_PROTO_IPV6;
			l4_protocol = ipv6_hdr(skb)->nexthdr;
			break;
		default:
			break;
		}

		if (l4_protocol == IPPROTO_TCP)
			ena_tx_ctx->l4_proto = ENA_ETH_IO_L4_PROTO_TCP;
		else
			ena_tx_ctx->l4_proto = ENA_ETH_IO_L4_PROTO_UDP;

		ena_meta->mss = mss;
		ena_meta->l3_hdr_len = skb_network_header_len(skb);
		ena_meta->l3_hdr_offset = skb_network_offset(skb);
		ena_tx_ctx->meta_valid = 1;
	} else if (disable_meta_caching) {
		memset(ena_meta, 0, sizeof(*ena_meta));
		ena_tx_ctx->meta_valid = 1;
	} else {
		ena_tx_ctx->meta_valid = 0;
	}
}

static int ena_check_and_linearize_skb(struct ena_ring *tx_ring,
				       struct sk_buff *skb)
{
	bool is_llq = ena_ring_is_llq(tx_ring);
	bool too_many_tx_frags;
	int rc;

	too_many_tx_frags = ena_too_many_tx_frags(skb_shinfo(skb)->nr_frags,
						  tx_ring->sgl_size,
						  skb_headlen(skb),
						  tx_ring->tx_max_header_size,
						  is_llq);
	if (likely(!too_many_tx_frags))
		return 0;

	ena_increase_stat(&tx_ring->tx_stats.linearize, 1, &tx_ring->syncp);

	rc = skb_linearize(skb);
	if (unlikely(rc)) {
		ena_increase_stat(&tx_ring->tx_stats.linearize_failed, 1,
				  &tx_ring->syncp);
	}

	return rc;
}

static int ena_tx_map_skb(struct ena_ring *tx_ring,
			  struct ena_tx_buffer *tx_info,
			  struct sk_buff *skb,
			  void **push_hdr,
			  u16 *header_len)
{
	struct ena_adapter *adapter = tx_ring->adapter;
	struct ena_com_buf *ena_buf;
	u16 push_len = 0, delta = 0;
	u32 skb_head_len;
	dma_addr_t dma;
	int rc;

	skb_head_len = skb_headlen(skb);
	tx_info->skb = skb;
	ena_buf = tx_info->bufs;

	if (ena_ring_is_llq(tx_ring)) {
		/* When the device is LLQ mode, the driver will copy
		 * the header into the device memory space.
		 * the ena_com layer assume the header is in a linear
		 * memory space.
		 * This assumption might be wrong since part of the header
		 * can be in the fragmented buffers.
		 * Use skb_header_pointer to make sure the header is in a
		 * linear memory space.
		 */

		push_len = min_t(u32, skb->len, tx_ring->tx_max_header_size);
		*push_hdr = skb_header_pointer(skb, 0, push_len,
					       tx_ring->push_buf_intermediate_buf);
		*header_len = push_len;
		if (unlikely(skb->data != *push_hdr)) {
			ena_increase_stat(&tx_ring->tx_stats.llq_buffer_copy, 1,
					  &tx_ring->syncp);

			delta = push_len - skb_head_len;
		}
	} else {
		*push_hdr = NULL;
		*header_len = min_t(u32, skb_head_len,
				    tx_ring->tx_max_header_size);
	}

	netif_dbg(adapter, tx_queued, adapter->netdev,
		  "skb: %p header_buf->vaddr: %p push_len: %d\n", skb,
		  *push_hdr, push_len);

	if (skb_head_len > push_len) {
		dma = dma_map_single(tx_ring->dev, skb->data + push_len,
				     skb_head_len - push_len, DMA_TO_DEVICE);
		rc = dma_mapping_error(tx_ring->dev, dma);
		if (unlikely(rc))
			goto error_report_dma_error;

		ena_buf->paddr = dma;
		ena_buf->len = skb_head_len - push_len;

		ena_buf++;
		tx_info->num_of_bufs++;
		tx_info->map_linear_data = 1;
	} else {
		tx_info->map_linear_data = 0;
	}

	rc = ena_tx_map_frags(skb_shinfo(skb), tx_info, tx_ring, ena_buf, delta);
	if (unlikely(rc))
		goto error_report_dma_error;

	return 0;

error_report_dma_error:
	ena_increase_stat(&tx_ring->tx_stats.dma_mapping_err, 1,
			  &tx_ring->syncp);
	netif_warn(adapter, tx_queued, adapter->netdev, "Failed to map skb\n");

	tx_info->skb = NULL;

	ena_unmap_tx_buff(tx_ring, tx_info);

	return rc;
}

/* Called with netif_tx_lock. */
static netdev_tx_t ena_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct ena_adapter *adapter = netdev_priv(dev);
	u16 next_to_use, req_id, header_len;
	struct ena_com_tx_ctx ena_tx_ctx;
	struct ena_tx_buffer *tx_info;
	struct ena_ring *tx_ring;
	struct netdev_queue *txq;
	void *push_hdr;
	int qid, rc;

	netif_dbg(adapter, tx_queued, dev, "%s skb %p\n", __func__, skb);
	/*  Determine which tx ring we will be placed on */
	qid = skb_get_queue_mapping(skb);
	tx_ring = &adapter->tx_ring[qid];
	txq = netdev_get_tx_queue(dev, qid);

	rc = ena_check_and_linearize_skb(tx_ring, skb);
	if (unlikely(rc))
		goto error_drop_packet;

#ifdef ENA_AF_XDP_SUPPORT
	if (unlikely(ENA_IS_XSK_RING(tx_ring) &&
		    (!ena_com_sq_have_enough_space(tx_ring->ena_com_io_sq,
						   tx_ring->sgl_size + 2))))
		goto error_drop_packet;

#endif
	next_to_use = tx_ring->next_to_use;
	req_id = tx_ring->free_ids[next_to_use];
	tx_info = &tx_ring->tx_buffer_info[req_id];
	tx_info->num_of_bufs = 0;

	WARN(tx_info->total_tx_size, "TX descriptor is still in use, req_iq = %d\n", req_id);

	rc = ena_tx_map_skb(tx_ring, tx_info, skb, &push_hdr, &header_len);
	if (unlikely(rc))
		goto error_drop_packet;

	memset(&ena_tx_ctx, 0x0, sizeof(struct ena_com_tx_ctx));
	ena_tx_ctx.ena_bufs = tx_info->bufs;
	ena_tx_ctx.push_header = push_hdr;
	ena_tx_ctx.num_bufs = tx_info->num_of_bufs;
	ena_tx_ctx.req_id = req_id;
	ena_tx_ctx.header_len = header_len;

	/* set flags and meta data */
	ena_tx_csum(&ena_tx_ctx, skb, tx_ring->disable_meta_caching);

	rc = ena_xmit_common(adapter,
			     tx_ring,
			     tx_info,
			     &ena_tx_ctx,
			     next_to_use,
			     skb->len);
	if (unlikely(rc))
		goto error_unmap_dma;

	ena_update_tx_stats(tx_ring, 1, skb->len);

	/* stop the queue when no more space available, the packet can have up
	 * to sgl_size + 2. one for the meta descriptor and one for header
	 * (if the header is larger than tx_max_header_size).
	 */
#ifndef ENA_AF_XDP_SUPPORT
	if (unlikely(!ena_com_sq_have_enough_space(tx_ring->ena_com_io_sq,
						   tx_ring->sgl_size + 2))) {
#else
	if (unlikely(!ENA_IS_XSK_RING(tx_ring) &&
		     !ena_com_sq_have_enough_space(tx_ring->ena_com_io_sq,
						   tx_ring->sgl_size + 2))) {
#endif
		netif_dbg(adapter, tx_queued, dev, "%s stop queue %d\n",
			  __func__, qid);

		netif_tx_stop_queue(txq);
		ena_increase_stat(&tx_ring->tx_stats.queue_stop, 1,
				  &tx_ring->syncp);

		/* There is a rare condition where this function decide to
		 * stop the queue but meanwhile clean_tx_irq updates
		 * next_to_completion and terminates.
		 * The queue will remain stopped forever.
		 * To solve this issue add a mb() to make sure that
		 * netif_tx_stop_queue() write is vissible before checking if
		 * there is additional space in the queue.
		 */
		smp_mb();

		if (ena_com_sq_have_enough_space(tx_ring->ena_com_io_sq,
						 ENA_TX_WAKEUP_THRESH)) {
			netif_tx_wake_queue(txq);
			ena_increase_stat(&tx_ring->tx_stats.queue_wakeup, 1,
					  &tx_ring->syncp);
		}
	}

	if (unlikely(skb_shinfo(skb)->tx_flags & SKBTX_HW_TSTAMP &&
		     ena_hw_tx_timestamp_requested(tx_ring->adapter)))
		skb_shinfo(skb)->tx_flags |= SKBTX_IN_PROGRESS;

	skb_tx_timestamp(skb);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 18, 0)
	if (netif_xmit_stopped(txq) || !netdev_xmit_more())
#endif
		/* trigger the dma engine. ena_ring_tx_doorbell()
		 * calls a memory barrier inside it.
		 */
		ena_ring_tx_doorbell(tx_ring);

	return NETDEV_TX_OK;

error_unmap_dma:
	ena_unmap_tx_buff(tx_ring, tx_info);
	tx_info->skb = NULL;

error_drop_packet:
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 18, 0)
	if (!netdev_xmit_more() && ena_com_used_q_entries(tx_ring->ena_com_io_sq))
#else
	if (ena_com_used_q_entries(tx_ring->ena_com_io_sq))
#endif
		ena_ring_tx_doorbell(tx_ring);

#ifdef ENA_SUPPORT_BUILD_AND_CONSUME_SKB
	napi_consume_skb(skb, 0);
#else
	dev_kfree_skb(skb);
#endif /* ENA_SUPPORT_BUILD_AND_CONSUME_SKB */
	return NETDEV_TX_OK;
}

#ifdef HAVE_SET_RX_MODE
/* Unicast, Multicast and Promiscuous mode set
 * @netdev: network interface device structure
 *
 * The set_rx_mode entry point is called whenever the unicast or multicast
 * address lists or the network interface flags are updated.  This routine is
 * responsible for configuring the hardware for proper unicast, multicast,
 * promiscuous mode, and all-multi behavior.
 */
static void ena_set_rx_mode(struct net_device *netdev)
{
/*	struct ena_adapter *adapter = netdev_priv(netdev); */
	/* TODO set Rx mode */

	if (netdev->flags & IFF_PROMISC) {
	} else if (netdev->flags & IFF_ALLMULTI) {
	} else if (netdev_mc_empty(netdev)) {
	} else {
	}
}

#endif /* HAVE_SET_RX_MODE */
static void ena_config_host_info(struct ena_com_dev *ena_dev, struct pci_dev *pdev)
{
	struct ena_admin_host_info *host_info;
	struct device *dev = &pdev->dev;
	ssize_t ret;
	int rc;

	/* Allocate only the host info */
	rc = ena_com_allocate_host_info(ena_dev);
	if (unlikely(rc)) {
		dev_err(dev, "Cannot allocate host info\n");
		return;
	}

	host_info = ena_dev->host_attr.host_info;

	host_info->bdf = pci_dev_id(pdev);
	host_info->os_type = ENA_ADMIN_OS_LINUX;
	host_info->kernel_ver = LINUX_VERSION_CODE;
	ret = strscpy(host_info->kernel_ver_str, utsname()->version,
		      sizeof(host_info->kernel_ver_str));
	if (ret < 0)
		dev_dbg(dev,
			"kernel version string will be truncated, status = %zd\n", ret);

	host_info->os_dist = 0;
	ret = strscpy(host_info->os_dist_str, utsname()->release,
		      sizeof(host_info->os_dist_str));
	if (ret < 0)
		dev_dbg(dev,
			"OS distribution string will be truncated, status = %zd\n", ret);

	host_info->driver_version =
		(DRV_MODULE_GEN_MAJOR) |
		(DRV_MODULE_GEN_MINOR << ENA_ADMIN_HOST_INFO_MINOR_SHIFT) |
		(DRV_MODULE_GEN_SUBMINOR << ENA_ADMIN_HOST_INFO_SUB_MINOR_SHIFT) |
		("g"[0] << ENA_ADMIN_HOST_INFO_MODULE_TYPE_SHIFT);
	host_info->num_cpus = num_online_cpus();

	host_info->driver_supported_features =
		ENA_ADMIN_HOST_INFO_RX_OFFSET_MASK |
		ENA_ADMIN_HOST_INFO_INTERRUPT_MODERATION_MASK |
		ENA_ADMIN_HOST_INFO_RX_BUF_MIRRORING_MASK |
		ENA_ADMIN_HOST_INFO_RSS_CONFIGURABLE_FUNCTION_KEY_MASK |
		ENA_ADMIN_HOST_INFO_RX_PAGE_REUSE_MASK |
		ENA_ADMIN_HOST_INFO_TX_IPV6_CSUM_OFFLOAD_MASK |
		ENA_ADMIN_HOST_INFO_PHC_MASK |
		ENA_ADMIN_HOST_INFO_DEBUG_AREA_EXT_MASK;

	rc = ena_com_set_host_attributes(ena_dev);
	if (unlikely(rc)) {
		if (rc == -EOPNOTSUPP)
			dev_warn(dev, "Cannot set host attributes\n");
		else
			dev_err(dev, "Cannot set host attributes\n");

		goto err;
	}

	return;

err:
	ena_com_delete_host_info(ena_dev);
}

static void ena_config_debug_area(struct ena_adapter *adapter)
{
	u32 debug_area_size;
	int rc;

	debug_area_size = ena_get_debug_area_size(adapter);

	rc = ena_com_allocate_debug_area(adapter->ena_dev, debug_area_size);
	if (unlikely(rc)) {
		netif_err(adapter, drv, adapter->netdev,
			  "Cannot allocate debug area\n");
		return;
	}

	rc = ena_reset_reason_info_alloc(adapter);
	if (unlikely(rc)) {
		netif_err(adapter, drv, adapter->netdev,
			  "Failed to alloc reset reason info\n");
		goto err;
	}

	rc = ena_com_set_host_attributes(adapter->ena_dev);
	if (unlikely(rc)) {
		if (rc == -EOPNOTSUPP)
			netif_warn(adapter, drv, adapter->netdev, "Cannot set host attributes\n");
		else
			netif_err(adapter, drv, adapter->netdev,
				  "Cannot set host attributes\n");
		goto err;
	}

	return;
err:
	ena_reset_reason_info_free(adapter);
	ena_com_delete_debug_area(adapter->ena_dev);
}

#ifdef NDO_GET_STATS_64_V2
static void ena_get_stats64(struct net_device *netdev,
			    struct rtnl_link_stats64 *stats)
#else
static struct rtnl_link_stats64 *ena_get_stats64(struct net_device *netdev,
						 struct rtnl_link_stats64 *stats)
#endif
{
	struct ena_adapter *adapter = netdev_priv(netdev);
	struct ena_ring *rx_ring, *tx_ring;
	unsigned int start;
	u64 rx_overruns;
	u64 rx_drops;
	u64 tx_drops;
	int i;

	if (!test_bit(ENA_FLAG_DEV_UP, &adapter->flags))
#ifdef NDO_GET_STATS_64_V2
		return;
#else
		return NULL;
#endif

	for (i = 0; i < adapter->max_num_io_queues; i++) {
		u64 bytes, packets;

		tx_ring = &adapter->tx_ring[i];

		do {
			start = ena_u64_stats_fetch_begin(&tx_ring->syncp);
			packets = tx_ring->tx_stats.cnt;
			bytes = tx_ring->tx_stats.bytes;
		} while (ena_u64_stats_fetch_retry(&tx_ring->syncp, start));

		stats->tx_packets += packets;
		stats->tx_bytes += bytes;

		rx_ring = &adapter->rx_ring[i];

		do {
			start = ena_u64_stats_fetch_begin(&rx_ring->syncp);
			packets = rx_ring->rx_stats.cnt;
			bytes = rx_ring->rx_stats.bytes;
		} while (ena_u64_stats_fetch_retry(&rx_ring->syncp, start));

		stats->rx_packets += packets;
		stats->rx_bytes += bytes;
	}

	do {
		start = ena_u64_stats_fetch_begin(&adapter->syncp);
		rx_drops = adapter->dev_stats.ka_stats.rx_drops +
			   adapter->persistent_ka_stats.rx_drops;
		tx_drops = adapter->dev_stats.ka_stats.tx_drops +
			   adapter->persistent_ka_stats.tx_drops;
		rx_overruns = adapter->dev_stats.ka_stats.rx_overruns +
			      adapter->persistent_ka_stats.rx_overruns;
	} while (ena_u64_stats_fetch_retry(&adapter->syncp, start));

	stats->rx_dropped = rx_drops;
	stats->tx_dropped = tx_drops;

	stats->multicast = 0;
	stats->collisions = 0;

	stats->rx_length_errors = 0;
	stats->rx_crc_errors = 0;
	stats->rx_frame_errors = 0;
	stats->rx_fifo_errors = 0;
	stats->rx_missed_errors = 0;
	stats->tx_window_errors = 0;
	stats->rx_over_errors = rx_overruns;

	stats->rx_errors = stats->rx_over_errors;
	stats->tx_errors = 0;
#ifndef NDO_GET_STATS_64_V2
		return stats;
#endif
}
#ifdef ENA_BUSY_POLL_SUPPORT

#define ENA_BP_NAPI_BUDGET 8
static int ena_busy_poll(struct napi_struct *napi)
{
	struct ena_napi *ena_napi = container_of(napi, struct ena_napi, napi);
	struct ena_ring *rx_ring = ena_napi->rx_ring;
	struct ena_adapter *adapter;
	int done;

	adapter = rx_ring->adapter;

	if (!test_bit(ENA_FLAG_DEV_UP, &adapter->flags))
		return LL_FLUSH_FAILED;

	if (!ena_bp_lock_poll(rx_ring))
		return LL_FLUSH_BUSY;

	ena_increase_stat(&rx_ring->rx_stats.bp_invocations_cnt, 1,
			  &rx_ring->syncp);

	done = ena_clean_rx_irq(rx_ring, napi, ENA_BP_NAPI_BUDGET);
	if (likely(done))
		rx_ring->rx_stats.bp_cleaned += done;
	else
		rx_ring->rx_stats.bp_missed++;

	ena_bp_unlock_poll(rx_ring);

	return done;
}
#endif

#ifdef CONFIG_RFS_ACCEL
static int ena_rx_flow_steer(struct net_device *dev,
			     const struct sk_buff *skb,
			     u16 rxq_index,
			     u32 flow_id)
{
	return -EOPNOTSUPP;
}

#endif /* CONFIG_RFS_ACCEL */
int ena_configure_hw_timestamping(struct ena_adapter *adapter)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	u8 tx_hw_support, rx_hw_support;
	u8 tx_enable, rx_enable;
	int rc;

	if (!ena_com_hw_timestamping_supported(ena_dev)) {
		netdev_dbg(adapter->netdev, "HW timestamping is not supported\n");
		rc = -EOPNOTSUPP;
		goto out;
	}

	tx_enable = ena_hw_tx_timestamp_requested(adapter);
	rx_enable = ena_hw_rx_timestamp_requested(adapter);

	tx_hw_support = (adapter->hw_ts_state.hw_tx_supported ==
			 ENA_ADMIN_HW_TIMESTAMP_TX_SUPPORT_ALL);
	rx_hw_support = (adapter->hw_ts_state.hw_rx_supported ==
			 ENA_ADMIN_HW_TIMESTAMP_RX_SUPPORT_ALL);

	/* Check for configuration mismatch */
	if ((tx_enable && !tx_hw_support) || (rx_enable && !rx_hw_support)) {
		netdev_err(adapter->netdev,
			   "HW timestamping configuration mismatch. TX/RX req: %d/%d, TX/RX supp: %d/%d\n",
			   tx_enable, rx_enable,
			   tx_hw_support, rx_hw_support);
		rc = -EOPNOTSUPP;
		goto out;
	}

	rc = ena_com_set_hw_timestamping_configuration(ena_dev,
						       tx_enable,
						       rx_enable);
	if (rc) {
		netdev_err(adapter->netdev,
			   "Failed to set HW timestamping configuration, error: %d\n",
			   rc);
		goto out;
	}

	ena_dev->use_extended_tx_cdesc = tx_enable;
	ena_dev->use_extended_rx_cdesc = rx_enable;

	return 0;

out:
	/* In case of failure, set requested configuration to off/none.
	 * Also remove the need to use extended completion descriptors.
	 */
	adapter->hw_ts_state.ts_cfg.tx_type = HWTSTAMP_TX_OFF;
	adapter->hw_ts_state.ts_cfg.rx_filter = HWTSTAMP_FILTER_NONE;

	adapter->ena_dev->use_extended_tx_cdesc = false;
	adapter->ena_dev->use_extended_rx_cdesc = false;

	return rc;
}

static int ena_set_timestamp_config_internal(struct ena_adapter *adapter,
					     struct hwtstamp_config *config)
{
	int rc_ts, rc = 0;
	bool dev_was_up;

	if (!ena_com_hw_timestamping_supported(adapter->ena_dev)) {
		netdev_err(adapter->netdev, "HW timestamping is not supported\n");
		return -EOPNOTSUPP;
	}

	switch (config->tx_type) {
	case HWTSTAMP_TX_OFF:
	case HWTSTAMP_TX_ON:
		break;
	default:
		return -ERANGE;
	}

	switch (config->rx_filter) {
	case HWTSTAMP_FILTER_NONE:
		break;
	case HWTSTAMP_FILTER_PTP_V1_L4_SYNC:
	case HWTSTAMP_FILTER_PTP_V1_L4_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_L2_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_L4_EVENT:
	case HWTSTAMP_FILTER_PTP_V2_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_L2_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_L4_SYNC:
	case HWTSTAMP_FILTER_PTP_V2_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_L2_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V2_L4_DELAY_REQ:
	case HWTSTAMP_FILTER_PTP_V1_L4_EVENT:
#ifdef ENA_HAVE_HWTSTAMP_FILTER_NTP_ALL
	case HWTSTAMP_FILTER_NTP_ALL:
#endif /* ENA_HAVE_HWTSTAMP_FILTER_NTP_ALL */
	case HWTSTAMP_FILTER_ALL:
		config->rx_filter = HWTSTAMP_FILTER_ALL;
		break;
	default:
		return -ERANGE;
	}

	/* Store the configuration internally */
	memcpy(&adapter->hw_ts_state.ts_cfg,
	       config,
	       sizeof(adapter->hw_ts_state.ts_cfg));

	dev_was_up = test_bit(ENA_FLAG_DEV_UP, &adapter->flags);
	ena_close(adapter->netdev);

	/* Needs to be called before queues are created in ena_up().
	 * In case the procedure fails, return to default configuration and
	 * continue with driver initialization.
	 */
	rc_ts = ena_configure_hw_timestamping(adapter);

	if (dev_was_up)
		rc = ena_up(adapter);

	return rc_ts ? rc_ts : rc;
}

static int ena_set_timestamp_config(struct ena_adapter *adapter, struct ifreq *ifr)
{
	struct hwtstamp_config config;
	int rc;

	if (copy_from_user(&config, ifr->ifr_data, sizeof(config)))
		return -EFAULT;

	rc = ena_set_timestamp_config_internal(adapter, &config);
	if (rc) {
		netdev_err(adapter->netdev,
			   "Unable to set HW timestamp configuration, error = %d\n",
			   rc);
		return rc;
	}

	return copy_to_user(ifr->ifr_data, &config, sizeof(config)) ? -EFAULT : 0;
}

#ifdef SIOCGHWTSTAMP
static int ena_get_timestamp_config(struct ena_adapter *adapter, struct ifreq *ifr)
{
	if (!ena_com_hw_timestamping_supported(adapter->ena_dev))
		return -EOPNOTSUPP;

	return copy_to_user(ifr->ifr_data, &adapter->hw_ts_state.ts_cfg,
			    sizeof(adapter->hw_ts_state.ts_cfg)) ? -EFAULT : 0;
}

#endif /* SIOCGHWTSTAMP */
static int ena_ioctl(struct net_device *dev, struct ifreq *ifr, int cmd)
{
	struct ena_adapter *adapter = netdev_priv(dev);

	switch (cmd) {
	case SIOCSHWTSTAMP:
		return ena_set_timestamp_config(adapter, ifr);
#ifdef SIOCGHWTSTAMP
	case SIOCGHWTSTAMP:
		return ena_get_timestamp_config(adapter, ifr);
#endif /* SIOCGHWTSTAMP */
	default:
		return -EOPNOTSUPP;
	}
}

#ifdef ENA_HAVE_NDO_HWTSTAMP
static int ena_hwtstamp_get(struct net_device *dev,
			    struct kernel_hwtstamp_config *kernel_config)
{
	struct ena_adapter *adapter = netdev_priv(dev);

	if (!ena_com_hw_timestamping_supported(adapter->ena_dev))
		return -EOPNOTSUPP;

	kernel_config->flags = 0;
	kernel_config->tx_type = adapter->hw_ts_state.ts_cfg.tx_type;
	kernel_config->rx_filter = adapter->hw_ts_state.ts_cfg.rx_filter;

	return 0;
}

static int ena_hwtstamp_set(struct net_device *dev,
			    struct kernel_hwtstamp_config *kernel_config,
			    struct netlink_ext_ack *extack)
{
	struct ena_adapter *adapter = netdev_priv(dev);
	struct hwtstamp_config config;
	int rc;

	config.flags = 0;
	config.tx_type = kernel_config->tx_type;
	config.rx_filter = kernel_config->rx_filter;

	rc = ena_set_timestamp_config_internal(adapter, &config);
	if (rc)
		netdev_err(adapter->netdev,
			   "Unable to set HW timestamp configuration, error: %d\n",
			   rc);

	return rc;
}

#endif /* ENA_HAVE_NDO_HWTSTAMP */
static const struct net_device_ops ena_netdev_ops = {
	.ndo_open		= ena_open,
	.ndo_stop		= ena_close,
	.ndo_start_xmit		= ena_start_xmit,
	.ndo_get_stats64	= ena_get_stats64,
#ifdef HAVE_NDO_TX_TIMEOUT_STUCK_QUEUE_PARAMETER
	.ndo_tx_timeout		= ena_tx_timeout,
#else
	.ndo_tx_timeout		= ena_find_and_timeout_queue,
#endif
	.ndo_change_mtu		= ena_change_mtu,
#ifdef	HAVE_SET_RX_MODE
	.ndo_set_rx_mode	= ena_set_rx_mode,
#endif
	.ndo_validate_addr	= eth_validate_addr,
#ifdef ENA_BUSY_POLL_SUPPORT
	.ndo_busy_poll		= ena_busy_poll,
#endif
#ifdef ENA_XDP_SUPPORT
	.ndo_bpf		= ena_xdp,
	.ndo_xdp_xmit		= ena_xdp_xmit,
#ifdef ENA_AF_XDP_SUPPORT
	.ndo_xsk_wakeup         = ena_xdp_xsk_wakeup,
#endif /* ENA_AF_XDP_SUPPORT */
#endif /* ENA_XDP_SUPPORT */
#ifdef CONFIG_RFS_ACCEL
	.ndo_rx_flow_steer	= ena_rx_flow_steer,
#endif /* CONFIG_RFS_ACCEL */
#ifdef ENA_HAVE_NDO_ETH_IOCTL
	.ndo_eth_ioctl		= ena_ioctl,
#else
	.ndo_do_ioctl		= ena_ioctl,
#endif /* ENA_HAVE_NDO_ETH_IOCTL */
#ifdef ENA_HAVE_NDO_HWTSTAMP
	.ndo_hwtstamp_get	= ena_hwtstamp_get,
	.ndo_hwtstamp_set	= ena_hwtstamp_set
#endif /* ENA_HAVE_NDO_HWTSTAMP */
};

#ifdef ENA_HAVE_NETDEV_QUEUE_STATS
static void ena_accumulate_stats_rx(struct ena_ring *rx_ring,
				    struct netdev_queue_stats_rx *stats)
{
	u64 bytes, packets, alloc_fail, csum_bad;
	unsigned int start;

	do {
		start = ena_u64_stats_fetch_begin(&rx_ring->syncp);
		bytes = rx_ring->rx_stats.bytes;
		packets = rx_ring->rx_stats.cnt;
		alloc_fail = rx_ring->rx_stats.skb_alloc_fail +
			     rx_ring->rx_stats.page_alloc_fail;
		csum_bad = rx_ring->rx_stats.csum_bad;
	} while (ena_u64_stats_fetch_retry(&rx_ring->syncp, start));

	stats->bytes += bytes;
	stats->packets += packets;
	stats->alloc_fail += alloc_fail;
	stats->csum_bad += csum_bad;
}

static void ena_get_queue_stats_rx(struct net_device *netdev, int qid,
				   struct netdev_queue_stats_rx *stats)
{
	struct ena_adapter *adapter = netdev_priv(netdev);
	struct ena_ring *rx_ring = &adapter->rx_ring[qid];

	/* Unreported stats are initialized to 0xff */
	stats->bytes = 0;
	stats->packets = 0;
	stats->alloc_fail = 0;
	stats->csum_bad = 0;
	ena_accumulate_stats_rx(rx_ring, stats);
}

static void ena_accumulate_stats_tx(struct ena_ring *tx_ring,
				    struct netdev_queue_stats_tx *stats)
{
	u64 bytes, packets, stop, wake;
	unsigned int start;

	do {
		start = ena_u64_stats_fetch_begin(&tx_ring->syncp);
		bytes = tx_ring->tx_stats.bytes;
		packets = tx_ring->tx_stats.cnt;
		stop = tx_ring->tx_stats.queue_stop;
		wake = tx_ring->tx_stats.queue_wakeup;
	} while (ena_u64_stats_fetch_retry(&tx_ring->syncp, start));

	stats->bytes += bytes;
	stats->packets += packets;
	stats->stop += stop;
	stats->wake += wake;
}

static void ena_get_queue_stats_tx(struct net_device *netdev, int qid,
				   struct netdev_queue_stats_tx *stats)
{
	struct ena_adapter *adapter = netdev_priv(netdev);
	struct ena_ring *tx_ring = &adapter->tx_ring[qid];

	/* Unreported stats are initialized to 0xff */
	stats->bytes = 0;
	stats->packets = 0;
	stats->stop = 0;
	stats->wake = 0;
	ena_accumulate_stats_tx(tx_ring, stats);
}

static void ena_get_base_stats(struct net_device *netdev,
			       struct netdev_queue_stats_rx *rx,
			       struct netdev_queue_stats_tx *tx)
{
	struct ena_adapter *adapter = netdev_priv(netdev);
	unsigned int start;
	int i;

	do {
		start = ena_u64_stats_fetch_begin(&adapter->syncp);
		rx->hw_drops = adapter->dev_stats.ka_stats.rx_drops +
			       adapter->persistent_ka_stats.rx_drops;
		rx->hw_drop_overruns = adapter->dev_stats.ka_stats.rx_overruns +
				       adapter->persistent_ka_stats.rx_overruns;
		tx->hw_drops = adapter->dev_stats.ka_stats.tx_drops +
			       adapter->persistent_ka_stats.tx_drops;
	} while (ena_u64_stats_fetch_retry(&adapter->syncp, start));

	/* Count inactive queues stats, as they will not be called by
	 * ena_get_queue_stats
	 */
	rx->bytes = 0;
	rx->packets = 0;
	rx->alloc_fail = 0;
	rx->csum_bad = 0;
	tx->bytes = 0;
	tx->packets = 0;
	tx->stop = 0;
	tx->wake = 0;

	for (i = adapter->num_io_queues; i < adapter->max_num_io_queues; i++) {
		ena_accumulate_stats_tx(&adapter->tx_ring[i], tx);
		ena_accumulate_stats_rx(&adapter->rx_ring[i], rx);
	}
}

static const struct netdev_stat_ops ena_stat_ops = {
	.get_queue_stats_rx	= ena_get_queue_stats_rx,
	.get_queue_stats_tx	= ena_get_queue_stats_tx,
	.get_base_stats		= ena_get_base_stats,
};

#endif /* ENA_HAVE_NETDEV_QUEUE_STATS */
static int ena_calc_io_queue_size(struct ena_adapter *adapter,
				  struct ena_com_dev_get_features_ctx *get_feat_ctx)
{
	u32 max_tx_queue_size, max_rx_queue_size, tx_queue_size;
	struct ena_com_dev *ena_dev = adapter->ena_dev;

	/* If this function is called after driver load, the ring sizes have already
	 * been configured. Take it into account when recalculating ring size.
	 */
	if (adapter->tx_ring->ring_size) {
		tx_queue_size = adapter->tx_ring->ring_size;
	} else if (adapter->llq_hdr_size_policy == ENA_LLQ_HEADER_SIZE_POLICY_LARGE &&
		   ena_dev_is_llq(ena_dev)) {
		tx_queue_size = ENA_DEFAULT_WIDE_LLQ_RING_SIZE;
	} else {
		tx_queue_size = ENA_DEFAULT_RING_SIZE;
	}

	if (adapter->rx_ring->ring_size)
		rx_queue_size = adapter->rx_ring->ring_size;

	if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
		struct ena_admin_queue_ext_feature_fields *max_queue_ext =
			&get_feat_ctx->max_queue_ext.max_queue_ext;
		max_rx_queue_size = min_t(u32, max_queue_ext->max_rx_cq_depth,
					  max_queue_ext->max_rx_sq_depth);
		max_tx_queue_size = max_queue_ext->max_tx_cq_depth;

		if (ena_dev_is_llq(ena_dev))
			max_tx_queue_size = min_t(u32, max_tx_queue_size,
						  ena_com_get_llq_max_depth(ena_dev));
		else
			max_tx_queue_size = min_t(u32, max_tx_queue_size,
						  max_queue_ext->max_tx_sq_depth);

		adapter->max_tx_sgl_size = min_t(u16, ENA_PKT_MAX_BUFS,
						 max_queue_ext->max_per_packet_tx_descs);
		adapter->max_rx_sgl_size = min_t(u16, ENA_PKT_MAX_BUFS,
						 max_queue_ext->max_per_packet_rx_descs);
	} else {
		struct ena_admin_queue_feature_desc *max_queues =
			&get_feat_ctx->max_queues;
		max_rx_queue_size = min_t(u32, max_queues->max_cq_depth,
					  max_queues->max_sq_depth);
		max_tx_queue_size = max_queues->max_cq_depth;

		if (ena_dev_is_llq(ena_dev))
			max_tx_queue_size = min_t(u32, max_tx_queue_size,
						  ena_com_get_llq_max_depth(ena_dev));
		else
			max_tx_queue_size = min_t(u32, max_tx_queue_size,
						  max_queues->max_sq_depth);

		adapter->max_tx_sgl_size = min_t(u16, ENA_PKT_MAX_BUFS,
						 max_queues->max_packet_tx_descs);
		adapter->max_rx_sgl_size = min_t(u16, ENA_PKT_MAX_BUFS,
						 max_queues->max_packet_rx_descs);
	}

	if (adapter->llq_hdr_size_policy == ENA_LLQ_HEADER_SIZE_POLICY_LARGE) {
		if (ena_dev_is_llq(ena_dev)) {
			u32 max_wide_llq_size = max_tx_queue_size;
			u16 max_wide_depth = ena_com_get_llq_max_wide_depth(ena_dev);

			if (max_wide_depth == 0) {
				/* if there is no large llq max depth from device, we divide
				 * the queue size by 2, leaving the amount of memory
				 * used by the queues unchanged.
				 */
				max_wide_llq_size /= 2;
			} else if (max_wide_depth < max_wide_llq_size) {
				max_wide_llq_size = max_wide_depth;
			}
			if (max_wide_llq_size != max_tx_queue_size) {
				max_tx_queue_size = max_wide_llq_size;
				dev_info(&adapter->pdev->dev,
					 "Forcing large headers and decreasing maximum TX queue size to %d\n",
					 max_tx_queue_size);
			}
		} else {
			dev_err(&adapter->pdev->dev,
				"Forcing large headers failed: LLQ is disabled or device does not support large headers\n");

			adapter->llq_hdr_size_policy =
				ENA_LLQ_HEADER_SIZE_POLICY_NORMAL;
		}
	}

	max_tx_queue_size = rounddown_pow_of_two(max_tx_queue_size);
	max_rx_queue_size = rounddown_pow_of_two(max_rx_queue_size);

	if (max_tx_queue_size < ENA_MIN_TX_RING_SIZE) {
		netdev_err(adapter->netdev, "Device max TX queue size: %d < minimum: %d\n",
			   max_tx_queue_size, ENA_MIN_TX_RING_SIZE);
		return -EINVAL;
	}

	if (max_rx_queue_size < ENA_MIN_RX_RING_SIZE) {
		netdev_err(adapter->netdev, "Device max RX queue size: %d < minimum: %d\n",
			   max_rx_queue_size, ENA_MIN_RX_RING_SIZE);
		return -EINVAL;
	}

	tx_queue_size = clamp_val(tx_queue_size, ENA_MIN_TX_RING_SIZE,
				  max_tx_queue_size);
	rx_queue_size = clamp_val(rx_queue_size, ENA_MIN_RX_RING_SIZE,
				  max_rx_queue_size);

	tx_queue_size = rounddown_pow_of_two(tx_queue_size);
	rx_queue_size = rounddown_pow_of_two(rx_queue_size);

	adapter->max_tx_ring_size  = max_tx_queue_size;
	adapter->max_rx_ring_size = max_rx_queue_size;
	adapter->requested_tx_ring_size = tx_queue_size;
	adapter->requested_rx_ring_size = rx_queue_size;

	return 0;
}

static int ena_device_validate_params(struct ena_adapter *adapter,
				      struct ena_com_dev_get_features_ctx *get_feat_ctx)
{
	struct net_device *netdev = adapter->netdev;
	int rc;

	rc = ether_addr_equal(get_feat_ctx->dev_attr.mac_addr,
			      adapter->mac_addr);
	if (!rc) {
		netif_err(adapter, drv, netdev,
			  "Error, mac address are different\n");
		return -EINVAL;
	}

	if (get_feat_ctx->dev_attr.max_mtu < netdev->mtu) {
		netif_err(adapter, drv, netdev,
			  "Error, device max mtu is smaller than netdev MTU\n");
		return -EINVAL;
	}

	return 0;
}

static void ena_set_forced_llq_size_policy(struct ena_adapter *adapter)
{
	/* policy will be set according to device recommendation unless user
	 * forced either large/normal size
	 */
	if (force_large_llq_header != FORCE_LARGE_LLQ_HEADER_UNINIT_VALUE) {
		/* user selection is prioritized on top of device recommendation */
		adapter->llq_hdr_size_policy = force_large_llq_header ?
					       ENA_LLQ_HEADER_SIZE_POLICY_LARGE :
					       ENA_LLQ_HEADER_SIZE_POLICY_NORMAL;
	}
}

static void ena_set_forced_llq_placement_policy(struct ena_adapter *adapter)
{
	/* user selection is prioritized on top of the default policy */
	switch (force_llq_policy_mode) {
	case FORCE_LLQ_POLICY_MODE_HOST_LLQ:
		adapter->requested_placement_policy =
			ENA_ADMIN_PLACEMENT_POLICY_HOST_LLQ;
		break;
	case FORCE_LLQ_POLICY_MODE_DEVICE_LLQ:
		adapter->requested_placement_policy =
			ENA_ADMIN_PLACEMENT_POLICY_DEVICE_LLQ;
		break;
	case FORCE_LLQ_POLICY_MODE_AUTO:
		/* Force nothing, use the default policy */
		break;
	default:
		dev_warn(&adapter->pdev->dev,
			 "Invalid force_llq_policy_mode %d, using the default policy\n",
			 force_llq_policy_mode);
		break;
	}
}

static void ena_set_llq_configurations(struct ena_adapter *adapter,
				       struct ena_llq_configurations *llq_config,
				       struct ena_admin_feature_llq_desc *llq)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	bool use_large_llq;

	llq_config->llq_header_location = ENA_ADMIN_INLINE_HEADER;
	llq_config->llq_stride_ctrl = ENA_ADMIN_MULTIPLE_DESCS_PER_ENTRY;
	llq_config->llq_num_decs_before_header = ENA_ADMIN_LLQ_NUM_DESCS_BEFORE_HEADER_2;

	adapter->large_llq_header_supported =
		!!(ena_dev->supported_features & BIT(ENA_ADMIN_LLQ));
	adapter->large_llq_header_supported &=
		!!(llq->entry_size_ctrl_supported &
			ENA_ADMIN_LIST_ENTRY_SIZE_256B);

	use_large_llq =
		adapter->llq_hdr_size_policy != ENA_LLQ_HEADER_SIZE_POLICY_NORMAL;
	use_large_llq &= adapter->large_llq_header_supported;

	if (adapter->llq_hdr_size_policy == ENA_LLQ_HEADER_SIZE_POLICY_UNSPECIFIED)
		use_large_llq &= (llq->entry_size_recommended == ENA_ADMIN_LIST_ENTRY_SIZE_256B);

	if (!use_large_llq) {
		llq_config->llq_ring_entry_size = ENA_ADMIN_LIST_ENTRY_SIZE_128B;
		llq_config->llq_ring_entry_size_value = 128;
		adapter->llq_hdr_size_policy = ENA_LLQ_HEADER_SIZE_POLICY_NORMAL;
	} else {
		llq_config->llq_ring_entry_size = ENA_ADMIN_LIST_ENTRY_SIZE_256B;
		llq_config->llq_ring_entry_size_value = 256;
		adapter->llq_hdr_size_policy = ENA_LLQ_HEADER_SIZE_POLICY_LARGE;
	}
}

static void ena_set_queues_placement_policy(struct pci_dev *pdev,
					    struct ena_com_dev *ena_dev,
					    struct ena_admin_feature_llq_desc *llq,
					    struct ena_llq_configurations *llq_default_configurations)
{
	struct ena_adapter *adapter = pci_get_drvdata(pdev);
	int rc;

	ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;

	if (!(ena_dev->supported_features & BIT(ENA_ADMIN_LLQ))) {
		dev_warn(&pdev->dev,
			"LLQ is not supported. Fallback to host mode policy.\n");
		return;
	}

	rc = ena_com_config_llq_mode(ena_dev, llq, llq_default_configurations,
				     !!ena_dev->mem_bar);
	if (unlikely(rc)) {
		dev_err(&pdev->dev,
			"Failed to configure the LLQ mode. Fallback to host mode policy.\n");
		return;
	}

	/* Check for user request override */
	if (adapter->requested_placement_policy != ENA_ADMIN_PLACEMENT_POLICY_INVALID &&
	    (adapter->requested_placement_policy != ena_dev->tx_mem_queue_type)) {
		switch (adapter->requested_placement_policy) {
		case ENA_ADMIN_PLACEMENT_POLICY_DEVICE_LLQ:
			if (ena_com_device_llq_mode_supported(ena_dev)) {
				ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_DEVICE_LLQ;
			} else {
				dev_warn(&pdev->dev,
					 "Device LLQ mode is not supported, staying in Host LLQ mode.\n");
				/* Drop the rejected request so that a later
				 * reset does not apply it.
				 */
				adapter->requested_placement_policy =
					ENA_ADMIN_PLACEMENT_POLICY_INVALID;
			}
			break;
		case ENA_ADMIN_PLACEMENT_POLICY_HOST_LLQ:
			if (ena_com_host_llq_mode_supported(ena_dev)) {
				ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST_LLQ;
			} else {
				dev_warn(&pdev->dev,
					 "Host LLQ mode is not supported, staying in Device LLQ mode.\n");
				/* Drop the rejected request so that a later
				 * reset does not apply it.
				 */
				adapter->requested_placement_policy =
					ENA_ADMIN_PLACEMENT_POLICY_INVALID;
			}
			break;
		default:
			break;
		}
	}
}

static int ena_map_llq_mem_bar(struct pci_dev *pdev, struct ena_com_dev *ena_dev,
			       int bars)
{
	bool has_mem_bar = !!(bars & BIT(ENA_MEM_BAR));

	if (!has_mem_bar)
		return 0;

	ena_dev->mem_bar = devm_ioremap_wc(&pdev->dev,
					   pci_resource_start(pdev, ENA_MEM_BAR),
					   pci_resource_len(pdev, ENA_MEM_BAR));

	if (!ena_dev->mem_bar)
		return -EFAULT;

	return 0;
}

static int ena_device_init(struct ena_adapter *adapter, struct pci_dev *pdev,
			   struct ena_com_dev_get_features_ctx *get_feat_ctx,
			   bool *wd_state)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	struct net_device *netdev = adapter->netdev;
	struct ena_llq_configurations llq_config;
	netdev_features_t prev_netdev_features;
	struct device *dev = &pdev->dev;
	bool readless_supported;
	int dma_width, rc;
	u32 aenq_groups;

	rc = ena_com_mmio_reg_read_request_init(ena_dev);
	if (unlikely(rc)) {
		dev_err(dev, "Failed to init mmio read less\n");
		return rc;
	}

	/* The PCIe configuration space revision id indicate if mmio reg
	 * read is disabled
	 */
	readless_supported = !(pdev->revision & ENA_MMIO_DISABLE_REG_READ);
	ena_com_set_mmio_read_mode(ena_dev, readless_supported);

	rc = ena_com_dev_reset(ena_dev, ENA_REGS_RESET_NORMAL);
	if (rc) {
		dev_err(dev, "Can not reset device\n");
		goto err_mmio_read_less;
	}

	rc = ena_com_validate_version(ena_dev);
	if (rc) {
		dev_err(dev, "Device version is too low\n");
		goto err_mmio_read_less;
	}

	dma_width = ena_com_get_dma_width(ena_dev);
	if (unlikely(dma_width < 0)) {
		dev_err(dev, "Invalid dma width value %d", dma_width);
		rc = dma_width;
		goto err_mmio_read_less;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 13, 0)
	rc = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(dma_width));
	if (rc) {
		dev_err(dev, "dma_set_mask_and_coherent failed %d\n", rc);
		goto err_mmio_read_less;
	}
#else
	rc = pci_set_dma_mask(pdev, DMA_BIT_MASK(dma_width));
	if (rc) {
		dev_err(dev, "pci_set_dma_mask failed %d\n", rc);
		goto err_mmio_read_less;
	}

	rc = pci_set_consistent_dma_mask(pdev, DMA_BIT_MASK(dma_width));
	if (rc) {
		dev_err(dev, "err_pci_set_consistent_dma_mask failed %d\n",
			rc);
		goto err_mmio_read_less;
	}
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(3, 13, 0) */

	ena_devlink_params_get(adapter->devlink);

	/* ENA admin level init */
	rc = ena_com_admin_init(ena_dev, &aenq_handlers);
	if (unlikely(rc)) {
		dev_err(dev,
			"Can not initialize ena admin queue with device\n");
		goto err_mmio_read_less;
	}

	/* To enable the msix interrupts the driver needs to know the number
	 * of queues. So the driver uses polling mode to retrieve this
	 * information
	 */
	ena_com_set_admin_polling_mode(ena_dev, true);

	ena_config_host_info(ena_dev, pdev);

	/* Get Device Attributes*/
	rc = ena_com_get_dev_attr_feat(ena_dev, get_feat_ctx);
	if (rc) {
		dev_err(dev, "Cannot get attribute for ena device rc=%d\n", rc);
		goto err_admin_init;
	}

	/* Try to turn all the available aenq groups */
	aenq_groups = BIT(ENA_ADMIN_LINK_CHANGE) |
		BIT(ENA_ADMIN_FATAL_ERROR) |
		BIT(ENA_ADMIN_WARNING) |
		BIT(ENA_ADMIN_NOTIFICATION) |
		BIT(ENA_ADMIN_KEEP_ALIVE) |
		BIT(ENA_ADMIN_CONF_NOTIFICATIONS) |
		BIT(ENA_ADMIN_DEVICE_REQUEST_RESET);

	aenq_groups &= get_feat_ctx->aenq.supported_groups;

	rc = ena_com_set_aenq_config(ena_dev, aenq_groups);
	if (rc) {
		dev_err(dev, "Cannot configure aenq groups rc= %d\n", rc);
		goto err_admin_init;
	}

	*wd_state = !!(aenq_groups & BIT(ENA_ADMIN_KEEP_ALIVE));

	ena_set_llq_configurations(adapter, &llq_config, &get_feat_ctx->llq);

	ena_set_queues_placement_policy(pdev, ena_dev, &get_feat_ctx->llq,
					&llq_config);

	rc = ena_calc_io_queue_size(adapter, get_feat_ctx);
	if (unlikely(rc))
		goto err_admin_init;

	if (ena_dev_is_llq(ena_dev))
		dev_info(&pdev->dev, "ENA Large LLQ is %s\n",
			 adapter->llq_hdr_size_policy ==
			 ENA_LLQ_HEADER_SIZE_POLICY_LARGE ?
			 "enabled" : "disabled");

	/* Turned on features shouldn't change due to reset. */
	prev_netdev_features = adapter->netdev->features;
	ena_set_dev_offloads(get_feat_ctx, adapter);
	adapter->netdev->features = prev_netdev_features;

	rc = ena_phc_init(adapter);
	if (unlikely(rc && (rc != -EOPNOTSUPP)))
		netdev_err(netdev, "Failed initializing PHC, error: %d\n", rc);

	rc = ena_com_get_hw_timestamping_support(ena_dev, &adapter->hw_ts_state.hw_tx_supported,
						 &adapter->hw_ts_state.hw_rx_supported);
	if (unlikely(rc && (rc != -EOPNOTSUPP))) {
		netdev_err(netdev, "Failed to get HW timestamping support, error: %d\n", rc);
		goto err_phc_destroy;
	}

	return 0;

err_phc_destroy:
	ena_phc_destroy(adapter);
err_admin_init:
	ena_com_abort_admin_commands(ena_dev);
	ena_com_wait_for_abort_completion(ena_dev);
	ena_com_delete_host_info(ena_dev);
	ena_com_admin_destroy(ena_dev);
err_mmio_read_less:
	ena_com_mmio_reg_read_request_destroy(ena_dev);

	return rc;
}

static int ena_enable_msix_and_set_admin_interrupts(struct ena_adapter *adapter)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	struct device *dev = &adapter->pdev->dev;
	int rc;

	rc = ena_enable_msix(adapter);
	if (rc) {
		dev_err(dev, "Can not reserve msix vectors\n");
		return rc;
	}

	ena_setup_mgmnt_intr(adapter);

	rc = ena_request_mgmnt_irq(adapter);
	if (rc) {
		dev_err(dev, "Can not setup management interrupts\n");
		goto err_disable_msix;
	}

	ena_com_set_admin_polling_mode(ena_dev, false);

	ena_com_admin_aenq_enable(ena_dev);

	return 0;

err_disable_msix:
	ena_disable_msix(adapter);

	return rc;
}

int ena_destroy_device(struct ena_adapter *adapter, bool graceful)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	struct net_device *netdev = adapter->netdev;
	bool dev_up;
	int rc = 0;

	if (!test_bit(ENA_FLAG_DEVICE_RUNNING, &adapter->flags))
		return 0;

	netif_carrier_off(netdev);

#ifdef ENA_HAVE_DEL_TIMER
	del_timer_sync(&adapter->timer_service);
#else
	timer_delete_sync(&adapter->timer_service);
#endif /* ENA_HAVE_DEL_TIMER */

	dev_up = test_bit(ENA_FLAG_DEV_UP, &adapter->flags);
	adapter->dev_up_before_reset = dev_up;
	if (!graceful)
		ena_com_set_admin_running_state(ena_dev, false);

	if (dev_up)
		ena_down(adapter);

	/* Stop the device from sending AENQ events (in case reset flag is set
	 *  and device is up, ena_down() already reset the device.
	 */
	if (!(test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags) && dev_up)) {
		ena_save_persistent_stats(adapter);
		rc = ena_com_dev_reset(ena_dev, ena_get_reset_reason(adapter));
	}

	ena_free_mgmnt_irq(adapter);

	ena_disable_msix(adapter);

	ena_com_abort_admin_commands(ena_dev);

	ena_com_wait_for_abort_completion(ena_dev);

	ena_com_admin_destroy(ena_dev);

	ena_phc_destroy(adapter);

	ena_com_mmio_reg_read_request_destroy(ena_dev);

	/* return reset reason to default value */
	ena_set_reset_reason(adapter, ENA_REGS_RESET_NORMAL);

	clear_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags);
	clear_bit(ENA_FLAG_DEVICE_RUNNING, &adapter->flags);

	return rc;
}

int ena_restore_device(struct ena_adapter *adapter)
{
	struct ena_com_dev_get_features_ctx get_feat_ctx;
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	struct pci_dev *pdev = adapter->pdev;
	struct ena_ring *txr;
	bool wd_state;
	int rc, i;

	set_bit(ENA_FLAG_ONGOING_RESET, &adapter->flags);
	rc = ena_device_init(adapter, adapter->pdev, &get_feat_ctx, &wd_state);
	if (rc) {
		dev_err(&pdev->dev, "Can not initialize device\n");
		goto err;
	}
	adapter->wd_state = wd_state;

	for (i = 0 ; i < adapter->num_io_queues; i++) {
		txr = &adapter->tx_ring[i];
		txr->tx_mem_queue_type = ena_dev->tx_mem_queue_type;
		txr->tx_max_header_size = ena_dev->tx_max_header_size;
	}

	rc = ena_device_validate_params(adapter, &get_feat_ctx);
	if (rc) {
		dev_err(&pdev->dev, "Validation of device parameters failed\n");
		goto err_device_destroy;
	}

	rc = ena_enable_msix_and_set_admin_interrupts(adapter);
	if (rc) {
		dev_err(&pdev->dev, "Enable MSI-X failed\n");
		goto err_device_destroy;
	}

	rc = ena_flow_steering_restore(adapter, get_feat_ctx.dev_attr.flow_steering_max_entries);
	if (rc && (rc != -EOPNOTSUPP)) {
		dev_err(&pdev->dev, "Failed to restore flow steering rules\n");
		goto err_disable_msix;
	}

	/* Restore HW packet timestamp configuration, if requested */
	rc = ena_configure_hw_timestamping(adapter);
	if (rc && (rc != -EOPNOTSUPP)) {
		dev_err(&pdev->dev, "Failed to restore HW timestamping configuration\n");
		goto err_disable_msix;
	}

	/* If the interface was up before the reset bring it up */
	if (adapter->dev_up_before_reset) {
		rc = ena_up(adapter);
		if (rc) {
			dev_err(&pdev->dev, "Failed to create I/O queues\n");
			goto err_disable_msix;
		}
	}

	set_bit(ENA_FLAG_DEVICE_RUNNING, &adapter->flags);

	clear_bit(ENA_FLAG_ONGOING_RESET, &adapter->flags);
	if (test_bit(ENA_FLAG_LINK_UP, &adapter->flags))
		netif_carrier_on(adapter->netdev);

	mod_timer(&adapter->timer_service, round_jiffies(jiffies + HZ));
	adapter->last_keep_alive_jiffies = jiffies;

	return 0;
err_disable_msix:
	ena_free_mgmnt_irq(adapter);
	ena_disable_msix(adapter);
err_device_destroy:
	ena_com_abort_admin_commands(ena_dev);
	ena_com_wait_for_abort_completion(ena_dev);
	ena_set_reset_reason(adapter, ENA_REGS_RESET_DRIVER_INVALID_STATE);
	ena_update_reset_info_invalid_state(adapter);
	ena_write_to_debug_area(adapter);
	ena_com_dev_reset(ena_dev, ENA_REGS_RESET_DRIVER_INVALID_STATE);
	ena_com_admin_destroy(ena_dev);
	ena_phc_destroy(adapter);
	ena_com_mmio_reg_read_request_destroy(ena_dev);
err:
	clear_bit(ENA_FLAG_DEVICE_RUNNING, &adapter->flags);
	clear_bit(ENA_FLAG_ONGOING_RESET, &adapter->flags);
	dev_err(&pdev->dev, "Restore attempt failed.\n");

	return rc;
}

static void ena_fw_reset_device(struct work_struct *work)
{
	int rc = 0;

	struct ena_adapter *adapter =
		container_of(work, struct ena_adapter, reset_task);

	rtnl_lock();

	if (likely(test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags))) {
		netif_err(adapter, drv, adapter->netdev, "Trigger reset is on\n");

		/* This memory barrier ensures reset_reason is read after reset flag,
		 * to comply with write order of these two in ena_reset_device()
		 * and make sure up to date value of reset_reason is read
		 */
		smp_rmb();

		if (ena_get_reset_reason(adapter) != ENA_REGS_RESET_NORMAL)
			ena_dump_stats_to_log(adapter);

		rc |= ena_destroy_device(adapter, false);
		rc |= ena_restore_device(adapter);
		adapter->dev_stats.reset_fail += !!rc;

		dev_err(&adapter->pdev->dev,
			"Device reset completed, status: %d, Driver info: %s\n",
			rc, driver_info);
	}

	rtnl_unlock();
}

static int check_for_rx_interrupt_queue(struct ena_adapter *adapter,
					struct ena_ring *rx_ring)
{
	struct ena_napi *ena_napi = container_of(rx_ring->napi, struct ena_napi, napi);

	if (likely(READ_ONCE(ena_napi->last_intr_jiffies) != 0))
		return 0;

	if (ena_com_rx_cq_empty(rx_ring->ena_com_io_cq))
		return 0;

	rx_ring->no_interrupt_event_cnt++;

	if (rx_ring->no_interrupt_event_cnt == ENA_MAX_NO_INTERRUPT_ITERATIONS) {
		netif_err(adapter, rx_err, adapter->netdev,
			  "Potential MSIX issue on Rx side Queue = %d. Reset the device\n",
			  rx_ring->qid);

		ena_reset_device(adapter, ENA_REGS_RESET_MISS_FIRST_INTERRUPT);
		return -EIO;
	}

	return 0;
}

static void check_cdesc_in_tx_cq(struct ena_adapter *adapter,
				 struct ena_ring *tx_ring,
				 enum ena_regs_reset_reason_types *reset_reason,
				 bool missing_first_interrupt)
{
	struct net_device *netdev = adapter->netdev;
	struct ena_tx_buffer *tx_buf;
	int rc, i, missed_tx = 0;
	u64 hw_timestamp = 0;
	u16 req_id = 0;

	rc = ena_com_tx_comp_metadata_get(tx_ring->ena_com_io_cq,
					  &req_id,
					  &hw_timestamp);
	switch (rc) {
	case -EAGAIN:
		netif_err(adapter, tx_err, netdev, "No completion descriptors found in CQ %d",
			  tx_ring->qid);
		*reset_reason = ENA_REGS_RESET_MISS_TX_CMPL;
		return;
	case -EFAULT:
	case -EINVAL:
		handle_tx_comp_poll_error(tx_ring, req_id, rc);
		return;
	default:
		break;
	}

	/* TX CQ has cdescs */
	for (i = 0; i < tx_ring->ring_size; i++) {
		tx_buf = &tx_ring->tx_buffer_info[req_id];

		if (tx_buf->timed_out)
			missed_tx++;

		rc = ena_com_tx_comp_metadata_get(tx_ring->ena_com_io_cq,
						  &req_id, &hw_timestamp);
		if (rc) {
			handle_tx_comp_poll_error(tx_ring, req_id, rc);
			break;
		}
	}

	atomic64_sub(missed_tx, &tx_ring->tx_stats.pending_timedout_pkts);
	missed_tx = atomic64_read(&tx_ring->tx_stats.pending_timedout_pkts);

	if (missed_tx)
		*reset_reason = ENA_REGS_RESET_MISS_TX_CMPL;
	else if (missing_first_interrupt)
		*reset_reason = ENA_REGS_RESET_MISS_FIRST_INTERRUPT;
	else
		*reset_reason = ENA_REGS_RESET_MISS_INTERRUPT;
}

static void check_pending_pkts_in_txsq(struct ena_ring *tx_ring,
				       int first_index, u32 *new_missed_tx,
				       unsigned long miss_tx_comp_to_jiffies)
{
	struct ena_tx_buffer *tx_buf;
	unsigned long timeout;
	int i;

	for (i = first_index; i < tx_ring->ring_size; i++) {
		tx_buf = &tx_ring->tx_buffer_info[i];
		if (tx_buf->tx_sent_jiffies == 0 || tx_buf->timed_out)
			continue;

		timeout = tx_buf->tx_sent_jiffies + miss_tx_comp_to_jiffies;
		if (time_is_before_jiffies(timeout)) {
			tx_buf->timed_out = true;
			(*new_missed_tx)++;
		}
	}

	atomic64_add(*new_missed_tx, &tx_ring->tx_stats.pending_timedout_pkts);
}

static int check_missing_comp_in_tx_queue(struct ena_adapter *adapter, struct ena_ring *tx_ring)
{
	unsigned long miss_tx_comp_to_jiffies = adapter->missing_tx_completion_to_jiffies;
	struct ena_napi *ena_napi = container_of(tx_ring->napi, struct ena_napi, napi);
	enum ena_regs_reset_reason_types reset_reason = ENA_REGS_RESET_MISS_TX_CMPL;
	unsigned long graceful_timeout, timeout, last_napi, highest_timeout = 0;
	u32 missed_tx_thresh = min_t(u32, adapter->missing_tx_completion_threshold,
				     tx_ring->ring_size / 2);
	unsigned long jiffies_since_last_napi, jiffies_since_last_intr;
	int napi_scheduled, i, missed_tx, curr_napi_scheduled;
	bool is_expired, missing_first_interrupt = false;
	struct net_device *netdev = adapter->netdev;
	int napi_sched_changes = 0, rc = 0;
	struct ena_tx_buffer *tx_buf;
	u32 new_missed_tx = 0;

	/* Read the initial napi sched state and compare during the loop */
	napi_scheduled = !!(READ_ONCE(ena_napi->napi.state) & NAPIF_STATE_SCHED);

	for (i = 0; i < tx_ring->ring_size; i++) {
		tx_buf = &tx_ring->tx_buffer_info[i];
		if (tx_buf->tx_sent_jiffies == 0)
			/* No pending Tx at this location */
			continue;

		timeout = tx_buf->tx_sent_jiffies + miss_tx_comp_to_jiffies;
		graceful_timeout = timeout + miss_tx_comp_to_jiffies;

		/* Checking if current TX ring didn't get first interrupt */
		is_expired = time_is_before_jiffies(graceful_timeout);
		if (unlikely(READ_ONCE(ena_napi->last_intr_jiffies) == 0 && is_expired)) {
			/* If first interrupt is still not received, schedule a reset */
			netif_err(adapter, tx_err, netdev,
				  "Potential MSIX issue on Tx side Queue = %d.\n",
				  tx_ring->qid);
			missing_first_interrupt = true;
			check_pending_pkts_in_txsq(tx_ring, i, &new_missed_tx,
						   miss_tx_comp_to_jiffies);
			rc = -EIO;
			goto out;
		}

		/* Checking if current TX buffer got timeout */
		is_expired = time_is_before_jiffies(timeout);
		if (unlikely(is_expired)) {
			/* Checking if current TX ring got NAPI timeout */
			last_napi = READ_ONCE(tx_ring->tx_stats.last_napi_jiffies);

			jiffies_since_last_napi = jiffies - last_napi;
			jiffies_since_last_intr = jiffies - READ_ONCE(ena_napi->last_intr_jiffies);
			curr_napi_scheduled = !!(READ_ONCE(ena_napi->napi.state) & NAPIF_STATE_SCHED);
			if (jiffies_since_last_napi > miss_tx_comp_to_jiffies && curr_napi_scheduled) {
				/* We suspect napi isn't called because the bottom half is not run.
				 * Require a bigger timeout for these cases.
				 */
				if (time_is_after_jiffies(graceful_timeout))
					continue;

				reset_reason = ENA_REGS_RESET_SUSPECTED_POLL_STARVATION;
			}

			if (tx_buf->timed_out)
				continue;

			/* Add new TX completions which are missed */
			new_missed_tx++;

			netif_dbg(adapter, tx_err, netdev,
				  "TX hasn't completed, qid: %d, index: %d, %u msecs since interrupt, %u msecs since napi, napi scheduled: %d\n",
				  tx_ring->qid, i, jiffies_to_msecs(jiffies_since_last_intr),
				  jiffies_to_msecs(jiffies_since_last_napi), curr_napi_scheduled);

			tx_buf->timed_out = true;

			timeout = jiffies - tx_buf->tx_sent_jiffies;
			if (timeout > highest_timeout)
				highest_timeout = timeout;

			/* Checking if napi sched state changed */
			if (napi_scheduled != curr_napi_scheduled) {
				napi_scheduled = curr_napi_scheduled;
				napi_sched_changes++;
			}
		}
	}

	if (new_missed_tx) {
		curr_napi_scheduled =
			!!(READ_ONCE(ena_napi->napi.state) & NAPIF_STATE_SCHED);
		last_napi = READ_ONCE(tx_ring->tx_stats.last_napi_jiffies);
		jiffies_since_last_napi = jiffies - last_napi;
		jiffies_since_last_intr =
			jiffies - READ_ONCE(ena_napi->last_intr_jiffies);

		/* Checking if napi sched state changed */
		if (napi_scheduled != curr_napi_scheduled)
			napi_sched_changes++;

		netif_notice(adapter, tx_err, netdev,
			     "[1/2] %d new missed TX completions, qid: %d, %u msecs since interrupt, %u msecs since napi, napi scheduled: %d\n",
			     new_missed_tx,
			     tx_ring->qid,
			     jiffies_to_msecs(jiffies_since_last_intr),
			     jiffies_to_msecs(jiffies_since_last_napi),
			     curr_napi_scheduled);
		netif_notice(adapter, tx_err, netdev,
			     "[2/2] qid: %d, highest TX completion pending time (msec): %u, napi sched changes: %d, napi CPU: %d\n",
			     tx_ring->qid,
			     jiffies_to_msecs(highest_timeout),
			     napi_sched_changes,
			     adapter->rx_ring[tx_ring->qid].cpu);
	}

	atomic64_add(new_missed_tx, &tx_ring->tx_stats.pending_timedout_pkts);
	missed_tx = atomic64_read(&tx_ring->tx_stats.pending_timedout_pkts);
	/* Checking if this TX ring missing TX completions have passed the threshold */
	if (unlikely(missed_tx > missed_tx_thresh)) {
		jiffies_since_last_intr = jiffies - READ_ONCE(ena_napi->last_intr_jiffies);
		jiffies_since_last_napi = jiffies - READ_ONCE(tx_ring->tx_stats.last_napi_jiffies);
		netif_err(adapter, tx_err, netdev,
			  "[1/2] Lost TX completions are above threshold (%d > %d), completion timeout: %u (msec), %u msecs since interrupt, %u msecs since napi, qid: %d\n",
			  missed_tx,
			  missed_tx_thresh,
			  jiffies_to_msecs(miss_tx_comp_to_jiffies),
			  jiffies_to_msecs(jiffies_since_last_intr),
			  jiffies_to_msecs(jiffies_since_last_napi),
			  tx_ring->qid);
		netif_err(adapter, tx_err, netdev,
			  "[2/2] qid: %d, napi CPU: %d\n",
			  tx_ring->qid,
			  adapter->rx_ring[tx_ring->qid].cpu);

		if (unlikely(READ_ONCE(ena_napi->last_intr_jiffies) == 0))
			missing_first_interrupt = true;

		rc = -EIO;
	}

out:
	if (rc) {
		netif_err(adapter, tx_err, netdev, "Resetting the device\n");
		/* Set the reset flag to prevent NAPI from running */
		set_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags);
		/* Need to make sure that reset reason is visible to ena_io_poll to prevent it
		 * from accessing CQ concurrently with check_cdesc_in_tx_cq()
		 */
		smp_mb();
		napi_scheduled = !!(READ_ONCE(ena_napi->napi.state) & NAPIF_STATE_SCHED);
		if (!napi_scheduled)
			check_cdesc_in_tx_cq(adapter, tx_ring, &reset_reason,
					     missing_first_interrupt);

		/* Update reset reason */
		ena_reset_device(adapter, reset_reason);
	}

	/* Add the newly discovered missing TX completions */
	ena_increase_stat(&tx_ring->tx_stats.missed_tx, new_missed_tx, &tx_ring->syncp);

	return rc;
}

static void check_for_missing_completions(struct ena_adapter *adapter)
{
	struct ena_ring *tx_ring;
	struct ena_ring *rx_ring;
	int qid, budget, rc;

	/* Make sure the driver doesn't turn the device in other process */
	smp_rmb();

	if (!test_bit(ENA_FLAG_DEV_UP, &adapter->flags))
		return;

	if (test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags))
		return;

	if (adapter->missing_tx_completion_to_jiffies == ENA_HW_HINTS_NO_TIMEOUT)
		return;

	budget = min_t(u32, adapter->num_io_queues, ENA_MONITORED_QUEUES);

	qid = adapter->last_monitored_qid;

	while (budget) {
		qid = (qid + 1) % adapter->num_io_queues;

		tx_ring = &adapter->tx_ring[qid];
		rx_ring = &adapter->rx_ring[qid];

		rc = check_missing_comp_in_tx_queue(adapter, tx_ring);
		if (unlikely(rc))
			return;

		rc = check_for_rx_interrupt_queue(adapter, rx_ring);
		if (unlikely(rc))
			return;

		budget--;
	}

	adapter->last_monitored_qid = qid;
}

/* trigger napi schedule after 2 consecutive detections */
#define EMPTY_RX_REFILL 2
/* For the rare case where the device runs out of Rx descriptors and the
 * napi handler failed to refill new Rx descriptors (due to a lack of memory
 * for example).
 * This case will lead to a deadlock:
 * The device won't send interrupts since all the new Rx packets will be dropped
 * The napi handler won't allocate new Rx descriptors so the device will be
 * able to send new packets.
 *
 * This scenario can happen when the kernel's vm.min_free_kbytes is too small.
 * It is recommended to have at least 512MB, with a minimum of 128MB for
 * constrained environment).
 *
 * When such a situation is detected - Reschedule napi
 */
static void check_for_empty_rx_ring(struct ena_adapter *adapter)
{
	struct ena_ring *rx_ring;
	int i, refill_required;

	if (!test_bit(ENA_FLAG_DEV_UP, &adapter->flags))
		return;

	if (test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags))
		return;

	for (i = 0; i < adapter->num_io_queues; i++) {
		rx_ring = &adapter->rx_ring[i];
#ifdef ENA_AF_XDP_SUPPORT

		/* If using UMEM, app might not provide RX buffers and the ring
		 * can be empty
		 */
		if (ENA_IS_XSK_RING(rx_ring))
			continue;
#endif /* ENA_AF_XDP_SUPPORT */

		refill_required = ena_com_free_q_entries(rx_ring->ena_com_io_sq);
		if (unlikely(refill_required == (rx_ring->ring_size - 1))) {
			rx_ring->empty_rx_queue++;

			if (rx_ring->empty_rx_queue >= EMPTY_RX_REFILL) {
				ena_increase_stat(&rx_ring->rx_stats.empty_rx_ring, 1,
						  &rx_ring->syncp);

				netif_err(adapter, drv, adapter->netdev,
					  "Trigger refill for ring %d\n", i);

				napi_schedule(rx_ring->napi);
				rx_ring->empty_rx_queue = 0;
			}
		} else {
			rx_ring->empty_rx_queue = 0;
		}
	}
}

/* Check for keep alive expiration */
static void check_for_missing_keep_alive(struct ena_adapter *adapter)
{
	enum ena_regs_reset_reason_types reset_reason = ENA_REGS_RESET_KEEP_ALIVE_TO;
	unsigned long keep_alive_expired;

	if (!adapter->wd_state)
		return;

	if (adapter->keep_alive_timeout == ENA_HW_HINTS_NO_TIMEOUT)
		return;

	keep_alive_expired = adapter->last_keep_alive_jiffies +
			     adapter->keep_alive_timeout;
	if (unlikely(time_is_before_jiffies(keep_alive_expired))) {
		unsigned long jiffies_since_last_keep_alive =
			jiffies - adapter->last_keep_alive_jiffies;
		netif_err(adapter, drv, adapter->netdev,
			  "Keep alive watchdog timeout, %u msecs since last keep alive.\n",
			  jiffies_to_msecs(jiffies_since_last_keep_alive));
		if (ena_com_aenq_has_keep_alive(adapter->ena_dev))
			reset_reason = ENA_REGS_RESET_MISSING_ADMIN_INTERRUPT;

		ena_reset_device(adapter, reset_reason);
	}
}

static void check_for_admin_com_state(struct ena_adapter *adapter)
{
	if (unlikely(!ena_com_get_admin_running_state(adapter->ena_dev))) {
		netif_err(adapter, drv, adapter->netdev,
			  "ENA admin queue is not in running state!\n");
		ena_increase_stat(&adapter->dev_stats.admin_q_pause, 1,
				  &adapter->syncp);
		if (ena_com_get_missing_admin_interrupt(adapter->ena_dev))
			ena_reset_device(adapter, ENA_REGS_RESET_MISSING_ADMIN_INTERRUPT);
		else
			ena_reset_device(adapter, ENA_REGS_RESET_ADMIN_TO);
	}
}

static void ena_update_hints(struct ena_adapter *adapter,
			     struct ena_admin_ena_hw_hints *hints)
{
	struct net_device *netdev = adapter->netdev;

	if (hints->admin_completion_tx_timeout)
		adapter->ena_dev->admin_queue.completion_timeout =
			hints->admin_completion_tx_timeout * 1000;

	if (hints->mmio_read_timeout)
		/* convert to usec */
		adapter->ena_dev->mmio_read.reg_read_to =
			hints->mmio_read_timeout * 1000;

	if (hints->missed_tx_completion_count_threshold_to_reset)
		adapter->missing_tx_completion_threshold =
			hints->missed_tx_completion_count_threshold_to_reset;

	if (hints->missing_tx_completion_timeout) {
		if (hints->missing_tx_completion_timeout == ENA_HW_HINTS_NO_TIMEOUT)
			adapter->missing_tx_completion_to_jiffies = ENA_HW_HINTS_NO_TIMEOUT;
		else
			adapter->missing_tx_completion_to_jiffies =
				msecs_to_jiffies(hints->missing_tx_completion_timeout);
	}

	if (hints->netdev_wd_timeout)
		netdev->watchdog_timeo = msecs_to_jiffies(hints->netdev_wd_timeout);

	if (hints->driver_watchdog_timeout) {
		if (hints->driver_watchdog_timeout == ENA_HW_HINTS_NO_TIMEOUT)
			adapter->keep_alive_timeout = ENA_HW_HINTS_NO_TIMEOUT;
		else
			adapter->keep_alive_timeout =
				msecs_to_jiffies(hints->driver_watchdog_timeout);
	}
}

static void check_ring_for_lost_interrupt(struct ena_ring *ring,
					  u64 last_napi_jiffies,
					  bool *lost_interrupt)
{
	struct ena_com_io_cq *ena_com_io_cq = ring->ena_com_io_cq;
	bool is_cq_empty;

	is_cq_empty = (ena_com_io_cq->direction ==
		       ENA_COM_IO_QUEUE_DIRECTION_TX) ?
		       ena_com_tx_cq_empty(ena_com_io_cq) :
		       ena_com_rx_cq_empty(ena_com_io_cq);

	if (!is_cq_empty && !ring->last_checked_is_cq_empty &&
	    last_napi_jiffies == ring->last_checked_last_napi_jiffies)
		*lost_interrupt = true;

	ring->last_checked_last_napi_jiffies = last_napi_jiffies;
	ring->last_checked_is_cq_empty = is_cq_empty;
}

static void check_for_lost_interrupts(struct ena_adapter *adapter)
{
	struct ena_ring *tx_ring, *rx_ring;
	unsigned long last_napi_jiffies;
	struct ena_napi *ena_napi;
	bool lost_interrupt;
	int i;

	if (!test_bit(ENA_FLAG_DEV_UP, &adapter->flags))
		return;

	if (test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags))
		return;

	for (i = 0; i < adapter->num_io_queues; i++) {
		lost_interrupt = false;
		tx_ring = &adapter->tx_ring[i];
		ena_napi = container_of(tx_ring->napi, struct ena_napi, napi);

		/* In order to classify a lost interrupt the following
		 * conditions should be met:
		 * 1. NAPI is not scheduled
		 * 2. The completion queue is not empty now and not in the
		 *    previous check for either rx or tx rings
		 * 3. The last_napi_jiffies hasn't changed since the last check
		 */
		if (!!(READ_ONCE(ena_napi->napi.state) & NAPIF_STATE_SCHED)) {
			/* Reset indication of handled lost interrupt
			 * once ring is back to healthy state
			 */
			ena_napi->lost_interrupt_unmask_handled = false;

			continue;
		}

		last_napi_jiffies =
			READ_ONCE(tx_ring->tx_stats.last_napi_jiffies);
		check_ring_for_lost_interrupt(tx_ring, last_napi_jiffies,
					      &lost_interrupt);

		rx_ring = &adapter->rx_ring[i];
		check_ring_for_lost_interrupt(rx_ring,
					      last_napi_jiffies,
					      &lost_interrupt);

		if (lost_interrupt) {
			/* Send unmask interrupt only one time once identified,
			 * and not in a sequence until handled
			 */
			if (!ena_napi->lost_interrupt_unmask_handled) {
				ena_napi->lost_interrupt_unmask_handled = true;
				ena_unmask_interrupt(tx_ring, rx_ring, true);
				ena_increase_stat(&tx_ring->tx_stats.lost_interrupt,
						  1,
						  &tx_ring->syncp);
			}
		} else {
			/* Reset indication of handled lost interrupt
			 * once ring is back to healthy state
			 */
			ena_napi->lost_interrupt_unmask_handled = false;
		}
	}
}

static void ena_update_host_info(struct ena_admin_host_info *host_info,
				 struct net_device *netdev)
{
	host_info->supported_network_features[0] =
		FIELD_GET(GENMASK_ULL(31, 0), netdev->features);
	host_info->supported_network_features[1] =
		FIELD_GET(GENMASK_ULL(63, 32), netdev->features);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
static void ena_timer_service(struct timer_list *t)
{
	struct ena_adapter *adapter = timer_container_of(adapter, t,
							 timer_service);
#else
static void ena_timer_service(unsigned long data)
{
	struct ena_adapter *adapter = (struct ena_adapter *)data;
#endif
	struct ena_admin_host_info *host_info =
		adapter->ena_dev->host_attr.host_info;

	check_for_missing_keep_alive(adapter);

	check_for_admin_com_state(adapter);

	check_for_lost_interrupts(adapter);

	check_for_missing_completions(adapter);

	check_for_empty_rx_ring(adapter);

	if (host_info)
		ena_update_host_info(host_info, adapter->netdev);

	if (unlikely(test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags))) {
		/* We don't destroy driver resources if we're not able to
		 * communicate with the device. Failure in validating the
		 * version implies unresponsive device.
		 */
		if (ena_com_validate_version(adapter->ena_dev) == -ETIME) {
			netif_err(adapter, drv, adapter->netdev,
				  "FW isn't responsive, skipping reset routine\n");
			mod_timer(&adapter->timer_service, round_jiffies(jiffies + HZ));
			return;
		}

		queue_work(ena_wq, &adapter->reset_task);
		return;
	}

	/* Reset the timer */
	mod_timer(&adapter->timer_service, round_jiffies(jiffies + HZ));
}

static u32 ena_calc_max_io_queue_num(struct pci_dev *pdev,
				     struct ena_com_dev *ena_dev,
				     struct ena_com_dev_get_features_ctx *get_feat_ctx)
{
	u32 io_tx_sq_num, io_tx_cq_num, io_rx_num, max_num_io_queues;

	if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
		struct ena_admin_queue_ext_feature_fields *max_queue_ext =
			&get_feat_ctx->max_queue_ext.max_queue_ext;
		io_rx_num = min_t(u32, max_queue_ext->max_rx_sq_num,
				  max_queue_ext->max_rx_cq_num);

		io_tx_sq_num = max_queue_ext->max_tx_sq_num;
		io_tx_cq_num = max_queue_ext->max_tx_cq_num;
	} else {
		struct ena_admin_queue_feature_desc *max_queues =
			&get_feat_ctx->max_queues;
		io_tx_sq_num = max_queues->max_sq_num;
		io_tx_cq_num = max_queues->max_cq_num;
		io_rx_num = min_t(u32, io_tx_sq_num, io_tx_cq_num);
	}

	/* In case of LLQ use the llq fields for the tx SQ/CQ */
	if (ena_dev_is_llq(ena_dev))
		io_tx_sq_num = get_feat_ctx->llq.max_llq_num;

	max_num_io_queues = min_t(u32, num_online_cpus(), ENA_MAX_NUM_IO_QUEUES);
	max_num_io_queues = min_t(u32, max_num_io_queues, io_rx_num);
	max_num_io_queues = min_t(u32, max_num_io_queues, io_tx_sq_num);
	max_num_io_queues = min_t(u32, max_num_io_queues, io_tx_cq_num);
	/* 1 IRQ for mgmnt and 1 IRQs for each IO direction */
	max_num_io_queues = min_t(u32, max_num_io_queues, pci_msix_vec_count(pdev) - 1);

	return max_num_io_queues;
}

static void ena_set_dev_offloads(struct ena_com_dev_get_features_ctx *feat,
				 struct ena_adapter *adapter)
{
	struct net_device *netdev = adapter->netdev;
	netdev_features_t dev_features = 0;

	/* Set offload features */
	if (feat->offload.tx &
		ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L4_IPV4_CSUM_PART_MASK)
		dev_features |= NETIF_F_IP_CSUM;

	if (feat->offload.tx &
		ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L4_IPV6_CSUM_PART_MASK)
		dev_features |= NETIF_F_IPV6_CSUM;

	if (feat->offload.tx & ENA_ADMIN_FEATURE_OFFLOAD_DESC_TSO_IPV4_MASK)
		dev_features |= NETIF_F_TSO;

	if (feat->offload.tx & ENA_ADMIN_FEATURE_OFFLOAD_DESC_TSO_IPV6_MASK)
		dev_features |= NETIF_F_TSO6;

	if (feat->offload.tx & ENA_ADMIN_FEATURE_OFFLOAD_DESC_TSO_ECN_MASK)
		dev_features |= NETIF_F_TSO_ECN;

	if (feat->offload.rx_supported &
		ENA_ADMIN_FEATURE_OFFLOAD_DESC_RX_L4_IPV4_CSUM_MASK)
		dev_features |= NETIF_F_RXCSUM;

	if (feat->offload.rx_supported &
		ENA_ADMIN_FEATURE_OFFLOAD_DESC_RX_L4_IPV6_CSUM_MASK)
		dev_features |= NETIF_F_RXCSUM;

	netdev->features =
		dev_features |
		NETIF_F_SG |
		NETIF_F_RXHASH |
		NETIF_F_HIGHDMA;

	if (adapter->ena_dev->supported_features & BIT(ENA_ADMIN_FLOW_STEERING_CONFIG))
		netdev->features |= NETIF_F_NTUPLE;

	netdev->hw_features |= netdev->features;
	netdev->vlan_features |= netdev->features;
}

static void ena_set_conf_feat_params(struct ena_adapter *adapter,
				     struct ena_com_dev_get_features_ctx *feat)
{
	struct net_device *netdev = adapter->netdev;

	/* Copy mac address */
	if (!is_valid_ether_addr(feat->dev_attr.mac_addr)) {
		eth_hw_addr_random(netdev);
		ether_addr_copy(adapter->mac_addr, netdev->dev_addr);
	} else {
		ether_addr_copy(adapter->mac_addr, feat->dev_attr.mac_addr);
		eth_hw_addr_set(netdev, adapter->mac_addr);
	}

	/* Set offload features */
	ena_set_dev_offloads(feat, adapter);

	adapter->max_mtu = feat->dev_attr.max_mtu;
#ifdef HAVE_MTU_MIN_MAX_IN_NET_DEVICE
	netdev->max_mtu = adapter->max_mtu;
	netdev->min_mtu = ENA_MIN_MTU;
#endif
}

static int ena_rss_init_default(struct ena_adapter *adapter)
{
	struct ena_com_dev *ena_dev = adapter->ena_dev;
	struct device *dev = &adapter->pdev->dev;
	u32 table_size;
	int rc, i;
	u32 val;

	rc = ena_com_rss_init(ena_dev);
	if (unlikely(rc)) {
		dev_err(dev, "Cannot init indirect table\n");
		goto err_rss_init;
	}

	table_size = get_rss_indirection_table_size(adapter);
	if (table_size == 0)
		return -EOPNOTSUPP;

	for (i = 0; i < table_size; i++) {
		val = ethtool_rxfh_indir_default(i, adapter->num_io_queues);
		rc = ena_com_indirect_table_fill_entry(ena_dev, i,
						       ENA_IO_RXQ_IDX(val));
		if (unlikely(rc)) {
			dev_err(dev, "Cannot fill indirect table\n");
			goto err_fill_indir;
		}
	}

	rc = ena_com_fill_hash_function(ena_dev, ENA_ADMIN_TOEPLITZ, NULL, ENA_HASH_KEY_SIZE,
					0xFFFFFFFF);
	if (unlikely(rc && (rc != -EOPNOTSUPP))) {
		dev_err(dev, "Cannot fill hash function\n");
		goto err_fill_indir;
	}

	rc = ena_com_set_default_hash_ctrl(ena_dev);
	if (unlikely(rc && (rc != -EOPNOTSUPP))) {
		dev_err(dev, "Cannot fill hash control\n");
		goto err_fill_indir;
	}

	return 0;

err_fill_indir:
	ena_com_rss_destroy(ena_dev);
err_rss_init:

	return rc;
}

static void ena_release_bars(struct ena_com_dev *ena_dev, struct pci_dev *pdev)
{
	int release_bars = pci_select_bars(pdev, IORESOURCE_MEM) & ENA_BAR_MASK;

	pci_release_selected_regions(pdev, release_bars);
}

static void ena_free_stats_buffers(struct ena_adapter *adapter)
{
	struct ena_stats_buffers *s_buf = &adapter->stats_buffers;

	vfree(s_buf->queue_data_buf);
	s_buf->queue_data_buf = NULL;
	vfree(s_buf->base_data_buf);
	s_buf->base_data_buf = NULL;
	vfree(s_buf->queue_strings_buf);
	s_buf->queue_strings_buf = NULL;
	vfree(s_buf->base_strings_buf);
	s_buf->base_strings_buf = NULL;
}

static void ena_alloc_stats_buffers(struct ena_adapter *adapter)
{
	struct ena_stats_buffers *s_buf = &adapter->stats_buffers;
	int base_stats_num, queue_stats_num;

	base_stats_num = ena_get_base_sw_stats_count(adapter, true);
	queue_stats_num = ena_get_queue_sw_stats_count(adapter, true);

	s_buf->base_strings_buf = vzalloc(base_stats_num * ETH_GSTRING_LEN);
	if (!s_buf->base_strings_buf)
		goto err_allocation;

	s_buf->queue_strings_buf = vzalloc(queue_stats_num * ETH_GSTRING_LEN);
	if (!s_buf->queue_strings_buf)
		goto err_allocation;

	s_buf->base_data_buf = vzalloc(base_stats_num * sizeof(u64));
	if (!s_buf->base_data_buf)
		goto err_allocation;

	s_buf->queue_data_buf = vzalloc(queue_stats_num * sizeof(u64));
	if (!s_buf->queue_data_buf)
		goto err_allocation;

	return;
err_allocation:
	ena_free_stats_buffers(adapter);
	netdev_err(adapter->netdev, "Cannot allocate stats buffers\n");
}

/* ena_probe - Device Initialization Routine
 * @pdev: PCI device information struct
 * @ent: entry in ena_pci_tbl
 *
 * Returns 0 on success, negative on failure
 *
 * ena_probe initializes an adapter identified by a pci_dev structure.
 * The OS initialization, configuring of the adapter private structure,
 * and a hardware reset occur.
 */
static int ena_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
	struct ena_com_dev_get_features_ctx get_feat_ctx;
	struct ena_com_dev *ena_dev = NULL;
	struct ena_adapter *adapter;
	struct net_device *netdev;
	static int adapters_found;
	struct devlink *devlink;
	u32 max_num_io_queues;
	bool wd_state;
	int bars, rc;

	dev_dbg(&pdev->dev, "%s\n", __func__);

	dev_info_once(&pdev->dev, "%s", driver_info);

	rc = pci_enable_device_mem(pdev);
	if (rc) {
		dev_err(&pdev->dev, "pci_enable_device_mem() failed!\n");
		return rc;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 13, 0)
	rc = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(ENA_MAX_PHYS_ADDR_SIZE_BITS));
	if (rc) {
		dev_err(&pdev->dev, "dma_set_mask_and_coherent failed %d\n", rc);
		goto err_disable_device;
	}
#else /* LINUX_VERSION_CODE >= KERNEL_VERSION(3, 13, 0) */
	rc = pci_set_dma_mask(pdev, DMA_BIT_MASK(ENA_MAX_PHYS_ADDR_SIZE_BITS));
	if (rc) {
		dev_err(&pdev->dev, "pci_set_dma_mask failed %d\n", rc);
		goto err_disable_device;
	}

	rc = pci_set_consistent_dma_mask(pdev, DMA_BIT_MASK(ENA_MAX_PHYS_ADDR_SIZE_BITS));
	if (rc) {
		dev_err(&pdev->dev, "err_pci_set_consistent_dma_mask failed %d\n",
			rc);
		goto err_disable_device;
	}
#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(3, 13, 0) */

	pci_set_master(pdev);

	ena_dev = vzalloc(sizeof(*ena_dev));
	if (!ena_dev) {
		rc = -ENOMEM;
		goto err_disable_device;
	}

	bars = pci_select_bars(pdev, IORESOURCE_MEM) & ENA_BAR_MASK;
	rc = pci_request_selected_regions(pdev, bars, DRV_MODULE_NAME);
	if (rc) {
		dev_err(&pdev->dev, "pci_request_selected_regions failed %d\n",
			rc);
		goto err_free_ena_dev;
	}

	ena_dev->reg_bar = devm_ioremap(&pdev->dev,
					pci_resource_start(pdev, ENA_REG_BAR),
					pci_resource_len(pdev, ENA_REG_BAR));
	if (!ena_dev->reg_bar) {
		dev_err(&pdev->dev, "Failed to remap regs bar\n");
		rc = -EFAULT;
		goto err_free_region;
	}

	ena_dev->ena_min_poll_delay_us = ENA_ADMIN_POLL_DELAY_US;

	ena_dev->dmadev = &pdev->dev;

	netdev = alloc_etherdev_mq(sizeof(struct ena_adapter), ENA_MAX_RINGS);
	if (!netdev) {
		dev_err(&pdev->dev, "alloc_etherdev_mq failed\n");
		rc = -ENOMEM;
		goto err_free_region;
	}

	SET_NETDEV_DEV(netdev, &pdev->dev);
	adapter = netdev_priv(netdev);
	adapter->ena_dev = ena_dev;
	adapter->netdev = netdev;
	adapter->pdev = pdev;
	adapter->msg_enable = netif_msg_init(debug, DEFAULT_MSG_ENABLE);

	ena_dev->net_device = netdev;

	pci_set_drvdata(pdev, adapter);

	rc = ena_phc_alloc(adapter);
	if (rc) {
		netdev_err(netdev, "ena_phc_alloc failed\n");
		goto err_netdev_destroy;
	}

	adapter->llq_hdr_size_policy = ENA_LLQ_HEADER_SIZE_POLICY_UNSPECIFIED;
	adapter->requested_placement_policy = ENA_ADMIN_PLACEMENT_POLICY_INVALID;

	ena_set_forced_llq_size_policy(adapter);
	ena_set_forced_llq_placement_policy(adapter);

#ifdef ENA_PHC_SUPPORT
	ena_phc_enable(adapter, !!phc_enable);

#endif /* ENA_PHC_SUPPORT */
	rc = ena_com_allocate_customer_metrics_buffer(ena_dev);
	if (unlikely(rc)) {
		netdev_err(netdev, "ena_com_allocate_customer_metrics_buffer failed\n");
		goto err_free_phc;
	}

	rc = ena_map_llq_mem_bar(pdev, ena_dev, bars);
	if (rc) {
		dev_err(&pdev->dev, "ENA LLQ bar mapping failed\n");
		goto err_metrics_destroy;
	}

	/* Need to do this before ena_device_init */
	devlink = ena_devlink_alloc(adapter);
	if (!devlink) {
		netdev_err(netdev, "ena_devlink_alloc failed\n");
		rc = -ENOMEM;
		goto err_metrics_destroy;
	}

	rc = ena_device_init(adapter, pdev, &get_feat_ctx, &wd_state);
	if (rc) {
		dev_err(&pdev->dev, "ENA device init failed\n");
		if (rc == -ETIME)
			rc = -EPROBE_DEFER;
		goto ena_devlink_destroy;
	}

	/* Initial TX and RX interrupt delay. Assumes 1 usec granularity.
	 * Updated during device initialization with the real granularity
	 */
	ena_dev->intr_moder_tx_interval = ENA_INTR_INITIAL_TX_INTERVAL_USECS;
	ena_dev->intr_moder_rx_interval = ENA_INTR_INITIAL_RX_INTERVAL_USECS;
	ena_dev->intr_delay_resolution = ENA_DEFAULT_INTR_DELAY_RESOLUTION;
	max_num_io_queues = ena_calc_max_io_queue_num(pdev, ena_dev, &get_feat_ctx);
	if (unlikely(!max_num_io_queues)) {
		rc = -EFAULT;
		goto err_device_destroy;
	}

	ena_set_conf_feat_params(adapter, &get_feat_ctx);

	ena_set_reset_reason(adapter, ENA_REGS_RESET_NORMAL);

	adapter->num_io_queues = clamp_val(num_io_queues, ENA_MIN_NUM_IO_QUEUES,
					   max_num_io_queues);
#ifdef ENA_LPC_SUPPORT

	if (lpc_size < ENA_LPC_MULTIPLIER_NOT_CONFIGURED) {
		dev_warn(&pdev->dev,
			 "A negative lpc_size (%d) is not supported, treating as unspecified\n",
			 lpc_size);
		lpc_size = ENA_LPC_MULTIPLIER_NOT_CONFIGURED;
	}

	adapter->configured_lpc_size = lpc_size;

	adapter->used_lpc_size = lpc_size != ENA_LPC_MULTIPLIER_NOT_CONFIGURED ? lpc_size :
				 ENA_LPC_DEFAULT_MULTIPLIER;

#endif /* ENA_LPC_SUPPORT */
	adapter->max_num_io_queues = max_num_io_queues;
	adapter->last_monitored_qid = 0;

	adapter->rx_copybreak = ENA_DEFAULT_RX_COPYBREAK;
	if (ena_dev_is_llq(ena_dev))
		adapter->disable_meta_caching =
			!!(get_feat_ctx.llq.accel_mode.u.get.supported_flags &
			   BIT(ENA_ADMIN_DISABLE_META_CACHING));

	adapter->wd_state = wd_state;

	snprintf(adapter->name, ENA_NAME_MAX_LEN, "ena_%d", adapters_found);

	rc = ena_com_init_interrupt_moderation(adapter->ena_dev);
	if (rc) {
		dev_err(&pdev->dev,
			"Failed to query interrupt moderation feature\n");
		goto err_device_destroy;
	}

	/* Enabling DIM needs to happen before enabling IRQs since DIM
	 * is run from napi routine.
	 */
	if (ena_com_interrupt_moderation_supported(adapter->ena_dev))
		ena_com_enable_adaptive_moderation(adapter->ena_dev);

	/* Init all potential io rings */
	ena_init_io_rings(adapter, adapter->max_num_io_queues);

	netdev->netdev_ops = &ena_netdev_ops;
#ifdef ENA_HAVE_NETDEV_QUEUE_STATS
	netdev->stat_ops = &ena_stat_ops;
#endif /* ENA_HAVE_NETDEV_QUEUE_STATS */
	netdev->watchdog_timeo = TX_TIMEOUT;
	ena_set_ethtool_ops(netdev);

#if defined(NETIF_F_MQ_TX_LOCK_OPT)
	netdev->features &= ~NETIF_F_MQ_TX_LOCK_OPT;
#endif /* defined(NETIF_F_MQ_TX_LOCK_OPT) */
#ifdef IFF_UNICAST_FLT
	netdev->priv_flags |= IFF_UNICAST_FLT;
#endif /* IFF_UNICAST_FLT */

#ifdef ENA_HAVE_XDP_HINTS_DEPS
	netdev->xdp_metadata_ops = &ena_xdp_md_ops;
#endif /* ENA_HAVE_XDP_HINTS_DEPS */
#if defined(ENA_AF_XDP_SUPPORT) && defined(ENA_HAVE_XSK_TX_METADATA)
	netdev->xsk_tx_metadata_ops = &ena_xsk_tx_metadata_ops;
#endif /* defined(ENA_AF_XDP_SUPPORT) && defined(ENA_HAVE_XSK_TX_METADATA) */

	u64_stats_init(&adapter->syncp);

	rc = ena_enable_msix_and_set_admin_interrupts(adapter);
	if (rc) {
		dev_err(&pdev->dev,
			"Failed to enable and set the admin interrupts\n");
		goto err_worker_destroy;
	}
	rc = ena_sysfs_init(&adapter->pdev->dev);
	if (rc) {
		dev_err(&pdev->dev, "Cannot init sysfs\n");
		goto err_free_msix;
	}
	rc = ena_rss_init_default(adapter);
	if (unlikely(rc && (rc != -EOPNOTSUPP))) {
		dev_err(&pdev->dev, "Cannot init RSS rc: %d\n", rc);
		goto err_terminate_sysfs;
	}

	rc = ena_com_flow_steering_init(ena_dev, get_feat_ctx.dev_attr.flow_steering_max_entries);
	if (rc && (rc != -EOPNOTSUPP)) {
		dev_err(&pdev->dev, "Cannot init Flow steering rules rc: %d\n", rc);
		goto err_rss;
	}

	/* Default requested configuration as disabled */
	adapter->hw_ts_state.ts_cfg.tx_type = HWTSTAMP_TX_OFF;
	adapter->hw_ts_state.ts_cfg.rx_filter = HWTSTAMP_FILTER_NONE;

#ifdef ENA_HAVE_NETDEV_XDP_FEATURES
	netdev->xdp_features = ENA_XDP_FEATURES;

#endif
	memcpy(adapter->netdev->perm_addr, adapter->mac_addr, netdev->addr_len);

	netif_carrier_off(netdev);

	rc = register_netdev(netdev);
	if (rc) {
		dev_err(&pdev->dev, "Cannot register net device\n");
		goto err_flow_steering;
	}

	ena_config_debug_area(adapter);

	ena_alloc_stats_buffers(adapter);

	ena_debugfs_init(netdev);

	INIT_WORK(&adapter->reset_task, ena_fw_reset_device);

	adapter->last_keep_alive_jiffies = jiffies;
	adapter->keep_alive_timeout = ENA_DEVICE_KALIVE_TIMEOUT;
	adapter->missing_tx_completion_to_jiffies = TX_TIMEOUT;
	adapter->missing_tx_completion_threshold = MAX_NUM_OF_TIMEOUTED_PACKETS;

	ena_update_hints(adapter, &get_feat_ctx.hw_hints);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
	timer_setup(&adapter->timer_service, ena_timer_service, 0);
#else
	setup_timer(&adapter->timer_service, ena_timer_service,
		    (unsigned long)adapter);
#endif
	mod_timer(&adapter->timer_service, round_jiffies(jiffies + HZ));

	dev_info(&pdev->dev,
		 "%s found at mem %lx, mac addr %pM\n",
		 DEVICE_NAME, (long)pci_resource_start(pdev, 0),
		 netdev->dev_addr);

	set_bit(ENA_FLAG_DEVICE_RUNNING, &adapter->flags);

	adapters_found++;

	/* From this point, the devlink device is visible to users.
	 * Perform the registration last to ensure that all the resources
	 * are available and that the netdevice is registered.
	 */
	ena_devlink_register(devlink, &pdev->dev);

	return 0;

err_flow_steering:
	ena_com_flow_steering_destroy(ena_dev);
err_rss:
	ena_com_rss_destroy(ena_dev);
err_terminate_sysfs:
	ena_sysfs_terminate(&pdev->dev);
err_free_msix:
	ena_com_dev_reset(ena_dev, ENA_REGS_RESET_INIT_ERR);
	/* stop submitting admin commands on a device that was reset */
	ena_com_set_admin_running_state(ena_dev, false);
	ena_free_mgmnt_irq(adapter);
	ena_disable_msix(adapter);
err_worker_destroy:
#ifdef ENA_HAVE_DEL_TIMER
	del_timer(&adapter->timer_service);
#else
	timer_delete(&adapter->timer_service);
#endif /* ENA_HAVE_DEL_TIMER */
err_device_destroy:
	ena_com_delete_host_info(ena_dev);
	ena_com_admin_destroy(ena_dev);
ena_devlink_destroy:
	ena_devlink_free(devlink);
err_metrics_destroy:
	ena_com_delete_customer_metrics_buffer(ena_dev);
err_free_phc:
	ena_phc_free(adapter);
err_netdev_destroy:
	free_netdev(netdev);
	/* The adapter is freed with the netdev; only ena_dev and pdev remain valid. */
	pci_set_drvdata(pdev, NULL);
err_free_region:
	ena_release_bars(ena_dev, pdev);
err_free_ena_dev:
	vfree(ena_dev);
err_disable_device:
	pci_disable_device(pdev);
	return rc;
}

/*****************************************************************************/

/* __ena_shutoff - Helper used in both PCI remove/shutdown routines
 * @pdev: PCI device information struct
 * @shutdown: Is it a shutdown operation? If false, means it is a removal
 *
 * __ena_shutoff is a helper routine that does the real work on shutdown and
 * removal paths; the difference between those paths is with regards to whether
 * dettach or unregister the netdevice.
 */
static void __ena_shutoff(struct pci_dev *pdev, bool shutdown)
{
	struct ena_adapter *adapter = pci_get_drvdata(pdev);
	struct ena_com_dev *ena_dev;
	struct net_device *netdev;

	ena_dev = adapter->ena_dev;
	netdev = adapter->netdev;

#ifndef ENA_NETIF_ENABLE_CPU_RMAP
#ifdef CONFIG_RFS_ACCEL
	if ((adapter->msix_vecs >= 1) && (netdev->rx_cpu_rmap)) {
		free_irq_cpu_rmap(netdev->rx_cpu_rmap);
		netdev->rx_cpu_rmap = NULL;
	}

#endif /* CONFIG_RFS_ACCEL */
#endif /* ENA_NETIF_ENABLE_CPU_RMAP */
	ena_sysfs_terminate(&adapter->pdev->dev);
	ena_debugfs_terminate(netdev);

	/* Make sure timer and reset routine won't be called after
	 * freeing device resources.
	 */
#ifdef ENA_HAVE_DEL_TIMER
	del_timer_sync(&adapter->timer_service);
#else
	timer_delete_sync(&adapter->timer_service);
#endif /* ENA_HAVE_DEL_TIMER */
	cancel_work_sync(&adapter->reset_task);

	rtnl_lock(); /* lock released inside the below if-else block */
	ena_set_reset_reason(adapter, ENA_REGS_RESET_SHUTDOWN);
	ena_destroy_device(adapter, true);

	ena_phc_free(adapter);

	ena_devlink_unregister(adapter->devlink);
	ena_devlink_free(adapter->devlink);

	ena_reset_reason_info_free(adapter);
	ena_free_stats_buffers(adapter);

	if (shutdown) {
		netif_device_detach(netdev);
		dev_close(netdev);
		rtnl_unlock();
	} else {
		rtnl_unlock();
		unregister_netdev(netdev);
		free_netdev(netdev);
		/* The adapter lives in the netdev private area, so it is freed
		 * too. NULL them so later misuse faults instead of going unnoticed.
		 */
		adapter = NULL;
		pci_set_drvdata(pdev, NULL);
	}

	ena_com_rss_destroy(ena_dev);

	ena_com_flow_steering_destroy(ena_dev);

	ena_com_delete_debug_area(ena_dev);

	ena_com_delete_host_info(ena_dev);

	ena_com_delete_customer_metrics_buffer(ena_dev);

	ena_release_bars(ena_dev, pdev);

	pci_disable_device(pdev);

	vfree(ena_dev);
}

/* ena_remove - Device Removal Routine
 * @pdev: PCI device information struct
 *
 * ena_remove is called by the PCI subsystem to alert the driver
 * that it should release a PCI device.
 */
static void ena_remove(struct pci_dev *pdev)
{
	__ena_shutoff(pdev, false);
}

/* ena_shutdown - Device Shutdown Routine
 * @pdev: PCI device information struct
 *
 * ena_shutdown is called by the PCI subsystem to alert the driver that
 * a shutdown/reboot (or kexec) is happening and device must be disabled.
 */
static void ena_shutdown(struct pci_dev *pdev)
{
	__ena_shutoff(pdev, true);
}

#ifdef CONFIG_PM
#ifdef ENA_GENERIC_PM_OPS
/* ena_suspend - PM suspend callback
 * @dev_d: Device information struct
 */
static int __maybe_unused ena_suspend(struct device *dev_d)
{
	struct pci_dev *pdev = to_pci_dev(dev_d);
#else /* ENA_GENERIC_PM_OPS */
/* ena_suspend - PM suspend callback
 * @pdev: PCI device information struct
 * @state:power state
 */
static int ena_suspend(struct pci_dev *pdev,  pm_message_t state)
{
#endif /* ENA_GENERIC_PM_OPS */
	struct ena_adapter *adapter = pci_get_drvdata(pdev);

	ena_increase_stat(&adapter->dev_stats.suspend, 1, &adapter->syncp);

	rtnl_lock();
	if (unlikely(test_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags))) {
		dev_err(&pdev->dev,
			"Ignoring device reset request as the device is being suspended\n");
		clear_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags);
	}
	ena_destroy_device(adapter, true);
	rtnl_unlock();
	return 0;
}

#ifdef ENA_GENERIC_PM_OPS
/* ena_resume - PM resume callback
 * @dev_d: Device information struct
 */
static int __maybe_unused ena_resume(struct device *dev_d)
{
	struct ena_adapter *adapter = dev_get_drvdata(dev_d);
#else /* ENA_GENERIC_PM_OPS */
/* ena_resume - PM resume callback
 * @pdev: PCI device information struct
 *
 */
static int ena_resume(struct pci_dev *pdev)
{
	struct ena_adapter *adapter = pci_get_drvdata(pdev);
#endif /* ENA_GENERIC_PM_OPS */
	int rc;

	ena_increase_stat(&adapter->dev_stats.resume, 1, &adapter->syncp);

	rtnl_lock();
#if LINUX_VERSION_CODE < KERNEL_VERSION(5,5,0)
	pci_set_power_state(pdev, PCI_D0);
#endif
	rc = ena_restore_device(adapter);
	rtnl_unlock();
	return rc;
}
#endif /* CONFIG_PM */
#ifdef ENA_GENERIC_PM_OPS

static DEFINE_SIMPLE_DEV_PM_OPS(ena_pm_ops, ena_suspend, ena_resume);
#endif /* ENA_GENERIC_PM_OPS */

static struct pci_driver ena_pci_driver = {
	.name		= DRV_MODULE_NAME,
	.id_table	= ena_pci_tbl,
	.probe		= ena_probe,
	.remove		= ena_remove,
	.shutdown	= ena_shutdown,
#ifdef ENA_GENERIC_PM_OPS
	.driver.pm	= &ena_pm_ops,
#else /* ENA_GENERIC_PM_OPS */
#ifdef CONFIG_PM
	.suspend    = ena_suspend,
	.resume     = ena_resume,
#endif /* CONFIG_PM */
#endif /* ENA_GENERIC_PM_OPS */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4,18,0)
	.sriov_configure = pci_sriov_configure_simple,
#endif
};

static int __init ena_init(void)
{
	int ret;

	ena_wq = create_singlethread_workqueue(DRV_MODULE_NAME);
	if (!ena_wq) {
		pr_err("Failed to create workqueue\n");
		return -ENOMEM;
	}

	ret = pci_register_driver(&ena_pci_driver);
	if (ret)
		destroy_workqueue(ena_wq);

	return ret;
}

static void __exit ena_cleanup(void)
{
	pci_unregister_driver(&ena_pci_driver);

	if (ena_wq) {
		destroy_workqueue(ena_wq);
		ena_wq = NULL;
	}
}

/******************************************************************************
 ******************************** AENQ Handlers *******************************
 *****************************************************************************/
/* ena_update_on_link_change:
 * Notify the network interface about the change in link status
 */
static void ena_update_on_link_change(void *adapter_data,
				      struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_adapter *adapter = (struct ena_adapter *)adapter_data;
	struct ena_admin_aenq_link_change_desc *aenq_desc =
		(struct ena_admin_aenq_link_change_desc *)aenq_e;
	int status = aenq_desc->flags &
		ENA_ADMIN_AENQ_LINK_CHANGE_DESC_LINK_STATUS_MASK;

	if (status) {
		netif_dbg(adapter, ifup, adapter->netdev, "%s\n", __func__);
		set_bit(ENA_FLAG_LINK_UP, &adapter->flags);
		if (!test_bit(ENA_FLAG_ONGOING_RESET, &adapter->flags))
			netif_carrier_on(adapter->netdev);
	} else {
		clear_bit(ENA_FLAG_LINK_UP, &adapter->flags);
		netif_carrier_off(adapter->netdev);
	}
}

static void ena_keep_alive_wd(void *adapter_data,
			      struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_adapter *adapter = (struct ena_adapter *)adapter_data;
	struct ena_admin_aenq_keep_alive_desc *desc;
	u64 rx_overruns, rx_drops, tx_drops;

	desc = (struct ena_admin_aenq_keep_alive_desc *)aenq_e;
	adapter->last_keep_alive_jiffies = jiffies;

	rx_drops = ENA_HIGH_LOW_TO_U64(desc->rx_drops_high, desc->rx_drops_low);
	tx_drops = ENA_HIGH_LOW_TO_U64(desc->tx_drops_high, desc->tx_drops_low);
	rx_overruns = ENA_HIGH_LOW_TO_U64(desc->rx_overruns_high, desc->rx_overruns_low);

	u64_stats_update_begin(&adapter->syncp);
	/* These stats are accumulated by the device, so the counters indicate
	 * all drops since last reset.
	 */
	adapter->dev_stats.ka_stats.rx_drops = rx_drops;
	adapter->dev_stats.ka_stats.tx_drops = tx_drops;
	adapter->dev_stats.ka_stats.rx_overruns = rx_overruns;
	u64_stats_update_end(&adapter->syncp);
}

static void ena_notification(void *adapter_data,
			     struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_adapter *adapter = (struct ena_adapter *)adapter_data;
	struct ena_admin_ena_hw_hints *hints;

	WARN(aenq_e->aenq_common_desc.group != ENA_ADMIN_NOTIFICATION,
	     "Invalid group(%x) expected %x\n",
	     aenq_e->aenq_common_desc.group,
	     ENA_ADMIN_NOTIFICATION);

	switch (aenq_e->aenq_common_desc.syndrome) {
	case ENA_ADMIN_UPDATE_HINTS:
		hints = (struct ena_admin_ena_hw_hints *)
			(&aenq_e->inline_data_w4);
		ena_update_hints(adapter, hints);
		break;
	default:
		netif_err(adapter, drv, adapter->netdev,
			  "Invalid aenq notification link state %d\n",
			  aenq_e->aenq_common_desc.syndrome);
	}
}

static void ena_refresh_fw_capabilites(void *adapter_data,
				       struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_adapter *adapter = (struct ena_adapter *)adapter_data;

	netdev_info(adapter->netdev, "Received requet to refresh capabilities\n");

	set_bit(ENA_FLAG_TRIGGER_RESET, &adapter->flags);
}

static void ena_conf_notification(void *adapter_data,
				  struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_adapter *adapter = (struct ena_adapter *)adapter_data;
	struct ena_admin_aenq_conf_notifications_desc *desc;
	u64 bitmap;
	int bit;

	desc = (struct ena_admin_aenq_conf_notifications_desc *)aenq_e;
	bitmap = desc->notifications_bitmap;

	if (bitmap == 0) {
		netif_dbg(adapter, drv, adapter->netdev,
			  "Empty configuration notification bitmap\n");
		return;
	}

	for_each_set_bit(bit, (unsigned long *)&bitmap, BITS_PER_TYPE(bitmap)) {
		netif_info(adapter, drv, adapter->netdev,
			  "Sub-optimal configuration notification code: %d. Refer to AWS ENA documentation for additional details and mitigation options.\n",
			  bit + 1);
	}
}

static void ena_admin_device_request_reset(void *data,
					   struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_adapter *adapter = (struct ena_adapter *)data;

	netdev_warn(adapter->netdev,
		   "The device has detected an unhealthy state, reset is requested\n");

	ena_reset_device(adapter, ENA_REGS_RESET_DEVICE_REQUEST);
}

/* This handler will called for unknown event group or unimplemented handlers*/
static void unimplemented_aenq_handler(void *data,
				       struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_adapter *adapter = (struct ena_adapter *)data;

	netif_err(adapter, drv, adapter->netdev,
		  "Unknown event was received or event with unimplemented handler\n");
}

static struct ena_aenq_handlers aenq_handlers = {
	.handlers = {
		[ENA_ADMIN_LINK_CHANGE] = ena_update_on_link_change,
		[ENA_ADMIN_NOTIFICATION] = ena_notification,
		[ENA_ADMIN_KEEP_ALIVE] = ena_keep_alive_wd,
		[ENA_ADMIN_CONF_NOTIFICATIONS] = ena_conf_notification,
		[ENA_ADMIN_DEVICE_REQUEST_RESET] = ena_admin_device_request_reset,
		[ENA_ADMIN_REFRESH_CAPABILITIES] = ena_refresh_fw_capabilites,
	},
	.unimplemented_handler = unimplemented_aenq_handler
};

module_init(ena_init);
module_exit(ena_cleanup);
