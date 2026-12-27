# Vendor files

An image for the Archer AX73 v1 needs three files that are proprietary. They are not in this repository:

| File | What it is | From |
|---|---|---|
| `dl/tplink-archer-ax73-v1-cferam.000` | second stage of the boot loader. It has to be in the same partition as the kernel | TP-Link's firmware 1.3.6 (2024-04-07, EU) for the Archer AX73 v1 |
| `package/firmware/bcm43684-firmware/files/brcmfmac43684-pcie.bin` | firmware 17.10.188.75 of the 5 GHz radio | Netgear's firmware V1.2.14.114 for the RAXE500 |
| `.../files/brcmfmac43684-pcie.tplink,archer-ax73-v1.txt` | how the radio is wired on this board, and default calibration | TP-Link's firmware, as above |

`scripts/extract-firmware.py` takes them out of the two downloads, puts them into the tree and compares them with
`firmware.sha256`. A file with another checksum is not written: a wrong second stage would stop the boot loader.

The calibration of your own router comes from its flash (`tp_data`, which is only read), every time OpenWrt starts.

An image you build contains these files. No licence to pass them on is known, so please do not share images.
