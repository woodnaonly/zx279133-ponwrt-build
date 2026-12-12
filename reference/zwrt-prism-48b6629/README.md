# ZWRT Prism donor snapshot (reference only)

Source: https://github.com/fxfall/ZWRT/tree/48b66292dcc1233da2aaecc906ce5a49f3f031dd .
These are the byte-for-byte donor objects with original notices. Firmware
builds do not apply, load, install, or execute anything in this directory.

- `286-net-tun-npu-direct-fastpath.patch`: L3 TUN XDP receive and checksum path.
- `406-net-zx279133-direct-multiport-wan.patch`: includes npu_tun control and
  IDM receive-to-TUN, plus unrelated donor board changes.
- `737-net-zx279133-v3-zfp-debrand-phy-pon-tnl-mesh.patch`: includes zfp-tun
  microcode integration and relies on the donor PPU memory layout.
- `prism-ctl.reference`: original user-space controller, non-executable
  reference for the donor policy and ABI.
- `COPYING`: original donor repository licensing terms and notices.

The snapshots are **not** an SK-D840N enablement. Its RX descriptor already
assigns metadata word 3 bit 30 to the L3 hash-valid contract, not the ZWRT
TUN hint; its PC 8779 entry also differs. Do not apply the donor PPU and IDM
changes as-is to this board. Honk's TCX/namespace/socket admission is
separate and does not consume a Prism Fake-IP TUN.
