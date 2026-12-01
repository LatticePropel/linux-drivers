# Lattice USB I/O Bridge — Linux Drivers

Linux kernel drivers for the Lattice Semiconductor USB I/O bridge (NX33U
FPGA with RISC-V firmware). The bridge connects to a Linux host over USB
and exposes:

- an **I2C adapter** (`/dev/i2c-N`)
- a **GPIO chip** (`/dev/gpiochipN`, 16 lines)
- a **UART** (`/dev/ttyLSCC0`)

## Contents

```
├── Kbuild                       module list and include path
├── Makefile                     out-of-tree build / install
├── dkms.conf                    optional DKMS packaging
├── drivers/
│   ├── lscc-mfd.c               USB core driver; registers the I2C/GPIO/UART children
│   ├── i2c-lscc.c               I2C adapter
│   ├── gpio-lscc.c              GPIO chip
│   └── lscc-uart.c              tty/serial port
├── include/linux/mfd/
│   └── lscc-mfd.h               shared definitions
└── docs/
    └── protocol.md              USB packet protocol
```

| Module | Binds to | Provides |
|---|---|---|
| `lscc-mfd` | USB device `2ac1:fd00` | USB transport, sysfs firmware info, child devices |
| `i2c-lscc` | platform device `lscc-i2c` | I2C adapter named `lscc_i2c` |
| `gpio-lscc` | platform device `lscc-gpio` | GPIO chip labelled `lscc-gpio` |
| `lscc-uart` | platform device `lscc-uart` | `/dev/ttyLSCC0` |

## Requirements

- Linux **6.12 or later** (tested on 6.12 on Raspberry Pi 4, arm64).
  Newer kernels may need small updates if in-kernel APIs change.
- Kernel headers or a configured kernel tree for the target kernel.
- Kernel configuration with `CONFIG_USB`, `CONFIG_MFD_CORE`, `CONFIG_I2C`,
  `CONFIG_GPIOLIB` and `CONFIG_SERIAL_CORE` (built-in or modules).
- Bridge firmware that implements the protocol in
  [docs/protocol.md](docs/protocol.md).

Install headers:

```sh
# Raspberry Pi OS
sudo apt install raspberrypi-kernel-headers build-essential

# Debian / Ubuntu
sudo apt install linux-headers-$(uname -r) build-essential
```

## Build and install

This driver lives in the `lscc-usb-bridge/` folder of the
[linux-drivers](https://github.com/LatticePropel/linux-drivers) repository.
Run all commands below from inside that folder:

```sh
git clone https://github.com/LatticePropel/linux-drivers.git
cd linux-drivers/lscc-usb-bridge
make
sudo make install          # installs to /lib/modules/$(uname -r)/extra and runs depmod
```

After installation, plugging in the bridge loads `lscc-mfd` automatically,
which in turn loads the I2C, GPIO and UART modules.

To load the modules manually:

```sh
sudo modprobe lscc-mfd
```

To try the modules without installing, load the core module first:

```sh
sudo insmod lscc-mfd.ko
sudo insmod i2c-lscc.ko
sudo insmod gpio-lscc.ko
sudo insmod lscc-uart.ko
```

If `insmod lscc-mfd.ko` reports an unknown symbol such as
`devm_mfd_add_devices`, run `sudo modprobe mfd-core` first.

To remove:

```sh
sudo make uninstall
```

### Cross-compiling

```sh
make KDIR=/path/to/linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
```

### DKMS (optional)

DKMS rebuilds the modules automatically after kernel updates. From the
`linux-drivers` folder (the repository root), copy only this driver's
folder into `/usr/src`:

```sh
sudo cp -r lscc-usb-bridge /usr/src/lscc-usb-bridge-1.0.0
sudo dkms add     -m lscc-usb-bridge -v 1.0.0
sudo dkms build   -m lscc-usb-bridge -v 1.0.0
sudo dkms install -m lscc-usb-bridge -v 1.0.0
```

## Checking the driver

```sh
dmesg | grep -i lscc
```

A successful probe looks similar to:

```
lscc-mfd 1-1.3:1.0: probe
lscc-mfd 1-1.3:1.0: Selected altsetting 1
lscc-mfd 1-1.3:1.0: UART IRQ URB submitted on EP3 IN (bInterval=1)
lscc-i2c lscc-i2c.1.auto: LSCC I2C adapter registered
lscc-gpio lscc-gpio.2.auto: LSCC GPIO chip registered with 16 pins
lscc-uart lscc-uart.3.auto: LSCC UART port registered as ttyLSCC0
```

## Usage

### I2C

The I2C character device needs the `i2c-dev` module:

```sh
sudo modprobe i2c-dev
i2cdetect -l | grep lscc_i2c        # find the bus number N
i2cdetect -y N
i2cget -y N 0x50 0x00
```

Bus speed (100 kHz or 400 kHz):

```sh
cat /sys/bus/platform/devices/lscc-i2c.*/i2c_speed
echo 400000 | sudo tee /sys/bus/platform/devices/lscc-i2c.*/i2c_speed
```

### GPIO

```sh
gpiodetect | grep lscc-gpio         # find the chip, e.g. gpiochip2
gpioinfo gpiochip2
gpioset gpiochip2 3=1
gpioget gpiochip2 5
```

All lines are inputs after power-up. `gpioset` switches a line to output.

### UART

```sh
stty -F /dev/ttyLSCC0 115200 cs8 -parenb -cstopb raw -echo
echo -n "HELLO" > /dev/ttyLSCC0
```

Supported baud rates are 9600, 19200, 38400, 57600 and 115200.

Terminal settings are reset when the last user closes the port. To apply
`stty` settings and read on the same open file:

```sh
exec 3<>/dev/ttyLSCC0
stty raw -echo <&3
od -An -tx1 -w1 <&3                  # print each received byte immediately
exec 3>&-                            # close when done
```

`hexdump -C` prints only after 16 bytes have arrived, so it can look idle
while receiving short input.

Break, framing, parity and overrun errors are reported to the tty layer
(see `termios` `INPCK`, `IGNPAR`, `PARMRK`, `IGNBRK`) when the firmware
supports RX error marking.

### Firmware information

```sh
cat /sys/bus/usb/drivers/lscc-mfd/*/fw_version
```

## Known limitations

- One I2C, one GPIO bank and one UART are supported.
- I2C messages are sent as separate transactions; a write followed by a read
  in one `i2c_transfer()` is not issued with a repeated start.
- An I2C NAK is reported as `-ETIMEDOUT`.
- GPIO: 16 lines, no pull-up/down configuration, no interrupts.
- UART: no modem-control lines and no break generation. `tcdrain()` returns
  as soon as data has been queued in the firmware, before it has been
  transmitted.
- `fw_version`, `fw_major`, `fw_minor`, `fw_patch` and `pcb` read as 0
  until firmware version reporting is implemented.
- The packet CRC field is not used yet.

## License

These drivers are licensed under the GNU General Public License version 2
(GPL-2.0). See [LICENSE](../LICENSE) at the root of the repository. Each
source file carries an SPDX license identifier.

Copyright (C) 2026 Lattice Semiconductor Corporation.

## Support

Please report problems through the issue tracker of the
[linux-drivers](https://github.com/LatticePropel/linux-drivers/issues)
repository. Start the issue title with `lscc-usb-bridge:` and include the
kernel version (`uname -r`), the firmware version and the relevant `dmesg`
output.
