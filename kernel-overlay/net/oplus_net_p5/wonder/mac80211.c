// SPDX-License-Identifier: GPL-2.0
/*
 * Google Wonder WiFi Virtual Soft-MAC Driver
 *
 * This driver acts as a middleware layer using the mac80211 framework.
 * It provides a vendor-agnostic interface to userspace and
 * translates standard mac80211 calls into proprietary vendor driver functions.
 */
#define LOG_MODULE_NAME "mac80211"

#include <asm/unaligned.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/compiler.h>

#include "core.h"
#include "mac80211.h"
#include "mac80211_txs.h"
#include "wonder_log.h"
#include "wondertap_internal.h"
#include "reg.h"
#include "nl80211_ven_cmd.h"
#include "ssr.h"

enum {
	WONDER_DATA_80211_RADIOTAP = 0,
	WONDER_DATA_80211,
	WONDER_DATA_8023,
	WONDER_DATA_MAX,
};

/* Global instance of our driver data */
static struct wonder_data *g_wonder;

char *physical_name = PDEV_NAME;

static inline void wonder_pdev_put(struct wonder_data *wonder)
{
	struct net_device *pdev;

	if (!wonder)
		return;

	pdev = xchg(&wonder->pdev, NULL);
	if (pdev) {
		synchronize_rcu();
		dev_put(pdev);
	}
}

static inline int wonder_pdev_get(struct wonder_data *wonder, const char *pdev_name)
{
	struct net_device *pdev = dev_get_by_name(&init_net, pdev_name);
	struct net_device *old;

	if (!pdev) {
		wonder_error("Could not find physical device %s\n", pdev_name);
		return -ENODEV;
	}
	old = xchg(&wonder->pdev, pdev);
	if (old) {
		synchronize_rcu();
		dev_put(old);
	}
	return 0;
}

/* RX filter is always enabled (donor CONFIG_WONDER_RX_FILTER_SUPPORT inlined) */
static bool wonder_80211_filter(struct ieee80211_hdr *hdr)
{
	if (ieee80211_is_ctl(hdr->frame_control))
		return false;
	if (ieee80211_is_mgmt(hdr->frame_control) &&
	    !ieee80211_is_action(hdr->frame_control))
		return false;
	return true;
}

static rx_handler_result_t wonder_rx_80211_frame(struct wonder_data *wonder,
						 struct sk_buff *skb)
{
	struct ieee80211_hdr *hdr;
	struct ieee80211_radiotap_header *radhdr;
	struct net_device *vdev = wonder ? READ_ONCE(wonder->vdev) : NULL;
	u16 rtap_len;

	if (!wonder || !vdev) {
		wonder_err_rl("RX received but interface not active. Dropping.\n");
		goto drop;
	}
	if (!pskb_may_pull(skb, sizeof(*radhdr))) {
		wonder_err_rl("Dropping short RX frame.\n");
		vdev->stats.rx_length_errors++;
		goto drop;
	}

	radhdr = (struct ieee80211_radiotap_header *)skb->data;
	rtap_len = le16_to_cpu(radhdr->it_len);
	if (rtap_len < sizeof(*radhdr) ||
	    !pskb_may_pull(skb, rtap_len + sizeof(struct ieee80211_hdr_3addr))) {
		wonder_err_rl("Dropping malformed RX frame (rtap_len=%u, len=%u).\n",
			      rtap_len, skb->len);
		vdev->stats.rx_length_errors++;
		goto drop;
	}

	radhdr = (struct ieee80211_radiotap_header *)skb->data;
	hdr = (struct ieee80211_hdr *)(skb->data + rtap_len);
	if (IS_ENABLED(CONFIG_WONDER_RX_DEBUG)) {
		wonder_error("%s(): receive packet from %s, send to mac80211, skb->protocol: %x, radhdr_len: %u\n",
			     __func__, skb->dev->name, skb->protocol, rtap_len);
		wonder_hexdump("wonder_rx_header: ", (u8 *)hdr, sizeof(struct ieee80211_hdr_3addr));
	}
	if (!wonder_80211_filter(hdr)) {
		vdev->stats.rx_dropped++;
		if (IS_ENABLED(CONFIG_WONDER_RX_DEBUG))
			wonder_error("Dropping frame with frame control: %x.\n",
				     hdr->frame_control);
		goto drop;
	}
	/* Populate necessary metadata for mac80211 */
	skb->dev = vdev;

	if (wonder->data_version == WONDER_DATA_80211 ||
	    wonder->data_version == WONDER_DATA_80211_RADIOTAP) {
		dev_sw_netstats_rx_add(vdev, skb->len);
		vdev->stats.rx_packets++;
		vdev->stats.rx_bytes += skb->len;
	}
	/* Pass the raw 802.11 frame into the mac80211 processing pipeline. */
	switch (wonder->data_version) {
	case WONDER_DATA_80211:
		ieee80211_rx_irqsafe(wonder->hw, skb);
		break;
	case WONDER_DATA_80211_RADIOTAP:
		netif_receive_skb(skb);
		break;
	default:
		vdev->stats.rx_dropped++;
		wonder_err_rl("Dropping Not supported data_version %d.\n",
			      wonder->data_version);
		goto drop;
	}
	return RX_HANDLER_CONSUMED;
drop:
	if (vdev)
		dev_core_stats_rx_dropped_inc(vdev);
	kfree_skb(skb);
	return RX_HANDLER_CONSUMED;
}

static rx_handler_result_t wonder_rx_monitor_handler(struct wonder_data *wonder,
						     struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;

	/*
	 * It's expected the mac_header and protocol values will be filled in vendor's driver.
	 *   skb_reset_mac_header(skb);
	 *   skb->protocol = htons(ETH_P_802_2);
	 */
	if (skb->protocol == htons(ETH_P_802_2))
		return wonder_rx_80211_frame(wonder, skb);

	return RX_HANDLER_PASS;
}

static bool wonder_80211_common_filter(struct wonder_data *wonder,
				       struct ieee80211_hdr_3addr *hdr)
{
	struct net_device *vdev = READ_ONCE(wonder->vdev);
	unsigned int filters = wonder->config_filters;

	if (!vdev)
		return false;

	/* Receiving all packets owned by device. */
	if (memcmp(hdr->addr1, vdev->dev_addr, ETH_ALEN) == 0)
		return true;

	if (is_multicast_ether_addr(hdr->addr1)) {
		/* Receiving all BMC frames */
		if (filters & FIF_ALLMULTI)
			return true;
		/* Receiving my BSSID frames */
		if (wonder->vif) {
			struct ieee80211_bss_conf *bss_conf = &wonder->vif->bss_conf;

			if (memcmp(hdr->addr3, bss_conf->bssid, ETH_ALEN) == 0)
				return true;
		}
	}
	/* Receiving Beacon, and probe response frames. */
	if ((filters & FIF_BCN_PRBRESP_PROMISC) &&
	    (ieee80211_is_probe_resp(hdr->frame_control) ||
	     ieee80211_is_beacon(hdr->frame_control)))
		return true;

	/* Receiving control frames. */
	if ((filters & FIF_CONTROL) && ieee80211_is_ctl(hdr->frame_control))
		return true;
	/* Receiving probe request frames. */
	if ((filters & FIF_PROBE_REQ) && ieee80211_is_probe_req(hdr->frame_control))
		return true;
	/* Receiving action frames. */
	if ((filters & FIF_MCAST_ACTION) && ieee80211_is_action(hdr->frame_control))
		return true;
	return false;
}

static int wonder_fill_rx_status(struct ieee80211_radiotap_header *rth,
				 u16 max_len,
				 struct ieee80211_rx_status *status)
{
	struct ieee80211_radiotap_iterator iterator;
	int ret;
	u16 rtap_len;

	/* Read the total length from the header (Radiotap fields are little-endian) */
	rtap_len = le16_to_cpu(rth->it_len);
	if (rtap_len < sizeof(*rth) || rtap_len > max_len)
		return -EINVAL;

	/* Initialize the radiotap iterator */
	ret = ieee80211_radiotap_iterator_init(&iterator, rth, rtap_len, NULL);
	if (ret) {
		wonder_warn_rl("%s(): Invalid radiotap header (ret %d)\n", __func__, ret);
		return ret;
	}

	while (ieee80211_radiotap_iterator_next(&iterator) == 0) {
		switch (iterator.this_arg_index) {
		case IEEE80211_RADIOTAP_CHANNEL: {
			__le16 *chan_data = (__le16 *)iterator.this_arg;
			u16 freq, flags;

			if (iterator.this_arg_size < 4)
				break;
			freq = le16_to_cpu(chan_data[0]);
			flags = le16_to_cpu(chan_data[1]);

			status->freq = freq;
			if (flags & IEEE80211_CHAN_2GHZ)
				status->band = NL80211_BAND_2GHZ;
			else if (flags & IEEE80211_CHAN_5GHZ)
				status->band = NL80211_BAND_5GHZ;
			break;
		}
		case IEEE80211_RADIOTAP_TSFT:
			if (iterator.this_arg_size < 8)
				break;
			status->mactime = le64_to_cpu(*(__le64 *)iterator.this_arg);
			status->flag |= RX_FLAG_MACTIME_START;
			break;
		case IEEE80211_RADIOTAP_FLAGS:
			if (iterator.this_arg_size < 1)
				break;
			if (*iterator.this_arg & IEEE80211_RADIOTAP_F_BADFCS)
				status->flag |= RX_FLAG_FAILED_FCS_CRC;

			if (*iterator.this_arg & IEEE80211_RADIOTAP_F_SHORTPRE)
				status->enc_flags |= RX_ENC_FLAG_SHORTPRE;
			break;
		case IEEE80211_RADIOTAP_DBM_ANTSIGNAL:
			if (iterator.this_arg_size < 1)
				break;
			status->signal = (s8)*iterator.this_arg;
			break;
		case IEEE80211_RADIOTAP_ANTENNA:
			if (iterator.this_arg_size < 1)
				break;
			status->antenna = *iterator.this_arg;
			break;
		case IEEE80211_RADIOTAP_MCS: {
			u8 *mcs_data = (u8 *)iterator.this_arg;
			u8 flags, mcs_index;

			if (iterator.this_arg_size < 3)
				break;
			flags = mcs_data[1];
			mcs_index = mcs_data[2];

			status->rate_idx = mcs_index;
			status->encoding = RX_ENC_HT;

			if (flags & IEEE80211_RADIOTAP_MCS_SGI)
				status->enc_flags |= RX_ENC_FLAG_SHORT_GI;

			if (flags & IEEE80211_RADIOTAP_MCS_BW_40)
				status->bw = RATE_INFO_BW_40;
			else
				status->bw = RATE_INFO_BW_20;
			break;
		}
		case IEEE80211_RADIOTAP_VHT: {
			u8 *vht_data = (u8 *)iterator.this_arg;
			u16 known;
			u8 flags, bw, mcs_nss_0;

			if (iterator.this_arg_size < 5)
				break;
			known = get_unaligned_le16(vht_data + 0);
			flags = vht_data[2];
			bw = vht_data[3];
			mcs_nss_0 = vht_data[4];

			status->encoding = RX_ENC_VHT;
			status->rate_idx = mcs_nss_0 >> 4;
			status->nss = mcs_nss_0 & 0x0F;

			if ((known & IEEE80211_RADIOTAP_VHT_KNOWN_GI) &&
			    (flags & IEEE80211_RADIOTAP_VHT_FLAG_SGI))
				status->enc_flags |= RX_ENC_FLAG_SHORT_GI;

			if (known & IEEE80211_RADIOTAP_VHT_KNOWN_BANDWIDTH) {
				switch (bw) {
				case 0:
					status->bw = RATE_INFO_BW_20;
					break;
				case 1:
					status->bw = RATE_INFO_BW_40;
					break;
				case 4:
					status->bw = RATE_INFO_BW_80;
					break;
				default:
					break;
				}
			}
			break;
		}
		default:
			break;
		}
	}

	if (IS_ENABLED(CONFIG_WONDER_RX_DEBUG)) {
		wonder_debug("%s(): signal %d\n", __func__, status->signal);
		wonder_debug("%s(): antenna %d\n", __func__, status->antenna);
		wonder_debug("%s(): freq %d\n", __func__, status->freq);
		wonder_debug("%s(): band %d\n", __func__, status->band);
		wonder_debug("%s(): mactime %llu\n", __func__, status->mactime);
		wonder_debug("%s(): flag %d\n", __func__, status->flag);
		wonder_debug("%s(): encoding %d, enc_flags %d\n",
			     __func__, status->encoding, status->enc_flags);
		wonder_debug("%s(): nss %d, rate %d, bw %d\n",
			     __func__, status->nss, status->rate_idx, status->bw);
	}
	return 0;
}

static rx_handler_result_t wonder_rx_adhoc_handler(struct wonder_data *wonder,
						   struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;
	struct ieee80211_hdr_3addr *hdr;
	struct ieee80211_radiotap_header *radhdr;
	struct net_device *vdev = wonder ? READ_ONCE(wonder->vdev) : NULL;
	struct ieee80211_rx_status *rx_status = IEEE80211_SKB_RXCB(skb);
	u16 rtap_len;

	if (!wonder || !vdev) {
		wonder_err_rl("RX received but interface not active. Dropping.\n");
		goto drop;
	}
	if (!pskb_may_pull(skb, sizeof(*radhdr))) {
		wonder_err_rl("Dropping short RX frame.\n");
		goto drop;
	}

	radhdr = (struct ieee80211_radiotap_header *)skb->data;
	rtap_len = le16_to_cpu(radhdr->it_len);
	if (rtap_len < sizeof(*radhdr) ||
	    !pskb_may_pull(skb, rtap_len + sizeof(*hdr))) {
		wonder_err_rl("Dropping malformed RX frame (rtap_len=%u, len=%u).\n",
			      rtap_len, skb->len);
		goto drop;
	}

	radhdr = (struct ieee80211_radiotap_header *)skb->data;
	hdr = (struct ieee80211_hdr_3addr *)(skb->data + rtap_len);

	/* Filtering */
	if (!wonder_80211_common_filter(wonder, hdr))
		goto drop;

	/* Fill RX status from radiotap header before pulling it */
	memset(rx_status, 0, sizeof(*rx_status));
	if (wonder_fill_rx_status(radhdr, rtap_len, rx_status))
		goto drop;

	/* Pull radiotap since this frame is being forwarded to mac80211. */
	skb_pull(skb, rtap_len);
	hdr = (struct ieee80211_hdr_3addr *)skb->data;

	/*
	 * Change pkt_type since the default type from monitor mode is
	 * PACKET_OTHERHOST.
	 */
	if (ieee80211_is_data(hdr->frame_control))
		skb->pkt_type = PACKET_HOST;

	/* Populate necessary metadata for mac80211 */
	skb->dev = vdev;

	if (IS_ENABLED(CONFIG_WONDER_RX_DEBUG)) {
		wonder_error("%s(): receive packet from %s, send to mac80211, skb->protocol: %x, radhdr_len: %u\n",
			     __func__, skb->dev->name, skb->protocol, rtap_len);
		wonder_hexdump("wonder_rx_header: ", (u8 *)hdr,
			       sizeof(struct ieee80211_hdr_3addr));
		wonder_hexdump("wonder_rx_frame: ", skb->data, skb->len);
	}
	ieee80211_rx_irqsafe(wonder->hw, skb);
	return RX_HANDLER_CONSUMED;
drop:
	kfree_skb(skb);
	return RX_HANDLER_CONSUMED;
}

/*
 * RX handler to process packets from the physical device
 */
static rx_handler_result_t wonder_rx_handler(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;
	struct wonder_data *wonder = rcu_dereference(skb->dev->rx_handler_data);

	if (!wonder || !wonder->hw)
		return RX_HANDLER_PASS;

	if (IS_ENABLED(CONFIG_WONDER_RX_DEBUG))
		wonder_error("%s(): receive packet from pdev %s.\n",
			     __func__, skb->dev->name);

	/* send txs to mac80211 */
	wonder_txs_dequeue(wonder->hw);
	/* start RX process by interface type. */
	switch (wonder->iftype) {
	case NL80211_IFTYPE_MONITOR:
		return wonder_rx_monitor_handler(wonder, pskb);
	case NL80211_IFTYPE_ADHOC:
		return wonder_rx_adhoc_handler(wonder, pskb);
	case NL80211_IFTYPE_STATION:
	case NL80211_IFTYPE_NAN:
	default:
		break;
	}
	return RX_HANDLER_PASS;
}

static int wonder_rx_setup(struct wonder_data *wonder)
{
	int ret;

	if (!wonder->pdev)
		return -ENODEV;

	if (WARN_ON_ONCE(!rtnl_is_locked()))
		return -EAGAIN;

	if (!READ_ONCE(wonder->vdev)) {
		struct net_device *vdev = dev_get_by_name(&init_net, VDEV_NAME);

		if (vdev) {
			struct net_device *old = xchg(&wonder->vdev, vdev);

			if (old) {
				synchronize_rcu();
				dev_put(old);
			}
		}
	}

	if (!READ_ONCE(wonder->vdev)) {
		wonder_error("Failed to get virtual device %s\n", VDEV_NAME);
		return -ENODEV;
	}

	ret = netdev_rx_handler_register(wonder->pdev, wonder_rx_handler, wonder);
	if (ret) {
		struct net_device *old = xchg(&wonder->vdev, NULL);

		if (old) {
			synchronize_rcu();
			dev_put(old);
		}
		wonder_error("Failed to register RX handler\n");
		return ret;
	}
	wonder->rx_handler_registered = true;
	wonder_info("Registered mac80211 RX handler with Vendor.\n");
	return 0;
}

static void wonder_rx_reset(struct wonder_data *wonder)
{
	struct net_device *old;

	if (wonder->pdev && wonder->rx_handler_registered) {
		if (!WARN_ON_ONCE(!rtnl_is_locked())) {
			netdev_rx_handler_unregister(wonder->pdev);
			wonder->rx_handler_registered = false;
		}
	}

	old = xchg(&wonder->vdev, NULL);
	if (old) {
		synchronize_rcu();
		dev_put(old);
	}
}

#define WONDER_TX_ROOM (sizeof(struct ieee80211_radiotap_header) + 1 + sizeof(struct wonder_txd))
/* --- mac80211 Operation Implementations (The Core Middleware Logic) --- */
static void wonder_tx(struct ieee80211_hw *hw,
		      struct ieee80211_tx_control *control,
		      struct sk_buff *skb)
{
	struct wonder_data *wonder = hw->priv;
	struct net_device *pdev;
	struct net_device *vdev;
	struct ieee80211_radiotap_header *radhdr;
	struct ieee80211_hdr *hdr;
	struct wonder_txd *txd;

	rcu_read_lock();
	pdev = READ_ONCE(wonder->pdev);
	vdev = READ_ONCE(wonder->vdev);
	if (unlikely(!pdev) || unlikely(!vdev)) {
		wonder_err_rl("Physical device does not exist, dropping packet.\n");
		goto drop;
	}

	if (!pskb_may_pull(skb, sizeof(struct ieee80211_hdr_3addr))) {
		vdev->stats.tx_errors++;
		wonder_err_rl("Invalid 802.11 header, dropping packet.\n");
		goto drop;
	}
	hdr = (struct ieee80211_hdr *)skb->data;
	if (ieee80211_is_data_qos(hdr->frame_control) &&
	    !pskb_may_pull(skb, ieee80211_hdrlen(hdr->frame_control))) {
		vdev->stats.tx_errors++;
		goto drop;
	}
	if (skb_cow_head(skb, WONDER_TX_ROOM)) {
		vdev->stats.tx_errors++;
		wonder_err_rl("Insufficient headroom, dropping packet.\n");
		goto drop;
	}

	if (IS_ENABLED(CONFIG_WONDER_TX_DEBUG)) {
		wonder_error("Forward packet to pdev %s, len %d\n", pdev->name, skb->len);
		wonder_hexdump("wonder_tx: ", skb->data, skb->len);
	}

	hdr = (struct ieee80211_hdr *)skb->data;
	/* mac80211 probe request may use Broadcast BSSID; correct it here. */
	if (wonder->iftype == NL80211_IFTYPE_ADHOC &&
	    ieee80211_is_probe_req(hdr->frame_control)) {
		struct ieee80211_vif *vif = READ_ONCE(wonder->vif);

		if (vif) {
			struct ieee80211_bss_conf *bss_conf = &vif->bss_conf;

			memcpy(hdr->addr3, bss_conf->bssid, ETH_ALEN);
		}
	}

	/* Require headroom for radiotap and wonder_txd */
	skb_push(skb, WONDER_TX_ROOM);
	txd = (struct wonder_txd *)skb->data;
	/* Assign wonder txd */
	txd->frame_type = le16_to_cpu(hdr->frame_control) & IEEE80211_FCTL_FTYPE;
	txd->is_unicast = !is_multicast_ether_addr(hdr->addr1);
	txd->tid = ieee80211_is_data_qos(hdr->frame_control) ?
		   ieee80211_get_tid(hdr) : 0;
	skb_pull(skb, sizeof(struct wonder_txd));
	/* Monitor mode requires non-zero length of radiotap. */
	radhdr = (struct ieee80211_radiotap_header *)skb->data;
	memset(radhdr, 0, sizeof(*radhdr) + 1);
	radhdr->it_version = 0;
	radhdr->it_pad = 0;
	radhdr->it_len = cpu_to_le16(sizeof(struct ieee80211_radiotap_header) + 1);
	/* Assign the skb to the physical device for transmission */
	skb->dev = pdev;

	if (unlikely(!netif_running(pdev) || !netif_device_present(pdev)))
		goto drop;

	/* Report fake TX status to adjust rate and AMSDU length */
	wonder_txs_direct_report(hw, control ? control->sta : NULL, skb);

	dev_sw_netstats_tx_add(vdev, 1, skb->len);
	vdev->stats.tx_packets++;
	vdev->stats.tx_bytes += skb->len;
	/* Call the physical device's transmit handler */
	dev_queue_xmit(skb);
	rcu_read_unlock();
	return;
drop:
	if (vdev)
		dev_core_stats_tx_dropped_inc(vdev);
	rcu_read_unlock();
	dev_kfree_skb_any(skb);
}

static int wonder_start(struct ieee80211_hw *hw)
{
	struct wonder_data *wonder = hw->priv;
	struct wondertap_init_params wondertap_init_params = {};
	struct wondertap_capability wondertap_capabilities = {};
	const char *pdev_name = physical_name;
	int ret;

	if (!pdev_name || !*pdev_name)
		return -EINVAL;

	/* This should turn on the hardware and frame reception. */
	wonder_info("HW started.\n");
	ret = wondertap_get_capabilities(&wonder->wondertap_data, &wondertap_capabilities);
	if (ret) {
		wonder_error("Failed to get wondertap capabilities, error: %d\n", ret);
		return ret;
	}

	wonder_info("wondertap version: %u\n", wondertap_capabilities.version);
	wonder_info("wondertap capabilities: 0x%X\n", wondertap_capabilities.raw_bits);

	wondertap_init_params.ampdu_enable = wondertap_capabilities.bits.ampdu_aggregation;
	wondertap_init_params.amsdu_enable = wondertap_capabilities.bits.amsdu_aggregation;
	wondertap_init_params.rate_adaptation_enable = wondertap_capabilities.bits.rate_adaptation;
	ret = wondertap_init(&wonder->wondertap_data, &wondertap_init_params);
	if (ret) {
		wonder_error("Failed to initialize wondertap0, error: %d\n", ret);
		return ret;
	}
	/*
	 * The vendor-specific init() operation may create the underlying physical
	 * network device, so retrieve it after wondertap_init().
	 */
	ret = wonder_pdev_get(wonder, pdev_name);
	if (ret) {
		wonder_error("Failed to get physical device %s\n", pdev_name);
		wondertap_deinit(&wonder->wondertap_data);
		return ret;
	}

	/* turn on frame reception */
	ret = wonder_rx_setup(wonder);
	if (ret) {
		wonder_pdev_put(wonder);
		wondertap_deinit(&wonder->wondertap_data);
		return ret;
	}
	return 0;
}

static void wonder_stop(struct ieee80211_hw *hw)
{
	struct wonder_data *wonder = hw->priv;

	wonder_info("HW stopped.\n");
	wonder_rx_reset(wonder);
	wonder_pdev_put(wonder);
	wondertap_deinit(&wonder->wondertap_data);
}

static int wonder_config(struct ieee80211_hw *hw, u32 changed)
{
	wonder_debug(DRV_NAME ": HW configuration changed (0x%X).\n", changed);
	return 0;
}

static void wonder_configure_filter(struct ieee80211_hw *hw,
				    unsigned int changed_flags,
				    unsigned int *total_flags,
				    u64 multicast)
{
	struct wonder_data *wonder = hw->priv;
	const unsigned int supported = FIF_ALLMULTI |
				       FIF_BCN_PRBRESP_PROMISC |
				       FIF_CONTROL |
				       FIF_PROBE_REQ |
				       FIF_MCAST_ACTION;

	wonder_info("RX filter configured (changed=0x%X).\n", changed_flags);
	*total_flags &= supported;
	wonder->config_filters = *total_flags;
}

static void wonder_wake_tx_queue(struct ieee80211_hw *hw,
				 struct ieee80211_txq *txq)
{
	struct wonder_data *wonder = hw->priv;
	unsigned long frame_count = 0;
	unsigned long byte_count = 0;

	if (IS_ENABLED(CONFIG_WONDER_TX_DEBUG))
		wonder_info("TX queue woken up.\n");

	ieee80211_txq_get_depth(txq, &frame_count, &byte_count);
	if (IS_ENABLED(CONFIG_WONDER_TX_DEBUG))
		wonder_info("Waking up TXQ for AC %d, mac80211 has %lu frames (%lu bytes) pending\n",
			    txq->ac, frame_count, byte_count);

	if (!wonder->tx_stop)
		ieee80211_handle_wake_tx_queue(hw, txq);
}

static void wonder_channel_switch(struct ieee80211_hw *hw,
				  struct ieee80211_vif *vif,
				  struct ieee80211_channel_switch *ch_switch)
{
}

/* --- NAN Operation Implementations (Mandatory for NL80211_IFTYPE_NAN support) --- */

static int wonder_start_nan(struct ieee80211_hw *hw,
			    struct ieee80211_vif *vif,
			    struct cfg80211_nan_conf *conf)
{
	wonder_info("START NAN operation on VIF (Type: %d).\n", vif->type);
	return 0;
}

static int wonder_stop_nan(struct ieee80211_hw *hw,
			   struct ieee80211_vif *vif)
{
	wonder_info("STOP NAN operation on VIF (Type: %d).\n", vif->type);
	return 0;
}

static int wonder_add_nan_func(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif,
			       const struct cfg80211_nan_func *nan_func)
{
	wonder_info("ADD NAN function (VIF: %d, Instance ID: %u).\n",
		    vif->type, nan_func->instance_id);
	return 0;
}

static void wonder_del_nan_func(struct ieee80211_hw *hw,
				struct ieee80211_vif *vif,
				u8 instance_id)
{
	wonder_info("DELETE NAN function (VIF: %d, Instance ID: %u).\n",
		    vif->type, instance_id);
}

static int wonder_force_set_mac(struct wonder_data *wonder,
				struct ieee80211_vif *vif)
{
	struct net_device *pdev = wonder->pdev;
	struct net_device *vdev = wonder->vdev;

	if (!pdev || !vdev)
		return -ENODEV;

	eth_hw_addr_set(vdev, pdev->dev_addr);
	memcpy(vif->addr, pdev->dev_addr, ETH_ALEN);
	ether_addr_copy(vif->bss_conf.addr, vif->addr);
	wonder_info("Set physical mac address %pM to virtual interface %s\n",
		    pdev->dev_addr, vdev->name);
	return 0;
}

static int wonder_add_interface(struct ieee80211_hw *hw,
				struct ieee80211_vif *vif)
{
	struct wonder_data *wonder = hw->priv;
	struct wireless_dev *wdev;
	struct net_device *vdev;

	if (wonder->vif) {
		if (vif->type != NL80211_IFTYPE_STATION) {
			wonder_error("Only one virtual interface other than STATION is supported.\n");
			return -EOPNOTSUPP;
		}
	}

	if (vif->type != NL80211_IFTYPE_MONITOR &&
	    vif->type != NL80211_IFTYPE_ADHOC &&
	    vif->type != NL80211_IFTYPE_STATION &&
	    vif->type != NL80211_IFTYPE_NAN) {
		wonder_error("Interface type %d not supported.\n", vif->type);
		return -EOPNOTSUPP;
	}

	wdev = ieee80211_vif_to_wdev(vif);
	if (!wdev || !wdev->netdev)
		return -EINVAL;

	vdev = wdev->netdev;
	dev_hold(vdev);
	{
		struct net_device *old = xchg(&wonder->vdev, vdev);

		if (old) {
			synchronize_rcu();
			dev_put(old);
		}
	}
	wonder->vif = vif;
	wonder->iftype = wdev->iftype;
	wonder_info("Added virtual interface %s (Type: %d), name %s\n",
		    wiphy_name(hw->wiphy), vif->type, vdev->name);
	{
		int ret = wonder_force_set_mac(wonder, vif);

		if (ret) {
			struct net_device *old = xchg(&wonder->vdev, NULL);

			wonder->vif = NULL;
			wonder->iftype = NL80211_IFTYPE_MONITOR;
			if (old) {
				synchronize_rcu();
				dev_put(old);
			}
		}
		return ret;
	}
}

static void wonder_remove_interface(struct ieee80211_hw *hw,
				    struct ieee80211_vif *vif)
{
	struct wonder_data *wonder = hw->priv;

	if (wonder->vif == vif) {
		struct net_device *old = xchg(&wonder->vdev, NULL);

		WRITE_ONCE(wonder->vif, NULL);
		wonder->iftype = NL80211_IFTYPE_MONITOR;
		synchronize_rcu();
		if (old)
			dev_put(old);
	}
	wonder_info("Removed virtual interface.\n");
}

static bool wonder_amsdu_sanity(struct ieee80211_hw *hw,
				struct sk_buff *head,
				struct sk_buff *skb)
{
	wonder_info("TX AMSDU sanity check.\n");
	return true;
}

static int wonder_ampdu_action(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif,
			       struct ieee80211_ampdu_params *params)
{
	wonder_info("%s().\n", __func__);
	return 0;
}

static void wonder_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 u32 queues, bool drop)
{
	wonder_info("%s().\n", __func__);
}

static void wonder_flush_sta(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			     struct ieee80211_sta *sta)
{
	wonder_info("%s().\n", __func__);
}

static int wonder_sta_add(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			  struct ieee80211_sta *sta)
{
	wonder_info("%s().\n", __func__);
	return 0;
}

static int wonder_sta_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			     struct ieee80211_sta *sta)
{
	wonder_info("%s().\n", __func__);
	wonder_txs_purge_sta(sta);
	return 0;
}

static void wonder_sta_notify(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			      enum sta_notify_cmd cmd, struct ieee80211_sta *sta)
{
	wonder_info("%s().\n", __func__);
}

static int wonder_sta_set_txpwr(struct ieee80211_hw *hw,
				struct ieee80211_vif *vif,
				struct ieee80211_sta *sta)
{
	wonder_info("%s().\n", __func__);
	return 0;
}

static void wonder_sta_pre_rcu_remove(struct ieee80211_hw *hw,
				      struct ieee80211_vif *vif,
				      struct ieee80211_sta *sta)
{
	wonder_info("%s().\n", __func__);
}

static void wonder_sta_rate_tbl_update(struct ieee80211_hw *hw,
				       struct ieee80211_vif *vif,
				       struct ieee80211_sta *sta)
{
	struct ieee80211_sta_rates *sta_rates;
	int i;

	rcu_read_lock();
	sta_rates = rcu_dereference(sta->rates);
	if (sta_rates) {
		for (i = 0; i < ARRAY_SIZE(sta_rates->rate); i++) {
			if (sta_rates->rate[i].idx < 0 || !sta_rates->rate[i].count)
				break;
		}
	}
	rcu_read_unlock();
}

static void wonder_sta_statistics(struct ieee80211_hw *hw,
				  struct ieee80211_vif *vif,
				  struct ieee80211_sta *sta,
				  struct station_info *sinfo)
{
	wonder_info("%s().\n", __func__);
}

static int wonder_tx_last_beacon(struct ieee80211_hw *hw)
{
	struct wonder_data *wonder = hw->priv;

	return wonder->iftype == NL80211_IFTYPE_ADHOC;
}

static const struct ieee80211_ops wonder_mac80211_ops = {
	.tx                     = wonder_tx,
	.start                  = wonder_start,
	.stop                   = wonder_stop,
	.config                 = wonder_config,
	.add_interface          = wonder_add_interface,
	.remove_interface       = wonder_remove_interface,
	.configure_filter       = wonder_configure_filter,
	.wake_tx_queue          = wonder_wake_tx_queue,
	.channel_switch         = wonder_channel_switch,
	/* --- Mandatory NAN Hooks --- */
	.start_nan              = wonder_start_nan,
	.stop_nan               = wonder_stop_nan,
	.add_nan_func           = wonder_add_nan_func,
	.del_nan_func           = wonder_del_nan_func,
	/* --- AMSDU Support -- */
	.can_aggregate_in_amsdu = wonder_amsdu_sanity,
	/* --- AMPDU Support --- */
	.ampdu_action           = wonder_ampdu_action,
	/* --- Station Support --- */
	.sta_add                = wonder_sta_add,
	.sta_remove             = wonder_sta_remove,
	.sta_notify             = wonder_sta_notify,
	.sta_set_txpwr          = wonder_sta_set_txpwr,
	.sta_pre_rcu_remove     = wonder_sta_pre_rcu_remove,
	.sta_rate_tbl_update    = wonder_sta_rate_tbl_update,
	.sta_statistics         = wonder_sta_statistics,
	/* --- TXQ Support --- */
	.flush                  = wonder_flush,
	.flush_sta              = wonder_flush_sta,
	/* -- ADHOC Support -- */
	.tx_last_beacon         = wonder_tx_last_beacon,
};

int wonder_features_init(struct wonder_data *wonder)
{
	struct ieee80211_hw *hw = wonder->hw;
	int ret;

	/* Initialize TX status queue before exposing hw to mac80211 */
	ret = wonder_txs_queue_init();
	if (ret) {
		wonder_error("Failed to initialize TX status queue: %d\n", ret);
		return ret;
	}

	/* Set regulator before register_hw */
	ret = wonder_set_custom_regulator(hw);
	if (ret)
		wonder_warn("Failed to set custom regulatory domain: %d\n", ret);

	/* Register with mac80211 */
	ret = ieee80211_register_hw(hw);
	if (ret) {
		wonder_error("Wonder Virtual Soft-MAC Driver load failed: %d\n", ret);
		wonder_txs_queue_exit();
		return ret;
	}
	wonder->hw_registered = true;

	wonder_get_regulator_domain(hw);

	wonder_info("Wonder Virtual Soft-MAC Driver loaded successfully.\n");
	return 0;
}

void wonder_features_exit(struct wonder_data *wonder)
{
	if (wonder->hw_registered) {
		ieee80211_unregister_hw(wonder->hw);
		wonder->hw_registered = false;
	}
	wonder_txs_queue_exit();
	wonder_info("Wonder Virtual Soft-MAC Driver unloaded successfully.\n");
}

struct wonder_data *wonder_mac80211_init(void)
{
	struct ieee80211_hw *hw;
	struct wonder_data *wonder = NULL;
	u8 random_mac_addr[ETH_ALEN];
	int ret;

	hw = ieee80211_alloc_hw_nm(sizeof(*wonder), &wonder_mac80211_ops, DRV_NAME);
	if (!hw) {
		wonder_error("Failed to allocate mac80211 hardware.\n");
		return NULL;
	}

	wonder = hw->priv;
	wonder->hw = hw;
	wonder->pdev = NULL;
	wonder->data_version = WONDER_DATA_80211_RADIOTAP;
	wonder->iftype = NL80211_IFTYPE_MONITOR;
	wonder->config_filters = 0;
	wonder->tx_stop = false;
	wonder->hw_registered = false;

	/* Prepare wondertap structure once */
	wondertap_prep(&wonder->wondertap_data);

	/* Set Band Capabilities */
	hw->wiphy->bands[NL80211_BAND_2GHZ] = &wonder_band_2ghz;
	hw->wiphy->bands[NL80211_BAND_5GHZ] = &wonder_band_5ghz;

	/* Set Vendor Command Capabilities for cfg80211 */
	hw->wiphy->vendor_commands = wonder_get_wiphy_vendor_command();
	hw->wiphy->n_vendor_commands = wonder_get_wiphy_vendor_command_array_size();

	/* To support WMM (QoS), queues must be at least 4 */
	hw->queues = 4;

	/* Set Hardware Capabilities */
	ieee80211_hw_set(hw, SUPPORTS_PS);
	ieee80211_hw_set(hw, SINGLE_SCAN_ON_ALL_BANDS);
	ieee80211_hw_set(hw, SIGNAL_DBM);
	ieee80211_hw_set(hw, TX_AMSDU);
	ieee80211_hw_set(hw, SUPPORT_FAST_XMIT);
	/* NO_AUTO_VIF ensures no default interface is created automatically. */
	ieee80211_hw_set(hw, NO_AUTO_VIF);

	eth_random_addr(random_mac_addr);
	SET_IEEE80211_PERM_ADDR(hw, random_mac_addr);
	wonder_info("Set default random MAC addr: %pM\n", random_mac_addr);

	hw->extra_tx_headroom = 0;

	hw->wiphy->interface_modes |=
		BIT(NL80211_IFTYPE_ADHOC) |
		BIT(NL80211_IFTYPE_MONITOR) |
		BIT(NL80211_IFTYPE_NAN) |
		BIT(NL80211_IFTYPE_STATION);

	hw->wiphy->nan_supported_bands |= BIT(NL80211_BAND_2GHZ);
	wiphy_ext_feature_set(hw->wiphy, NL80211_EXT_FEATURE_VHT_IBSS);

	ret = wonder_features_init(wonder);
	if (unlikely(ret)) {
		wonder_error("Failed to register mac80211 hardware. Ret: %d\n", ret);
		ieee80211_free_hw(hw);
		return NULL;
	}

	ret = wonder_ssr_init(wonder);
	if (ret) {
		wonder_error("Failed to initialize SSR notifier. Ret: %d\n", ret);
		wonder_features_exit(wonder);
		ieee80211_free_hw(hw);
		return NULL;
	}

	g_wonder = wonder;
	return wonder;
}

void wonder_mac80211_unregister(struct wonder_data *wonder)
{
	if (!wonder)
		return;

	wonder_ssr_exit(wonder);
	if (wonder->hw_registered) {
		ieee80211_unregister_hw(wonder->hw);
		wonder->hw_registered = false;
	}
}

void wonder_mac80211_free(struct wonder_data *wonder)
{
	if (!wonder)
		return;

	wonder_txs_queue_exit();
	ieee80211_free_hw(wonder->hw);
	if (g_wonder == wonder)
		g_wonder = NULL;
}

void wonder_mac80211_exit(void)
{
	struct wonder_data *wonder = g_wonder;

	if (!wonder)
		return;

	wonder_mac80211_unregister(wonder);
	wonder_mac80211_free(wonder);
}
