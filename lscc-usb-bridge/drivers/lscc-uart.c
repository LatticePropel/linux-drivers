// SPDX-License-Identifier: GPL-2.0
/*
 * Lattice Semiconductor USB I/O bridge — UART (tty) driver
 *
 * TX: drains the uart xmit_fifo (kernel 6.6+ kfifo API) via a workqueue,
 *     then calls lscc_mfd_transfer() — bulk OUT+IN, may sleep.
 *
 * RX: driven by USB interrupt endpoint (EP2 IN).  The MFD driver submits a
 *     persistent interrupt URB.  When the FPGA pushes UART bytes, the URB
 *     completes and calls lscc_uart_rx_callback() from softirq context.
 *     No polling loop, no delayed_work for RX.
 *
 * TTY flip buffer:
 *   lscc_uart_rx_callback() writes received bytes with uart_insert_char()
 *   into the TTY flip buffer (double-buffered ring inside tty_port), then
 *   calls tty_flip_buffer_push() to schedule the line discipline.  This
 *   decouples IRQ/softirq reception from the (potentially sleeping) ldisc.
 *
 * UART CONFIG packet encoding:
 *   cmd_param = (baud_code << 8) | cfg_byte
 *   cfg_byte  = data_bits[7:6] | parity[5:4] | stop[3] | flow[1:0]
 *
 * Copyright (C) 2026 Lattice Semiconductor Corporation
 */
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/mfd/lscc-mfd.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/serial_core.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/workqueue.h>

#define LSCC_UART_MAX_PORTS	1
#define LSCC_UART_FIFO_SIZE	LSCC_MAX_UART_DATA_SIZE

/* Line status bits for read/ignore_status_mask (driver-local, 8250 style) */
#define LSCC_ST_FE		BIT(0)
#define LSCC_ST_PE		BIT(1)
#define LSCC_ST_BI		BIT(2)
#define LSCC_ST_OE		BIT(3)

/* RX stream parser state when error marking is on */
enum lscc_rx_state { LSCC_RX_DATA, LSCC_RX_ESC, LSCC_RX_FE, LSCC_RX_PE };

struct lscc_uart_data {
	struct uart_port	port;
	struct lscc_mfd_data	*lscc;
	struct work_struct	tx_work;	/* drains TX kfifo outside spinlock */
	bool			rx_enabled;	/* cleared by stop_rx / shutdown */
	bool			rx_mark;	/* firmware marks line errors */
	u8			rx_state;	/* enum lscc_rx_state; kept across URBs */
	u8			channel;
};

/* -------------------------------------------------------------------------
 * Helpers
 * ---------------------------------------------------------------------- */

static inline struct lscc_uart_data *port_to_udata(struct uart_port *port)
{
	return container_of(port, struct lscc_uart_data, port);
}

static u8 lscc_uart_baud_code(unsigned int baud)
{
	if (baud >= 115200)
		return LSCC_UART_BAUD_115200;
	if (baud >= 57600)
		return LSCC_UART_BAUD_57600;
	if (baud >= 38400)
		return LSCC_UART_BAUD_38400;
	if (baud >= 19200)
		return LSCC_UART_BAUD_19200;
	return LSCC_UART_BAUD_9600;
}

/* -------------------------------------------------------------------------
 * RX — interrupt endpoint callback
 *
 * Called by lscc_mfd from URB completion (softirq context) whenever the
 * FPGA pushes bytes on EP2 IN.  Must not sleep.
 *
 * Flow:
 *   FPGA UART RX FIFO → EP2 IN interrupt URB → this callback
 *   → uart_insert_char() into TTY flip buffer
 *   → tty_flip_buffer_push() schedules ldisc work
 *   → n_tty delivers bytes to user's read()
 * ---------------------------------------------------------------------- */

/* Deliver one received byte with its line status; port lock held. */
static void lscc_uart_rx_char(struct uart_port *port, u8 ch, unsigned int st)
{
	u8 flag = TTY_NORMAL;

	port->icount.rx++;
	if (st & LSCC_ST_BI) {
		port->icount.brk++;
		if (uart_handle_break(port))
			return;
	} else if (st & LSCC_ST_PE) {
		port->icount.parity++;
	} else if (st & LSCC_ST_FE) {
		port->icount.frame++;
	}

	st &= port->read_status_mask;
	if (st & LSCC_ST_BI)
		flag = TTY_BREAK;
	else if (st & LSCC_ST_PE)
		flag = TTY_PARITY;
	else if (st & LSCC_ST_FE)
		flag = TTY_FRAME;

	uart_insert_char(port, st, 0, ch, flag);
}

/* Parse the error-marked stream (see lscc-mfd.h); port lock held. */
static void lscc_uart_rx_marked(struct lscc_uart_data *udata, u8 b)
{
	struct uart_port *port = &udata->port;

	switch (udata->rx_state) {
	case LSCC_RX_DATA:
		if (b == LSCC_UART_MARK_ESC)
			udata->rx_state = LSCC_RX_ESC;
		else
			lscc_uart_rx_char(port, b, 0);
		return;
	case LSCC_RX_FE:
		udata->rx_state = LSCC_RX_DATA;
		lscc_uart_rx_char(port, b, LSCC_ST_FE);
		return;
	case LSCC_RX_PE:
		udata->rx_state = LSCC_RX_DATA;
		lscc_uart_rx_char(port, b, LSCC_ST_PE);
		return;
	}

	/* LSCC_RX_ESC */
	udata->rx_state = LSCC_RX_DATA;
	switch (b) {
	case LSCC_UART_MARK_ESC:
		lscc_uart_rx_char(port, LSCC_UART_MARK_ESC, 0);
		break;
	case LSCC_UART_MARK_FRAMING:
		udata->rx_state = LSCC_RX_FE;
		break;
	case LSCC_UART_MARK_PARITY:
		udata->rx_state = LSCC_RX_PE;
		break;
	case LSCC_UART_MARK_BREAK:
		lscc_uart_rx_char(port, 0, LSCC_ST_BI);
		break;
	case LSCC_UART_MARK_OVERRUN:
		port->icount.overrun++;
		if (!(port->ignore_status_mask & LSCC_ST_OE))
			tty_insert_flip_char(&port->state->port, 0, TTY_OVERRUN);
		break;
	default:	/* unknown code: pass both bytes through */
		lscc_uart_rx_char(port, LSCC_UART_MARK_ESC, 0);
		lscc_uart_rx_char(port, b, 0);
		break;
	}
}

static void lscc_uart_rx_callback(void *ctx, const u8 *buf, unsigned int len)
{
	struct lscc_uart_data *udata = ctx;
	struct uart_port *port = &udata->port;
	unsigned long flags;
	unsigned int i;

	if (!udata->rx_enabled || !len)
		return;

	uart_port_lock_irqsave(port, &flags);

	for (i = 0; i < len; i++) {
		if (udata->rx_mark)
			lscc_uart_rx_marked(udata, buf[i]);
		else
			lscc_uart_rx_char(port, buf[i], 0);
	}

	uart_port_unlock_irqrestore(port, flags);

	/*
	 * tty_flip_buffer_push() is safe from softirq context.
	 * It schedules flush_to_ldisc work — the ldisc (n_tty) runs in
	 * process context and copies bytes to the read() buffer.
	 */
	tty_flip_buffer_push(&port->state->port);
}

/* -------------------------------------------------------------------------
 * TX — workqueue (sleepable context)
 *
 * uart_write() calls start_tx() with uart_port_lock_irqsave() held
 * (spinlock + IRQs off).  usb_bulk_msg() may sleep, so all USB I/O
 * is deferred to tx_work, following the sc16is7xx / max310x pattern.
 *
 * Phase 1 (spinlock held):  drain xmit_fifo into local buf[].
 * Phase 2 (no lock):        call lscc_mfd_transfer() — may sleep.
 *
 * Kernel 6.6+ API: xmit buffer is port->state->port.xmit_fifo (kfifo).
 * uart_port_lock_irqsave() takes unsigned long *flags (pointer).
 * ---------------------------------------------------------------------- */

static void lscc_uart_tx_work(struct work_struct *work)
{
	struct lscc_uart_data *udata =
		container_of(work, struct lscc_uart_data, tx_work);
	struct uart_port *port = &udata->port;
	const u16 target_id = (LSCC_DEV_UART << 8) | LSCC_DEV_NUM;
	u8 buf[LSCC_UART_FIFO_SIZE];
	unsigned long flags;
	unsigned int count = 0, n;
	int ret;

	uart_port_lock_irqsave(port, &flags);

	if (!port->state)
		goto unlock;

	/* x_char (XON/XOFF/BRK) takes priority */
	if (port->x_char) {
		buf[count++] = port->x_char;
		port->icount.tx++;
		port->x_char = 0;
	}

	if (!port->hw_stopped) {
		n = kfifo_out(&port->state->port.xmit_fifo,
			      buf + count, LSCC_UART_FIFO_SIZE - count);
		port->icount.tx += n;
		count += n;
	}

	if (kfifo_is_empty(&port->state->port.xmit_fifo))
		uart_write_wakeup(port);

unlock:
	uart_port_unlock_irqrestore(port, flags);

	if (count > 0) {
		ret = lscc_mfd_transfer(udata->lscc, target_id,
					LSCC_CMD_UART_WRITE,
					0, LSCC_UART_AUX(udata->channel),
					buf, count);
		if (ret < 0)
			dev_err(port->dev, "UART TX failed: %d\n", ret);
	}
}

/* -------------------------------------------------------------------------
 * uart_ops
 * ---------------------------------------------------------------------- */

static unsigned int lscc_uart_tx_empty(struct uart_port *port)
{
	return TIOCSER_TEMT;
}

static void lscc_uart_set_mctrl(struct uart_port *port, unsigned int mctrl) {}

static unsigned int lscc_uart_get_mctrl(struct uart_port *port)
{
	return TIOCM_CTS | TIOCM_DSR | TIOCM_CAR;
}

static void lscc_uart_stop_tx(struct uart_port *port) {}

static void lscc_uart_start_tx(struct uart_port *port)
{
	struct lscc_uart_data *udata = port_to_udata(port);

	schedule_work(&udata->tx_work);
}

static void lscc_uart_stop_rx(struct uart_port *port)
{
	struct lscc_uart_data *udata = port_to_udata(port);

	/*
	 * Prevent lscc_uart_rx_callback() from pushing more bytes.
	 * The interrupt URB itself stays armed in the MFD driver — it is
	 * shared infrastructure.  We simply discard any bytes that arrive
	 * after the port is stopped.
	 */
	udata->rx_enabled = false;
}

static void lscc_uart_break_ctl(struct uart_port *port, int ctl) {}

/* Ask the firmware to mark RX line errors (on) or send raw bytes (off). */
static int lscc_uart_set_rxmark(struct lscc_uart_data *udata, bool on)
{
	const u16 target_id = (LSCC_DEV_UART << 8) | LSCC_DEV_NUM;

	return lscc_mfd_transfer(udata->lscc, target_id,
				 LSCC_CMD_UART_SET_RXMARK, 0,
				 LSCC_UART_AUX(udata->channel), NULL, on ? 1 : 0);
}

static int lscc_uart_startup(struct uart_port *port)
{
	struct lscc_uart_data *udata = port_to_udata(port);
	int ret;

	/*
	 * Error marking lets break / framing / parity errors reach the tty
	 * layer.  Older firmware rejects the command; then RX stays raw and
	 * line errors are not reported.
	 */
	udata->rx_state = LSCC_RX_DATA;
	ret = lscc_uart_set_rxmark(udata, true);
	udata->rx_mark = (ret == 0);
	if (ret)
		dev_info(port->dev, "RX error marking unavailable (%d)\n", ret);

	udata->rx_enabled = true;
	return 0;
}

static void lscc_uart_shutdown(struct uart_port *port)
{
	struct lscc_uart_data *udata = port_to_udata(port);

	udata->rx_enabled = false;
	cancel_work_sync(&udata->tx_work);
	if (udata->rx_mark) {
		lscc_uart_set_rxmark(udata, false);	/* back to firmware default */
		udata->rx_mark = false;
	}
}

static void lscc_uart_set_termios(struct uart_port *port,
				  struct ktermios *termios,
				  const struct ktermios *old)
{
	struct lscc_uart_data *udata = port_to_udata(port);
	const u16 target_id = (LSCC_DEV_UART << 8) | LSCC_DEV_NUM;
	unsigned long flags;
	unsigned int baud;
	u8 baud_code, cfg = LSCC_UART_CFG_PARITY_NONE | LSCC_UART_CFG_STOP_1;
	u16 cmd_param;

	baud = uart_get_baud_rate(port, termios, old, 9600, 115200);
	baud_code = lscc_uart_baud_code(baud);

	switch (termios->c_cflag & CSIZE) {
	case CS5: cfg |= LSCC_UART_CFG_DATABITS_5; break;
	case CS6: cfg |= LSCC_UART_CFG_DATABITS_6; break;
	case CS7: cfg |= LSCC_UART_CFG_DATABITS_7; break;
	case CS8:
	default:  cfg |= LSCC_UART_CFG_DATABITS_8; break;
	}

	if (termios->c_cflag & PARENB)
		cfg |= (termios->c_cflag & PARODD)
			? LSCC_UART_CFG_PARITY_ODD
			: LSCC_UART_CFG_PARITY_EVEN;

	if (termios->c_cflag & CSTOPB)
		cfg |= LSCC_UART_CFG_STOP_2;

	if (termios->c_cflag & CRTSCTS)
		cfg |= LSCC_UART_CFG_FLOW_RTSCTS;
	if (termios->c_iflag & (IXON | IXOFF))
		cfg |= LSCC_UART_CFG_FLOW_XONXOFF;

	cmd_param = ((u16)baud_code << 8) | cfg;

	lscc_mfd_transfer(udata->lscc, target_id, LSCC_CMD_UART_CONFIG,
			  0, LSCC_UART_AUX(udata->channel),
			  NULL, cmd_param);

	/* Which line errors to report or ignore (same rules as 8250) */
	uart_port_lock_irqsave(port, &flags);
	port->read_status_mask = LSCC_ST_OE;
	if (termios->c_iflag & INPCK)
		port->read_status_mask |= LSCC_ST_FE | LSCC_ST_PE;
	if (termios->c_iflag & (IGNBRK | BRKINT | PARMRK))
		port->read_status_mask |= LSCC_ST_BI;

	port->ignore_status_mask = 0;
	if (termios->c_iflag & IGNPAR)
		port->ignore_status_mask |= LSCC_ST_FE | LSCC_ST_PE;
	if (termios->c_iflag & IGNBRK) {
		port->ignore_status_mask |= LSCC_ST_BI;
		if (termios->c_iflag & IGNPAR)
			port->ignore_status_mask |= LSCC_ST_OE;
	}

	uart_update_timeout(port, termios->c_cflag, baud);
	uart_port_unlock_irqrestore(port, flags);
}

static const char *lscc_uart_type(struct uart_port *port)
{
	return "LSCC UART";
}

static void lscc_uart_config_port(struct uart_port *port, int flags) {}

static int lscc_uart_verify_port(struct uart_port *port,
				 struct serial_struct *ser)
{
	return 0;
}

static void lscc_uart_release_port(struct uart_port *port) {}

static int lscc_uart_request_port(struct uart_port *port)
{
	return 0;
}

static const struct uart_ops lscc_uart_ops = {
	.tx_empty	= lscc_uart_tx_empty,
	.set_mctrl	= lscc_uart_set_mctrl,
	.get_mctrl	= lscc_uart_get_mctrl,
	.stop_tx	= lscc_uart_stop_tx,
	.start_tx	= lscc_uart_start_tx,
	.stop_rx	= lscc_uart_stop_rx,
	.break_ctl	= lscc_uart_break_ctl,
	.startup	= lscc_uart_startup,
	.shutdown	= lscc_uart_shutdown,
	.set_termios	= lscc_uart_set_termios,
	.type		= lscc_uart_type,
	.config_port	= lscc_uart_config_port,
	.verify_port	= lscc_uart_verify_port,
	.release_port	= lscc_uart_release_port,
	.request_port	= lscc_uart_request_port,
};

/* -------------------------------------------------------------------------
 * uart_driver registration
 * ---------------------------------------------------------------------- */

static struct uart_driver lscc_uart_driver = {
	.owner		= THIS_MODULE,
	.driver_name	= "lscc_uart",
	.dev_name	= "ttyLSCC",
	.nr		= LSCC_UART_MAX_PORTS,
};

/* -------------------------------------------------------------------------
 * platform_driver probe / remove
 * ---------------------------------------------------------------------- */

static int lscc_uart_probe(struct platform_device *pdev)
{
	struct lscc_mfd_data *lscc = dev_get_drvdata(pdev->dev.parent);
	struct lscc_uart_data *udata;
	int ret;

	if (!lscc) {
		dev_err(&pdev->dev, "Failed to get parent MFD data\n");
		return -EINVAL;
	}

	udata = devm_kzalloc(&pdev->dev, sizeof(*udata), GFP_KERNEL);
	if (!udata)
		return -ENOMEM;

	udata->lscc    = lscc;
	udata->channel = 0;

	INIT_WORK(&udata->tx_work, lscc_uart_tx_work);

	udata->port.dev		= &pdev->dev;
	udata->port.ops		= &lscc_uart_ops;
	udata->port.line	= 0;
	udata->port.fifosize	= LSCC_UART_FIFO_SIZE;
	udata->port.type	= PORT_16550A;
	udata->port.flags	= UPF_FIXED_TYPE | UPF_FIXED_PORT | UPF_SKIP_TEST;
	udata->port.iotype	= UPIO_MEM;
	udata->port.membase	= (void __iomem *)~0UL;
	udata->port.uartclk	= 115200 * 16;

	ret = uart_add_one_port(&lscc_uart_driver, &udata->port);
	if (ret) {
		dev_err(&pdev->dev, "Failed to add UART port: %d\n", ret);
		return ret;
	}

	/*
	 * Register the RX callback with the MFD driver.
	 * The MFD's interrupt URB (EP2 IN) will call lscc_uart_rx_callback()
	 * from softirq context whenever the FPGA pushes UART data.
	 */
	lscc_mfd_set_uart_rx_cb(lscc, lscc_uart_rx_callback, udata);

	platform_set_drvdata(pdev, udata);
	dev_info(&pdev->dev, "LSCC UART port registered as ttyLSCC%d\n",
		 udata->port.line);
	return 0;
}

static void lscc_uart_remove(struct platform_device *pdev)
{
	struct lscc_uart_data *udata = platform_get_drvdata(pdev);

	if (udata) {
		/* Unregister RX callback before tearing down the port */
		lscc_mfd_set_uart_rx_cb(udata->lscc, NULL, NULL);
		udata->rx_enabled = false;
		cancel_work_sync(&udata->tx_work);
		uart_remove_one_port(&lscc_uart_driver, &udata->port);
	}
}

static struct platform_driver lscc_uart_platform_driver = {
	.driver = {
		.name = "lscc-uart",
	},
	.probe  = lscc_uart_probe,
	.remove = lscc_uart_remove,
};

static int __init lscc_uart_init(void)
{
	int ret;

	ret = uart_register_driver(&lscc_uart_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&lscc_uart_platform_driver);
	if (ret)
		uart_unregister_driver(&lscc_uart_driver);

	return ret;
}

static void __exit lscc_uart_exit(void)
{
	platform_driver_unregister(&lscc_uart_platform_driver);
	uart_unregister_driver(&lscc_uart_driver);
}

module_init(lscc_uart_init);
module_exit(lscc_uart_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Joyce Ooi <joyce.ooi@latticesemi.com>");
MODULE_DESCRIPTION("Lattice Semiconductor USB-UART Driver");
MODULE_ALIAS("platform:lscc-uart");
