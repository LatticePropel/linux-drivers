# Lattice Linux Drivers

Linux kernel drivers for Lattice Semiconductor FPGA-based devices and
reference designs.

Each driver lives in its own folder with its own build files and
documentation. Build and install a driver from inside its folder; see the
driver's README for details.

## Drivers

| Driver | Description | Tested kernels |
|---|---|---|
| [lscc-usb-bridge](lscc-usb-bridge/) | USB I/O bridge (NX33U, RISC-V firmware) exposing I2C, GPIO and UART to Linux | 6.12 (Raspberry Pi 4, arm64) |

## Getting the source

```sh
git clone https://github.com/LatticePropel/linux-drivers.git
cd linux-drivers/<driver-folder>
make
sudo make install
```

## Releases

Each driver is versioned on its own. Release tags use the driver's folder
name as a prefix, for example `lscc-usb-bridge-v1.0.0`. See the repository's
**Releases** and **Tags** pages for available versions.

## License

All drivers in this repository are licensed under the GNU General Public
License version 2 (GPL-2.0); see [LICENSE](LICENSE). Each source file
carries an SPDX license identifier. A driver folder that contains its own
LICENSE file is covered by that file instead.

Copyright (C) 2026 Lattice Semiconductor Corporation.

## Reporting issues

Please use the [issue tracker](https://github.com/LatticePropel/linux-drivers/issues).
Start the issue title with the driver's folder name, for example
`lscc-usb-bridge: I2C read fails at 400 kHz`, and include:

- the kernel version (`uname -r`) and platform
- the firmware or bitstream version of the device
- the relevant `dmesg` output

## Repository conventions

For maintainers adding or changing drivers:

- One folder per driver, named in lowercase with hyphens. Each folder is
  self-contained: sources, `Makefile`/`Kbuild`, optional `dkms.conf`,
  `README.md` and any protocol documentation.
- Commit titles start with the driver's folder name, for example
  `lscc-usb-bridge: fix I2C speed attribute`.
- Tag releases as `<driver-folder>-vX.Y.Z`.
- Do not commit build output (`*.ko`, `*.o`, `Module.symvers`, and so on).
- Firmware, bitstreams and other non-GPL material are published separately,
  not in this repository.
