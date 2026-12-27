# TP-Link Archer AX73 v1 and Archer GX90 v1 - experimental OpenWrt

> **Experimental, for testing only.** Not everything works yet and it is not stable. It still needs a lot of debugging,
> testing and patches. For now it is not recommended as your daily or main router.

OpenWrt for two TP-Link routers with Broadcom BCA chips:

- **Archer AX73 v1** (AX5400): BCM6750, a BCM63178 with three Cortex-A7 cores
- **Archer GX90 v1** (AX6600): BCM6755, a BCM47622 with four Cortex-A7 cores

It is OpenWrt's pull request [#27323](https://github.com/openwrt/openwrt/pull/27323) by Ho Jie Feng, which adds the
target `bcmbca`, at `de7a46674a`, with the two routers on top. Linux is 6.18.67.

It is for people who want to help or to port another router. It was tested on one Archer AX73 v1 and one Archer GX90 v1,
for hours and not for weeks. You need a serial console to install it, and you should be able to recover the router
without this page. There are only sources here: no images and no vendor files ([FIRMWARE.md](FIRMWARE.md)).

Report problems here, not to OpenWrt.

---

## What works

| | Archer AX73 v1 | Archer GX90 v1 |
|---|---|---|
| Cores, console, restart, watchdog | yes, 3 | yes, 4 |
| LAN | yes, 1 Gb/s | yes, 1 Gb/s, one socket tried |
| WAN | yes, 1 Gb/s | yes, 2.5 Gb/s: up to 2.1 Gb/s into the router and 2.3 Gb/s out of it |
| NAT with hardware flow offloading | 940 Mb/s both ways, a quarter of one core | 940 Mb/s both ways, a quarter of one core |
| Flash | yes, OpenWrt in the first bank | read only, OpenWrt starts from RAM |
| 5 GHz, BCM43684 | access point: 912 Mb/s to a client, 906 Mb/s from it (80 MHz) | access point, only channel 100 and up: 1480 Mb/s to a client, 1444 Mb/s from it (160 MHz), 1077 and 954 Mb/s at 80 MHz |
| 2.4 GHz, in the main chip | no | no |
| Second 5 GHz radio, in the BCM6755 | - | no |
| USB | the controllers start | yes: USB 3.0 at 303 MB/s, USB 2.0 at 36 MB/s |
| LEDs | yes | no |
| Buttons | yes | reset, Wi-Fi and WPS; the LED button not yet |
| Temperature | yes | yes |

**Flow offloading** is off by default, as everywhere in OpenWrt. Switch it on in LuCI under Network, Firewall, "Flow
offloading type: Hardware". It is for IPv4 TCP and UDP between the LAN sockets and the WAN socket, without VLAN or
PPPoE on the WAN. All other traffic goes through the software. The four LAN sockets of the GX90 share a link of 1 Gb/s
to the chip, so its 2.5G socket cannot give them more than that together.

The access points were tried with one client (an Archer AX6000) next to them, for about a minute each: the AX73 on
channel 36 at 80 MHz, the GX90 on channel 100. WPA3 and many clients were not tried on these routers, nor were 160 MHz
and radar detection on the AX73.

**Channels of the GX90:** a filter on the board keeps the lower channels out of this radio, they belong to the second
one, which has no driver yet. Channels 100 to 144 need radar detection. In Europe the radio listens for one minute before
it starts at 80 MHz on channel 100, and for ten minutes at 160 MHz, because of the weather radars.

**2.4 GHz:** the radio in the main chip needs the free driver `b67`, which is being written in
[b43-next](https://github.com/aleferri/b43-next). It already runs on the AX73, but only at a short range. It is not in
this tree.

## Building

You need what OpenWrt needs on a Linux host, and also `curl` and `unsquashfs` (squashfs-tools). One command does all of
it for one router, `ax73` or `gx90`:

```sh
git clone <this repository> openwrt && cd openwrt
tplink-bca/build.sh ax73
```

It gets the vendor files from the vendors' own servers and checks them ([FIRMWARE.md](FIRMWARE.md)): 120 MB for the AX73,
850 MB for the GX90. Then it gets the feeds, sets the configuration and builds. To change the configuration, run
`make menuconfig` and then the command again.

The images are in `bin/targets/bcmbca/cortexa7_hwfpe/`:

- `...-tplink_archer-ax73-v1-initramfs.elf`: all of OpenWrt in one file, starts from RAM and writes nothing
- `...-tplink_archer-ax73-v1-squashfs-sysupgrade.bin`: for the flash. There is none for the GX90 yet.

## Starting it from RAM

Do this first. It leaves the router as it is: without power it is back to what it had.

1. Connect a serial console at 3.3 V, 115200 baud, 8N1. The pads are on the board, so the case has to come off.
2. Give the PC the address 192.168.0.100/24, connect it to LAN socket 1, and serve the `.elf` with a TFTP server.
3. Switch the router on and press a key when CFE offers it, within a second. At the `CFE>` prompt:

   ```
   r 192.168.0.100:openwrt-bcmbca-cortexa7_hwfpe-tplink_archer-ax73-v1-initramfs.elf
   ```

OpenWrt then has the address 192.168.1.1, and the console a shell. Started this way the 5 GHz radio works with the
default calibration and a default MAC address: it reads its settings before OpenWrt can put those of your router in.
From the flash it gets them in time.

**In CFE use only `r` and `help`.** A wrong `w`, `f` or `e` overwrites the boot loader, and then only a programmer for
the flash chip helps.

## Installing it (AX73 only)

The flash has two banks with a complete system each, and the boot loader starts the newer one. OpenWrt uses the first
bank. The second one keeps TP-Link's firmware and is read-only in OpenWrt, like the boot loader and the data of your
router (MAC address, calibration). The boot loader falls back to it when the first bank is not complete.

1. Make sure that the second bank has TP-Link's firmware. Sysupgrade checks that and refuses otherwise.
2. Start OpenWrt from RAM, copy the `sysupgrade.bin` to `/tmp` and run `sysupgrade -n /tmp/...-sysupgrade.bin`.

From then on `sysupgrade` or LuCI does it.

**Back to TP-Link's firmware:** `mtd erase bootfs && reboot` in OpenWrt. The boot loader then starts the second bank.

## For ports to other routers

The kernel patches are for the chips, not for these two boards, so another router with one of them needs little more
than a device tree of its own. Known ones with the chip of the AX73: the Netgear RAX50v2, which has
[a port of its own](https://github.com/negrusti/RAX50v2), and TP-Link's VX220-G2u, a DSL router with a BCM63177 of the
same family (its DSL part has no driver). The board table in the
vendor's GPL code (`boardparms_63178.c`, `boardparms_47622.c`) tells how a board is wired.

- `target/linux/bcmbca/dts/bcm6750.dtsi`: what is missing for this chip in Linux
- `target/linux/bcmbca/dts/bcm47622-pcie-usb.dtsi`: PCIe and USB of the BCM47622 and BCM6755
- `target/linux/bcmbca/patches-6.18/786-*`, `791-*` to `796-*`: power domains, LEDs, switch, USB, PCIe, Ethernet

## Where the code comes from

- The target, the drivers of the BCM47622 and much else: Ho Jie Feng and the others in pull request #27323.
- The Ethernet driver of the BCM6750 with flow offloading: Wadim Mueller and the
  [RAX50v2 port](https://github.com/negrusti/RAX50v2). Added here: a transmit ring for each port of the switch.
- The driver of the BCM43684 (`brcmfmac`): 74 patches from the
  [port to the Archer AX6000 and AX11000](https://github.com/mlody1212/openwrt-archer-ax6000-11000), some by Peter
  Bjursten.
- Flow offloading on the BCM6755: written here for the driver of #27323. How the packet engine works was found out by
  the RAX50v2 port.
- The rest of the two boards: this repository.

Everything is under the licences of OpenWrt and Linux (GPL-2.0).
