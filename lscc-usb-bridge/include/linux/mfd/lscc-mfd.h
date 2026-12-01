// SPDX-License-Identifier: GPL-2.0
/*
 * Lattice Semiconductor USB I/O bridge — shared definitions
 *
 * Copyright (C) 2026 Lattice Semiconductor Corporation
 */
#ifndef __MFD_LSCC_H
#define __MFD_LSCC_H

#include <linux/mutex.h>	/* struct mutex */
#include <linux/types.h>	/* u8, u16, bool, __be16, dma_addr_t */

/* Forward declarations for pointer-only fields in lscc_mfd_data */
struct device;
struct i2c_adapter;
struct urb;
struct usb_device;
struct usb_interface;

/**
 * lscc_uart_rx_fn - Callback invoked from the MFD interrupt URB completion.
 * @ctx: Opaque pointer registered alongside the callback (typically the
 *       lscc_uart_data that owns the UART port).
 * @buf: Pointer to the received bytes (valid only for the duration of the call).
 * @len: Number of bytes in @buf (always > 0 when called).
 *
 * Called in softirq / URB-completion context.  Must not sleep.
 */
typedef void (*lscc_uart_rx_fn)(void *ctx, const u8 *buf, unsigned int len);

#define USB_VENDOR_ID 0x2AC1
#define USB_PRODUCT_ID 0xFD00

#define LSCC_SOP		0xA5
#define LSCC_DEV_NUM		0x00 //TODO: shouldn't hardcode? it's how many devices
#define LSCC_DEV_I2C		0x01
#define LSCC_DEV_GPIO		0x02
#define LSCC_DEV_UART		0x03

/* I2C commands */
#define LSCC_CMD_I2C_CONFIG	0x10
#define LSCC_CMD_I2C_WRITE	0x11
#define LSCC_CMD_I2C_READ	0x12
#define LSCC_CMD_I2C_SLAVE_DATA	0x13
#define LSCC_CMD_I2C_STATUS	0x14

/* I2C io_info bits (bytes 6-7) */
#define LSCC_I2C_TYPE_REG_EN	BIT(15)		/* aux_info carries a register address */
#define LSCC_I2C_TYPE_REG_2B	BIT(14)		/* register address is 2 bytes wide */

#define LSCC_I2C_WRITE_DATALEN	0x03
#define LSCC_I2C_READ_DATALEN	0x01

/* GPIO commands — host → firmware */
#define LSCC_CMD_GPIO_SET_DIR		0x20	/* Set pin direction; cmd_param = LSCC_GPIO_DIR_* */
#define LSCC_CMD_GPIO_SET_PIN		0x21	/* Drive pin level; payload[0] = 0/1, cmd_param = 1 */
#define LSCC_CMD_GPIO_GET_DIR		0x22	/* Request pin direction */
#define LSCC_CMD_GPIO_GET_PIN		0x23	/* Request pin level */

/* GPIO responses — firmware → host */
#define LSCC_CMD_GPIO_STATUS		0x24	/* ACK/NAK for SET_DIR / SET_PIN */
#define LSCC_CMD_GPIO_GET_DIR_RESP	0x25	/* Pin direction data; payload[0] = LSCC_GPIO_DIR_* */
#define LSCC_CMD_GPIO_GET_PIN_RESP	0x26	/* Pin level data; payload[0] = 0/1 */

/* GPIO direction codes (cmd_param for LSCC_CMD_GPIO_SET_DIR) */
#define LSCC_GPIO_DIR_INPUT	0x00
#define LSCC_GPIO_DIR_OUTPUT	0x01

/*
 * GPIO aux_info (bytes 8-9):
 *   bits [15:8] : reserved, set to 0x00
 *   bits  [7:0] : bank/port number (0 = default bank)
 *
 * Use LSCC_GPIO_AUX(bank) to build the aux_info value.
 */
#define LSCC_GPIO_AUX(bank)	((u16)((bank) & 0xFF))
#define LSCC_GPIO_NUM_PINS	16		/* pins per bank; TODO: query from firmware */
#define LSCC_MAX_GPIO_DATA_SIZE	498		/* USB high-speed: 512 - 14 (header + CRC) */

/* UART commands — host → firmware */
#define LSCC_CMD_UART_CONFIG		0x30	/* Configure port; cmd_param = (baud_code << 8) | ctrl */
#define LSCC_CMD_UART_WRITE		0x31	/* Transmit data; cmd_param = data length */
#define LSCC_CMD_UART_READ		0x32	/* Poll for received bytes; cmd_param = 0x0000 (unused) */

/* UART responses — firmware → host */
#define LSCC_CMD_UART_STATUS		0x33	/* ACK/NAK for CONFIG / WRITE */
#define LSCC_CMD_UART_READ_RESP		0x34	/* Received bytes data; payload carries the bytes */

/*
 * RX line-error marking (DEF-UART-004).  SET_RXMARK cmd_param 1 = on, 0 = off;
 * firmware answers with UART_STATUS.  Off by default and again after every
 * EP3 re-enable.  When on, the EP3 stream is escaped with 0xFF:
 *   FF FF     data byte 0xFF          FF 03     break
 *   FF 01 xx  byte xx, framing error  FF 04     receiver overrun
 *   FF 02 xx  byte xx, parity error
 */
#define LSCC_CMD_UART_SET_RXMARK	0x37
#define LSCC_UART_MARK_ESC		0xFF
#define LSCC_UART_MARK_FRAMING		0x01
#define LSCC_UART_MARK_PARITY		0x02
#define LSCC_UART_MARK_BREAK		0x03
#define LSCC_UART_MARK_OVERRUN		0x04

/* UART baud rate codes — upper byte of cmd_param for LSCC_CMD_UART_CONFIG */
#define LSCC_UART_BAUD_9600	0x01
#define LSCC_UART_BAUD_19200	0x02
#define LSCC_UART_BAUD_38400	0x03
#define LSCC_UART_BAUD_57600	0x04
#define LSCC_UART_BAUD_115200	0x05

/*
 * UART cmd_param lower byte for LSCC_CMD_UART_CONFIG — all port configuration:
 *   bits [7:6] : data bits  (00=5, 01=6, 10=7, 11=8)
 *   bits [5:4] : parity     (00=none, 01=odd, 10=even)
 *   bit  [3]   : stop bits  (0=1 stop, 1=2 stop)
 *   bit  [2]   : reserved
 *   bit  [1]   : XON/XOFF software flow control
 *   bit  [0]   : RTS/CTS hardware flow control
 *
 * Upper byte [15:8] = baud code (LSCC_UART_BAUD_*)
 * Full cmd_param = (LSCC_UART_BAUD_* << 8) | LSCC_UART_CFG_*
 */
#define LSCC_UART_CFG_DATABITS_5	0x00
#define LSCC_UART_CFG_DATABITS_6	0x40
#define LSCC_UART_CFG_DATABITS_7	0x80
#define LSCC_UART_CFG_DATABITS_8	0xC0
#define LSCC_UART_CFG_PARITY_NONE	0x00
#define LSCC_UART_CFG_PARITY_ODD	0x10
#define LSCC_UART_CFG_PARITY_EVEN	0x20
#define LSCC_UART_CFG_STOP_1		0x00
#define LSCC_UART_CFG_STOP_2		0x08
#define LSCC_UART_CFG_FLOW_XONXOFF	BIT(1)
#define LSCC_UART_CFG_FLOW_RTSCTS	BIT(0)

/* UART status bits — byte 10 of STATUS response */
#define LSCC_UART_STATUS_TX_EMPTY	BIT(0)
#define LSCC_UART_STATUS_RX_AVAIL	BIT(1)
#define LSCC_UART_STATUS_OVERRUN	BIT(4)
#define LSCC_UART_STATUS_PARITY_ERR	BIT(5)
#define LSCC_UART_STATUS_FRAME_ERR	BIT(6)
#define LSCC_UART_STATUS_ERROR		BIT(7)

/*
 * UART aux_info (bytes 8-9):
 *   bits [15:8] : reserved, set to 0x00
 *   bits  [7:0] : channel number (0 = default channel)
 */
#define LSCC_UART_AUX(ch)	((u16)((ch) & 0xFF))

#define LSCC_MAX_UART_DATA_SIZE	498		/* USB high-speed: 512 - 14 (header + CRC) */

/* Common */
#define LSCC_TIMEOUT_MS		10000
#define LSCC_MIN_RESP_SIZE	(sizeof(struct lscc_mfd_header) + 2) /* 12 (header) + 2 (CRC) */

/*
 * lscc_mfd_header — 12-byte USB packet header, shared by all protocols.
 *
 * Bytes 0-5  : USB transport
 * Bytes 6-11 : metadata (meaning is protocol- and command-specific)
 *
 *   bytes 6-7  io_info : I2C — type bits + slave addr
 *                           GPIO — pin offset within bank
 *                           UART — 0x0000 (point-to-point, no address)
 *
 *   bytes 8-9  aux_info   : I2C  — register address (when LSCC_I2C_TYPE_REG_EN set)
 *                           GPIO — bank number in bits [7:0]
 *                           UART — channel number in bits [7:0]
 *
 *   bytes 10-11 cmd_param:
 *                           CONFIG  → speed code (I2C) | direction (GPIO) | (baud<<8)|ctrl (UART)
 *                           WRITE   → data length (N bytes)
 *                           READ    → I2C/GPIO: expected byte count | UART: 0x0000 (unused)
 *                           *_RESP  → status code (I2C/GPIO STATUS) | bit-field (UART STATUS)
 *                                     or actual byte count (*_DATA / GET_PIN/DIR_RESP / READ_RESP)
 */
struct lscc_mfd_header {
	/* USB transport bytes 0-5 */
	u8 sop;				/* 0xA5 */
	u8 dev_type;			/* 0x01=I2C, 0x02=GPIO, 0x03=UART */
	u8 dev_num;			/* HPM CPLD Number */
	u8 cmd;				/* Command byte */
	__be16 len;			/* Metadata(6) + Data(N) */
	/* Metadata bytes 6-11 */
	__be16 io_info;		/* I2C: type bits [15:10] + slave addr [9:0]
				 * GPIO: pin offset within bank
				 * UART: 0x0000 (point-to-point, no address) */
	__be16 aux_info;		/* I2C: reg addr  | GPIO: bank [7:0] | UART: ch [7:0] */
	__be16 cmd_param;	/* Speed / data length / status (see above) */
} __packed;

struct lscc_mfd_data {
	struct usb_interface *interface;
	struct usb_device *udev;
	struct device *dev;
	struct i2c_adapter *adap;
	struct mutex io_lock;
	u8 *tx_buf;
	u8 *rx_buf;
	u16 max_pkt_size;	/* bulk endpoint max packet size (512 for USB high-speed) */
	u8 bulk_out_ep;
	u8 bulk_in_ep;

	u8 i2c_speed;
	unsigned char v_major;
	unsigned char v_minor;
	unsigned char v_patch;
	unsigned char pcb;
	bool is_golden_image;

	/* UART RX — interrupt IN endpoint (EP3 IN).
	 * irq_urb is submitted once in probe and re-submitted in the completion
	 * callback; it runs forever until disconnect.  uart_rx_cb / uart_rx_ctx
	 * are registered by the UART sub-driver via lscc_mfd_set_uart_rx_cb(). */
	struct urb      *irq_urb;
	u8              *irq_buf;
	dma_addr_t       irq_buf_dma;
	lscc_uart_rx_fn  uart_rx_cb;
	void            *uart_rx_ctx;
};

int  lscc_mfd_transfer(struct lscc_mfd_data *lscc, u16 target_id, u8 cmd,
		       u16 io_info, u16 aux_info, u8 *data, u16 cmd_param);

void lscc_mfd_set_uart_rx_cb(struct lscc_mfd_data *lscc,
			     lscc_uart_rx_fn cb, void *ctx);

#endif
