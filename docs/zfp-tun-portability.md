# SK-D840N zfp-tun portability preflight

**Do not arm the ZWRT PPU hook on the current SK-D840N board image.** This
checkpoint adds only a host-side, read-only checker and tests. It does not
enable hardware direct-TUN, alter the PPU builder or kernel, or describe a
supported runtime binding.

## Provenance and source boundaries

Source comparison: SK-D840N `2701db8aa9c8e6ae9ff040648ddade40ef07bdc9`
and ZWRT `48b66292dcc1233da2aaecc906ce5a49f3f031dd`. ZWRT's firmware build
copies `package/firmware/zte/flies/zx279133-npu.bin` from its SR1010 firmware
directory to the kernel firmware's `mcode_intel.bin`; the documented PPU layout
is tied to CRC `0xef1d7647`. See [target Makefile](https://github.com/fxfall/ZWRT/blob/48b6629/target/linux/zte/Makefile),
[firmware path](https://github.com/fxfall/ZWRT/blob/48b6629/target/linux/zte/sr1010.mk)
and [slot replan patch](https://github.com/fxfall/ZWRT/blob/48b6629/target/linux/zte/patches-7.3/735-net-zx279133-ppu-slot-replan.patch#L1-L17).

The ZWRT Linux source and its in-tree patch stack use the Linux GPL-2.0
licensing framework; Prism's [separate package](https://github.com/fxfall/ZWRT/blob/48b6629/package/fxfall/luci-app-prism/Makefile#L1-L17)
declares MIT. Neither fact establishes a license for the opaque ZTE firmware or
for vendor-derived instruction words. Confirm per-file notices and
redistribution provenance before copying any code. This change imports no
foreign firmware, code, instructions, or ACL tables; it reports compatibility
facts from the sources. SK's existing local assembler consumes only the
existing immutable SK board baseline (CRC32 and SHA-256 both checked in
`npu-mcode/build_mcode.py`) and the default symbolic passes. The checker does
not copy or emit the baseline or its product.

## Reproduce the blocked result

```sh
python3 tools/check-sk-zfp-tun-port.py
# prints JSON with "can_arm": false; exits 2 on a known blocker
python3 tools/check-sk-zfp-tun-port.py --expect-blocked
python3 tests/test_sk_zfp_tun_port.py
```

The CI-style invocation succeeds only when all known blockers reproduce;
success is **not** an enable signal. Any missing proof remains unreviewed and
can never result in `can_arm=true`. On the reference build:

| Contract | ZWRT | SK-D840N generated defaults |
|---|---|---|
| Firmware layout | `0xef1d7647` SR1010 | board baseline `0xc839b946`, verified output `0x4bf7b70b` (4,382 main words) |
| Real patched hook | original branch at PC 8779, replay to PC 8780/8813 | IDLE at PC 8779; `L3379` relocates to 3009, port and CPU entry labels to 4130 and 4220 |
| PC 11800–11855 | ZFP TUN reservation in the ZWRT ledger | 56 IDLE slots in this file, **not** a reservation or proof of runtime availability |
| IDM descriptor word 3 | bit 31 L4 hash valid, bit 30 TUN_HINT, bit 29 L3_UNFRAG | bit 31 L4 hash; bit 30 L3 hash for ESP/GRE/ICMP/fragments |

The final ZWRT hook is the RX-hash branch at PC 8779, despite an older source
comment still mentioning PC 6635. The
[old/new hooks and descriptor contract](https://github.com/fxfall/ZWRT/blob/48b6629/target/linux/zte/patches-7.3/735-net-zx279133-ppu-slot-replan.patch#L3075-L3092)
and its positive compare-and-swap requirement mean unused SK slots do not
make that transplant valid. Moreover the SK producer in
`npu-mcode/passes/phase2.py` writes the existing L3 flag into the byte range
copied by `L3379`. The SK consumer in
`370-sk-npu-datapath-idm-fixes.patch` interprets it as `PKT_HASH_TYPE_L3`.
A renamed macro or a CRC exception would not fix either mismatch.

## Gates for a later native port

1. **Board identity and metadata ABI**: Explicit opt-in only. Match the board
   compatible and fingerprint of **its generated** firmware, with a distinct
   capability/ABI tag from the builder. Audit the byte lane and every producer
   and consumer before reserving a TUN hint. Preserve both existing RSS hash
   validity bits. Keep endpoint/status inactive whenever any gate is missing.
2. **Native symbolic path**: Use the SK assembler's existing label map and
   DSA/OMCI/PON paths rather than upstream absolute PCs. Prove supported unicast
   classification and unchanged packet/port trailer selection; verify
   live-register/RAW spacing, exceptional-path fallback, exact four-word
   instruction block ownership, and nonoverlap with the PPU OEM tail and any
   dynamic SK claims. Verify instruction/metadata equivalence using offline
   vectors. Then, and only under separate device authorization, verify
   read-back and teardown properties on a bench with rollback.
3. **Kernel/consumer policy**: The ZWRT fast path runs before the ordinary
   skb path. Never bind stock Honk's veth/netkit peers as if they were TUN, or
   let a TUN hint suppress Honk's namespace, DNS ownership, NFQUEUE, marks,
   fragment handling or fail-closed behavior. Prove per-flow policy (including
   forbidden paths) and lifecycle under overload, reload, rebind and removal,
   not just positive forwarding. Until then use present software interception
   and physically/policy-separated, explicitly allowed native HW forwarding.
