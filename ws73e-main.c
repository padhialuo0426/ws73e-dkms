// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/skbuff.h>
#include <linux/unaligned.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>

#include "ws73e.h"

#define WS73E_RX_SIZE (20 * 1024)
#define WS73E_RX_DEPTH 4
#define WS73E_IN_HEADER 92
#define WS73E_OUT_HEADER 64
#define WS73E_HCC_HEADER 4
#define WS73E_USB_HEADER 12
#define WS73E_HCC_SLOTS 24
#define WS73E_TX_LIMIT 128
#define WS73E_SLE_RX_LIMIT 512
#define WS73E_XFER_TIMEOUT 800
#define WS73E_SLE_RESET_TIMEOUT 1600
#define WS73E_DLI_HEADER 5
#define WS73E_DLI_COMMAND 0xa1
#define WS73E_DLI_EVENT 0xa2
#define WS73E_DLI_CMD_COMPLETE 0x0002
#define WS73E_DLI_RESET 0x0408

enum ws73e_queue {
	WS73E_BLE = 7,
	WS73E_SLE = 8,
	WS73E_PLATFORM = 9,
	WS73E_BSLE = 10,
};

enum ws73e_action {
	WS73E_BLE_OPEN,
	WS73E_BLE_CLOSE,
	WS73E_SLE_OPEN,
	WS73E_SLE_CLOSE,
};

struct ws73e_rx_slot {
	struct urb *urb;
	struct completion done;
};

struct ws73e {
	struct usb_interface *intf;
	struct usb_device *usb;
	struct kref refs;
	struct work_struct start_work;
	struct work_struct tx_work;
	struct task_struct *reader;
	struct ws73e_rx_slot rx[WS73E_RX_DEPTH];
	atomic_t rx_bad_length, rx_salvaged, rx_bad_slot, rx_nomem, rx_full;
	struct hci_dev *hdev;
	struct miscdevice sle;
	int index;
	char sle_name[24];
	u8 in, out, reg_in, reg_out, intr;
	u16 out_maxpacket;
	bool boot, dead, hci_registered, sle_registered, configured;
	/* Lock order: radio_mutex -> tx_mutex -> sle_rx.lock.
	 * sle_rx_mutex nests only sle_rx.lock, and RX takes no mutex.
	 */
	struct mutex tx_mutex, radio_mutex, sle_rx_mutex;
	wait_queue_head_t events;
	unsigned long actions;
	struct sk_buff_head ble_tx, sle_rx;
	bool sle_needs_close;	/* radio_mutex */
	bool sle_dirty;		/* tx_mutex: commands newer than the last reset */
	bool sle_open;		/* sle_rx.lock: userspace RX enabled */
	int sle_reset_status;	/* sle_rx.lock: -EINPROGRESS until DLI completion */
	u32 sequence;
	int queue;
	bdaddr_t address;
};

static DEFINE_IDA(ws73e_ids);

static const u8 ws73e_sle_reset[] = {
	WS73E_DLI_COMMAND, WS73E_DLI_RESET & 0xff, WS73E_DLI_RESET >> 8, 0, 0,
};

static void ws73e_sle_set_rx(struct ws73e *ws, bool open)
{
	struct sk_buff_head purge;

	__skb_queue_head_init(&purge);
	spin_lock_irq(&ws->sle_rx.lock);
	ws->sle_open = open && !READ_ONCE(ws->dead);
	skb_queue_splice_init(&ws->sle_rx, &purge);
	spin_unlock_irq(&ws->sle_rx.lock);
	__skb_queue_purge(&purge);
}

static void ws73e_release(struct kref *ref)
{
	struct ws73e *ws = container_of(ref, struct ws73e, refs);
	int i;

	if (ws->index >= 0)
		ida_free(&ws73e_ids, ws->index);
	skb_queue_purge(&ws->sle_rx);
	for (i = 0; i < WS73E_RX_DEPTH; i++)
		usb_free_urb(ws->rx[i].urb);
	usb_put_dev(ws->usb);
	kfree(ws);
}

int ws73e_bulk_msg(struct usb_device *usb, const bool *dead, unsigned int pipe,
		  void *buffer, int len, int *actual, int timeout)
{
	const char *direction = usb_pipein(pipe) ? "IN" : "OUT";
	int ret, clear;

	if (READ_ONCE(*dead))
		return -ENODEV;
	ret = usb_bulk_msg(usb, pipe, buffer, len, actual, timeout);
	if (READ_ONCE(*dead) || ret == -ENODEV || ret == -ESHUTDOWN)
		return ret;
	if (ret == -EPIPE) {
		/* Leave replay to the caller: an OUT transfer may have reached firmware. */
		clear = usb_clear_halt(usb, pipe);
		dev_warn_ratelimited(&usb->dev, "bulk %s ep %u stalled, clear halt: %d\n",
				     direction, usb_pipeendpoint(pipe), clear);
	} else if (ret && ret != -ETIMEDOUT) {
		dev_warn_ratelimited(&usb->dev, "bulk %s ep %u failed: %d\n",
				     direction, usb_pipeendpoint(pipe), ret);
	}
	return ret;
}

static int ws73e_bulk_out(struct ws73e *ws, u8 ep, void *buffer, size_t size)
{
	unsigned int pipe = usb_sndbulkpipe(ws->usb, ep);
	int actual, ret;

	ret = ws73e_bulk_msg(ws->usb, &ws->dead, pipe, buffer, size, &actual, WS73E_XFER_TIMEOUT);
	if (!ret && actual != size) {
		dev_warn_ratelimited(&ws->usb->dev, "short bulk OUT ep %u: %d of %zu bytes\n",
				     ep, actual, size);
		ret = -EIO;
	}
	/* USB runtime bulk frames of an exact packet multiple need a delimiter. */
	if (!ret && ep == ws->out && !(size % ws->out_maxpacket))
		ret = ws73e_bulk_msg(ws->usb, &ws->dead, pipe, buffer, 0, &actual,
				     WS73E_XFER_TIMEOUT);
	return ret;
}

/* Buffers built on the stack must be copied before submitting them to USB. */
static int ws73e_bulk_out_copy(struct ws73e *ws, u8 ep, const void *data, size_t size)
{
	void *buffer;
	int ret;

	buffer = kmemdup(data, size, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	ret = ws73e_bulk_out(ws, ep, buffer, size);
	kfree(buffer);
	return ret;
}

static int ws73e_descriptor(struct ws73e *ws, u32 type, u8 queue)
{
	u8 frame[WS73E_USB_HEADER + WS73E_HCC_SLOTS] = {};

	put_unaligned_le32(3, frame); /* USB_HCC_CONTROL_MSG */
	put_unaligned_le32(ws->sequence++, frame + 8);
	put_unaligned_le32(type, frame + WS73E_USB_HEADER);
	frame[16] = queue;
	return ws73e_bulk_out_copy(ws, ws->out, frame, sizeof(frame));
}

static int ws73e_wait_sle_reset(struct ws73e *ws)
{
	lockdep_assert_held(&ws->tx_mutex);

	if (!wait_event_timeout(ws->events, READ_ONCE(ws->dead) ||
				 READ_ONCE(ws->sle_reset_status) != -EINPROGRESS,
				 msecs_to_jiffies(WS73E_SLE_RESET_TIMEOUT)))
		return -ETIMEDOUT;
	return READ_ONCE(ws->dead) ? -ENODEV : READ_ONCE(ws->sle_reset_status);
}

static int ws73e_send_locked(struct ws73e *ws, u8 queue, u8 type, const void *data, u16 len)
{
	size_t size = WS73E_OUT_HEADER + max_t(size_t, 64, ALIGN(len + WS73E_HCC_HEADER, 8));
	bool command = queue == WS73E_SLE && len >= WS73E_DLI_HEADER &&
		       *(const u8 *)data == WS73E_DLI_COMMAND;
	bool reset = command && len == sizeof(ws73e_sle_reset) &&
		     !memcmp(data, ws73e_sle_reset, len);
	u8 *frame;
	int ret;

	lockdep_assert_held(&ws->tx_mutex);

	if (READ_ONCE(ws->dead))
		return -ENODEV;
	/* A reset event carries only the opcode. Keep at most one reset in flight. */
	if (reset && READ_ONCE(ws->sle_reset_status) == -EINPROGRESS) {
		ret = ws73e_wait_sle_reset(ws);
		if (ret == -ETIMEDOUT || ret == -ENODEV)
			return ret;
	}

	frame = kzalloc(size, GFP_KERNEL);
	if (!frame)
		return -ENOMEM;
	if (ws->queue != queue) {
		ws->queue = -1;
		ret = ws73e_descriptor(ws, 1, queue); /* Switch queue */
		if (!ret)
			ret = ws73e_descriptor(ws, 0, 0); /* Reset aggregation */
		if (ret)
			goto out;
		ws->queue = queue;
	}
	put_unaligned_le32(size, frame + 4);
	put_unaligned_le32(ws->sequence++, frame + 8);
	frame[WS73E_OUT_HEADER] = type;
	frame[WS73E_OUT_HEADER + 1] = queue;
	put_unaligned_le16(queue == WS73E_BLE || queue == WS73E_SLE ? len : len + WS73E_HCC_HEADER,
			   frame + WS73E_OUT_HEADER + 2);
	memcpy(frame + WS73E_OUT_HEADER + WS73E_HCC_HEADER, data, len);
	if (command) {
		ws->sle_dirty = !reset;
		if (reset) {
			/* Arm before submission. RX can complete even before Bulk OUT returns. */
			spin_lock_irq(&ws->sle_rx.lock);
			WRITE_ONCE(ws->sle_reset_status, -EINPROGRESS);
			spin_unlock_irq(&ws->sle_rx.lock);
		}
	}
	ret = ws73e_bulk_out(ws, ws->out, frame, size);
	if (ret)
		ws->queue = -1;
out:
	kfree(frame);
	return ret;
}

static int ws73e_send(struct ws73e *ws, u8 queue, u8 type, const void *data, u16 len)
{
	int ret;

	mutex_lock(&ws->tx_mutex);
	ret = ws73e_send_locked(ws, queue, type, data, len);
	mutex_unlock(&ws->tx_mutex);
	return ret;
}

static int ws73e_read_register(struct ws73e *ws, u16 reg, u32 *value)
{
	__le32 setup[4] = { 0, 0, cpu_to_le32(reg), cpu_to_le32((1U << 30) | 8) };
	__le32 *reply;
	int ret, actual;

	reply = kmalloc(sizeof(*reply), GFP_KERNEL);
	if (!reply)
		return -ENOMEM;
	ret = ws73e_bulk_out_copy(ws, ws->reg_out, setup, sizeof(setup));
	if (!ret) {
		ret = ws73e_bulk_msg(ws->usb, &ws->dead, usb_rcvbulkpipe(ws->usb, ws->reg_in),
				     reply, sizeof(*reply), &actual, WS73E_XFER_TIMEOUT);
		if (!ret && actual != sizeof(*reply))
			ret = -EIO;
		if (!ret)
			*value = le32_to_cpu(*reply);
	}
	kfree(reply);
	return ret;
}

static int ws73e_write_register(struct ws73e *ws, u16 reg, u32 value)
{
	__le32 setup[4] = { 0, 0, cpu_to_le32(reg), cpu_to_le32((1U << 30) | 9) };
	__le32 data = cpu_to_le32(value);
	int ret;

	ret = ws73e_bulk_out_copy(ws, ws->reg_out, setup, sizeof(setup));
	if (ret)
		return ret;
	return ws73e_bulk_out_copy(ws, ws->reg_out, &data, sizeof(data));
}

static int ws73e_efuse_byte(struct ws73e *ws, u8 address, u8 *byte)
{
	u32 value;
	int ret, attempt;

	ret = ws73e_read_register(ws, 0x8018, &value);
	if (ret || (value & (BIT(3) | BIT(2))) != BIT(2))
		return ret ?: -EIO;
	ret = ws73e_write_register(ws, 0x8014, address);
	if (ret)
		return ret;
	/* SDK's EFUSE read enable, never the programming command. */
	ret = ws73e_write_register(ws, 0x8010, 0x5a5a);
	if (ret)
		return ret;
	for (attempt = 0; attempt < 20; attempt++) {
		ret = ws73e_read_register(ws, 0x8018, &value);
		if (ret)
			return ret;
		if ((value & (BIT(3) | BIT(1))) == BIT(1)) {
			ret = ws73e_read_register(ws, 0x801c, &value);
			if (!ret)
				*byte = value;
			return ret;
		}
		usleep_range(100, 250);
	}
	return -ETIMEDOUT;
}

static void ws73e_get_address(struct ws73e *ws)
{
	u8 mac[ETH_ALEN];
	int base, i;

	/* SDK checks the three factory MAC slots from newest to oldest. */
	for (base = 112; base >= 100; base -= ETH_ALEN) {
		for (i = 0; i < ETH_ALEN; i++) {
			if (ws73e_efuse_byte(ws, base + i, &mac[i]))
				goto random;
		}
		if (is_valid_ether_addr(mac)) {
			for (i = ETH_ALEN - 1; i >= 3; i--) {
				if (++mac[i])
					break;
			}
			goto copy;
		}
	}
random:
	eth_random_addr(mac);
	dev_warn(&ws->intf->dev, "no readable factory BLE address, using a local address\n");
copy:
	for (i = 0; i < ETH_ALEN; i++)
		ws->address.b[i] = mac[ETH_ALEN - 1 - i];
}

static int ws73e_action_locked(struct ws73e *ws, enum ws73e_action action)
{
	static const u8 commands[] = { 25, 26, 29, 30 };
	__le32 command = cpu_to_le32(commands[action]);
	long timeout;
	int ret;

	lockdep_assert_held(&ws->radio_mutex);

	if (READ_ONCE(ws->dead))
		return -ENODEV;
	clear_bit(action, &ws->actions);
	ret = usb_control_msg_send(ws->usb, 0, 0, USB_TYPE_CLASS | USB_RECIP_INTERFACE,
				   0, 0, &command, sizeof(command), WS73E_XFER_TIMEOUT,
				   GFP_KERNEL);
	if (ret)
		return ret;
	timeout = wait_event_timeout(ws->events, READ_ONCE(ws->dead) ||
				     test_bit(action, &ws->actions), msecs_to_jiffies(1600));
	return READ_ONCE(ws->dead) ? -ENODEV : (timeout ? 0 : -ETIMEDOUT);
}

static int ws73e_action(struct ws73e *ws, enum ws73e_action action)
{
	int ret;

	mutex_lock(&ws->radio_mutex);
	ret = ws73e_action_locked(ws, action);
	mutex_unlock(&ws->radio_mutex);
	return ret;
}

static void ws73e_rx_hci(struct ws73e *ws, const u8 *data, size_t len)
{
	struct hci_dev *hdev = READ_ONCE(ws->hdev);
	struct sk_buff *skb;
	u8 type;

	if (!hdev || len < 2)
		return;
	type = *data++;
	len--;
	switch (type) {
	case HCI_EVENT_PKT:
		if (len < HCI_EVENT_HDR_SIZE || len != HCI_EVENT_HDR_SIZE + data[1])
			return;
		break;
	case HCI_ACLDATA_PKT:
		if (len < HCI_ACL_HDR_SIZE || len != HCI_ACL_HDR_SIZE + get_unaligned_le16(data + 2))
			return;
		break;
	case HCI_ISODATA_PKT:
		if (len < HCI_ISO_HDR_SIZE || len != HCI_ISO_HDR_SIZE + (get_unaligned_le16(data + 2) & 0x3fff))
			return;
		break;
	default:
		return;
	}
	skb = bt_skb_alloc(len, GFP_KERNEL);
	if (!skb)
		return;
	skb_put_data(skb, data, len);
	hci_skb_pkt_type(skb) = type;
	/* SDK firmware advertises extended advertising but rejects 0x2035. */
	if (type == HCI_EVENT_PKT && len == HCI_EVENT_HDR_SIZE + 3 + 9 &&
	    data[0] == HCI_EV_CMD_COMPLETE &&
	    get_unaligned_le16(data + HCI_EVENT_HDR_SIZE + 1) == HCI_OP_LE_READ_LOCAL_FEATURES &&
	    data[HCI_EVENT_HDR_SIZE + 3] == 0)
		skb->data[HCI_EVENT_HDR_SIZE + 5] &= ~(HCI_LE_EXT_ADV | HCI_LE_PERIODIC_ADV);
	hdev->stat.byte_rx += len;
	hci_recv_frame(hdev, skb);
}

static void ws73e_rx_sle(struct ws73e *ws, const u8 *data, size_t len)
{
	bool reset_complete = false, accept, full;
	struct sk_buff *skb;

	if (!len)
		return;
	spin_lock_irq(&ws->sle_rx.lock);
	if (ws->sle_reset_status == -EINPROGRESS && len >= WS73E_DLI_HEADER + 4 &&
	    data[0] == WS73E_DLI_EVENT && get_unaligned_le16(data + 1) == WS73E_DLI_CMD_COMPLETE &&
	    get_unaligned_le16(data + 3) == len - WS73E_DLI_HEADER &&
	    get_unaligned_le16(data + WS73E_DLI_HEADER) == WS73E_DLI_RESET) {
		WRITE_ONCE(ws->sle_reset_status, data[WS73E_DLI_HEADER + 3] ? -EIO : 0);
		reset_complete = true;
	}
	accept = ws->sle_open && !READ_ONCE(ws->dead);
	spin_unlock_irq(&ws->sle_rx.lock);
	if (reset_complete)
		wake_up_all(&ws->events);
	if (!accept)
		return;

	skb = alloc_skb(len, GFP_KERNEL);
	if (!skb) {
		atomic_inc(&ws->rx_nomem);
		return;
	}
	skb_put_data(skb, data, len);
	spin_lock_irq(&ws->sle_rx.lock);
	accept = ws->sle_open && !READ_ONCE(ws->dead);
	full = ws->sle_rx.qlen >= WS73E_SLE_RX_LIMIT;
	if (accept && !full)
		__skb_queue_tail(&ws->sle_rx, skb);
	spin_unlock_irq(&ws->sle_rx.lock);

	if (accept && !full) {
		wake_up_interruptible(&ws->events);
	} else {
		if (accept) {
			atomic_inc(&ws->rx_full);
			dev_warn_ratelimited(&ws->usb->dev, "dropping SLE RX frame: queue full\n");
		}
		kfree_skb(skb);
	}
}

static void ws73e_rx_payload(struct ws73e *ws, const u8 *p, size_t len)
{
	u16 tag;
	u32 event;

	switch (p[1]) {
	case WS73E_BLE:
		ws73e_rx_hci(ws, p + WS73E_HCC_HEADER, len);
		break;
	case WS73E_SLE:
		ws73e_rx_sle(ws, p + WS73E_HCC_HEADER, len);
		break;
	case WS73E_BSLE:
		if (len < 8)
			break;
		tag = get_unaligned_le16(p + 4);
		event = get_unaligned_le32(p + 8);
		if (tag == 2 && event == 2) {
			WRITE_ONCE(ws->configured, true);
			wake_up_all(&ws->events);
		} else if (tag == 4 && event <= WS73E_SLE_CLOSE) {
			set_bit(event, &ws->actions);
			wake_up_all(&ws->events);
		}
		break;
	}
}

/* An interrupted IN message can end after whole maxpackets and the next
 * message can complete in the same URB. Only accept an exact, independently
 * framed single SLE ACL at the end. Never deliver the truncated prefix,
 * search arbitrary offsets or reinterpret a command/event as an ACL.
 */
static size_t ws73e_rx_tail(const u8 *buf, size_t len, size_t declared,
			    unsigned int mps)
{
	const size_t payload = WS73E_IN_HEADER + WS73E_HCC_HEADER;
	const u8 *tail;
	size_t prefix;

	if (!mps || declared <= payload + WS73E_DLI_HEADER || declared >= len)
		return 0;
	prefix = len - declared;
	if (prefix % mps || prefix >= declared ||
	    prefix < payload + WS73E_DLI_HEADER)
		return 0;
	tail = buf + prefix;
	if (get_unaligned_le32(tail) != 2 ||
	    get_unaligned_le32(tail + 4) != declared ||
	    get_unaligned_le32(tail + 8) != WS73E_SLE ||
	    get_unaligned_le16(tail + WS73E_USB_HEADER) !=
		    declared - WS73E_IN_HEADER ||
	    memchr_inv(tail + WS73E_USB_HEADER + 2, 0,
		       2 * (WS73E_HCC_SLOTS - 1)) ||
	    tail[WS73E_IN_HEADER + 1] != WS73E_SLE ||
	    get_unaligned_le16(tail + WS73E_IN_HEADER + 2) !=
		    declared - payload ||
	    tail[payload] != 0xa3 ||
	    get_unaligned_le16(tail + payload + 1) & 0xf000 ||
	    get_unaligned_le16(tail + payload + 3) !=
		    declared - payload - WS73E_DLI_HEADER)
		return 0;
	/* Identical framing, queue and connection handle in both records. */
	if (memcmp(buf, tail, WS73E_USB_HEADER + 2 * WS73E_HCC_SLOTS) ||
	    memcmp(buf + WS73E_IN_HEADER, tail + WS73E_IN_HEADER,
		   WS73E_HCC_HEADER + WS73E_DLI_HEADER))
		return 0;
	return prefix;
}

static void ws73e_rx_packet(struct ws73e *ws, const u8 *buffer, size_t len)
{
	size_t offset = WS73E_IN_HEADER;
	size_t declared, prefix;
	int i;

	if (len < WS73E_IN_HEADER || get_unaligned_le32(buffer) != 2) {
		atomic_inc(&ws->rx_bad_length);
		return;
	}
	declared = get_unaligned_le32(buffer + 4);
	if (declared != len) {
		atomic_inc(&ws->rx_bad_length);
		prefix = ws73e_rx_tail(
			buffer, len, declared,
			usb_maxpacket(ws->usb,
				      usb_rcvbulkpipe(ws->usb, ws->in)));
		dev_warn_ratelimited(
			&ws->intf->dev,
			"IN length %zu, declared %zu, recovered tail offset %zu\n",
			len, declared, prefix);
		if (!prefix)
			return;
		atomic_inc(&ws->rx_salvaged);
		buffer += prefix;
		len -= prefix;
	}
	for (i = 0; i < WS73E_HCC_SLOTS; i++) {
		size_t size =
			get_unaligned_le16(buffer + WS73E_USB_HEADER + 2 * i);
		const u8 *p = buffer + offset;
		size_t payload;

		if (!size)
			break;
		if (size < WS73E_HCC_HEADER || size > len - offset) {
			atomic_inc(&ws->rx_bad_slot);
			return;
		}
		payload = get_unaligned_le16(p + 2);
		if (payload <= size - WS73E_HCC_HEADER)
			ws73e_rx_payload(ws, p, payload);
		else
			atomic_inc(&ws->rx_bad_slot);
		offset += size;
	}
}

static void ws73e_rx_done(struct urb *urb)
{
	complete(urb->context);
}

static int ws73e_alloc_rx(struct ws73e *ws)
{
	unsigned int pipe = usb_rcvbulkpipe(ws->usb, ws->in);
	int i;

	for (i = 0; i < WS73E_RX_DEPTH; i++) {
		struct ws73e_rx_slot *s = &ws->rx[i];
		void *buffer;

		s->urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!s->urb)
			return -ENOMEM;
		buffer = kmalloc(WS73E_RX_SIZE, GFP_KERNEL);
		if (!buffer)
			return -ENOMEM;
		init_completion(&s->done);
		usb_fill_bulk_urb(s->urb, ws->usb, pipe, buffer, WS73E_RX_SIZE,
				  ws73e_rx_done, &s->done);
		s->urb->transfer_flags |= URB_FREE_BUFFER;
	}
	return 0;
}

/* Keep bulk IN requests queued while the reader hands the previous message
 * to HCI or SLE. Only the reader submits, consumes and drains these URBs.
 * A timed wait checks for shutdown without cancelling a healthy transfer.
 */
static int ws73e_reader(void *data)
{
	struct ws73e *ws = data;
	unsigned int pipe = usb_rcvbulkpipe(ws->usb, ws->in);
	int i, ret;

	while (!kthread_should_stop() && !READ_ONCE(ws->dead)) {
		for (i = 0; i < WS73E_RX_DEPTH; i++) {
			reinit_completion(&ws->rx[i].done);
			ret = usb_submit_urb(ws->rx[i].urb, GFP_KERNEL);
			if (ret)
				goto drain;
		}
		i = 0;
		for (;;) {
			struct ws73e_rx_slot *s = &ws->rx[i];
			if (kthread_should_stop() || READ_ONCE(ws->dead))
				goto drain;
			if (!wait_for_completion_timeout(&s->done,
							 msecs_to_jiffies(100)))
				continue;
			ret = s->urb->status;
			if (ret || kthread_should_stop() || READ_ONCE(ws->dead))
				goto drain;
			ws73e_rx_packet(ws, s->urb->transfer_buffer,
					s->urb->actual_length);
			ret = usb_submit_urb(s->urb, GFP_KERNEL);
			if (ret)
				goto drain;
			i = (i + 1) % WS73E_RX_DEPTH;
		}
drain:
		for (i = 0; i < WS73E_RX_DEPTH; i++)
			usb_kill_urb(ws->rx[i].urb);
		if (kthread_should_stop() || READ_ONCE(ws->dead))
			break;
		dev_warn_ratelimited(&ws->intf->dev,
				     "bulk IN restart after %d\n", ret);
		if (ret == -EPIPE)
			usb_clear_halt(ws->usb, pipe);
		msleep(20);
	}
	while (!kthread_should_stop())
		msleep(20);
	return 0;
}

static void ws73e_ble_tx_work(struct work_struct *work)
{
	struct ws73e *ws = container_of(work, struct ws73e, tx_work);
	struct sk_buff *skb;
	int ret;

	while ((skb = skb_dequeue(&ws->ble_tx))) {
		ret = ws73e_send(ws, WS73E_BLE, 0, skb->data, skb->len);
		if (ret && !READ_ONCE(ws->dead))
			dev_warn_ratelimited(&ws->intf->dev, "BLE transmit failed: %d\n", ret);
		kfree_skb(skb);
	}
}

static int ws73e_hci_send(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct ws73e *ws = hci_get_drvdata(hdev);
	unsigned long flags;
	u8 type = hci_skb_pkt_type(skb);
	int ret;

	if (skb->len >= 4096)
		return -EMSGSIZE;
	ret = skb_cow_head(skb, 1);
	if (ret)
		return ret;
	spin_lock_irqsave(&ws->ble_tx.lock, flags);
	if (READ_ONCE(ws->dead) || ws->ble_tx.qlen >= WS73E_TX_LIMIT) {
		ret = READ_ONCE(ws->dead) ? -ENODEV : -ENOBUFS;
	} else {
		*(u8 *)skb_push(skb, 1) = type;
		__skb_queue_tail(&ws->ble_tx, skb);
		schedule_work(&ws->tx_work);
	}
	spin_unlock_irqrestore(&ws->ble_tx.lock, flags);
	return ret;
}

static int ws73e_hci_open(struct hci_dev *hdev)
{
	return ws73e_action(hci_get_drvdata(hdev), WS73E_BLE_OPEN);
}

static int ws73e_hci_close(struct hci_dev *hdev)
{
	struct ws73e *ws = hci_get_drvdata(hdev);

	return READ_ONCE(ws->dead) ? 0 : ws73e_action(ws, WS73E_BLE_CLOSE);
}

static int ws73e_hci_flush(struct hci_dev *hdev)
{
	struct ws73e *ws = hci_get_drvdata(hdev);

	cancel_work_sync(&ws->tx_work);
	skb_queue_purge(&ws->ble_tx);
	return 0;
}

static int ws73e_hci_setup(struct hci_dev *hdev)
{
	struct ws73e *ws = hci_get_drvdata(hdev);

	return __hci_cmd_sync_status(hdev, 0xfc32, sizeof(ws->address),
				     &ws->address, HCI_INIT_TIMEOUT);
}

static int ws73e_sle_fw_close(struct ws73e *ws)
{
	int ret;

	lockdep_assert_held(&ws->tx_mutex);

	ws->queue = -1;
	ret = ws73e_action_locked(ws, WS73E_SLE_CLOSE);
	ws73e_sle_set_rx(ws, false);
	if (ret && !READ_ONCE(ws->dead))
		dev_warn(&ws->usb->dev, "WS73E_SLE_CLOSE failed: %d\n", ret);
	return ret;
}

static int ws73e_sle_open(struct inode *inode, struct file *file)
{
	struct ws73e *ws = container_of(file->private_data, struct ws73e, sle);
	bool open;
	int ret;

	mutex_lock(&ws->radio_mutex);
	spin_lock_irq(&ws->sle_rx.lock);
	open = ws->sle_open;
	spin_unlock_irq(&ws->sle_rx.lock);
	if (open) {
		ret = -EBUSY;
		goto unlock_radio;
	}
	mutex_lock(&ws->tx_mutex);
	ws73e_sle_set_rx(ws, false);
	if (ws->sle_needs_close) {
		ret = ws73e_sle_fw_close(ws);
		if (ret)
			goto unlock_tx;
	}
	/* An acknowledged close fences reset state from the previous session. */
	ws->sle_dirty = false;
	spin_lock_irq(&ws->sle_rx.lock);
	WRITE_ONCE(ws->sle_reset_status, 0);
	spin_unlock_irq(&ws->sle_rx.lock);
	ws->queue = -1;
	ret = ws73e_action_locked(ws, WS73E_SLE_OPEN);
	ws->sle_needs_close = ret != 0;
	ws73e_sle_set_rx(ws, !ret);
unlock_tx:
	mutex_unlock(&ws->tx_mutex);
unlock_radio:
	mutex_unlock(&ws->radio_mutex);
	if (ret)
		return ret;
	kref_get(&ws->refs);
	file->private_data = ws;
	return nonseekable_open(inode, file);
}

static int ws73e_sle_close(struct inode *inode, struct file *file)
{
	struct ws73e *ws = file->private_data;
	int reset, ret;

	mutex_lock(&ws->radio_mutex);
	mutex_lock(&ws->tx_mutex);
	ws73e_sle_set_rx(ws, false);
	reset = ws73e_wait_sle_reset(ws);
	if (!reset && ws->sle_dirty) {
		ret = ws73e_send_locked(ws, WS73E_SLE, 0xa0, ws73e_sle_reset,
					sizeof(ws73e_sle_reset));
		/* An OUT error can still leave the reset in flight. */
		reset = ws73e_wait_sle_reset(ws);
		if (!reset)
			reset = ret;
	}
	if (reset && !READ_ONCE(ws->dead))
		dev_warn(&ws->usb->dev, "SLE DLI reset before close failed: %d\n", reset);
	ret = ws73e_sle_fw_close(ws);
	ws->sle_needs_close = reset || ret;
	dev_info(
		&ws->intf->dev,
		"SLE RX totals length_errors=%d recovered_tails=%d slot_errors=%d alloc_fail=%d queue_full=%d reset=%d close=%d\n",
		atomic_read(&ws->rx_bad_length), atomic_read(&ws->rx_salvaged),
		atomic_read(&ws->rx_bad_slot), atomic_read(&ws->rx_nomem),
		atomic_read(&ws->rx_full), reset, ret);
	mutex_unlock(&ws->tx_mutex);
	mutex_unlock(&ws->radio_mutex);
	kref_put(&ws->refs, ws73e_release);
	return 0;
}

static void ws73e_sle_read_unlock(struct ws73e *ws)
{
	mutex_unlock(&ws->sle_rx_mutex);
	/* A nonblocking reader may have seen contention with data queued. */
	if (!skb_queue_empty_lockless(&ws->sle_rx))
		wake_up_interruptible(&ws->events);
}

static ssize_t ws73e_sle_read(struct file *file, char __user *buf, size_t len, loff_t *off)
{
	struct ws73e *ws = file->private_data;
	struct sk_buff *skb, *consumed = NULL;
	bool nonblock = file->f_flags & O_NONBLOCK;
	int ret;

	if (!len)
		return 0;
	for (;;) {
		if (READ_ONCE(ws->dead))
			return -ENODEV;
		if (nonblock) {
			if (!mutex_trylock(&ws->sle_rx_mutex))
				return -EAGAIN;
		} else {
			ret = mutex_lock_interruptible(&ws->sle_rx_mutex);
			if (ret)
				return ret;
		}
		spin_lock_irq(&ws->sle_rx.lock);
		skb = skb_peek(&ws->sle_rx);
		if (skb && !READ_ONCE(ws->dead))
			skb_get(skb);
		else
			skb = NULL;
		spin_unlock_irq(&ws->sle_rx.lock);
		if (skb)
			break;
		ws73e_sle_read_unlock(ws);
		if (READ_ONCE(ws->dead))
			return -ENODEV;
		if (nonblock)
			return -EAGAIN;
		ret = wait_event_interruptible(ws->events, READ_ONCE(ws->dead) ||
					       !skb_queue_empty_lockless(&ws->sle_rx));
		if (ret)
			return ret;
	}
	/* Keep the head in FIFO order while copying, even if the copy faults. */
	len = min_t(size_t, len, skb->len);
	len -= copy_to_user(buf, skb->data, len);
	spin_lock_irq(&ws->sle_rx.lock);
	/* Disconnect can purge the queue while the reader holds its own reference. */
	if (len && skb == skb_peek(&ws->sle_rx)) {
		skb_pull(skb, len);
		if (!skb->len)
			consumed = __skb_dequeue(&ws->sle_rx);
	}
	spin_unlock_irq(&ws->sle_rx.lock);
	kfree_skb(consumed);
	kfree_skb(skb);
	ws73e_sle_read_unlock(ws);
	return len ? (ssize_t)len : -EFAULT;
}

static ssize_t ws73e_sle_write(struct file *file, const char __user *buf, size_t len, loff_t *off)
{
	struct ws73e *ws = file->private_data;
	u8 *data;
	int ret;

	if (!len)
		return 0;
	if (len > 4096)
		return -EMSGSIZE;
	data = memdup_user(buf, len);
	if (IS_ERR(data))
		return PTR_ERR(data);
	ret = ws73e_send(ws, WS73E_SLE, 0xa0, data, len);
	kfree(data);
	return ret ? ret : (ssize_t)len;
}

static __poll_t ws73e_sle_poll(struct file *file, poll_table *wait)
{
	struct ws73e *ws = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &ws->events, wait);
	if (READ_ONCE(ws->dead))
		return EPOLLHUP | EPOLLERR;
	if (!skb_queue_empty_lockless(&ws->sle_rx))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static const struct file_operations ws73e_sle_fops = {
	.owner = THIS_MODULE,
	.open = ws73e_sle_open,
	.release = ws73e_sle_close,
	.read = ws73e_sle_read,
	.write = ws73e_sle_write,
	.poll = ws73e_sle_poll,
};

/* The SDK USB E profile serializes a 152-byte RF/power configuration into
 * the BSLE service buffer. Both tested hardware revisions use this profile.
 * Station addresses are read per device from eFuse, outside this payload.
 */
static const u8 ws73e_usb_e_config[796] = {
	0x00, 0x00, 0x98, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x2c, 0x01, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00,
	0x08, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
	0x14, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
	0x14, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
	0x14, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
	0x14, 0x00, 0x00, 0x00, 0x14, 0x00, 0x0a, 0x00,
	0x32, 0x00, 0x20, 0x00, 0x46, 0x00, 0x40, 0x00,
	0x4a, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
	0x0a, 0x00, 0x00, 0x00, 0x06, 0x00, 0x4b, 0x00,
	0x06, 0x00, 0x4c, 0x00, 0x06, 0x00, 0x4d, 0x00,
	0x0e, 0x00, 0x4e, 0x00, 0xff, 0x00, 0xff, 0x00,
	0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00,
	[128] = 0x1f,
};

static int ws73e_start_runtime(struct ws73e *ws)
{
	/* Bring-up message for the USB E BSP, captured from the SDK's platform init. */
	static const u8 platform[28] = { 0, 0, 4, 0, 0x15, 0xa2 };
	struct hci_dev *hdev;
	u8 *notification;
	int ret, actual;

	notification = kmalloc(8, GFP_KERNEL);
	if (!notification)
		return -ENOMEM;
	/* A warm rebind does not always have an unread BSP-ready interrupt. */
	ret = usb_interrupt_msg(ws->usb, usb_rcvintpipe(ws->usb, ws->intr), notification, 8,
				&actual, 350);
	kfree(notification);
	if (ret && ret != -ETIMEDOUT)
		return ret;
	ret = ws73e_send(ws, WS73E_PLATFORM, 0x19, platform, sizeof(platform));
	if (ret)
		return ret;
	ws73e_get_address(ws);
	ret = ws73e_alloc_rx(ws);
	if (ret)
		return ret;
	ws->reader = kthread_run(ws73e_reader, ws, "ws73e-rx/%s", dev_name(&ws->intf->dev));
	if (IS_ERR(ws->reader)) {
		ret = PTR_ERR(ws->reader);
		ws->reader = NULL;
		return ret;
	}
	ret = ws73e_send(ws, WS73E_BSLE, 0x50, ws73e_usb_e_config, sizeof(ws73e_usb_e_config));
	if (ret)
		return ret;
	if (!wait_event_timeout(ws->events, READ_ONCE(ws->configured) || READ_ONCE(ws->dead),
				msecs_to_jiffies(1600)))
		return -ETIMEDOUT;
	if (READ_ONCE(ws->dead))
		return -ENODEV;

	ws->index = ida_alloc(&ws73e_ids, GFP_KERNEL);
	if (ws->index < 0)
		return ws->index;
	snprintf(ws->sle_name, sizeof(ws->sle_name), "hwsle%d", ws->index);

	hdev = hci_alloc_dev();
	if (!hdev)
		return -ENOMEM;
	hdev->bus = HCI_USB;
	hdev->manufacturer = 16;
	hdev->open = ws73e_hci_open;
	hdev->close = ws73e_hci_close;
	hdev->flush = ws73e_hci_flush;
	hdev->setup = ws73e_hci_setup;
	hdev->send = ws73e_hci_send;
	hci_set_drvdata(hdev, ws);
	hci_set_quirk(hdev, HCI_QUIRK_BROKEN_EXT_SCAN);
	/* Firmware rejects Extended Create Connection after legacy scan. */
	hci_set_quirk(hdev, HCI_QUIRK_BROKEN_EXT_CREATE_CONN);
	SET_HCIDEV_DEV(hdev, &ws->intf->dev);
	WRITE_ONCE(ws->hdev, hdev);
	ret = hci_register_dev(hdev);
	if (ret < 0)
		return ret;
	ws->hci_registered = true;

	ws->sle.minor = MISC_DYNAMIC_MINOR;
	ws->sle.name = ws->sle_name;
	ws->sle.fops = &ws73e_sle_fops;
	ws->sle.parent = &ws->intf->dev;
	ws->sle.mode = 0600;
	ret = misc_register(&ws->sle);
	if (ret)
		return ret;
	ws->sle_registered = true;
	dev_info(&ws->intf->dev, "registered %s and /dev/%s\n", hdev->name, ws->sle_name);
	return 0;
}

static void ws73e_stop_runtime(struct ws73e *ws)
{
	unsigned long flags;

	spin_lock_irqsave(&ws->ble_tx.lock, flags);
	WRITE_ONCE(ws->dead, true);
	spin_unlock_irqrestore(&ws->ble_tx.lock, flags);
	wake_up_all(&ws->events);
	ws73e_sle_set_rx(ws, false);
	if (ws->sle_registered) {
		misc_deregister(&ws->sle);
		ws->sle_registered = false;
	}
	if (ws->reader) {
		kthread_stop(ws->reader);
		ws->reader = NULL;
	}
	cancel_work_sync(&ws->tx_work);
	skb_queue_purge(&ws->ble_tx);
	if (ws->hci_registered) {
		hci_unregister_dev(ws->hdev);
		ws->hci_registered = false;
	}
	if (ws->hdev) {
		hci_free_dev(ws->hdev);
		ws->hdev = NULL;
	}
}

static void ws73e_start(struct work_struct *work)
{
	struct ws73e *ws = container_of(work, struct ws73e, start_work);
	int ret;

	if (ws->boot)
		ret = ws73e_boot(ws->intf, ws->in, ws->out, &ws->dead);
	else
		ret = ws73e_start_runtime(ws);
	if (ret && ret != -ENODEV && ret != -ESHUTDOWN)
		dev_err(&ws->intf->dev, "%s initialization failed: %d\n",
			ws->boot ? "ROM" : "runtime", ret);
	if (ret && !ws->boot)
		ws73e_stop_runtime(ws);
}

static int ws73e_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	const struct usb_host_interface *alt = intf->cur_altsetting;
	struct ws73e *ws;
	int i;

	if (alt->desc.bInterfaceNumber != 0 ||
	    (alt->desc.bNumEndpoints != 2 && alt->desc.bNumEndpoints != 5))
		return -ENODEV;
	ws = kzalloc(sizeof(*ws), GFP_KERNEL);
	if (!ws)
		return -ENOMEM;
	ws->intf = intf;
	ws->usb = usb_get_dev(interface_to_usbdev(intf));
	ws->index = -1;
	ws->queue = -1;
	ws->boot = alt->desc.bNumEndpoints == 2;
	kref_init(&ws->refs);
	mutex_init(&ws->tx_mutex);
	mutex_init(&ws->radio_mutex);
	mutex_init(&ws->sle_rx_mutex);
	init_waitqueue_head(&ws->events);
	skb_queue_head_init(&ws->ble_tx);
	skb_queue_head_init(&ws->sle_rx);
	INIT_WORK(&ws->start_work, ws73e_start);
	INIT_WORK(&ws->tx_work, ws73e_ble_tx_work);

	for (i = 0; i < alt->desc.bNumEndpoints; i++) {
		const struct usb_endpoint_descriptor *ep = &alt->endpoint[i].desc;

		if (usb_endpoint_is_bulk_in(ep) && ep->bEndpointAddress == 0x81)
			ws->in = usb_endpoint_num(ep);
		else if (usb_endpoint_is_bulk_out(ep) && ep->bEndpointAddress == 0x01) {
			ws->out = usb_endpoint_num(ep);
			ws->out_maxpacket = usb_endpoint_maxp(ep);
		} else if (usb_endpoint_is_bulk_in(ep) && ep->bEndpointAddress == 0x82)
			ws->reg_in = usb_endpoint_num(ep);
		else if (usb_endpoint_is_bulk_out(ep) && ep->bEndpointAddress == 0x02)
			ws->reg_out = usb_endpoint_num(ep);
		else if (usb_endpoint_is_int_in(ep) && ep->bEndpointAddress == 0x83)
			ws->intr = usb_endpoint_num(ep);
	}
	if (!ws->in || !ws->out || !ws->out_maxpacket ||
	    (!ws->boot && (!ws->reg_in || !ws->reg_out || !ws->intr))) {
		kref_put(&ws->refs, ws73e_release);
		return -ENODEV;
	}
	usb_set_intfdata(intf, ws);
	schedule_work(&ws->start_work);
	return 0;
}

static void ws73e_disconnect(struct usb_interface *intf)
{
	struct ws73e *ws = usb_get_intfdata(intf);

	usb_set_intfdata(intf, NULL);
	WRITE_ONCE(ws->dead, true);
	wake_up_all(&ws->events);
	cancel_work_sync(&ws->start_work);
	ws73e_stop_runtime(ws);
	kref_put(&ws->refs, ws73e_release);
}

static const struct usb_device_id ws73e_table[] = {
	{ USB_DEVICE_AND_INTERFACE_INFO(0xffff, 0x3733, 0xe0, 2, 2) },
	{}
};
MODULE_DEVICE_TABLE(usb, ws73e_table);

static struct usb_driver ws73e_driver = {
	.name = "ws73e",
	.id_table = ws73e_table,
	.probe = ws73e_probe,
	.disconnect = ws73e_disconnect,
	.disable_hub_initiated_lpm = 1,
};
module_usb_driver(ws73e_driver);

MODULE_DESCRIPTION("HiSilicon WS73E USB Bluetooth LE and NearLink SLE");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("ws73e/ws73.bin");
MODULE_FIRMWARE("ws73e/wifi_cali.bin");
MODULE_FIRMWARE("ws73e/btc_cali.bin");
