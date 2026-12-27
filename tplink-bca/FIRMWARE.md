# Vendor files

The images need some files that are proprietary. They are not in this repository.

**Archer AX73 v1:**

| File | What it is | From |
|---|---|---|
| `dl/tplink-archer-ax73-v1-cferam.000` | second stage of the boot loader. It has to be in the same partition as the kernel | TP-Link's firmware 1.3.6 (2024-04-07, EU) for the Archer AX73 v1 |
| `package/firmware/bcm43684-firmware/files/brcmfmac43684-pcie.bin` | firmware 17.10.188.75 of the 5 GHz radio | Netgear's firmware V1.2.14.114 for the RAXE500 |
| `.../files/brcmfmac43684-pcie.tplink,archer-ax73-v1.txt` | how the radio is wired on this board, and default calibration | TP-Link's firmware, as above |

**Archer GX90 v1:**

| File | What it is | From |
|---|---|---|
| `package/firmware/bcm43684-firmware/files/brcmfmac43684-pcie.bin` | firmware of the second 5 GHz radio | Netgear's firmware, as above |
| `.../files/brcmfmac43684-pcie.tplink,archer-gx90-v1.txt` | how this radio is wired on this board, and default calibration | TP-Link's firmware 1.2.3 (2025-06-03) for the Archer GX90 v1 |
| `package/firmware/bcm5499x-firmware/files/bcm5499x-b0.bin` | firmware 2.3.3 of the 2.5G PHY, a BCM54991E | TP-Link's GPL code for the Archer BE900 v2 |

`scripts/extract-firmware.py` takes them out of the downloads, puts them into the tree and compares them with
`firmware.sha256`. A file with another checksum is not written: a wrong second stage would stop the boot loader.

```sh
# Archer AX73 v1
tplink-bca/scripts/extract-firmware.py --ax73 "Archer AX73_V1_240407.zip" \
	--raxe500 RAXE500-V1.2.14.114_2.0.67.zip

# Archer GX90 v1, the GPL code unpacked before
tplink-bca/scripts/extract-firmware.py --gx90 "gx90v1-up-ver1-2-3-P1[20250603-rel66228].zip" \
	--raxe500 RAXE500-V1.2.14.114_2.0.67.zip --be900v2-gpl GPL_Archer_BE900v2
```

The calibration of your own router comes from its flash (`tp_data`, which is only read), every time OpenWrt starts from
the flash. Started from RAM it has the default one.

An image you build contains these files. No licence to pass them on is known, so please do not share images.
