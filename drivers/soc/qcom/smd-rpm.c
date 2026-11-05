// SPDX-License-Identifier: GPL-2.0
/*
 * Requests to the Qualcomm RPM over GLINK, without interrupts
 *
 * The RPM of SoCs such as SM6115 and QCM2290 talks GLINK through two FIFOs in
 * its message RAM, described by a table of contents at the end of the RAM.
 * This driver implements the little of GLINK that the "rpm_requests" channel
 * needs (version negotiation, intentless channel open and close, data), polls
 * the receive FIFO instead of waiting for the interrupt, and sends the
 * requests of the RPM SMD protocol on that channel.
 *
 * Based on the Linux drivers qcom_glink_rpm.c, qcom_glink_native.c and
 * smd-rpm.c.
 */

#define LOG_CATEGORY UCLASS_NOP

#include <dm.h>
#include <dm/device_compat.h>
#include <dm/ofnode.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <asm/io.h>
#include <time.h>
#include <soc/qcom/smd-rpm.h>

#define RPM_TOC_SIZE		256
#define RPM_TOC_MAGIC		0x67727430	/* grt0 */
#define RPM_TX_FIFO_ID		0x61703272	/* ap2r */
#define RPM_RX_FIFO_ID		0x72326170	/* r2ap */

#define GLINK_VERSION_1			1
#define GLINK_FEATURE_INTENTLESS	BIT(1)

#define GLINK_CMD_VERSION		0
#define GLINK_CMD_VERSION_ACK		1
#define GLINK_CMD_OPEN			2
#define GLINK_CMD_CLOSE			3
#define GLINK_CMD_OPEN_ACK		4
#define GLINK_CMD_INTENT		5
#define GLINK_CMD_RX_DONE		6
#define GLINK_CMD_RX_INTENT_REQ		7
#define GLINK_CMD_RX_INTENT_REQ_ACK	8
#define GLINK_CMD_TX_DATA		9
#define GLINK_CMD_CLOSE_ACK		11
#define GLINK_CMD_TX_DATA_CONT		12
#define GLINK_CMD_READ_NOTIF		13
#define GLINK_CMD_RX_DONE_W_REUSE	14
#define GLINK_CMD_SIGNALS		15

#define GLINK_NAME_SIZE		32
#define RPM_CHANNEL_NAME	"rpm_requests"
#define RPM_LCID		1
/* Subsystem restart notifications: the RPM resets the edge for a new OS */
#define SSR_CHANNEL_NAME	"glink_ssr"
#define SSR_LCID		2
#define GLINK_SSR_DO_CLEANUP	0

#define RPM_SERVICE_TYPE_REQUEST	0x00716572	/* "req\0" */
#define RPM_MSG_TYPE_ERR		0x00727265	/* "err\0" */
#define RPM_MSG_TYPE_MSG_ID		0x2367736d	/* "msg#" */

/* Packets to the RPM may not exceed 256 bytes */
#define RPM_MAX_PACKET		256

#define RPM_TIMEOUT_MS		1000

struct glink_msg {
	__le16 cmd;
	__le16 param1;
	__le32 param2;
} __packed;

struct glink_data_hdr {
	struct glink_msg msg;
	__le32 chunk_size;
	__le32 left_size;
} __packed;

struct qcom_rpm_header {
	__le32 service_type;
	__le32 length;
};

struct qcom_rpm_request {
	__le32 msg_id;
	__le32 flags;
	__le32 type;
	__le32 id;
	__le32 data_len;
};

struct qcom_rpm_message {
	__le32 msg_type;
	__le32 length;
	u8 message[];
};

struct glink_rpm_pipe {
	void __iomem *tail;
	void __iomem *head;
	void __iomem *fifo;
	u32 length;
};

struct qcom_smd_rpm_priv {
	struct glink_rpm_pipe rx;
	struct glink_rpm_pipe tx;
	void __iomem *ipc;
	u32 ipc_bit;

	/* Channel state */
	bool version_acked;
	bool local_open;	/* our OPEN acknowledged */
	bool remote_open;	/* OPEN received from the RPM */
	bool local_closed;
	u16 rcid;

	/* glink_ssr channel, used to hand the edge over to the OS */
	bool ssr_remote_open;
	bool ssr_local_open;
	u16 ssr_rcid;
	u32 data_rcid;

	/* Last packet received on the channel */
	u8 rx_buf[RPM_MAX_PACKET];
	u32 rx_len;
	bool rx_ready;

	u32 msg_id;
};

/* FIFOs: offsets and sizes are multiples of 4, accessed by words */

static u32 pipe_rx_avail(struct glink_rpm_pipe *p)
{
	u32 head = readl(p->head), tail = readl(p->tail);

	return head < tail ? p->length - tail + head : head - tail;
}

static void pipe_rx_peek(struct glink_rpm_pipe *p, void *data, u32 offset, u32 count)
{
	u32 *out = data;
	u32 pos = readl(p->tail) + offset;
	u32 i;

	for (i = 0; i < DIV_ROUND_UP(count, 4); i++) {
		if (pos >= p->length)
			pos -= p->length;
		out[i] = readl(p->fifo + pos);
		pos += 4;
	}
}

static void pipe_rx_advance(struct glink_rpm_pipe *p, u32 count)
{
	u32 tail = readl(p->tail) + count;

	if (tail >= p->length)
		tail -= p->length;
	writel(tail, p->tail);
}

static u32 pipe_tx_avail(struct glink_rpm_pipe *p)
{
	u32 head = readl(p->head), tail = readl(p->tail);

	return tail <= head ? p->length - head + tail : tail - head;
}

static u32 pipe_tx_write_one(struct glink_rpm_pipe *p, u32 head, const void *data, u32 count)
{
	const u32 *in = data;
	u32 i;

	for (i = 0; i < count / 4; i++) {
		writel(in[i], p->fifo + head);
		head += 4;
		if (head >= p->length)
			head -= p->length;
	}

	return head;
}

static int glink_tx(struct qcom_smd_rpm_priv *priv, const void *hdr, u32 hlen,
		    const void *data, u32 dlen)
{
	struct glink_rpm_pipe *p = &priv->tx;
	u32 tlen = hlen + dlen;
	u32 aligned_dlen = ALIGN_DOWN(dlen, 4);
	u8 padding[8] = { 0 };
	u32 pad, head;
	ulong start = get_timer(0);

	/* Keep one word free, so that a full FIFO is not taken for empty */
	while (pipe_tx_avail(p) < ALIGN(tlen, 8) + 4) {
		if (get_timer(start) > RPM_TIMEOUT_MS)
			return -ETIMEDOUT;
		udelay(10);
	}

	if (aligned_dlen != dlen)
		memcpy(padding, (const u8 *)data + aligned_dlen, dlen - aligned_dlen);

	head = readl(p->head);
	head = pipe_tx_write_one(p, head, hdr, hlen);
	head = pipe_tx_write_one(p, head, data, aligned_dlen);
	pad = ALIGN(tlen, 8) - ALIGN_DOWN(tlen, 4);
	if (pad)
		head = pipe_tx_write_one(p, head, padding, pad);
	/* The FIFO contents before the new head */
	wmb();
	writel(head, p->head);

	/* Kick the RPM */
	writel(BIT(priv->ipc_bit), priv->ipc);

	return 0;
}

static int glink_send_cmd(struct qcom_smd_rpm_priv *priv, u16 cmd, u16 param1, u32 param2)
{
	struct glink_msg msg = {
		.cmd = cpu_to_le16(cmd),
		.param1 = cpu_to_le16(param1),
		.param2 = cpu_to_le32(param2),
	};

	return glink_tx(priv, &msg, sizeof(msg), NULL, 0);
}

/* Handle the messages in the receive FIFO, without waiting */
static int glink_rx_process(struct udevice *dev)
{
	struct qcom_smd_rpm_priv *priv = dev_get_priv(dev);
	struct glink_rpm_pipe *p = &priv->rx;
	struct glink_msg msg;
	u32 avail, cmd, param1, param2;

	for (;;) {
		avail = pipe_rx_avail(p);
		if (avail < sizeof(msg))
			return 0;

		pipe_rx_peek(p, &msg, 0, sizeof(msg));
		cmd = le16_to_cpu(msg.cmd);
		param1 = le16_to_cpu(msg.param1);
		param2 = le32_to_cpu(msg.param2);

		switch (cmd) {
		case GLINK_CMD_VERSION:
			dev_dbg(dev, "version %u features %#x\n", param1, param2);
			pipe_rx_advance(p, sizeof(msg));
			if (param1)
				glink_send_cmd(priv, GLINK_CMD_VERSION_ACK, GLINK_VERSION_1,
					       param2 & GLINK_FEATURE_INTENTLESS);
			break;
		case GLINK_CMD_VERSION_ACK:
			dev_dbg(dev, "version ack %u features %#x\n", param1, param2);
			pipe_rx_advance(p, sizeof(msg));
			priv->version_acked = param1 != 0;
			break;
		case GLINK_CMD_OPEN: {
			u32 name_len = param2 & 0xffff;
			char name[GLINK_NAME_SIZE + 8] = { 0 };
			u32 len = ALIGN(sizeof(msg) + name_len, 8);

			if (avail < len)
				return 0;
			pipe_rx_peek(p, name, sizeof(msg), min_t(u32, name_len, GLINK_NAME_SIZE));
			name[GLINK_NAME_SIZE - 1] = 0;
			pipe_rx_advance(p, len);
			dev_dbg(dev, "remote open %u '%s'\n", param1, name);
			if (!strcmp(name, RPM_CHANNEL_NAME)) {
				priv->rcid = param1;
				priv->remote_open = true;
				glink_send_cmd(priv, GLINK_CMD_OPEN_ACK, param1, 0);
			} else if (!strcmp(name, SSR_CHANNEL_NAME)) {
				priv->ssr_rcid = param1;
				priv->ssr_remote_open = true;
				glink_send_cmd(priv, GLINK_CMD_OPEN_ACK, param1, 0);
			}
			break;
		}
		case GLINK_CMD_OPEN_ACK:
			dev_dbg(dev, "open ack %u\n", param1);
			pipe_rx_advance(p, sizeof(msg));
			if (param1 == RPM_LCID)
				priv->local_open = true;
			else if (param1 == SSR_LCID)
				priv->ssr_local_open = true;
			break;
		case GLINK_CMD_CLOSE:
			dev_dbg(dev, "remote close %u\n", param1);
			pipe_rx_advance(p, sizeof(msg));
			if (param1 == priv->rcid)
				priv->remote_open = false;
			glink_send_cmd(priv, GLINK_CMD_CLOSE_ACK, param1, 0);
			break;
		case GLINK_CMD_CLOSE_ACK:
			dev_dbg(dev, "close ack %u\n", param1);
			pipe_rx_advance(p, sizeof(msg));
			if (param1 == RPM_LCID)
				priv->local_closed = true;
			break;
		case GLINK_CMD_TX_DATA:
		case GLINK_CMD_TX_DATA_CONT: {
			struct glink_data_hdr hdr;
			u32 chunk, left;

			if (avail < sizeof(hdr))
				return 0;
			pipe_rx_peek(p, &hdr, 0, sizeof(hdr));
			chunk = le32_to_cpu(hdr.chunk_size);
			left = le32_to_cpu(hdr.left_size);
			if (avail < sizeof(hdr) + chunk)
				return 0;

			if (cmd == GLINK_CMD_TX_DATA) {
				priv->rx_len = 0;
				priv->data_rcid = param1;
			}
			if (priv->rx_len + chunk <= sizeof(priv->rx_buf)) {
				pipe_rx_peek(p, priv->rx_buf + priv->rx_len, sizeof(hdr), chunk);
				priv->rx_len += chunk;
			} else {
				dev_err(dev, "packet of %u bytes dropped\n", priv->rx_len + chunk);
				priv->rx_len = sizeof(priv->rx_buf) + 1;
			}
			pipe_rx_advance(p, ALIGN(sizeof(hdr) + chunk, 8));
			/* Only the answers on rpm_requests matter */
			if (!left && priv->rx_len <= sizeof(priv->rx_buf) &&
			    !(priv->ssr_remote_open && priv->data_rcid == priv->ssr_rcid))
				priv->rx_ready = true;
			break;
		}
		case GLINK_CMD_INTENT:
			pipe_rx_advance(p, ALIGN(sizeof(msg) + 8 * param2, 8));
			break;
		case GLINK_CMD_READ_NOTIF:
			pipe_rx_advance(p, sizeof(msg));
			writel(BIT(priv->ipc_bit), priv->ipc);
			break;
		case GLINK_CMD_RX_DONE:
		case GLINK_CMD_RX_DONE_W_REUSE:
		case GLINK_CMD_RX_INTENT_REQ:
		case GLINK_CMD_RX_INTENT_REQ_ACK:
		case GLINK_CMD_SIGNALS:
			pipe_rx_advance(p, sizeof(msg));
			break;
		default:
			dev_err(dev, "unknown command %u, dropping %u bytes\n", cmd, avail);
			writel(readl(p->head), p->tail);
			return -EPROTO;
		}
	}
}

/* Process the receive FIFO until *flag is set or the time runs out */
static int glink_wait(struct udevice *dev, bool *flag)
{
	ulong start = get_timer(0);
	int ret;

	for (;;) {
		ret = glink_rx_process(dev);
		if (ret)
			return ret;
		if (*flag)
			return 0;
		if (get_timer(start) > RPM_TIMEOUT_MS)
			return -ETIMEDOUT;
		udelay(10);
	}
}

static int qcom_smd_rpm_open(struct udevice *dev)
{
	struct qcom_smd_rpm_priv *priv = dev_get_priv(dev);
	struct {
		struct glink_msg msg;
		char name[GLINK_NAME_SIZE];
	} req = { 0 };
	u32 name_len = strlen(RPM_CHANNEL_NAME) + 1;
	int ret;

	if (priv->local_open && priv->remote_open)
		return 0;

	/* Whatever the previous bootloader left in the FIFO */
	ret = glink_rx_process(dev);
	if (ret)
		return ret;

	priv->version_acked = false;
	ret = glink_send_cmd(priv, GLINK_CMD_VERSION, GLINK_VERSION_1, GLINK_FEATURE_INTENTLESS);
	if (!ret)
		ret = glink_wait(dev, &priv->version_acked);
	if (ret) {
		dev_err(dev, "no version from the RPM: %d\n", ret);
		return ret;
	}

	req.msg.cmd = cpu_to_le16(GLINK_CMD_OPEN);
	req.msg.param1 = cpu_to_le16(RPM_LCID);
	req.msg.param2 = cpu_to_le32(name_len);
	strlcpy(req.name, RPM_CHANNEL_NAME, sizeof(req.name));
	priv->local_closed = false;
	ret = glink_tx(priv, &req, ALIGN(sizeof(req.msg) + name_len, 8), NULL, 0);
	if (!ret)
		ret = glink_wait(dev, &priv->local_open);
	if (!ret)
		ret = glink_wait(dev, &priv->remote_open);
	if (ret)
		dev_err(dev, "cannot open %s: %d\n", RPM_CHANNEL_NAME, ret);

	return ret;
}

int qcom_rpm_smd_write(struct udevice *dev, int state, u32 type, u32 id,
		       const void *buf, size_t count)
{
	struct qcom_smd_rpm_priv *priv = dev_get_priv(dev);
	struct {
		struct qcom_rpm_header hdr;
		struct qcom_rpm_request req;
		u8 payload[RPM_MAX_PACKET - sizeof(struct qcom_rpm_header) -
			   sizeof(struct qcom_rpm_request)];
	} pkt;
	size_t size = sizeof(pkt.hdr) + sizeof(pkt.req) + count;
	struct glink_data_hdr hdr;
	const u8 *p, *end;
	int status = 0;
	int ret;

	if (size >= RPM_MAX_PACKET)
		return -EINVAL;

	ret = qcom_smd_rpm_open(dev);
	if (ret)
		return ret;

	pkt.hdr.service_type = cpu_to_le32(RPM_SERVICE_TYPE_REQUEST);
	pkt.hdr.length = cpu_to_le32(sizeof(pkt.req) + count);
	pkt.req.msg_id = cpu_to_le32(++priv->msg_id);
	pkt.req.flags = cpu_to_le32(state);
	pkt.req.type = cpu_to_le32(type);
	pkt.req.id = cpu_to_le32(id);
	pkt.req.data_len = cpu_to_le32(count);
	memcpy(pkt.payload, buf, count);

	hdr.msg.cmd = cpu_to_le16(GLINK_CMD_TX_DATA);
	hdr.msg.param1 = cpu_to_le16(RPM_LCID);
	hdr.msg.param2 = cpu_to_le32(0);	/* intentless */
	hdr.chunk_size = cpu_to_le32(size);
	hdr.left_size = cpu_to_le32(0);

	priv->rx_ready = false;
	ret = glink_tx(priv, &hdr, sizeof(hdr), &pkt, size);
	if (!ret)
		ret = glink_wait(dev, &priv->rx_ready);
	if (ret) {
		dev_err(dev, "no answer to the request %#x %u: %d\n", type, id, ret);
		return ret;
	}

	/* The answer: a header, then messages of a type, a length and a payload */
	if (priv->rx_len < sizeof(struct qcom_rpm_header) ||
	    le32_to_cpu(((struct qcom_rpm_header *)priv->rx_buf)->service_type) !=
	    RPM_SERVICE_TYPE_REQUEST)
		return -EPROTO;

	p = priv->rx_buf + sizeof(struct qcom_rpm_header);
	end = priv->rx_buf + min_t(u32, priv->rx_len, sizeof(struct qcom_rpm_header) +
				   le32_to_cpu(((struct qcom_rpm_header *)priv->rx_buf)->length));
	while (p + sizeof(struct qcom_rpm_message) <= end) {
		const struct qcom_rpm_message *m = (const void *)p;
		u32 len = le32_to_cpu(m->length);

		if (le32_to_cpu(m->msg_type) == RPM_MSG_TYPE_ERR) {
			char err[32] = { 0 };

			memcpy(err, m->message, min_t(u32, len, sizeof(err) - 1));
			dev_dbg(dev, "request %#x %u: %s\n", type, id, err);
			status = !strcmp(err, "resource does not exist") ? -ENXIO : -EINVAL;
		}
		p += ALIGN(sizeof(struct qcom_rpm_message) + len, 4);
	}

	dev_dbg(dev, "request %#x %u: %u bytes of answer, status %d\n", type, id, priv->rx_len, status);

	return status;
}

static int qcom_smd_rpm_probe(struct udevice *dev)
{
	struct qcom_smd_rpm_priv *priv = dev_get_priv(dev);
	struct udevice *edge = dev_get_parent(dev);
	struct ofnode_phandle_args args;
	void __iomem *msg_ram;
	fdt_size_t size;
	fdt_addr_t addr;
	u32 toc[RPM_TOC_SIZE / 4];
	u32 i, count;
	int ret;

	ret = dev_read_phandle_with_args(edge, "qcom,rpm-msg-ram", NULL, 0, 0, &args);
	if (ret)
		return ret;
	addr = ofnode_get_addr_size_index(args.node, 0, &size);
	if (addr == FDT_ADDR_T_NONE || size < RPM_TOC_SIZE)
		return -EINVAL;
	msg_ram = (void __iomem *)addr;

	for (i = 0; i < ARRAY_SIZE(toc); i++)
		toc[i] = readl(msg_ram + size - RPM_TOC_SIZE + 4 * i);
	if (toc[0] != RPM_TOC_MAGIC) {
		dev_err(dev, "RPM TOC has invalid magic\n");
		return -EINVAL;
	}
	count = min_t(u32, toc[1], (RPM_TOC_SIZE / 4 - 2) / 3);
	for (i = 0; i < count; i++) {
		u32 id = toc[2 + 3 * i], offset = toc[3 + 3 * i], len = toc[4 + 3 * i];
		struct glink_rpm_pipe *p;

		if (offset > size || offset + len > size)
			continue;
		if (id == RPM_RX_FIFO_ID)
			p = &priv->rx;
		else if (id == RPM_TX_FIFO_ID)
			p = &priv->tx;
		else
			continue;
		p->length = len;
		p->tail = msg_ram + offset;
		p->head = msg_ram + offset + 4;
		p->fifo = msg_ram + offset + 8;
	}
	if (!priv->rx.fifo || !priv->tx.fifo) {
		dev_err(dev, "RPM FIFOs not found\n");
		return -EINVAL;
	}

	/* The outgoing interrupt: a bit of the APCS global block */
	ret = dev_read_phandle_with_args(edge, "mboxes", "#mbox-cells", 0, 0, &args);
	if (ret)
		return ret;
	addr = ofnode_get_addr(args.node);
	if (addr == FDT_ADDR_T_NONE)
		return -EINVAL;
	if (ofnode_device_is_compatible(args.node, "qcom,msm8996-apcs-hmss-global"))
		priv->ipc = (void __iomem *)addr + 16;
	else
		priv->ipc = (void __iomem *)addr + 8;
	priv->ipc_bit = args.args_count ? args.args[0] : 0;

	dev_dbg(dev, "rx %u bytes, tx %u bytes, ipc %p bit %u\n",
		priv->rx.length, priv->tx.length, priv->ipc, priv->ipc_bit);

	return 0;
}

/*
 * Hand the edge over to the operating system, as the bootloader before us
 * does: close rpm_requests, then tell the RPM through glink_ssr that the
 * application processor ("apss") restarts. The RPM then resets its side of
 * the FIFOs, and the OS starts them again from zero: Linux zeroes its own
 * indices at probe, and an RPM still reading from where we stopped would
 * take stale data for messages and crash.
 */
static int qcom_smd_rpm_handoff(struct udevice *dev)
{
	struct qcom_smd_rpm_priv *priv = dev_get_priv(dev);
	struct {
		struct glink_data_hdr hdr;
		__le32 version;
		__le32 command;
		__le32 seq_num;
		__le32 name_len;
		char name[32];
	} __packed msg = { 0 };
	struct {
		struct glink_msg msg;
		char name[GLINK_NAME_SIZE];
	} req = { 0 };
	u32 name_len = strlen(SSR_CHANNEL_NAME) + 1;
	ulong start;
	int ret;

	/* Nothing sent since the previous bootloader handed the edge over */
	if (!priv->version_acked)
		return 0;

	if (priv->local_open) {
		if (!glink_send_cmd(priv, GLINK_CMD_CLOSE, RPM_LCID, 0))
			glink_wait(dev, &priv->local_closed);
		priv->local_open = false;
	}

	if (!priv->ssr_local_open) {
		req.msg.cmd = cpu_to_le16(GLINK_CMD_OPEN);
		req.msg.param1 = cpu_to_le16(SSR_LCID);
		req.msg.param2 = cpu_to_le32(name_len);
		strlcpy(req.name, SSR_CHANNEL_NAME, sizeof(req.name));
		ret = glink_tx(priv, &req, ALIGN(sizeof(req.msg) + name_len, 8), NULL, 0);
		if (!ret)
			ret = glink_wait(dev, &priv->ssr_local_open);
		if (!ret)
			ret = glink_wait(dev, &priv->ssr_remote_open);
		if (ret) {
			dev_err(dev, "cannot open %s: %d\n", SSR_CHANNEL_NAME, ret);
			return ret;
		}
	}

	msg.hdr.msg.cmd = cpu_to_le16(GLINK_CMD_TX_DATA);
	msg.hdr.msg.param1 = cpu_to_le16(SSR_LCID);
	msg.hdr.chunk_size = cpu_to_le32(sizeof(msg) - sizeof(msg.hdr));
	msg.command = cpu_to_le32(GLINK_SSR_DO_CLEANUP);
	msg.seq_num = cpu_to_le32(1);
	msg.name_len = cpu_to_le32(strlen("apss"));
	strlcpy(msg.name, "apss", sizeof(msg.name));
	ret = glink_tx(priv, &msg, sizeof(msg), NULL, 0);
	if (ret)
		return ret;

	/*
	 * The RPM resets its indices, without a cleanup_done that we could
	 * read: wait for that, then reset ours.
	 */
	start = get_timer(0);
	while ((readl(priv->tx.tail) || readl(priv->rx.head)) && get_timer(start) < RPM_TIMEOUT_MS)
		udelay(100);
	dev_dbg(dev, "after cleanup: tx tail %u head %u, rx tail %u head %u\n",
		readl(priv->tx.tail), readl(priv->tx.head),
		readl(priv->rx.tail), readl(priv->rx.head));
	if (readl(priv->tx.tail) || readl(priv->rx.head)) {
		dev_err(dev, "the RPM did not reset the edge\n");
		return -ETIMEDOUT;
	}
	writel(0, priv->tx.head);
	writel(0, priv->rx.tail);
	priv->version_acked = false;
	priv->ssr_local_open = false;
	priv->ssr_remote_open = false;
	priv->remote_open = false;

	return 0;
}

static int qcom_smd_rpm_remove(struct udevice *dev)
{
	qcom_smd_rpm_handoff(dev);

	return 0;
}

static const struct udevice_id qcom_smd_rpm_ids[] = {
	{ .compatible = "qcom,glink-smd-rpm" },
	{ }
};

U_BOOT_DRIVER(qcom_smd_rpm) = {
	.name = "qcom_smd_rpm",
	.id = UCLASS_NOP,
	.of_match = qcom_smd_rpm_ids,
	.bind = dm_scan_fdt_dev,
	.probe = qcom_smd_rpm_probe,
	.remove = qcom_smd_rpm_remove,
	.priv_auto = sizeof(struct qcom_smd_rpm_priv),
	.flags = DM_FLAG_DEFAULT_PD_CTRL_OFF | DM_FLAG_OS_PREPARE,
};

