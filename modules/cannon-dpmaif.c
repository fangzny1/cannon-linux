// SPDX-License-Identifier: GPL-2.0-only
/*
 * cannon-dpmaif: Minimal MT6853/MT6297 DPMAIF raw-IP (ccmni) driver for Xiaomi cannon.
 *
 * Adapted from mt6853-mainline/modemmanager-mt6853 pecm30-dpmaif.c.
 * Safe by default: insmod only allocates DMA rings, maps MMIO, requests IRQ
 * (NO_AUTOEN), and registers ccmni<netif> DOWN. DMA starts only when userspace
 * writes "1" to /sys/module/cannon_dpmaif/parameters/run after MD HS2 + PDP.
 */

#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/skbuff.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <dt-bindings/clock/mt6853-clk.h>

#include "cannon-dpmaif-hw.h"

struct dpmaif_buffer {
	void *allocation;
	void *data;
	dma_addr_t address;
	bool consumed;
};

struct dpmaif_bat_queue {
	struct cannon_dpmaif_bat *ring;
	dma_addr_t address;
	struct dpmaif_buffer **buffers;
	u32 size;
	u32 write_index;
	u32 release_index;
};

struct dpmaif_tx_slot {
	struct sk_buff *packet;
	dma_addr_t address;
	u32 length;
};

struct dpmaif_tx_queue {
	struct cannon_dpmaif_drb *ring;
	dma_addr_t address;
	struct dpmaif_tx_slot *slots;
	u32 write_index;
	u32 release_index;
};

#define CANNON_DPMAIF_MAX_NETIFS	4U

struct dpmaif_device;

struct dpmaif_netdev_priv {
	struct dpmaif_device *dev;
	u8 netif_id;
};

struct dpmaif_device {
	struct platform_device *platform;
	struct net_device *netdevs[CANNON_DPMAIF_MAX_NETIFS];
	unsigned int num_netifs;
	struct pecm30_dpmaif_hw hw;
	struct clk *clocks[2];
	struct dpmaif_bat_queue bat[2];
	struct dpmaif_tx_queue tx[CANNON_DPMAIF_TX_QUEUES];
	struct cannon_dpmaif_pit *pit;
	dma_addr_t pit_address;
	u32 pit_read;
	u16 pit_sequence;
	u64 pit_wait_started;
	u32 dummy_count;
	bool dummy_reload;
	bool irq_enabled;
	bool pinned;
	bool hardware_touched;
	bool started;
	bool clocks_stopped;
	struct sk_buff *rx_packet;
	u8 rx_channel;
	bool rx_drop;
	bool rx_message;
	struct sk_buff_head pending;
	struct delayed_work service;
	struct mutex lock;
	int irq;
};

static struct dpmaif_device *dpmaif_dev;
static DEFINE_MUTEX(control_lock);

static unsigned int netif;
static unsigned int num_netifs = 2;
static unsigned int tx_queue;
static bool running;
static bool faulted;
static bool allow_tx = true;
static unsigned int md_bank_base = 0x96000000U;
static int last_error;
static unsigned long interrupts;
static unsigned long ul_not_ready_events;
static unsigned long ul_power_not_ready_events;
static unsigned long tx_packets;
static unsigned long rx_packets;
static unsigned long rx_fragments;
static unsigned long rx_dummies;
static unsigned long rx_bytes;
static unsigned long tx_bytes;
static unsigned long tx_reclaimed;
static unsigned long rx_dropped;
static unsigned long tx_dropped;
static unsigned long pit_seq_resync;
static unsigned long rx_partial_dropped;

module_param(netif, uint, 0444);
module_param(num_netifs, uint, 0444);
module_param(tx_queue, uint, 0644);
module_param(allow_tx, bool, 0644);
module_param(md_bank_base, uint, 0444);
MODULE_PARM_DESC(md_bank_base,
		 "AP base phys addr for MD DPMAIF bank0/1 remap (32 MiB aligned; cannon=0x96000000)");
module_param(faulted, bool, 0444);
module_param(last_error, int, 0444);
module_param(interrupts, ulong, 0444);
module_param(ul_not_ready_events, ulong, 0444);
module_param(ul_power_not_ready_events, ulong, 0444);
module_param(tx_packets, ulong, 0444);
module_param(rx_packets, ulong, 0444);
module_param(rx_fragments, ulong, 0444);
module_param(rx_dummies, ulong, 0444);
module_param(rx_bytes, ulong, 0444);
module_param(tx_bytes, ulong, 0444);
module_param(tx_reclaimed, ulong, 0444);
module_param(rx_dropped, ulong, 0444);
module_param(tx_dropped, ulong, 0444);
module_param(pit_seq_resync, ulong, 0444);
module_param(rx_partial_dropped, ulong, 0444);

static int dpmaif_stop_locked(struct dpmaif_device *device)
{
	int result;

	for (unsigned int i = 0; i < device->num_netifs; i++)
		if (device->netdevs[i])
			netif_carrier_off(device->netdevs[i]);
	if (!device->hardware_touched)
		return 0;
	dpmaif_hw_mask(&device->hw);
	if (device->irq_enabled) {
		disable_irq(device->irq);
		device->irq_enabled = false;
	}
	result = dpmaif_hw_stop(&device->hw);
	if (result) {
		faulted = true;
		last_error = result;
		dev_err(&device->platform->dev,
			"DMA stop not confirmed (%d); retaining buffers, clocks and module pin\n",
			result);
		return result;
	}
	WRITE_ONCE(running, false);
	device->hardware_touched = false;
	device->started = false;
	skb_queue_purge(&device->pending);
	if (device->pinned) {
		device->pinned = false;
		module_put(THIS_MODULE);
	}
	return 0;
}

static int dpmaif_refill_bat(struct dpmaif_device *device, unsigned int fragment)
{
	struct dpmaif_bat_queue *queue = &device->bat[fragment];
	u32 count = 0;

	while (count < CANNON_DPMAIF_BAT_ENTRIES - 1) {
		struct dpmaif_buffer *buffer = queue->buffers[queue->release_index];

		if (!buffer || !buffer->consumed)
			break;
		if (queue->buffers[queue->write_index])
			return -EUCLEAN;
		buffer->consumed = false;
		queue->buffers[queue->write_index] = buffer;
		queue->buffers[queue->release_index] = NULL;
		cannon_dpmaif_encode_bat(&queue->ring[queue->write_index],
					 buffer->address, queue->size);
		queue->write_index = (queue->write_index + 1) % CANNON_DPMAIF_BAT_ENTRIES;
		queue->release_index = (queue->release_index + 1) % CANNON_DPMAIF_BAT_ENTRIES;
		count++;
	}
	if (!count)
		return 0;
	dma_wmb();
	return dpmaif_command(device->hw.pd + 0x100, DPMAIF_PD_DL_BAT_ADD,
			      BIT(31) | (fragment ? BIT(16) : 0) | count);
}

static int dpmaif_receive_payload(struct dpmaif_device *device,
				  const struct cannon_dpmaif_rx_info *info)
{
	struct device *dma_device = &device->platform->dev;
	struct dpmaif_bat_queue *queue = &device->bat[info->fragment];
	struct dpmaif_buffer *buffer;
	u32 offset;
	int result;

	if (!device->rx_message || info->buffer_id >= CANNON_DPMAIF_BAT_ENTRIES)
		return -EPROTO;
	buffer = queue->buffers[info->buffer_id];
	if (!buffer || buffer->consumed)
		return -EUCLEAN;
	result = cannon_dpmaif_rx_bounds(info, buffer->address, queue->size, &offset);
	if (result)
		return result;
	if (!info->fragment && device->rx_packet) {
		dev_kfree_skb(device->rx_packet);
		device->rx_packet = NULL;
	}
	if (info->fragment && !device->rx_packet) {
		buffer->consumed = true;
		rx_dropped++;
		return 0;
	}
	if (!info->fragment) {
		device->rx_packet = alloc_skb(CANNON_DPMAIF_PACKET_BUF_SIZE + NET_IP_ALIGN,
					      GFP_KERNEL);
		if (!device->rx_packet)
			return -ENOMEM;
		skb_reserve(device->rx_packet, NET_IP_ALIGN);
	}
	if (info->length > skb_tailroom(device->rx_packet))
		return -EMSGSIZE;
	dma_sync_single_for_cpu(dma_device, buffer->address, queue->size, DMA_FROM_DEVICE);
	skb_put_data(device->rx_packet, buffer->data + offset, info->length);
	dma_sync_single_for_device(dma_device, buffer->address, queue->size, DMA_FROM_DEVICE);
	buffer->consumed = true;
	rx_bytes += info->length;
	if (info->fragment)
		rx_fragments++;

	if (!info->continued) {
		struct sk_buff *packet = device->rx_packet;
		u8 version = packet->len ? (packet->data[0] >> 4) : 0;
		struct net_device *nd = (device->rx_channel < device->num_netifs) ?
					device->netdevs[device->rx_channel] : NULL;
		bool deliver = nd && !device->rx_drop &&
			       netif_running(nd) && (version == 4 || version == 6);

		device->rx_packet = NULL;
		device->rx_message = false;
		if (rx_packets < 8)
			dev_info(&device->platform->dev,
				 "RX pkt len=%u ipver=%u ch=%u drop=%u deliver=%u\n",
				 packet->len, version, device->rx_channel,
				 device->rx_drop, deliver);
		rx_packets++;
		if (deliver) {
			packet->dev = nd;
			packet->protocol = htons(version == 6 ? ETH_P_IPV6 : ETH_P_IP);
			skb_reset_network_header(packet);
			packet->ip_summed = CHECKSUM_NONE;
			nd->stats.rx_packets++;
			nd->stats.rx_bytes += packet->len;
			netif_rx(packet);
		} else {
			rx_dropped++;
			if (nd)
				nd->stats.rx_dropped++;
			dev_kfree_skb(packet);
		}
	}
	return 0;
}

static int dpmaif_receive(struct dpmaif_device *device)
{
	u32 write_index = readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA2) & 0xffff;
	u32 count = 0;
	int result;

	if (write_index >= CANNON_DPMAIF_PIT_ENTRIES)
		return -ERANGE;
	dma_rmb();
	while (device->pit_read != write_index && count < 128) {
		struct cannon_dpmaif_pit *entry = &device->pit[device->pit_read];
		struct cannon_dpmaif_rx_info info;
		u16 sequence = le32_to_cpu(READ_ONCE(entry->word[3])) & 0xffff;

		if (sequence != device->pit_sequence) {
			/*
			 * MT6853 hardware can publish 2-entry (MSG+PD) pairs slightly
			 * out of sequence order (e.g. obs_seq 44 before 42). When the
			 * entry is already within the producer window (pit_read < wr),
			 * resync immediately instead of stalling 100 ms.
			 */
			device->pit_sequence = sequence;
			device->pit_wait_started = 0;
			pit_seq_resync++;
		}
		device->pit_wait_started = 0;
		dma_rmb();

		cannon_dpmaif_decode_pit(entry, &info);
		if (info.ignore) {
			rx_dummies++;
			device->dummy_count++;
			device->dummy_reload |= !!(le32_to_cpu(entry->word[3]) & BIT(23));
		} else if (info.message) {
			/*
			 * Mobility (cell handover) or a dropped PIT tail can leave a
			 * partial frame unfinished. Drop the stale partial skb and
			 * start the new message instead of halting the DMA device.
			 */
			if (device->rx_packet) {
				dev_kfree_skb(device->rx_packet);
				device->rx_packet = NULL;
				rx_partial_dropped++;
			}
			device->rx_message = true;
			device->rx_channel = info.channel;
			device->rx_drop = info.drop || info.error;
		} else {
			result = dpmaif_receive_payload(device, &info);
			if (result) {
				/*
				 * Never permanently stop the data path for a malformed
				 * or orphaned payload descriptor. Release any half-built
				 * skb, retire this BAT buffer so the ring keeps recycling,
				 * and keep consuming PIT entries.
				 */
				dev_err_ratelimited(&device->platform->dev,
					"PIT skip payload error=%d idx=%u wr=%u words=%08x/%08x/%08x/%08x\n",
					result, device->pit_read, write_index,
					le32_to_cpu(entry->word[0]),
					le32_to_cpu(entry->word[1]),
					le32_to_cpu(entry->word[2]),
					le32_to_cpu(entry->word[3]));
				if (device->rx_packet) {
					dev_kfree_skb(device->rx_packet);
					device->rx_packet = NULL;
				}
				device->rx_message = false;
				if (info.buffer_id < CANNON_DPMAIF_BAT_ENTRIES) {
					struct dpmaif_buffer *b =
						device->bat[info.fragment].buffers[info.buffer_id];
					if (b)
						b->consumed = true;
				}
				rx_partial_dropped++;
			}
		}
		device->pit_read = (device->pit_read + 1) % CANNON_DPMAIF_PIT_ENTRIES;
		device->pit_sequence++;
		count++;
	}
	if (count) {
		result = dpmaif_refill_bat(device, 1);
		if (result)
			return result;
		result = dpmaif_refill_bat(device, 0);
		if (result)
			return result;
		dma_wmb();
		result = dpmaif_command(device->hw.pd + 0x100,
					DPMAIF_PD_DL_PIT_ADD, BIT(31) | count);
		if (result)
			return result;
	}
	if (device->dummy_reload) {
		result = dpmaif_hw_reload_dummy(&device->hw, device->dummy_count);
		if (result < 0)
			return result;
		if (result) {
			device->dummy_reload = false;
			device->dummy_count = 0;
		}
	}
	return 0;
}

static int dpmaif_transmit(struct dpmaif_device *device)
{
	struct device *dma_device = &device->platform->dev;
	u32 number = READ_ONCE(tx_queue);
	struct dpmaif_tx_queue *queue;
	u32 hardware_index, count;
	struct sk_buff *packet;
	int result;

	if (number >= CANNON_DPMAIF_TX_QUEUES)
		number = 0;
	queue = &device->tx[number];
	result = cannon_dpmaif_drb_index(readl(device->hw.ao + DPMAIF_ULQ_STA0_n(number)) >> 16,
					 &hardware_index);
	if (result)
		return result;
	count = (hardware_index + CANNON_DPMAIF_DRB_ENTRIES - queue->release_index) %
		CANNON_DPMAIF_DRB_ENTRIES;
	if (count > (queue->write_index + CANNON_DPMAIF_DRB_ENTRIES - queue->release_index) %
	    CANNON_DPMAIF_DRB_ENTRIES)
		return -EUCLEAN;
	while (queue->release_index != hardware_index) {
		struct dpmaif_tx_slot *slot = &queue->slots[queue->release_index];

		if (slot->packet) {
			dma_unmap_single(dma_device, slot->address, slot->length, DMA_TO_DEVICE);
			dev_kfree_skb(slot->packet);
			slot->packet = NULL;
			tx_reclaimed++;
		}
		queue->release_index = (queue->release_index + 1) % CANNON_DPMAIF_DRB_ENTRIES;
	}
	while ((packet = skb_dequeue(&device->pending))) {
		struct cannon_dpmaif_drb entries[2];
		u32 free_entries = (queue->release_index + CANNON_DPMAIF_DRB_ENTRIES -
				    queue->write_index - 1) % CANNON_DPMAIF_DRB_ENTRIES;
		u32 payload_index = (queue->write_index + 1) % CANNON_DPMAIF_DRB_ENTRIES;
		dma_addr_t address;

		if (free_entries < 2) {
			skb_queue_head(&device->pending, packet);
			break;
		}
		if (skb_linearize(packet)) {
			tx_dropped++;
			if (packet->dev)
				packet->dev->stats.tx_dropped++;
			dev_kfree_skb(packet);
			continue;
		}
		address = dma_map_single(dma_device, packet->data, packet->len, DMA_TO_DEVICE);
		if (dma_mapping_error(dma_device, address)) {
			tx_dropped++;
			if (packet->dev)
				packet->dev->stats.tx_dropped++;
			dev_kfree_skb(packet);
			continue;
		}
		result = cannon_dpmaif_encode_tx(entries, address, packet->len, packet->cb[0]);
		if (result) {
			dma_unmap_single(dma_device, address, packet->len, DMA_TO_DEVICE);
			tx_dropped++;
			if (packet->dev)
				packet->dev->stats.tx_dropped++;
			dev_kfree_skb(packet);
			continue;
		}
		queue->ring[queue->write_index] = entries[0];
		queue->ring[payload_index] = entries[1];
		queue->slots[payload_index] = (struct dpmaif_tx_slot) {
			.packet = packet, .address = address, .length = packet->len,
		};
		queue->write_index = (payload_index + 1) % CANNON_DPMAIF_DRB_ENTRIES;
		dma_wmb();
		result = dpmaif_command(device->hw.pd, DPMAIF_ULQ_ADD_DESC_CH_n(number),
					BIT(31) | 4);
		if (result)
			return result;
		tx_packets++;
		tx_bytes += packet->len;
		if (packet->dev) {
			packet->dev->stats.tx_packets++;
			packet->dev->stats.tx_bytes += packet->len;
		}
	}
	return 0;
}

static void dpmaif_service(struct work_struct *work)
{
	struct dpmaif_device *device = container_of(to_delayed_work(work),
						    struct dpmaif_device, service);
	u32 uplink, downlink, busy;
	int result = 0;

	mutex_lock(&device->lock);
	if (!running || faulted)
		goto unlock;
	uplink = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_UL_L2TISAR0);
	downlink = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_DL_L2TISAR0);
	writel(uplink, device->hw.pd + 0x400 + DPMAIF_PD_AP_UL_L2TISAR0);
	writel(downlink, device->hw.pd + 0x400 + DPMAIF_PD_AP_DL_L2TISAR0);
	busy = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	writel(busy, device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	if (uplink & DPMAIF_UL_INT_MD_NOTREADY_MSK)
		ul_not_ready_events++;
	if (uplink & DPMAIF_UL_INT_MD_PWR_NOTREADY_MSK)
		ul_power_not_ready_events++;
	if (dpmaif_hw_irq_fault(uplink, downlink)) {
		dev_err(&device->platform->dev,
			"DMA interrupt error ul=%08x dl=%08x\n", uplink, downlink);
		result = -EIO;
		goto stop;
	}
	result = dpmaif_receive(device);
	if (!result)
		result = dpmaif_transmit(device);
	if (result)
		goto stop;
	dpmaif_hw_unmask(&device->hw);
	schedule_delayed_work(&device->service, msecs_to_jiffies(5));
	goto unlock;
stop:
	last_error = result;
	faulted = true;
	dev_err(&device->platform->dev, "data service stopped: %d\n", result);
	dpmaif_stop_locked(device);
unlock:
	mutex_unlock(&device->lock);
}

static irqreturn_t dpmaif_interrupt(int irq, void *data)
{
	struct dpmaif_device *device = data;
	u32 busy;

	if (!READ_ONCE(running))
		return IRQ_NONE;
	interrupts++;
	dpmaif_hw_mask(&device->hw);
	busy = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	writel(busy, device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	mod_delayed_work(system_dfl_wq, &device->service, 0);
	return IRQ_HANDLED;
}

static netdev_tx_t dpmaif_start_xmit(struct sk_buff *packet, struct net_device *netdev)
{
	struct dpmaif_netdev_priv *priv = netdev_priv(netdev);
	struct dpmaif_device *device = priv->dev;

	if (!READ_ONCE(allow_tx) || !READ_ONCE(running) || READ_ONCE(faulted) ||
	    !packet->len || packet->len > 1500 || skb_queue_len(&device->pending) >= 64) {
		tx_dropped++;
		netdev->stats.tx_dropped++;
		dev_kfree_skb(packet);
		return NETDEV_TX_OK;
	}
	packet->cb[0] = priv->netif_id;
	packet->dev = netdev;
	skb_queue_tail(&device->pending, packet);
	mod_delayed_work(system_dfl_wq, &device->service, 0);
	return NETDEV_TX_OK;
}

static int dpmaif_open(struct net_device *netdev)
{
	if (READ_ONCE(running) && !READ_ONCE(faulted))
		netif_carrier_on(netdev);
	netif_start_queue(netdev);
	return 0;
}

static int dpmaif_close(struct net_device *netdev)
{
	netif_stop_queue(netdev);
	netif_carrier_off(netdev);
	return 0;
}

static const struct net_device_ops dpmaif_netdev_ops = {
	.ndo_open = dpmaif_open,
	.ndo_stop = dpmaif_close,
	.ndo_start_xmit = dpmaif_start_xmit,
};

static void dpmaif_netdev_setup(struct net_device *netdev)
{
	netdev->netdev_ops = &dpmaif_netdev_ops;
	netdev->type = ARPHRD_NONE;
	netdev->flags = IFF_POINTOPOINT | IFF_NOARP;
	netdev->mtu = 1500;
	netdev->min_mtu = 68;
	netdev->max_mtu = 1500;
	netdev->hard_header_len = 0;
	netdev->addr_len = 0;
	netdev->tx_queue_len = 64;
}

static int dpmaif_set_run(const char *value, const struct kernel_param *parameter)
{
	struct dpmaif_device *device;
	bool enable;
	dma_addr_t transmit[CANNON_DPMAIF_TX_QUEUES];
	u32 prev_map0a, prev_map0c;
	int result = kstrtobool(value, &enable);

	if (result)
		return result;
	mutex_lock(&control_lock);
	device = READ_ONCE(dpmaif_dev);
	if (!device) {
		result = enable ? -EAGAIN : 0;
		goto control_unlock;
	}
	if (!enable)
		cancel_delayed_work_sync(&device->service);
	mutex_lock(&device->lock);
	if (!enable) {
		result = dpmaif_stop_locked(device);
		goto unlock;
	}
	if (running || device->hardware_touched || faulted || device->started) {
		result = -EBUSY;
		goto unlock;
	}
	/*
	 * Clear leftover PIT descriptors published before a prior abnormal DMA
	 * stop or module reload. When MD PIT init (bit7) is set but AO still has
	 * unpublished PIT entries (PIT_STA2 != 0), realign PIT write/read indices
	 * via the hardware PIT reload primitive before starting DMA.
	 */
	if (readl(device->hw.md_misc + NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT) & BIT(7)) {
		u32 sta2 = readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA2);
		u32 stale = sta2 & 0xffff;

		if (stale > 0 && stale < 64) {
			device->dummy_count = stale;
			dpmaif_hw_reload_dummy(&device->hw, stale);
			device->dummy_count = 0;
			device->pit_read = sta2 >> 16;
			msleep(20);
		}
	}
	if (!dpmaif_hw_start_ready(&device->hw)) {
		dev_err(&device->platform->dev,
			"DMA start requires MD receive init (md_dl_rb_pit_init bit7) and idle AP queues\n");
		result = -EAGAIN;
		goto unlock;
	}
	if (!md_bank_base || (md_bank_base & 0x01ffffffU) ||
	    md_bank_base > 0xe0000000U) {
		dev_err(&device->platform->dev,
			"invalid md_bank_base=0x%08x (must be non-zero, 32 MiB aligned, <=0xe0000000)\n",
			md_bank_base);
		result = -EINVAL;
		goto unlock;
	}
	prev_map0a = readl(device->hw.ao + 0x800 + NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPA);
	prev_map0c = readl(device->hw.ao + 0x800 + NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPC);
	__module_get(THIS_MODULE);
	device->started = true;
	device->pinned = true;
	device->hardware_touched = true;
	for (unsigned int q = 0; q < CANNON_DPMAIF_TX_QUEUES; q++)
		transmit[q] = device->tx[q].address;
	result = dpmaif_hw_start(&device->hw, device->bat[0].address,
				 device->bat[1].address, device->pit_address, transmit,
				 md_bank_base);
	if (result) {
		last_error = result;
		faulted = true;
		dpmaif_stop_locked(device);
		goto unlock;
	}
	WRITE_ONCE(running, true);
	enable_irq(device->irq);
	device->irq_enabled = true;
	dpmaif_hw_unmask(&device->hw);
	for (unsigned int i = 0; i < device->num_netifs; i++)
		if (device->netdevs[i] && netif_running(device->netdevs[i]))
			netif_carrier_on(device->netdevs[i]);
	schedule_delayed_work(&device->service, 0);
	dev_info(&device->platform->dev,
		 "cannon-dpmaif DMA started (%u netifs, tx_queue=%u, md_bank_base=0x%08x, map0a=%08x->%08x, map0c=%08x->%08x, map1d=%08x)\n",
		 device->num_netifs, READ_ONCE(tx_queue), md_bank_base,
		 prev_map0a, readl(device->hw.ao + 0x800 + NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPA),
		 prev_map0c, readl(device->hw.ao + 0x800 + NRL2_DPMAIF_MISC_AO_REMAP_BANK0_MAPC),
		 readl(device->hw.ao + 0x800 + NRL2_DPMAIF_MISC_AO_REMAP_BANK1_MAPD));
unlock:
	mutex_unlock(&device->lock);
control_unlock:
	mutex_unlock(&control_lock);
	return result;
}

static int dpmaif_get_run(char *buffer, const struct kernel_param *parameter)
{
	return sysfs_emit(buffer, "%c\n", READ_ONCE(running) ? 'Y' : 'N');
}

static const struct kernel_param_ops dpmaif_run_ops = {
	.set = dpmaif_set_run,
	.get = dpmaif_get_run,
};

module_param_cb(run, &dpmaif_run_ops, NULL, 0644);

static int dpmaif_get_status(char *buffer, const struct kernel_param *parameter)
{
	struct dpmaif_device *device = READ_ONCE(dpmaif_dev);

	if (!device)
		return sysfs_emit(buffer, "nodev\n");
	return sysfs_emit(buffer,
			"run=%d fault=%d err=%d ready=%d md_pit_init=0x%08x arb0=0x%08x ul_dbg2=0x%08x pit_sta2=0x%08x pit_sta3=0x%08x pit_rd=%u seq=%u irq=%lu tx=%lu/%luB reclaim=%lu drop=%lu rx=%lu/%luB frag=%lu dummy=%lu drop=%lu partial_drop=%lu\n",
			READ_ONCE(running), READ_ONCE(faulted), last_error,
			dpmaif_hw_start_ready(&device->hw),
			readl(device->hw.md_misc + NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT),
			readl(device->hw.ao + NRL2_DPMAIF_AO_UL_CHNL_ARB0),
			readl(device->hw.pd + DPMAIF_PD_UL_DBG_STA2),
			readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA2),
			readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA3),
			device->pit_read, device->pit_sequence,
			interrupts, tx_packets, tx_bytes, tx_reclaimed, tx_dropped,
			rx_packets, rx_bytes, rx_fragments, rx_dummies, rx_dropped,
			rx_partial_dropped);
}

static const struct kernel_param_ops dpmaif_status_ops = {
	.get = dpmaif_get_status,
};

module_param_cb(status, &dpmaif_status_ops, NULL, 0444);

static void dpmaif_free_rings(struct dpmaif_device *device)
{
	struct device *dma_device = &device->platform->dev;

	dev_kfree_skb(device->rx_packet);
	skb_queue_purge(&device->pending);
	for (unsigned int fragment = 0; fragment < 2; fragment++) {
		struct dpmaif_bat_queue *queue = &device->bat[fragment];

		if (queue->buffers) {
			for (unsigned int i = 0; i < CANNON_DPMAIF_BAT_ENTRIES; i++) {
				struct dpmaif_buffer *buffer = queue->buffers[i];

				if (!buffer)
					continue;
				if (buffer->data)
					dma_unmap_single(dma_device, buffer->address,
							 queue->size, DMA_FROM_DEVICE);
				kfree(buffer->allocation);
				kfree(buffer);
			}
		}
		kvfree(queue->buffers);
		if (queue->ring)
			dma_free_coherent(dma_device,
					  CANNON_DPMAIF_BAT_ENTRIES * sizeof(*queue->ring),
					  queue->ring, queue->address);
	}
	for (unsigned int q = 0; q < CANNON_DPMAIF_TX_QUEUES; q++) {
		struct dpmaif_tx_queue *queue = &device->tx[q];

		if (queue->slots) {
			for (unsigned int i = 0; i < CANNON_DPMAIF_DRB_ENTRIES; i++) {
				struct dpmaif_tx_slot *slot = &queue->slots[i];

				if (!slot->packet)
					continue;
				dma_unmap_single(dma_device, slot->address,
						 slot->length, DMA_TO_DEVICE);
				dev_kfree_skb(slot->packet);
			}
		}
		kvfree(queue->slots);
		if (queue->ring)
			dma_free_coherent(dma_device,
					  CANNON_DPMAIF_DRB_ENTRIES * sizeof(*queue->ring),
					  queue->ring, queue->address);
	}
	if (device->pit)
		dma_free_coherent(dma_device,
				  CANNON_DPMAIF_PIT_ENTRIES * sizeof(*device->pit),
				  device->pit, device->pit_address);
}

static int dpmaif_allocate_rings(struct dpmaif_device *device)
{
	struct device *dma_device = &device->platform->dev;

	for (unsigned int fragment = 0; fragment < 2; fragment++) {
		struct dpmaif_bat_queue *queue = &device->bat[fragment];

		queue->size = fragment ? CANNON_DPMAIF_FRAG_BUF_SIZE :
					 CANNON_DPMAIF_PACKET_BUF_SIZE;
		queue->write_index = CANNON_DPMAIF_BAT_ENTRIES - 1;
		queue->buffers = kvcalloc(CANNON_DPMAIF_BAT_ENTRIES,
					  sizeof(*queue->buffers), GFP_KERNEL);
		queue->ring = dma_alloc_coherent(dma_device,
						 CANNON_DPMAIF_BAT_ENTRIES * sizeof(*queue->ring),
						 &queue->address, GFP_KERNEL);
		if (!queue->buffers || !queue->ring)
			return -ENOMEM;
		memset(queue->ring, 0, CANNON_DPMAIF_BAT_ENTRIES * sizeof(*queue->ring));
		for (unsigned int i = 0; i < CANNON_DPMAIF_BAT_ENTRIES - 1; i++) {
			struct dpmaif_buffer *buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
			void *data;

			if (!buffer)
				return -ENOMEM;
			queue->buffers[i] = buffer;
			buffer->allocation = kmalloc(queue->size + 63, GFP_KERNEL);
			if (!buffer->allocation)
				return -ENOMEM;
			data = PTR_ALIGN(buffer->allocation, 64);
			buffer->address = dma_map_single(dma_device, data,
							 queue->size, DMA_FROM_DEVICE);
			if (dma_mapping_error(dma_device, buffer->address))
				return -EIO;
			buffer->data = data;
			if (cannon_dpmaif_encode_bat(&queue->ring[i], buffer->address,
						     queue->size))
				return -ERANGE;
		}
	}
	device->pit = dma_alloc_coherent(dma_device,
					 CANNON_DPMAIF_PIT_ENTRIES * sizeof(*device->pit),
					 &device->pit_address, GFP_KERNEL);
	if (!device->pit)
		return -ENOMEM;
	memset(device->pit, 0, CANNON_DPMAIF_PIT_ENTRIES * sizeof(*device->pit));
	for (unsigned int i = 0; i < CANNON_DPMAIF_PIT_ENTRIES; i++)
		device->pit[i].word[3] = cpu_to_le32(0xffff);
	for (unsigned int q = 0; q < CANNON_DPMAIF_TX_QUEUES; q++) {
		struct dpmaif_tx_queue *queue = &device->tx[q];

		queue->ring = dma_alloc_coherent(dma_device,
						 CANNON_DPMAIF_DRB_ENTRIES * sizeof(*queue->ring),
						 &queue->address, GFP_KERNEL);
		queue->slots = kvcalloc(CANNON_DPMAIF_DRB_ENTRIES,
					sizeof(*queue->slots), GFP_KERNEL);
		if (!queue->ring || !queue->slots)
			return -ENOMEM;
		memset(queue->ring, 0, CANNON_DPMAIF_DRB_ENTRIES * sizeof(*queue->ring));
	}
	dma_wmb();
	return 0;
}

static int dpmaif_probe_device(struct platform_device *platform)
{
	struct dpmaif_device *device = *(struct dpmaif_device **)dev_get_platdata(&platform->dev);
	struct of_phandle_args clock_spec = { .args_count = 1 };
	const unsigned int clock_ids[] = { CLK_INFRA_DPMAIF_MAIN, CLK_INFRA_CLDMA_BCLK };
	struct device_node *provider;
	int result;

	platform_set_drvdata(platform, device);
	device->platform = platform;
	result = dma_set_mask_and_coherent(&platform->dev, DMA_BIT_MASK(40));
	if (result)
		return result;
	device->hw.ao = devm_platform_ioremap_resource(platform, 0);
	device->hw.pd = devm_platform_ioremap_resource(platform, 1);
	device->hw.md_misc = devm_platform_ioremap_resource(platform, 2);
	device->hw.infra = devm_ioremap(&platform->dev, 0x10001000, 0x1000);
	device->hw.infra_mem = devm_ioremap(&platform->dev, 0x10002000, 0x1000);
	if (IS_ERR(device->hw.ao) || IS_ERR(device->hw.pd) || IS_ERR(device->hw.md_misc) ||
	    !device->hw.infra || !device->hw.infra_mem)
		return -ENXIO;
	provider = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-infracfg");
	if (!provider)
		return -ENODEV;
	clock_spec.np = provider;
	for (unsigned int i = 0; i < ARRAY_SIZE(clock_ids); i++) {
		clock_spec.args[0] = clock_ids[i];
		device->clocks[i] = of_clk_get_from_provider(&clock_spec);
		if (IS_ERR(device->clocks[i])) {
			result = PTR_ERR(device->clocks[i]);
			device->clocks[i] = NULL;
			goto clocks;
		}
		result = clk_prepare_enable(device->clocks[i]);
		if (result) {
			clk_put(device->clocks[i]);
			device->clocks[i] = NULL;
			goto clocks;
		}
	}
	result = dpmaif_allocate_rings(device);
	if (result)
		goto rings;
	device->irq = platform_get_irq(platform, 0);
	if (device->irq < 0) {
		result = device->irq;
		goto rings;
	}
	result = devm_request_irq(&platform->dev, device->irq, dpmaif_interrupt,
				  IRQF_NO_AUTOEN, "cannon-dpmaif", device);
	if (result)
		goto rings;
	device->num_netifs = clamp_t(unsigned int, num_netifs, 1, CANNON_DPMAIF_MAX_NETIFS);
	for (unsigned int i = 0; i < device->num_netifs; i++) {
		struct net_device *nd = alloc_netdev(sizeof(struct dpmaif_netdev_priv),
						     "ccmni%d", NET_NAME_UNKNOWN,
						     dpmaif_netdev_setup);
		struct dpmaif_netdev_priv *priv;

		if (!nd) {
			result = -ENOMEM;
			goto netdevs_err;
		}
		snprintf(nd->name, IFNAMSIZ, "ccmni%u", i);
		priv = netdev_priv(nd);
		priv->dev = device;
		priv->netif_id = (u8)i;
		SET_NETDEV_DEV(nd, &platform->dev);
		netif_carrier_off(nd);
		result = register_netdev(nd);
		if (result) {
			free_netdev(nd);
			goto netdevs_err;
		}
		device->netdevs[i] = nd;
	}
	of_node_put(provider);
	dev_info(&platform->dev,
		 "MT6297 DPMAIF ready; %u ccmni netifs registered DOWN, DMA idle; PIT=%pad BAT=%pad\n",
		 device->num_netifs, &device->pit_address, &device->bat[0].address);
	return 0;
netdevs_err:
	for (unsigned int i = 0; i < device->num_netifs; i++) {
		if (device->netdevs[i]) {
			unregister_netdev(device->netdevs[i]);
			free_netdev(device->netdevs[i]);
			device->netdevs[i] = NULL;
		}
	}
rings:
	dpmaif_free_rings(device);
clocks:
	of_node_put(provider);
	for (unsigned int i = 0; i < ARRAY_SIZE(device->clocks); i++) {
		if (device->clocks[i]) {
			clk_disable_unprepare(device->clocks[i]);
			clk_put(device->clocks[i]);
			device->clocks[i] = NULL;
		}
	}
	return result;
}

static void dpmaif_remove_device(struct platform_device *platform)
{
	struct dpmaif_device *device = platform_get_drvdata(platform);

	cancel_delayed_work_sync(&device->service);
	for (unsigned int i = 0; i < device->num_netifs; i++) {
		if (device->netdevs[i]) {
			unregister_netdev(device->netdevs[i]);
			free_netdev(device->netdevs[i]);
			device->netdevs[i] = NULL;
		}
	}
	dpmaif_free_rings(device);
	for (unsigned int i = 0; i < ARRAY_SIZE(device->clocks); i++) {
		if (!device->clocks_stopped && device->clocks[i])
			clk_disable_unprepare(device->clocks[i]);
		if (device->clocks[i])
			clk_put(device->clocks[i]);
	}
}

static int dpmaif_suspend(struct device *device)
{
	struct dpmaif_device *ctx = dev_get_drvdata(device);

	return READ_ONCE(ctx->hardware_touched) ? -EBUSY : 0;
}

static const struct dev_pm_ops dpmaif_pm = {
	.suspend = dpmaif_suspend,
};

static struct platform_driver dpmaif_driver = {
	.probe = dpmaif_probe_device,
	.remove = dpmaif_remove_device,
	.driver = {
		.name = "cannon-dpmaif",
		.pm = &dpmaif_pm,
		.suppress_bind_attrs = true,
	},
};

static int __init dpmaif_init(void)
{
	struct device_node *interrupt_controller;
	struct irq_fwspec spec = { .param_count = 3, .param = { 0, 209, IRQ_TYPE_LEVEL_HIGH } };
	struct resource resources[] = {
		DEFINE_RES_MEM(0x10014000, 0x1000),
		DEFINE_RES_MEM(0x1022d000, 0x1000),
		DEFINE_RES_MEM(0x1022c000, 0x1000),
		DEFINE_RES_IRQ(0),
	};
	struct platform_device_info info = {
		.name = "cannon-dpmaif",
		.id = PLATFORM_DEVID_NONE,
		.res = resources,
		.num_res = ARRAY_SIZE(resources),
		.dma_mask = DMA_BIT_MASK(40),
	};
	struct platform_device *platform;
	struct dpmaif_device *device;
	int result;

	if (netif > 20 || tx_queue >= CANNON_DPMAIF_TX_QUEUES)
		return -EINVAL;
	device = kzalloc(sizeof(*device), GFP_KERNEL);
	if (!device)
		return -ENOMEM;
	mutex_init(&device->lock);
	skb_queue_head_init(&device->pending);
	INIT_DELAYED_WORK(&device->service, dpmaif_service);

	interrupt_controller = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!interrupt_controller) {
		result = -ENODEV;
		goto err_free;
	}
	spec.fwnode = of_fwnode_handle(interrupt_controller);
	device->irq = irq_create_fwspec_mapping(&spec);
	of_node_put(interrupt_controller);
	if (device->irq <= 0) {
		result = -ENXIO;
		goto err_free;
	}
	resources[3].start = device->irq;
	resources[3].end = device->irq;
	info.data = &device;
	info.size_data = sizeof(device);

	result = platform_driver_register(&dpmaif_driver);
	if (result)
		goto err_free;
	platform = platform_device_register_full(&info);
	if (IS_ERR(platform)) {
		result = PTR_ERR(platform);
		goto err_driver;
	}
	if (!platform->dev.driver) {
		result = -ENODEV;
		platform_device_unregister(platform);
		goto err_driver;
	}
	WRITE_ONCE(dpmaif_dev, device);
	return 0;

err_driver:
	platform_driver_unregister(&dpmaif_driver);
err_free:
	kfree(device);
	return result;
}

static void __exit dpmaif_exit(void)
{
	struct dpmaif_device *device;

	mutex_lock(&control_lock);
	device = dpmaif_dev;
	WRITE_ONCE(dpmaif_dev, NULL);
	if (device) {
		platform_device_unregister(device->platform);
		platform_driver_unregister(&dpmaif_driver);
		kfree(device);
	}
	mutex_unlock(&control_lock);
}

module_init(dpmaif_init);
module_exit(dpmaif_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Xiaomi cannon MT6853/MT6297 DPMAIF raw-IP (ccmni) driver");
