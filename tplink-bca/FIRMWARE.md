# Vendor files

The images need some files that are proprietary. They are not in this repository.

**Archer AX73 v1:**

| File | What it is | From |
|---|---|---|
| `dl/tplink-archer-ax73-v1-cferam.000` | second stage of the boot loader. It has to be in the same partition as the kernel | TP-Link's firmware 1.3.6 (2024-04-07, EU) for the Archer AX73 v1 |
| `package/firmware/bcm43684-firmware/files/brcmfmac43684-pcie.bin` | firmware 17.10.188.75 of the 5 GHz radio | Netgear's firmware V1.2.14.114 for the RAXE500 |
| `.../files/brcmfmac43684-pcie.tplink,archer-ax73-v1.txt` | how the radio is wired on this board, and default calibration | TP-Link's firmware, as above |
| `package/firmware/b67-firmware/files/*.fw` (13 files) | microcode of the 2.4 GHz radio, release 17.10.157 | ASUS's firmware 3.0.0.4.386_53244 for the RT-AX55 |
| `.../files/tplink,archer-ax73-v1-2g.txt` | how the 2.4 GHz radio is wired on this board, and default calibration | TP-Link's firmware, as above |

**Archer GX90 v1:**

| File | What it is | From |
|---|---|---|
| `package/firmware/bcm43684-firmware/files/brcmfmac43684-pcie.bin` | firmware of the second 5 GHz radio | Netgear's firmware, as above |
| `.../files/brcmfmac43684-pcie.tplink,archer-gx90-v1.txt` | how this radio is wired on this board, and default calibration | TP-Link's firmware 1.2.3 (2025-06-03) for the Archer GX90 v1 |
| `package/firmware/b67-firmware/files/*.fw` (13 files) | microcode of the two radios in the BCM6755 | ASUS's firmware, as above |
| `.../files/tplink,archer-gx90-v1-2g.txt`, `...-5g.txt` | how these two are wired on this board, and default calibration | TP-Link's firmware, as above |
| `package/firmware/bcm5499x-firmware/files/bcm5499x-b0.bin` | firmware 2.3.3 of the 2.5G PHY, a BCM54991E | TP-Link's GPL code for the Archer BE900 v2 |

The microcode has to be of this release: with the one from the AX73's own firmware the `b67` driver receives but cannot
send.

`build.sh` downloads these files when it needs them, and `scripts/extract-firmware.py` takes the vendor files out of them
and puts them into the tree:

- <https://static.tp-link.com/upload/firmware/2024/202407/20240702/Archer%20AX73_V1_240407.zip>
- <https://static.tp-link.com/upload/firmware/2025/202507/20250704/gx90v1-up-ver1-2-3-P1%5B20250603-rel66228%5D.zip>
- <https://www.downloads.netgear.com/files/GDC/RAXE500/RAXE500-V1.2.14.114_2.0.67.zip>
- <https://dlcdnets.asus.com/pub/ASUS/wireless/RT-AX55/FW_RT_AX55_300438653244.zip>
- <https://static.tp-link.com/upload/gpl-code/2024/202405/20240517/GPL_Archer_BE900v2.tar.gz>

Each vendor file is compared with `firmware.sha256`. One with another checksum is not written: a wrong second stage would
stop the boot loader. You can also run the tool by itself, `--help` tells how.

The calibration of your own router comes from its flash (`tp_data`, which is only read), every time OpenWrt starts from
the flash. Started from RAM it has the default one.

An image you build contains these files. No licence to pass them on is known, so please do not share images.
