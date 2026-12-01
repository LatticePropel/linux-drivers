// SPDX-License-Identifier: GPL-2.0
/*
 * Lattice Semiconductor USB I/O bridge — USB core / MFD parent driver
 *
 * Binds to the bridge's vendor interface, owns the bulk command/response
 * endpoints and the UART interrupt IN endpoint, and registers the I2C,
 * GPIO and UART child devices.
 *
 * Copyright (C) 2026 Lattice Semiconductor Corporation
 */
#include <linux/crc16.h>
#include <linux/i2c.h>
#include <linux/mfd/core.h>
#include <linux/mfd/lscc-mfd.h>
#include <linux/module.h>
#include <linux/serial_core.h>
#include <linux/unaligned.h>
#include <linux/usb.h>

/* Size of the DMA buffer for the UART interrupt IN URB.
 * Must be <= wMaxPacketSize of EP3 IN (64 bytes for high-speed interrupt). */
#define LSCC_IRQ_BUF_SIZE	64

static const struct mfd_cell lscc_mfd_cells[] = {
	MFD_CELL_NAME("lscc-i2c"),
	MFD_CELL_NAME("lscc-gpio"),
	MFD_CELL_NAME("lscc-uart"),
};

/**
 * lscc_mfd_transfer - Core transfer logic
 * @lscc: Pointer to the main driver state structure (contains udev, pipes, etc.)
 * @target_id: 16-bit ID (Dev Type MSB + Dev Num LSB) e.g., 0x0100
 * @cmd: Command byte (e.g. 0x11 for I2C Write, 0x21 for GPIO Write)
 * @io_info: I/O target info — I2C: type bits + slave addr | GPIO: pin offset | UART: 0x0000
 * @aux_info: Secondary addressing — I2C: register address | GPIO: bank [7:0] | UART: channel [7:0]
 * @data: Buffer for payload (input for write, output for read)
 * @cmd_param: Written into the cmd_param header field — config value (speed/direction/baud)
 *             for CONFIG, data length for WRITE/READ
 *
 * Returns number of bytes received for READ commands (>= 0), or a negative
 * error code on failure (e.g., -ENXIO for NACK, -ETIMEDOUT, -EIO).
 */
int lscc_mfd_transfer(struct lscc_mfd_data *lscc, u16 target_id, u8 cmd,
		      u16 io_info, u16 aux_info, u8 *data, u16 cmd_param)
{
	struct lscc_mfd_header *header;
	int ret, actual_len;
	u16 crc;
	const int header_size = sizeof(struct lscc_mfd_header);

	/*
	 * Payload is sent for WRITE commands only.
	 * CONFIG commands encode their parameter in cmd_param,
	 * and READ commands carry no TX payload.
	 */
	int tx_payload_len = 0;

	if (cmd == LSCC_CMD_I2C_WRITE ||
	    cmd == LSCC_CMD_GPIO_SET_PIN ||
	    cmd == LSCC_CMD_UART_WRITE)
		tx_payload_len = (u16)cmd_param;

	const int total_tx_len = header_size + tx_payload_len + 2; /* header + data + crc(2) */

	if (total_tx_len > lscc->max_pkt_size) {
		dev_err(lscc->dev, "Transmission too large: %d bytes (max %u)\n",
			total_tx_len, lscc->max_pkt_size);
		return -EINVAL;
	}

	mutex_lock(&lscc->io_lock);

	header = (struct lscc_mfd_header *)lscc->tx_buf;
	header->sop = LSCC_SOP;
	header->dev_type = (target_id >> 8) & 0xFF;
	header->dev_num = (target_id & 0xFF);
	header->cmd = cmd;
	header->len = cpu_to_be16(6 + tx_payload_len);

	header->io_info = cpu_to_be16(io_info & 0x03FF);
	header->aux_info = cpu_to_be16(aux_info);

	/* cmd_param meaning per command:
	 *   CONFIG  -> I2C: speed code | GPIO: direction | UART: (baud<<8)|ctrl
	 *   WRITE   -> data length (N bytes)
	 *   READ    -> I2C/GPIO: expected byte count | UART: 0x0000 (unused)
	 *   *_RESP  -> status code / bit-field (STATUS) or actual byte count (data responses)
	 */
	header->cmd_param = cpu_to_be16(cmd_param);

	/* WRITE: Copy payload data after the header */
	if ((tx_payload_len > 0) && (data != NULL))
		memcpy(lscc->tx_buf + header_size, data, tx_payload_len);

	/* Calculate CRC16 & place at the end of packet (big endian) */
	/* TODO: enable later, FW now sets CRC to 0 */
	crc = 0;
	put_unaligned_be16(crc, lscc->tx_buf + header_size + tx_payload_len);

	print_hex_dump_debug("lscc-mfd tx: ", DUMP_PREFIX_OFFSET, 16, 1,
			     lscc->tx_buf, total_tx_len, false);

	/* Send OUT Transaction */
	ret = usb_bulk_msg(lscc->udev, usb_sndbulkpipe(lscc->udev, lscc->bulk_out_ep),
			   lscc->tx_buf, total_tx_len, &actual_len, LSCC_TIMEOUT_MS);
	if (ret) {
		dev_err(lscc->dev, "USB OUT failed: %d\n", ret);
		goto out;
	}

	/* Receive IN Transaction */
	ret = usb_bulk_msg(lscc->udev, usb_rcvbulkpipe(lscc->udev, lscc->bulk_in_ep),
			   lscc->rx_buf, lscc->max_pkt_size, &actual_len, LSCC_TIMEOUT_MS);
	if (ret) {
		dev_err(lscc->dev, "USB IN failed: %d\n", ret);
		goto out;
	}
	print_hex_dump_debug("lscc-mfd rx: ", DUMP_PREFIX_OFFSET, 16, 1,
			     lscc->rx_buf, actual_len, false);

	if (actual_len < LSCC_MIN_RESP_SIZE || lscc->rx_buf[0] != LSCC_SOP) {
		dev_err(lscc->dev, "USB IN invalid SOP response or length: %d\n", actual_len);
		ret = -EPROTO;
		goto out;
	}

	/* STATUS response: firmware returns this for SET commands */
	if (lscc->rx_buf[3] == LSCC_CMD_I2C_STATUS  ||
	    lscc->rx_buf[3] == LSCC_CMD_GPIO_STATUS  ||
	    lscc->rx_buf[3] == LSCC_CMD_UART_STATUS) {
		u8 status = get_unaligned_be16(lscc->rx_buf + 10) & 0xFF;

		if (status != 0x00) {
			dev_dbg(lscc->dev, "CPLD status response error: 0x%02x\n", status);
			ret = (status == 0xF5) ? -ETIMEDOUT : -EIO;
			goto out;
		}
	}

	/*
	 * DATA response for I2C / GPIO: cmd_param carries the expected byte
	 * count (caller's buffer size). Cap at cmd_param to avoid overflow.
	 */
	if (lscc->rx_buf[3] == LSCC_CMD_I2C_SLAVE_DATA    ||
	    lscc->rx_buf[3] == LSCC_CMD_GPIO_GET_PIN_RESP  ||
	    lscc->rx_buf[3] == LSCC_CMD_GPIO_GET_DIR_RESP) {
		if (data != NULL && cmd_param > 0) {
			struct lscc_mfd_header *rx_hdr =
				(struct lscc_mfd_header *)lscc->rx_buf;
			u16 resp_len = be16_to_cpu(rx_hdr->len);
			u16 data_len = (resp_len > 6) ? (resp_len - 6) : 0;
			u16 copy_len = min_t(u16, data_len, cmd_param);

			memcpy(data, lscc->rx_buf + header_size, copy_len);
			ret = (int)copy_len;
			goto out;
		}
	}

	/*
	 * DATA response for UART READ: cmd_param = 0 (unused by design).
	 * Copy however many bytes firmware returned — it is already capped
	 * by the USB packet size, and the caller's buf is LSCC_UART_FIFO_SIZE.
	 */
	if (lscc->rx_buf[3] == LSCC_CMD_UART_READ_RESP) {
		if (data != NULL) {
			struct lscc_mfd_header *rx_hdr =
				(struct lscc_mfd_header *)lscc->rx_buf;
			u16 resp_len = be16_to_cpu(rx_hdr->len);
			u16 data_len = (resp_len > 6) ? (resp_len - 6) : 0;

			memcpy(data, lscc->rx_buf + header_size, data_len);
			ret = (int)data_len;
			goto out;
		}
	}

	ret = 0;

out:
	mutex_unlock(&lscc->io_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(lscc_mfd_transfer);

/* -------------------------------------------------------------------------
 * lscc_mfd_set_uart_rx_cb — register / unregister UART RX callback.
 *
 * Called by the UART sub-driver (uart-lscc) in probe (to register) and
 * remove (to unregister, passing cb=NULL, ctx=NULL).  The MFD interrupt URB
 * completion routine reads these fields with READ_ONCE(); storing them with
 * WRITE_ONCE() is sufficient because the UART probe/remove serialisation is
 * guaranteed by the platform bus.
 * -------------------------------------------------------------------------*/
void lscc_mfd_set_uart_rx_cb(struct lscc_mfd_data *lscc,
			     lscc_uart_rx_fn cb, void *ctx)
{
	WRITE_ONCE(lscc->uart_rx_ctx, ctx);
	/* Write ctx before cb so the completion never sees cb!=NULL with stale ctx */
	smp_wmb();
	WRITE_ONCE(lscc->uart_rx_cb, cb);
}
EXPORT_SYMBOL_GPL(lscc_mfd_set_uart_rx_cb);

/* -------------------------------------------------------------------------
 * lscc_uart_irq_complete — interrupt URB completion callback.
 *
 * Called in softirq context whenever the host receives data from EP3 IN (the
 * UART interrupt endpoint).  On success the payload is dispatched to the
 * UART sub-driver via uart_rx_cb, then the URB is immediately re-submitted
 * so the host stays ready for the next 1 ms poll interval.
 * -------------------------------------------------------------------------*/
static void lscc_uart_irq_complete(struct urb *urb)
{
	struct lscc_mfd_data *lscc = urb->context;
	lscc_uart_rx_fn cb;
	void *ctx;
	int ret;

	switch (urb->status) {
	case 0:
		/* Successful transfer — dispatch payload */
		break;
	case -ECONNRESET:
	case -ENOENT:
	case -ESHUTDOWN:
		/* URB was explicitly killed (disconnect / rmmod); stop here */
		return;
	default:
		/* Transient error (e.g. -EPROTO); log and resubmit */
		dev_dbg(lscc->dev, "UART IRQ URB status %d — resubmitting\n",
			urb->status);
		goto resubmit;
	}

	if (urb->actual_length > 0) {
		cb  = READ_ONCE(lscc->uart_rx_cb);
		ctx = READ_ONCE(lscc->uart_rx_ctx);
		if (cb)
			cb(ctx, urb->transfer_buffer, urb->actual_length);
		else
			dev_warn(lscc->dev, "UART IRQ: rx_cb is NULL — data dropped\n");
	}

resubmit:
	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (ret && ret != -EPERM)
		dev_err(lscc->dev, "UART IRQ URB resubmit failed: %d\n", ret);
}

static ssize_t fw_major_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct usb_interface *interface = to_usb_interface(dev);
	struct lscc_mfd_data *lscc = usb_get_intfdata(interface);
	return sysfs_emit(buf, "%u\n", lscc->v_major);
}
static DEVICE_ATTR_RO(fw_major);

static ssize_t fw_minor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct usb_interface *interface = to_usb_interface(dev);
	struct lscc_mfd_data *lscc = usb_get_intfdata(interface);
	return sysfs_emit(buf, "%u\n", lscc->v_minor);
}
static DEVICE_ATTR_RO(fw_minor);

static ssize_t fw_patch_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct usb_interface *interface = to_usb_interface(dev);
	struct lscc_mfd_data *lscc = usb_get_intfdata(interface);
	return sysfs_emit(buf, "%u\n", lscc->v_patch);
}
static DEVICE_ATTR_RO(fw_patch);

static ssize_t pcb_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct usb_interface *interface = to_usb_interface(dev);
	struct lscc_mfd_data *lscc = usb_get_intfdata(interface);
	return sysfs_emit(buf, "%u\n", lscc->pcb);
}
static DEVICE_ATTR_RO(pcb);

static ssize_t is_golden_image_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct usb_interface *interface = to_usb_interface(dev);
	struct lscc_mfd_data *lscc = usb_get_intfdata(interface);
	return sysfs_emit(buf, "%d\n", lscc->is_golden_image ? 1 : 0);
}
static DEVICE_ATTR_RO(is_golden_image);

static ssize_t fw_version_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct usb_interface *interface = to_usb_interface(dev);
	struct lscc_mfd_data *lscc = usb_get_intfdata(interface);
	return sysfs_emit(buf, "%u.%u.%u (%s)\n",
		lscc->v_major,
		lscc->v_minor,
		lscc->v_patch,
		lscc->is_golden_image ? "golden" : "primary");
}
static DEVICE_ATTR_RO(fw_version);

static struct attribute *lscc_mfd_attrs[] = {
	&dev_attr_fw_major.attr,
	&dev_attr_fw_minor.attr,
	&dev_attr_fw_patch.attr,
	&dev_attr_pcb.attr,
	&dev_attr_is_golden_image.attr,
	&dev_attr_fw_version.attr,
	NULL,
};

static const struct attribute_group lscc_mfd_attr_group = {
	.attrs = lscc_mfd_attrs,
};

static int lscc_mfd_probe(struct usb_interface *interface, const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(interface);
	struct usb_endpoint_descriptor *bulk_in;
	struct usb_endpoint_descriptor *bulk_out;
	struct usb_endpoint_descriptor *int_in = NULL;
	int i, ret = 0;

	dev_info(&interface->dev, "probe");

	struct lscc_mfd_data *lscc = devm_kzalloc(
		&interface->dev, sizeof(struct lscc_mfd_data), GFP_KERNEL);
	if (!lscc) {
		dev_err(&interface->dev,
			"Cannot allocate memory for device data\n");
		return -ENOMEM;
	}

	/*
	 * Scan all alternate settings and select the first one that exposes
	 * both a bulk IN and a bulk OUT endpoint.  USB devices start on
	 * AlternateSetting 0; the firmware may place its endpoints in any
	 * altsetting, so we do not hardcode the number.
	 */
	{
		int j;
		bool found = false;
		u8 iface_num = interface->cur_altsetting->desc.bInterfaceNumber;

		for (j = 0; j < interface->num_altsetting; j++) {
			struct usb_host_interface *alt = &interface->altsetting[j];
			struct usb_endpoint_descriptor *tmp_in, *tmp_out;

			if (usb_find_common_endpoints(alt, &tmp_in, &tmp_out,
						      NULL, NULL) != 0)
				continue;   /* this altsetting lacks bulk IN+OUT */

			ret = usb_set_interface(udev, iface_num,
						alt->desc.bAlternateSetting);
			if (ret) {
				dev_err(&interface->dev,
					"Failed to select altsetting %u: %d\n",
					alt->desc.bAlternateSetting, ret);
				return ret;
			}
			dev_info(&interface->dev,
				 "Selected altsetting %u\n",
				 alt->desc.bAlternateSetting);
			found = true;
			break;
		}

		if (!found) {
			dev_err(&interface->dev,
				"No altsetting with bulk IN+OUT endpoints found\n");
			return -ENODEV;
		}
	}

	/* interface->cur_altsetting is now the one we just selected */
	ret = usb_find_common_endpoints(interface->cur_altsetting, &bulk_in,
					&bulk_out, NULL, NULL);
	if (ret) {
		dev_err(&interface->dev,
			"bulk IN+OUT endpoints disappeared after altsetting switch (ret=%d)\n",
			ret);
		return -ENODEV;
	}

	/* Scan for interrupt IN endpoint (EP3 IN — UART RX push).
	 * Optional: probe succeeds even without it; IRQ URB is only set up
	 * when the endpoint is present (i.e. FPGA has UART IRQ firmware). */
	for (i = 0; i < interface->cur_altsetting->desc.bNumEndpoints; i++) {
		struct usb_endpoint_descriptor *ep =
			&interface->cur_altsetting->endpoint[i].desc;
		if (usb_endpoint_is_int_in(ep)) {
			int_in = ep;
			break;
		}
	}

	lscc->udev        = udev;
	lscc->dev         = &interface->dev;
	lscc->bulk_in_ep  = usb_endpoint_num(bulk_in);
	lscc->bulk_out_ep = usb_endpoint_num(bulk_out);
	lscc->max_pkt_size = usb_endpoint_maxp(bulk_in); /* reads actual wMaxPacketSize */

	lscc->tx_buf = devm_kzalloc(lscc->dev, lscc->max_pkt_size, GFP_KERNEL);
	lscc->rx_buf = devm_kzalloc(lscc->dev, lscc->max_pkt_size, GFP_KERNEL);
	if (!lscc->tx_buf || !lscc->rx_buf)
		return -ENOMEM;

	mutex_init(&lscc->io_lock);
	usb_set_intfdata(interface, lscc);

	/* ------------------------------------------------------------------ *
	 * UART interrupt IN URB — set up only when EP3 IN is present.         *
	 * The URB is submitted once here and re-submitted from its completion  *
	 * callback so the host polls EP3 IN every bInterval (≈1 ms).          *
	 * ------------------------------------------------------------------ */
	if (int_in) {
		lscc->irq_buf = usb_alloc_coherent(udev, LSCC_IRQ_BUF_SIZE,
						   GFP_KERNEL,
						   &lscc->irq_buf_dma);
		if (!lscc->irq_buf) {
			dev_err(lscc->dev, "Failed to alloc UART IRQ DMA buf\n");
			ret = -ENOMEM;
			goto err_intfdata;
		}

		lscc->irq_urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!lscc->irq_urb) {
			dev_err(lscc->dev, "Failed to alloc UART IRQ URB\n");
			ret = -ENOMEM;
			goto err_free_irq_buf;
		}

		usb_fill_int_urb(lscc->irq_urb, udev,
				 usb_rcvintpipe(udev, usb_endpoint_num(int_in)),
				 lscc->irq_buf, LSCC_IRQ_BUF_SIZE,
				 lscc_uart_irq_complete, lscc,
				 int_in->bInterval);
		lscc->irq_urb->transfer_dma = lscc->irq_buf_dma;
		lscc->irq_urb->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;

		ret = usb_submit_urb(lscc->irq_urb, GFP_KERNEL);
		if (ret) {
			dev_err(lscc->dev,
				"Failed to submit UART IRQ URB: %d\n", ret);
			goto err_free_irq_urb;
		}
		dev_info(lscc->dev, "UART IRQ URB submitted on EP%u IN (bInterval=%u)\n",
			 usb_endpoint_num(int_in), int_in->bInterval);
	} else {
		dev_info(lscc->dev, "No interrupt IN endpoint — UART RX IRQ disabled\n");
	}

	/* Create sysfs entries */
	ret = devm_device_add_group(lscc->dev, &lscc_mfd_attr_group);
	if (ret) {
		dev_err(lscc->dev, "Failed to create sysfs group: %d\n", ret);
		goto err_kill_irq_urb;
	}

	/* Register MFD sub-devices to the platform bus */
	ret = devm_mfd_add_devices(lscc->dev, PLATFORM_DEVID_AUTO,
				   lscc_mfd_cells, ARRAY_SIZE(lscc_mfd_cells),
				   NULL, 0, NULL);
	if (ret) {
		dev_err(lscc->dev, "Failed to register sub-devices: %d\n", ret);
		goto err_kill_irq_urb;
	}

	return 0;

err_kill_irq_urb:
	if (lscc->irq_urb)
		usb_kill_urb(lscc->irq_urb);
err_free_irq_urb:
	if (lscc->irq_urb) {
		usb_free_urb(lscc->irq_urb);
		lscc->irq_urb = NULL;
	}
err_free_irq_buf:
	if (lscc->irq_buf) {
		usb_free_coherent(udev, LSCC_IRQ_BUF_SIZE,
				  lscc->irq_buf, lscc->irq_buf_dma);
		lscc->irq_buf = NULL;
	}
err_intfdata:
	usb_set_intfdata(interface, NULL);
	return ret;
}

static void lscc_mfd_disconnect(struct usb_interface *interface)
{
	struct lscc_mfd_data *lscc = usb_get_intfdata(interface);

	dev_info(&interface->dev, "USB device disconnected\n");

	if (lscc && lscc->irq_urb) {
		/* Stop any in-flight transfer; completion won't resubmit after kill */
		usb_kill_urb(lscc->irq_urb);
		usb_free_urb(lscc->irq_urb);
		lscc->irq_urb = NULL;
		usb_free_coherent(lscc->udev, LSCC_IRQ_BUF_SIZE,
				  lscc->irq_buf, lscc->irq_buf_dma);
		lscc->irq_buf = NULL;
	}

	usb_set_intfdata(interface, NULL);
}

static struct usb_device_id lscc_mfd_table[] = {
	{ USB_DEVICE(USB_VENDOR_ID, USB_PRODUCT_ID) },
	{}
};
MODULE_DEVICE_TABLE(usb, lscc_mfd_table);

static struct usb_driver lscc_mfd_driver = {
	.name = "lscc-mfd",
	.id_table = lscc_mfd_table,
	.probe = lscc_mfd_probe,
	.disconnect = lscc_mfd_disconnect,
};
module_usb_driver(lscc_mfd_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Joyce Ooi <joyce.ooi@latticesemi.com>");
MODULE_DESCRIPTION("Lattice Semiconductor USB I/O Bridge Driver");
