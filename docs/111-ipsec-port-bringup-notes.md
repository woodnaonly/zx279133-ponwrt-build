# ZX279133 IPsec port: bring-up notes

> **Status update (7.3.6 release line)**: The 32-slot async Linux Crypto API
> hardware IPsec driver (`kernel-overlays-73/drivers/crypto/zx279133-ipsec.c` +
> `kernel-patches/7.3-local/550-sk-zx279133-ipsec-crypto.patch`, enabled via
> `CONFIG_CRYPTO_DEV_ZX279133_IPSEC=y` in `configs/sk-d840n-offload.config`)
> has been merged into the 7.3 (`7.3.6`) release line, supporting AES-CBC/CTR/
> GCM/authenc/HMAC with the verified hardware GCM mode code **`0x14`**. The
> opt-in RAM-only KAT build (`inputs.ipsec_kat=true`,
> `CONFIG_CRYPTO_DEV_ZX279133_IPSEC_KAT=y`) remains mutually exclusive with the
> production driver.
>
> **Historical note**: The 6.18 line (`build-sk-d840n.yml`,
> `diagnose-config.yml`, and the former `docs/112-the-6-18-line-is-retired-20261129.md`)
> has been removed; `reference/6.18/` was renamed to `reference/vendor-9132-sdt/`.
> The notes below preserve the original 2026-11-28/29 bring-up log.

Status: `ecb-aes-zx279133` works on the SK-D840N 7.3.4 live kernel through
the opt-in RAM module. AES-128/192/256, SPI 174 and the controlled reset
experiment were measured on hardware. The built-in path remains opt-in;
normal images keep the driver, device and DDR reservation disabled.

> **2026-11-29: the 6.18 line is retired.** It is no longer maintained, no
> longer built and no longer published; the 7.3 line is the only line this
> project maintains and releases. The "6.18 overlay" that the notes below
> refer to is no longer a build input: that generation is kept as a frozen
> reference at `reference/vendor-9132-sdt/zx279133-np.c`, which nothing compiles and
> nothing copies into a tree. The console that the notes below plan to port
> is already on the 7.3 line, carried by
> `kernel-patches/7.3-local/280-sk-9132-nppt-console.patch` (the retired 6.18
> workflow `build-sk-d840n.yml` has since been deleted).

## Source of the wiring

- The factory DT's `top_clk_gate2` uses parallel arrays. Aligning
  `clock-output-names` with `zx-clock,bit-shift` identifies `ipsec_wclk`
  as bit 17 (parent `cci_aclk`) and `ipsec_aclk` as bit 19 (parent
  `sys_aclk`). The bits are at TOPCRM offset `0x38`, not bits 10/11.
  `low_power_api_ipsec_clk_reset` independently reads and clears exactly
  those two bits. It also clears TOPCRM `0x60` bit 13 in a low-power
  routine; that by itself is not evidence for a safe cold-start reset
  sequence. `zx_ipsec_reset` in this binary is a no-op.
- The module platform driver object is `.data+0x230`; its probe is
  `.text+0x48c`. The stores in `.text+0x518`, `+0x548` and `+0x554` and
  their destination object symbols identify the base addresses below.
- The stock DT phandle identifies `0x90000000..0x901fffff` as a separate
  2 MiB IPsec area. It lies inside SK-D840N DRAM and does not overlap any
  reservation in the SK-D840N DTS. The NPPT `se-hash` phandle still names
  the original `0x9e100000..0x9f0fffff` region. The new reservation is
  disabled along with the device, so it does not reserve RAM in the
  normal image. Use neither region for IPsec DMA until the design is
  checked on hardware.
- The new patches belong to `kernel-patches/7.3-local/`: the build lock
  deliberately keeps `kernel-patches/7.3/` byte-for-byte upstream.

| Vendor symbol | Meaning |
| --- | --- |
| `ipsec_bttl_base` | Resource 0, `0x12000000` |
| `ipsec_base` | Resource 0 + `0x400000`, `0x12400000` |
| `trng_base` | Resource 1, `0x13000000`; not a second descriptor queue |
| `g_ipsec_irq` | Ten entries; `register_ipsec_int` requests indices `0..9` and passes the index to the common handler at `.text+0x130818` |

The stock DT has **11** entries, SPI 174..184 (`0xae..0xb8`). The probe
calls `of_irq_get(node, i)` for `i = 0..9` in order (`.text+0x588`), with
no remapping. The table below describes the factory handler's software
dispatch, not confirmed wiring on the board. The diagnostic does not
request any IRQs.

| DT index / SPI | Observed vendor handler at `.text+0x130818` |
| --- | --- |
| 0..3 / 174..177 | Read QC `0x180 + 4*i`, clear `0xf << (6*i)` in QC `0x10`; schedule completion work for queues 0 and 1 only |
| 4..7 / 178..181 | Read RAM status at QC `0x154 + 12*(i-4)` and then read `0x14c + 12*(i-4)` |
| 8 / 182 | Read FIFO status at QC `0x148` and then read QC `0x140` |
| 9 / 183 | Read BTLL `0x20` and dispatch QI, JS and the two EUCs |
| 10 / 184 | Not requested by this binary |

`crypt_irqcb` confirms the per-queue stride is 4 bytes for the encrypt
and decrypt count, completion FIFO and completion credit registers.
The factory IRQ names are not reliable by themselves: cross-check the
index, register access and observed IRQ on hardware. The KAT masks all
three QC enables (`0x08`, `0x0c`, `0x10`); this is not a claim that
separate BTLL error outputs are disabled.

### Watchdog recovery candidate

The handler for BTLL global error bits 2 and 3 calls `.text+0x12e768`
with EUC 1 and 2. It reads EUC status and enable at BTLL
`0x3020/0x3024` or `0x4020/0x4024`. When status bit 0 reports watchdog
overflow, it writes `1` to the corresponding `0x3010/0x4010` register
and polls it until zero with no deadline. It then writes back the status
and enable. This is an EUC-local recovery candidate, **not** proof that
pending AXI transactions, QC FIFOs or the other EUC have stopped. Do not
issue that sequence or reclaim a timed-out descriptor on the basis of
the watchdog reset alone. On KAT failure the diagnostic only reads the
BTLL global and two EUC status registers to preserve the initial evidence.

## Initialization trace

`np_init_module` calls `ipsec_init`, which calls `zx_ipsec_init_for_rest`,
then `register_ipsec_int`, then `zxic_crypt_async_init`. `se_init` is not
part of that chain: it initializes the NPPT parser, SMMU, hash tables and
statistics.

The calls below are in order within `zx_ipsec_init_for_rest`. These are
observed writes, not a recommended bring-up script. Register field names
are deliberately omitted where only the numeric operation is known.

| Function | Observed operation |
| --- | --- |
| `ipsec_pd_khb_ddr_init` | Populates software queue/context pointers from `ipsec_ddr_phy_start` with direct-map arithmetic |
| `zx_ipsec_top_init` | BTLL `+0x18 = 0x7e9b`; BTLL `+0x04` OR `0x08010000`, then read back |
| `zx_ipsec_int_init` | Engine `+0x100028/+0x10002c = 0x80`, `+0x100030/+0x100034 = 0x2710`, `+0x100008 = 0xf`, `+0x10000c = 0xffff`, `+0x100010 = 0x003cf3cf` |
| `zx_ipsec_qi_init` | BTLL `+0x1080..+0x109c = 0x44444444` at 4-byte intervals, then `+0x1040 = 0xf` |
| `zx_ipsec_wd_init` | Enables two watchdogs with count `0x3fffff`; sets BTLL `+0x3024/+0x4024 = 1` |
| `zx_ipsec_set_cpu_num` | Selects one of several queue configurations and RAM gaps from a module variable |
| `ipsec_addr_constra` | Programs four windows relative to the IPsec DDR base, spaced by `0x20000` and encoded at `>> 16` granularity |

To reproduce the static trace from the workspace root:

```powershell
python tools/ponelf.py pon/vendor-modules/np_133.ko xref '^(ipsec_init|zx_ipsec_init_for_rest|se_init)$'
llvm-objdump -dr -j .text --start-address=0x48c --stop-address=0x6a8 pon/vendor-modules/np_133.ko
llvm-objdump -dr --disassemble-symbols=low_power_api_ipsec_clk_reset,zx_ipsec_top_init,zx_ipsec_int_init,zx_ipsec_qi_init,zx_ipsec_wd_init,zx_ipsec_set_cpu_num,ipsec_addr_constra,register_ipsec_int pon/vendor-modules/np_133.ko
```

## Before enabling the device

`tools/trace-ipsec-kat.py` runs the pinned factory module's two synchronous
paths in Unicorn. Its completion is fabricated on the FIFO write: it
checks what the CPU emits, not what the accelerator does. From the
`ci-build-repo` directory, with Unicorn 2.1.4 available:

```powershell
python tools/trace-ipsec-kat.py ..\pon\vendor-modules\np_133.ko
```

| Operation | Encrypt queue 0 | Decrypt queue 0 |
| --- | --- | --- |
| Completion count | `0xe0` | `0xf0` |
| Request credit | `0x80` | `0x90` |
| Submission FIFO | `0x80000` | `0x80010` |
| Completion FIFO | `0x80020` | `0x80030` |
| Completion credit | `0xa0` | `0xb0` |

These offsets are relative to QC at `0x12500000`. The fixed recipe is
AES-128 ECB (`0x13`), with PD/KHB at DDR offsets `0`/`0x40`, key/dynamic
context at `0x80000`/`0x120000`, and source/destination bounce buffers at
`0x1f0000`/`0x1f0040`. It encodes the observed physical addresses directly
for the dedicated board reservation; the SoC's DMA translation and
completion-to-output ordering still require measurement. The on-board
KAT still submits only the two AES-128 ECB requests.

`trace-ipsec-kat.py --matrix` also exercises factory preparation for AES
ECB (`0x13`), CBC (`0x12`), and CTR (`0x11`), with 16/24/32-byte keys, two
sample lengths per mode (including 31 bytes for CTR), each direction,
and synchronous plus asynchronous queue 0/1 paths. This starts at the
factory packing functions, not its Linux scatterlist wrappers. For
these samples the KHB contains the byte key length at `+0x05` and the
actual payload length at both `+0x10` and `+0x16` (big endian); CBC and
CTR copy their 16-byte IV to the start of the dynamic context. Async
submission reads the input count at QC `0xc0`/`0xd0` (encrypt/decrypt),
then writes request credit and the FIFO. The queue stride is 4 bytes.
The factory async path checks for capacity, it does not wait for the
completion. The matrix stops at submission. To run the actual ARM64
factory IRQ handler against synthetic completion FIFO values:

```powershell
python tools/trace-ipsec-kat.py ..\pon\vendor-modules\np_133.ko --matrix
python tools/trace-ipsec-kat.py ..\pon\vendor-modules\np_133.ko --irq
```

The 16 IRQ cases cover two directions, two queues, and four scenarios.
The valid first-packet completions read the TX FIFO at `0x12580020/24`
or RX FIFO at `0x12580030/34`, enqueue CPU work at `.text+0x13ca68`
with the derived APD index, then write one credit to `0x125000a0/a4`
or `0x125000b0/b4`. Empty queues enqueue no work; the sampled
`0xffffffff` invalid token and simulated work allocation failure return
`-1` without work or credit. The FIFO and allocation are mocked. This
does not execute the work item or prove hardware authentication.

With the factory's two-queue setting, the first asynchronous queue 1
slot is PD `DDR+0x40000`, KHB `DDR+0x40040`, key `DDR+0x140000`, dynamic
context `DDR+0x1e0000`. `ipsec_get_next_{phy_,}apd` uses strides of 128,
320 and 64 bytes for the PD/KHB pair, key and dynamic context,
respectively; `zx_ipsec_get_depth` returns a hardware queue depth of
1024 with this setting. These are layout observations, not ownership or
recovery rules for an in-flight descriptor.

Clang's ARM64 syntax check passed against the prepared Linux 7.3.4 tree.
All 57 patches applied to pinned vanilla, and the compiled SK-D840N DTB
contains exactly the stock IRQ cells and a disabled IPsec node.

After running `kcheck` with the KAT file, compile the real ARM64 routine
and exercise its queue logic with a synthetic MMIO device:

```powershell
python tools/check-ipsec-kat.py --tree $KernelTree --gen $KcheckHeaders ..\pon\vendor-modules\np_133.ko
```

The compiled Linux encoder matched all 108 factory PD/KHB pairs, and
the trace checks the raw key and initial IV placement for each sample.
The fixed ECB diagnostic also matched its factory contexts. In each
direction the model tested normal completion, a pending input on queue 1,
stale completion, timeout, invalid count, wrong returned address and wrong
output, including whether the driver reads the completion FIFO and
returns a credit. The model supplies a known output or fault; it does not
verify that the hardware encrypts, transfers DMA or delivers interrupts.
Before initializing queues and before each descriptor write, the KAT
rejects nonzero QC input/output counts for both queues and directions.
Zero counters are a preflight check, not proof that AXI DMA is idle.

### Controlled RAM-only test

1. Manually dispatch the 7.3 workflow on the source ref with
   `mode=initramfs`, `ipsec_kat=true`, `publish_release=false`. This mode
   cannot publish or build a flash job. Its separate Actions artifact,
   `sk-d840n-73-ipsec-kat-ram-only`, contains the gated FIT, its SHA256,
   and `boot-manifest.json` with the full-transfer CRC32 and the four
   recomputed U-Boot subimage hashes. The generated build enables the diagnostic and its no-map
   reservation, forces `rdinit=/bin/sh` and `zx279133_ipsec_kat.enable=1`,
   turns off kexec, suspend and hibernation, and disables SPI NAND in the DT.
2. Verify the FIT checksum. Start from a physical cold power-on and boot
   the FIT from RAM through the U-Boot console at `0x89000000`. The
   artifact gate checks this transfer range and the decompressed kernel
   range against the IPsec reservation. Follow `docs/UBOOT-COMPAT.md`
   for non-executing `bootm start` and transfer verification, using the
   expected values from `boot-manifest.json`; send one
   command at a time and do not save the environment or write flash.
   Capture the full serial log, including `reserved mem`, `cold-boot KAT`
   and the KAT result. Do not use kexec to enter the diagnostic.
3. A pass requires matching outputs for hardware AES-128 encrypt and
   decrypt. A timeout, stale completion or wrong slot stops submission;
   do not retry on the live system. Both clocks remain enabled and the
   reserved DDR stays `no-map`, even after a successful diagnostic. Use a
   physical power cycle before running any other kernel.
4. Before registering the provider, verify interrupt routing and errors,
   and prove a method to quiesce pending DMA before reusing slots on
   timeout, reset or removal. Then cover other key lengths, modes, Crypto
   API selftests and `/proc/crypto`. The TRNG is not part of this test.

### First board run: 2026-11-28

After physical OFF/ON, the board verified the FIT kernel and DTB hashes in
both staged and full boot, as well as the RAM transfer CRC32 `802808e1`.
Linux 7.3.4 reached the diagnostic probe. It printed `BTLL[4]=0x0 QC[0]=0x0`
before initialization, then timed out on the encrypt completion with all
three reported BTLL error status values zero. It quarantined the IPsec DDR
and did not submit the decrypt request. This is not evidence that DMA was
idle or that either clock, reset or DMA address path was correct.

The serial-only kernel also passed the unrecognized bare `pd_ignore_unused`
token as an argument to `/bin/sh`, causing PID 1 to exit and panic. Use the
assignment form so kernels lacking generic power-domain support pass it as
an environment variable instead. This does not fix the hardware timeout.

### Second image and U-Boot observations: 2026-11-28

The next U-Boot session read `0x33fbf77f` at TOPCRM `0x10e10038` and
`0x00002fff` at `0x10e10060`. Both identified IPsec gate bits were set.
The latter address is the stock DT's `zte,zx296718-reset` controller;
Linux `reset-simple` models it as active-low, so bit 13 read back
deasserted. This measures the U-Boot state only, not the registers after
Linux's clock and power setup. It does not justify writing the reset bit.

The second RAM FIT (transfer CRC32 `e275c7d7`) passed staged image hash
verification. Its driver checks the already-read BTLL `0x04` bits before
configuring the queues, reports QC mode and the first address window, and
reports input and output counts on a timeout. An unlatching BTLL value
stops the diagnostic before any descriptor is submitted. A matching
readback proves only that the checked registers retained their values;
it does not prove that DMA, key fetch or AES execution took place.

The operator confirmed that this U-Boot session followed physical OFF/ON.
The full boot also verified both subimages. Linux again read zero from
BTLL `0x04` and QC `0x00`. After the BTLL control write, its readback
was still zero; the driver returned `-EIO` from initialization without
programming queue mode or writing a submission doorbell. The three
BTLL error reads were zero. This shifts the immediate investigation to
MMIO access, clock, reset or bus state before descriptor DMA. The shell
init command ran without the bare argument that caused the first panic.

### Third board run: 2026-11-28

The operator performed another physical OFF/ON. U-Boot read gate2
`0x33fbf77f`, bus divider `0x11` and reset `0x2fff`. After verified RAM
boot (transfer CRC32 `d5512a3c`), Linux read the same values before and
after obtaining both clock enables. The clock framework reported wclk
500 MHz and aclk 250 MHz; these are calculated rates, not physical clock
measurements. BTLL `0x04` and QC `0x00` still read zero. The BTLL control
write was again read back as zero, so the diagnostic stopped before
queue programming or any DMA submission. All three error reads were
zero. Linux removing the two gate enables is not consistent with these
observations. Look for independent evidence of address decoding or an
additional access prerequisite before changing reset or repeating the KAT.

### R4: reference initialization and offline gate

The original SG350H 7.3.4 FIT (SHA256
`c6e5010d4b59dbb28d94b6ead8c44d94024c912d761b93fd5186b2d1855fc046`) has
the IPsec implementation built into its gzip-compressed ARM64 Image.
Its separate initrd reaches the newc trailer and has no IPsec hardware
module. The enabled node and Crypto API registration strings do not show
whether the SG350H hardware ever passed its KAT.

Offsets below are file offsets in that decompressed Image:

| Offset | Reference behavior used for R4 |
| --- | --- |
| `0x7edb80..0x7edc14` | Gets/enables the four named clocks, then obtains the named IPsec reset. |
| `0x7e6340..0x7e6358` and `0x7e5d84..0x7e5d94` | Asserts the reset for 1,000-1,500 us, then deasserts it and waits 300-400 us. |
| `0x7edab0..0x7edabc` and `0x7e5d98..0x7e5dbc` | Separates SEC (+0x400000) from QC (+0x500000); writes 0x05000000 at SEC +0x450 and reads it back. |
| `0x7e5dcc..0x7e5e34` | Writes BTLL +0x18, then sets the BTLL +0x04 control bits. |

The factory DT corroborates TOPCRM gate2 bits 28/29 and SEC WCLK mux
bits 13:12 at TOPCRM +0x08 (25/125/172/200 MHz). R4 reads the bootloader's
selector and does not reparent or retune the clock. The reset is owned by
the existing active-low reset controller; the diagnostic samples both
states of bit 13 before proceeding. Masking and programming QC only begins
after the BTLL control bits read back. The diagnostic logs pre-submission
failures separately from failures after a doorbell.

R4 retains the factory-derived descriptor layout used by R3. The SG350H
driver programs a different QC window size, so do not mix its queue
configuration with the existing factory descriptor layout without tracing
the two together. Its cold-start reset sequence is not evidence that a
timed-out DMA transfer is safe to abandon or retry.

R4 passed the ARM64 GCC and DTB builds, 42 FIT/parser checks, the
synthetic BTLL/queue checks and 108 factory descriptor comparisons. The
gated RAM-only FIT has transfer CRC32 `08adc5e4` and SHA256
`a01fc02847be7006be5297c308c49d3535c5718b4a66df9bee2cccf3cf37b3a5`.
It has not booted on SK-D840N. Collect mux/rates, both reset values,
SEC/BTLL readback, QC configuration and, only if initialization passes,
AES outcomes in one board window. Do not repeat an unchanged image to
collect the same evidence. No provider, interrupt delivery or DMA
recovery acceptance is implied by the offline results.

### Live pre-DMA measurements and R5

The factory module confirms the auxiliary write independently of the
SG350H binary: `ipsec_init` writes 0x05000000 at `ipsec_base+0x450`
unconditionally at .text+0x130e50. The separate conditional write in
`zx_ipsec_init_for_rest` depends on `reset_flag`; it is not the cold
entry point.

A temporary module in the flashed kernel's /tmp measured mux 0x3711
(SEC selector 3, 200 MHz nominal), gate2 0x33fbf77f and reset 0x2fff.
BTLL +0x04/+0x18 and SEC +0x450 initially read zero, but QC +0x04 read
0x1f000000; all input/output counts were zero. The live init-only check
obtained the existing reset controller's line 13 exclusively through
the reset framework. Assertion/deassertion status was 1/0. The SEC
write read back as 0x5 and BTLL +0x04 **latched 0x08010000**. A second
reset cleared both values. The module unloaded and uptime remained
continuous. This established the BTLL initialization path without a
power cycle, but it did not submit DMA.

The first live QC-only build allocated a 2 MiB coherent arena at
0x9a300000, then faulted before touching QC: it derived SEC by adding
a physical offset to the separately mapped BTLL virtual address.
Linux panicked and its automatic restart and the serial reset signal
did not bring back U-Boot. **No descriptor was submitted.** R5 passes
SEC as a separate mapping and sizes the BTLL/QC mappings for the
highest offsets used by the selected mode. The model keeps SEC at an
unrelated virtual address and covers relocated coherent descriptors
and both doorbells, in addition to the fixed-reservation path.

The rebuilt module defaults to read-only. The opt-in `init_check=1
queue_check=1` path validates mode and all address windows without a
doorbell and verifies the reset state before returning the arena.
R5 passed this pre-DMA test. With `aes_check=1` its encryption matched,
but decryption returned `6be7331965d2ee7712ea43cf0108dfb6` after a valid
completion. The lower-level factory descriptor trace had bypassed
`ciper_set_key`, which builds the decryption seed. Treating the original
AES-128 key as round key 10 reproduces that exact erroneous plaintext
with software AES. Supplying the actual round key
`13111d7fe3944a17f307a78b4d2b30c5` fixed R6. R5's two completions were
drained; a separate reset-only run verified all counts zero and reset
the engine, retaining R5's original DMA allocation. R6 passed both
directions with a fresh arena, without rebooting.

### R7-R9 live acceptance

- R7 required a real queue-0 interrupt for each completion. GIC SPI 174
  reported QC status `0x2` for encrypt and `0x1` for decrypt; the
  corresponding output count was one each time. Polling cannot pass
  this check by itself.
- R8 injected cancellation immediately after the doorbell, before the
  completion was drained. The sampled input/output counts were `0/0`,
  so this does not establish the exact AXI in-flight state at reset.
  After the pulse the queues were empty and the entire DMA arena's CRC
  stayed unchanged over 50 ms. The arena at `0x9a500000` stayed pinned.
  A separate R7 run at `0x9a700000` passed the IRQ KAT again. This is not
  proof of safe reclamation after every timeout; the provider still
  stops on ambiguous completion and retains the arena.
- R9 registered `ecb-aes-zx279133` as an asynchronous `ecb(aes)` skcipher
  on Linux 7.3.4. The independent smoke module selected it by exact
  driver name and compared 96-byte fragmented encrypt and in-place
  decrypt with software AES for 128-, 192- and 256-bit keys. All passed.
  The hardware IRQ count increased from 6 to 18 during those requests.
  No reboots or flash writes were needed for R6 through R9.

The built-in path requires both `zx279133_ipsec_kat.enable=1` and
`zx279133_ipsec_kat.provider=1`, the enabled diagnostic DT, and an IRQ
KAT before provider registration. Build and gate it using `--provider`
on both `prepare` and `gate` in `tools/sk-ipsec-kat-image.py`. The final
shared-header R10 module repeated all three independent comparisons;
the interrupt count increased from 20 to 32. The live kernel did not
enable `CONFIG_CRYPTO_SELFTESTS`, so its `/proc/crypto` `selftest: passed`
field is not additional test evidence. R10 remains loaded from `/tmp`.

The built-in RAM-only FIT compiled and passed the gate, with CRC32
`2192fdca` and SHA256
`f9ae388f94ac4f7eac2fca856a9950240d43871f4b0e731f5f57b080eced8599`.
It has not been cold-booted on the board. Other modes
such as CBC, CTR, GCM, and actual ESP traffic are not implemented or
claimed as accelerated. ECB support alone does not offload IPsec ESP.

## Vendor ESP forwarding path

The factory 4.19 modules expose an ESP fast path, but not a Linux
`xfrmdev_ops` implementation that can be enabled on 7.3.4:

| Evidence | What it establishes |
| --- | --- |
| `ffe.ko`: `ipsec_parse`, `ipsec_down_process_cpu0` | Receive paths call `xfrm4_rcv`. The alternative path can enqueue to CPU1. |
| `ffe.ko`: `CMD_IPSEC_PROCESS`, `ipsec_up_exec_cmd` | The transmit path uses Linux XFRM state, expiration, and replay overflow handling. There is also an optional CPU1 handoff. |
| `switch.ko`: `ipsecUpAddL2Reg` | Registers `driver_ipsec_up_send` and L2 entry add/delete callbacks with the FFE. |
| `np_133.ko`: `driver_ipsec_up_send`, `np_ipsec_l2_head_add` | The send hook targets the NPPT IDM TX path. The L2 hook programs output-info and MAC/VLAN tables, not a demonstrated SA or key table. |
| `np_133.ko`: `ipsec_up_out_info_table_set`, `ipsec_up_mac_vlan_table_set` | Call `se_eram_table_set` with SDT IDs `0x7b` and `0x7c`, respectively. Both IDs are present in the ported SK-D840N SDT inventory in `200-sk-9132-vendor-sdt-table-set.patch`. |

Reproduce the call-chain evidence from the bench root:

```text
python tools/ponelf.py pon/vendor-modules/ffe.ko xref '^(ipsec_parse|ipsec_down_process_cpu0|CMD_IPSEC_PROCESS|ipsec_up_exec_cmd)$'
python tools/ponelf.py pon/vendor-modules/switch.ko xref '^(ipsecUpAddL2Reg|driver_ipsec_l2_head_add)$'
python tools/ponelf.py pon/vendor-modules/np_133.ko xref '^(driver_ipsec_up_send|np_ipsec_l2_head_add|ipsec_up_out_info_table_set|ipsec_up_mac_vlan_table_set)$'
llvm-objdump -dr --disassemble-symbols=ipsec_up_out_info_table_set,ipsec_up_mac_vlan_table_set pon/vendor-modules/np_133.ko
```

### Factory IPv4 ESP packet processing

The ELF recovered from the gzip payload at `0x2d4` in
`staging/kernel_stock.bin` identifies the factory kernel as `4.19.136+`.
These addresses refer to that ELF, not Linux 7.3.4:

| Evidence | What it establishes |
| --- | --- |
| `esp_type` at `0xffffff80087bf768` | Offsets `0x28` and `0x30` point to `esp_input` and `esp_output`. This resolves the `[state + 0x2c0] -> [type + 0x30]` call in `ffe.ko:CMD_IPSEC_PROCESS`. |
| `esp_output_tail`, `0xffffff800866a4c0`, `0xffffff800866a550` | Sets `esp_output_done` as the ordinary asynchronous completion and dispatches the transmit crypto request through the AEAD transform. |
| `esp_output_done`, `0xffffff800866a710` to `0xffffff800866a74c` | Loads the `ipsec_up_send` hook at `0xffffff8008b13a18`, updates the IPv4 length and checksum, then calls the NPPT send hook. This is downstream of AEAD, not the encrypt operation. |
| `xfrm_input`, `0xffffff8008683948` to `0xffffff8008683aa4` | The normal receive branch performs replay and expiration checks around the ESP input call through `[state + 0x2c0] -> [type + 0x28]`, with replay advancement after successful input. |
| `esp_input`, `0xffffff800866b488`; `esp_input_done`, `0xffffff800866aa5c` | Dispatches receive AEAD through the transform and returns asynchronous completion to `xfrm_input_resume`. |
| `esp_init_aead`, `0xffffff800866aae8` to `0xffffff800866ab30` | Allocates the Crypto API transform and sets the key and authentication size. Static inspection does not identify the provider selected at runtime. |

This path uses NPPT for forwarding, with ESP processing in XFRM and its
Crypto API provider. It does not establish an NPU ESP cipher, inbound
SPI lookup, or an NPU interface for programming SAs and replay state.
The independent `ecb(aes)` provider only proves its own DMA and IRQ
completion and does not service the ESP AEAD operation above.

The published `mcode_133.named.s` at `cnjn/zx279133_npu@65436a3383e5`
is a different build. Using `build/npu-re/npdis.py` and `npasm.py` from
that revision, the SK-D840N blob shipped in `overlays-73` disassembles
and reassembles to the same SHA-256:
`251acd2858aa1486dac66386842285a3e4aef55a5335891da5d595b937084db0`.
Use these PCs for this board:

| PC | SK-D840N PPU operation |
| --- | --- |
| 4443, 4449 | Uses counter ID `0x1ab` and performs the statistics lookup. The ID is labelled `ipsec process pkt cnt` in the published variant. |
| 4459, 4460, 4528 | Looks up SDT `0x7b` using the index from `h3+8`, then copies the result's output port to packet metadata. |
| 4509, 4518 | Looks up SDT `0x7c` by the same index and copies the result to packet header memory (`h1`), matching `ipsec_up_mac_vlan_table_set`. |
| 4537, 604-633 | Leaves the IPsec-specific branch for the shared egress path. |

Neither lookup handles an SA or keys. The counter demonstrates that a
packet reached that branch; it is not evidence of ESP crypto.

The receive-side classifier is not evidence of a crypto submission
either. At PC 185, SDT 57 is queried with six bytes from `h1+0`, the
Ethernet header. The same table is used at PC 3815 with six bytes from
`h2+0`. SDT 58 at PC 3800 uses a 14-bit value assembled from metadata
registers, not an ESP SPI. That branch writes metadata and reaches
`send` at PC 3849 without a visible crypto request. These observations
describe this branch, not every possible hardware block on the SoC.

Two further checks did not identify a separate packet-offload path:

- The other factory bank (`backups/mtd6_kernel1.bin`, Linux `4.19.136+`
  build `#4`, April 24, 2024) is a distinct kernel build. It still
  calls `ipsec_up_send` from `esp_output_done` (`0xffffff800866a364`),
  calls the ESP input callback from `xfrm_input` (`0xffffff8008683600`),
  and returns from `esp_input_done` to `xfrm_input_resume`
  (`0xffffff800866a678`).
- `np_133.ko:register_ipsec_decrypted_miss_rx_handle` stores its argument
  to `ipsec_decrypted_miss_rx` (`.bss+0x6fe0`). `idm_rx_test` dispatches
  an skb to that callback for a matching RX descriptor (`0x150d0` to
  `0x1511c`); it does not perform decryption or authenticate the skb.
  No direct import of this registration function, the callback variable,
  or `idm_ipsec_dn_send` was found in the 38 modules under the available
  factory `lib/modules/4.19.136+`. The callback name is not proof of a
  configured hardware decrypt path, and a dynamic registrant has not
  been ruled out.

On the live 7.3.4 image, `ethtool -k` reported `esp-hw-offload: off [fixed]`
on `eth0`, `lan-cpu0`, `lan1`, and `br-lan`. The image has the independent
`ecb-aes-zx279133` provider, but not `CONFIG_XFRM_USER`, `CONFIG_INET_ESP`,
or `CONFIG_INET6_ESP`. No firmware was written for this check.

### Who consumes the crypto completion

In the factory `idm_ipsec_dn_send` variant at `.text+0x11388..0x114f8`,
the CPU builds 32 bytes of ring metadata with the skb length and port
fields, then tracks the skb buffer address and sets the data offset.
After recording the skb in the software ring (`.text+0x115e0`), it
rings `nppt_base+0x2800a4` (`.text+0x11634`). One `driver_ipsec_up_send`
branch likewise rings NPPT at `nppt_base+0x2800a8` (`.text+0xfee8`).
In contrast, the crypto
submission trace enqueues an APD address to `0x12580000/10` (queue 0),
with a KHB pointer at APD `+0x24` and source, destination and context
addresses in that KHB. These are separate descriptor formats and
doorbells. The traced IDM variant neither builds that KHB nor transfers
its skb to the crypto queue. This does not rule out another hardware
producer of crypto requests.

`np_133.ko:zxic_alloc_pd` (`.text+0x13c91c`) allocates the CPU request ID
in the Linux IDR. The IRQ worker (`.text+0x13ca68`) resolves the derived
APD index through `idr_find` (`.text+0x13c264`), then dispatches the
algorithm's direction-specific dequeue method (`.text+0x13cadc`).
The type-2 branch calls the saved request's completion callback with the
dequeue result (`.text+0x13cb60..0x13cb7c`). That type is read from the
algorithm entries at `.data+0x2c5a0` and `.data+0x2c648` and copied into
the CPU wrapper by `init_async_pd`. For the demonstrated factory path,
the FIFO notifies CPU-owned work; it is not an NPU-side authenticated
forwarding decision.

In the synchronous decrypt path, `.text+0x1319a0..0x1319e8` reads a
big-endian halfword at descriptor `+0x1e` for a set of mode values and
logs it as `qc_pd->error_code`. That is a CPU observation point, not a
verified GCM tag-failure encoding or an NPU-visible completion flag.

`zxic_algs_init` (`.text+0x1388a8..0x1388b8`) calls
`crypto_register_aeads` with `.data+0x2ae80` and count 2. The two
registered names are `ccm(aes)` (`.data+0x2af38`) and
`authenc(hmac(md5),cbc(aes))` (`.data+0x2b1b8`). GCM strings elsewhere
in the binary do not establish registration of `rfc4106(gcm(aes))`.
This does not rule out undocumented engine modes, or software GCM
using a lower-level Crypto API provider.

### PPU code inventory and remaining gates

With the pinned `build/npu-re` directory on `PYTHONPATH`, run from the
`ci-build-repo` directory:

```powershell
python tools/audit-sk-esp-ppu.py overlays-73/target/linux/zte/zx279133/firmware/zte/zx279133/mcode_intel.bin
```

The 12,288-word RAM has 5,166 main words plus two alignment words, and
80 high words physically loaded at PC 12208..12287. In the factory
loader (`.text+0xf1748..0xf17e0`), 12205 is the loop's initial value,
but it only writes on the fourth word of each block. This agrees with
the 7.3 loader and explains the difference from the disassembler's
high-section labels. The stock upload does not write PCs 5168..12207;
that is a capacity bound, not proof of usable execution or table space.

The decoder classifies all main words and 15 high words. The 65 raw
high words are reported verbatim; their semantics are not inferred.
The 229 decoded lookups are 97 index, 112 statistic and 20 hash reads;
none is decoded as a shared-state lock or table-update operation.
Decoded `ld`, `st` and `cp` target packet windows, not an arbitrary
bus address, and the stock `send` encoding has no queue operand. This
does not prove all hardware routes absent: egress uses metadata and
undecoded high words or untested lookup operations can have effects
not captured here. The inventory is not a control-flow or ISA emulator.

The custom PPU route now has a separate, host-only GHASH prototype.
With the same pinned decoder on `PYTHONPATH` and Python `cryptography`:

```powershell
python tools/check-sk-ppu-ghash.py
```

The tool encodes 57 words, round-trips each through the assembler, and
runs the decoded register/loop subset. The zero-key GCM known answers
and ten independent AES-GCM comparisons with RFC 4106 nonce/AAD layout
pass. The modeled tags change when the sequence number or ciphertext is
changed. One 16-byte multiply costs 6,280 modeled instructions including
inserted NOPs; 1,472 bytes plus ESP AAD and the GCM length block need 94
multiplies (590,320 modeled instructions), before AES or packet I/O.
This is a baseline, not a useful-speed design or a measured cycle count.
AES runs on the host in this test. The model assumes the decoder's
instruction semantics and uses an out-of-program loop exit as a test
sentinel. It is not directly loadable and tests neither full-payload
access, ESP framing, key isolation nor replay-state updates.

### Follow-up: payload and replay candidates

The pinned public `NPU_MCODE.md` experiments 55-58, 96/97/99 and 147
provide independent evidence of a 128-byte packet window, global locks,
mutable statistics entries and a separate 16-byte DPI read response.
They do not establish DPI's full offset encoding, a write-back path,
or SK-D840N access from DPI to the crypto queue.

The factory module gives two concrete trace points. The call at
`.text+0x2b178` selects `smct_reg_table` index 36. The 28-byte entry at
`.data+0x2208` encodes word offset `0x302c`, mask `0xf`, shift 12;
the register helpers dispatch bank 2 to NPPT, making this the field at
NPPT byte offset `0xc0b0`. This is the DPI FIFO almost-full threshold,
not a submission register. `.text+0x80a1c` selects PPS debug table
entry 11 (`.data+0xc954`), word offset `0x24040`, which gives the low
16 bits of a sampled BP address at PPS byte offset `0x90100`. A partial
debug value is not a transferable packet DMA address or a lifetime
guarantee. No register was read or written on the board for this trace.

The live device tree maps BMU to `0x9c200000`, IDM to `0x9d700000`
and the dedicated crypto reservation to `0x90000000`. Those are distinct
reservations, not proof of DMA reachability or shared ownership.

`python tools/check-sk-ppu-replay.py` tests a candidate 32-packet replay
window using three 64-bit statistics entries with 32-bit add/subtract
deltas under one lock. An odd marker rejects use after a partial update;
an unsettled write retains the lock in the model. The test covers 1,014
sequence cases and 12 loss-of-completion cases. Hardware ordering, ACK
semantics, isolation, and lock recovery are still gates. This model takes
the authentication result as input; it does not implement authentication.

Keep `NETIF_F_HW_ESP` unset. The direct route needs demonstrable
PPU-to-QC submission, packet-buffer ownership, and authenticated
completion visible to the forwarding path. A custom microcode route
needs full payload access, protected SA/key storage, and serialized
sequence/replay updates as well as AES-GCM. No tested sequence provides
those primitives together. An offline model that assumes the missing
semantics cannot clear the gate; the IRQ trace does not stand in for
ESP known answers or negative authentication tests. Neither route is
proved physically impossible, but neither qualifies for a RAM boot
or XFRM registration on the current evidence.

### SK-D840N PD completion status, 2026-11-29

The serial-only diagnostic adds a BE16 read at PD `+0x1e` after the
completion DMA address has been matched and before returning the FIFO
credit. It reports the value without changing the ECB pass criterion.
The compiled synthetic tests cover both the MMIO and coherent DMA paths,
including a nonzero injected status and invalid completion addresses.

Cold RAM boot verified the 3,497,332-byte FIT (transfer CRC32 `360d4b73`,
SHA256 `4aa98831bf4d7bc9ca761d08f43c5c66a226a0a0c403feff594330823648d9b6`).
U-Boot verified both FIT subimages. With the PD zeroed before submit,
the board reported `0xffff` for both AES-ECB known answers, then
registered `ecb-aes-zx279133`. `/proc/crypto` listed the provider and
`/proc/interrupts` reported two `zx279133-ipsec` interrupts. This confirms
the SK-D840N ECB success writeback. It does not validate the SG350H
bad-tag mapping, hardware GCM, or a PPU-owned completion path. There
was no persistent flash write.

### Direct-submit and reinjection cross-check, 2026-11-29

`audit-sk-esp-ppu.py --sg350h-kernel <SG350H kernel.Image> <SK-D840N blob>`
verifies both blob hashes and compares the decoded main and high sections.
The 80 high words (PC 12208..12287) match byte-for-byte, including all 65
words the decoder cannot classify. The SK-D840N main section has no
decoded DPI, insert, or op19 lookups. SG350H has one DPI lookup at PC
3339, 17 insert lookups, 57 op19 lookups (54 with ID 192, three with ID 0),
and one unclassified main word at PC 3501. DPI is followed by packet-window
reads, not a demonstrated QC submit. op19 semantics are unresolved; its
presence on SG350H is not evidence of a path on SK-D840N.

SG350H PD1 is also CPU-consumed. With the recovered ELF address
correction, `0x18a580c` and `0x18a5844` call the PD1 polling routine;
the drain reads a completion at `0x18a4bcc`, returns a credit at
`0x18a4be8`, calls the same status decoder at `0x18a4c20`, and clears a
software slot at `0x18a4cac`. It is not a demonstrated independent
PPU completion or authenticated reinjection channel. The factory IDM
decrypted-miss callback is a CPU skb dispatch, not that missing channel.

The cold-boot RAM image is a serial-only crypto diagnostic and cannot
exercise NPPT forwarding. No valid or invalid ESP packets were sent in
that image. Do not report a pass, or infer hardware impossibility from
the lack of a known producer. An on-board acceptance needs a candidate
with identifiable PPU-owned QC submission and an observable completion
to NPPT transfer, with the CPU submit path excluded and a failed tag
shown to produce no plaintext egress.

### SG350H op19 relocation inventory

The `sg350h.op19_relocation` report now records all 57 sites, exact
64-bit words, selector IDs, result slots, raw family bits, remaining
bits and adjacent words. All 57 round-trip through the pinned decoder's
encoder. The low ten bits above the opcode are `0x29` at all 57 sites;
54 use ID `0xc0` and three use ID 0. These are encoded values, not a
verified predicate or crypto command. Neither ID appears in the 53
entries of the factory `np_133.ko` core SDT array; this does not rule
out another table bank or an opcode that does not use the ordinary SDT.

Zero sites have an exact match for both immediate neighboring words in
the SK-D840N main program. This only rules out the tested direct
substitution heuristic: branches and operands can be relocated, and a
semantic counterpart might have a different instruction sequence.

The public `cnjn/zx279133_npu` notes at commit `65436a3383e5`,
`NPU_MCODE.md` experiment 88, report that a bare opcode-19 probe on
their test target left the PPU processing packets but interrupted CPU
delivery via IDM; reloading stock microcode did not recover delivery.
That probe does not establish the behavior of the 57 SG350H
encodings on SK-D840N. It does rule out treating an on-board opcode
injection as a harmless discovery step. The report emits no loadable
patch. A candidate needs the same entry state and request path, tracked
result/side effects, and a verified IDM recovery before any RAM test.

### SG350H core SDT profile

SG350H `npu.ko` has the array without a named `g_core_sdt_info` symbol.
`zx279133_native_sdt128_io` at `0xc130` relocates to `.rodata+0x598`,
then adds `0x520` for the first row and `0x990` for the exclusive end.
It advances by 16 bytes per row and starts the ERAM block cursor at
`0x3000`. `extract-sg350h-core-sdt.py` checks the module hash and
associated width table, preserves all 71 original rows in order, and
compares against the effective, patched SK-D840N initializer.

The effective SK-D840N table has 56 rows: 53 factory plus three local.
There are 3 identical descriptors, 31 incompatible shared IDs, 37 IDs
only in SG350H and 22 only in SK-D840N. Examples: ID `0x32` is SG350H
ERAM but SK-D840N hash; ID `0x1c` is SG350H statistics but SK-D840N
ERAM. Even identical descriptors need not have identical physical
ERAM placement, because preceding rows consume blocks. Do not merge
or replace the default table. The extracted C profile is offline only.

This corrects the factory-only view of ID 0: the effective SK-D840N
driver adds `{ 0x00, 1, 0x3, 0x1000 }`, identical to the SG350H row.
ID `0xc0` is absent from both static arrays. SG350H's SE-DDR replay
loop spans IDs 0..127; its observed initial binds use `0x36` and
`0x39`. Neither is evidence for `0xc0` or proof that op19's numeric
operand addresses the normal core SDT bank.

### Ordered ERAM and op19 decoder cross-check

Both drivers advance from block `0x3000` for types 1 and 5 only, by
`ceil(width_bits * row_count / 128)` for each row. The offline allocation
report includes exclusive end blocks and does not measure hardware
capacity or assume that op19 selects this bank. With the pinned SG350H
module and effective SK-D840N source, the exclusive ends are `0x6d8c`
(35 ERAM rows) and `0x7641` (41 ERAM rows). ID 0 spans
`[0x3000, 0x4000)` on SG350H and `[0x6201, 0x7201)` on SK-D840N. All
three identical descriptors (`0x00`, `0x04`, `0x06`) have different
base blocks. ID `0xc0` still has no static row in either profile.

The pinned public `npisa.py` describes lookup bits 21:5 as raw family
bits and bit 22 as the upper result-half selector. Its matching manual
calls bits 14:5 a condition field, but we have not measured what `0x29`
does for op19. The report now retains all 17 raw bits and distinguishes
the nominal result word from actual writeback. At SG350H PC 59, the
next code selects r32..r35 according to r14-derived bits. At PC 146,
`op19.h s1` is followed by reads of r39 and r43; only r39 is in the
upper half of slot 1. These reads identify live registers to trace;
they do not establish which words were written by op19 or whether a
crypto queue is involved. No PPU code or SDT registers were written.

### DPI source and destination, checked against real artifacts

`audit-sk-esp-ppu.py --sg350h-kernel` verifies decoded operands and
reports the exact words at nine SG350H DPI-path PCs. At PC 3333 the
program loads `h3+28`; PCs 3335-3336 copy bits 31:18 to key-word-0
bits 29:16 and clear bits 8:0. The intervening bits 15:9 and top bits
31:30 are not defined by this slice. Do not zero them and assume an
equivalent request. PC 3337 skips the path if the key's high half is
`0x3fff`. PC 3338 passes r4 to the SE key; PC 3339 issues op6 into
slot 2. This is not a demonstrated APD bus address. Guarded stores
at 3359/3362 copy slot 2's nominal r40..r43 to `h1`; the separate
store at 3365 reads r44, not part of slot 2's nominal 16-byte result.
These stores target the packet window, not a proven arbitrary DMA
write or authenticated reinjection mechanism.

Separately, in the same SG350H image, op19 sites 146, 657, 2953 and
3402 sit on hash table `0x2b`'s fall-through path, while its miss
branches to hash table `0x0e`. This independently reproduces the
published SR1010 fast-table control-flow pattern and does not assign
semantics to the remaining op19 sites.

To check the public board capture, pass
`build/npu-exp/oracle/runs/exp97.json` from `cnjn/zx279133_npu` commit
`65436a3383e5e64e9caf30debcd660313d2afaef` to
`tools/check-sk-ppu-dpi-capture.py`. All 25 requests returned 16 bytes
(13 distinct replies); zero replies exactly matched 16 consecutive
known bytes of the long frame at offsets 48 and up. Key zero yielded
an Ethernet/IPv4 header, not proof of arbitrary payload access. This
is a negative result for the keys actually tested, not for the SG350H
descriptor-derived key or untested offsets. A subsequent capture can
use `--frame` to provide exact transmitted bytes; a full read claim
requires the same offset on independently patterned packets, not one
matching word or one successful frame. No new microcode was run.

### DPI microcode provenance and per-frame checks

Reassembling the public `build/npu-re/asm/mcode_intel.named.s` at
`65436a3383e5e64e9caf30debcd660313d2afaef` produced the exact 103,456-byte
SG350H container (SHA-256 `056da8ecb66d8aa13248eb974a87b81ad97d96507fc5c526edbe2b98cc992b40`).
Pass the resulting binary to `audit-sk-esp-ppu.py --sg350h-reference`
along with `--sg350h-kernel` to reproduce the full-container comparison.
The reassembled public `mcode_133.named.s` is different and has no
decoded DPI or op19 site. The published experiment 97 probe is a custom
lookup with provided key words, not an execution trace of stock PC 3339.

The factory SK-D840N BMU initializes sequential big-endian 16-bit BPPE
entries (`tm_bmu_init` at `0x738ac..0x738c4`). The measured factory
profile has `0x3400` normal buffers of `0x900` bytes, whereas the
effective 7.3.4 build configures `0x1800` normal buffers of `0x840`
bytes and `0x20` jumbo buffers of `0x2600` bytes. Both counts fit a
14-bit selector, but the bounds and strides differ. Neither the BPPE
initialization nor the public observations that `h3+28` changes per
packet establish an equality between that field and a BMU index. Do not
use it to calculate an APD or a DMA offset on either profile yet.

`check-sk-ppu-dpi-capture.py --descriptor-captures capture.json` accepts
an array of observations, each with `frame_hex`, `h3_word_28`,
`r4_before` (before PCs 3335-3336), and `key`/`result` arrays of four
unsigned words (`result` can be null). It rejects a key that does not
match the stock bit operations and a request the stock branch would
skip. A corroborated offset requires two different 16-byte replies at
the same offset beyond the 128-byte window, each unique to its own
patterned frame. This is a read-only capture check: even successful
matches do not establish buffer ownership after completion, a DMA
write path, or ESP processing.

### DPI retained bits and independent descriptor consumers

On the SG350H path taking the branch at PC 3310, PC 3285 reads
`{r4,r5}` from `h3+64`, and PC 3292 replaces `r4[15:0]` from the
first two bytes of the six-byte load at the then-current `h1+16`.
PC 3332 takes the other path away from DPI. Consequently the key's
bits 31:30 come from `h3+64[31:30]` and bits 15:9 from that BE16
header-window value. Do not assume `h1+16` here equals wire offset 16:
PC 3290 changes the header pointer before the load. Descriptor capture
objects can now supply `h3_word_64` and `h1_word_16` instead of
`r4_before`; when both forms are supplied, the retained bits must
agree. This reconstructs the operand, not the meaning of each field.

The SG350H routine at PCs 4519-4542 also loads `h3+28` and `h3+36`,
then compares their respective bits 31:18 to results read from SDT
`0x2e` (named INMF in the public cross-reference). A mismatch branches
to PC 4382; the other path reaches an insertion into the same table.
The recovered SG350H row is `{0x2e, 5, 3, 256}`; SK-D840N's row at
that ID is type 4, not an equivalent table. This is an independent
consumer of the field, not a buffer-release or QC-completion witness.
The SK-D840N main program has 30 byte-identical instances of the
five-word template at PC 672 that rewrites `h3+28` bit 16 only, without
changing bits 31:18. Neither observation identifies a DMA address or
proves the field matches the debug BP sample on the same packet.

### Checking normal BMU pool snapshots against DPI captures

Descriptor capture objects may also contain `bmu_normal_pool` with
`before` and `after` file paths relative to the capture JSON, and
integer `stride`, `frame_offset`, and `count` for the measured profile.
Each file must cover the entire normal data pool, starting at its
first slot, excluding BPPE, jumbo, and descriptor regions. Supply exact
Ethernet frame bytes as stored in that pool, not a pcap header or assumed
FCS. Take before/after snapshots around one isolated test frame and
record the PPU observation before that buffer can be reused.

The checker requires the entire frame to be absent before and present
in exactly one slot after. It reports whether `h3+28[31:18]` equals
that slot. `corroborated_bmu_offsets` requires distinct slots with
independent frame patterns and the same uniquely matched DPI offset.
A mismatch is recorded rather than turned into an inferred address or
masked index. This checks the direct-index hypothesis with supplied
snapshots; it does not establish BP ownership, capture timing, DMA
reachability, or QC completion by itself. The tool never reads MMIO.

### The NP's own capability envelope, 2026-11-29

The sources here are the vendor's own instruction reference (NPU_HANDBOOK.md
of cnjn/zx279133_npu@65436a3, sections 2.1, 4.2, 4.3, 4.4 and 4.5), the
pinned decoder and the stock SK-D840N blob.
`tools/check-sk-ppu-esp-capability.py` and
`tests/test_sk_ppu_esp_capability.py` check the statements below and fail
when the inventory no longer covers the decoder.

- Every documented memory write lands in one of three domains: the packet
  buffer window (`st`, `sti`, `cp`, handbook 4.3), the lookup key area
  (`kld`, `kmov`, `kmovi`, 4.4), and the lookup index buffer (`xld`,
  `xmov`, `xmovi`, 4.4). No instruction addresses an arbitrary bus
  address. The decoder's format list is fully classified by that inventory;
  an unclassified format fails the run instead of weakening the statement.
- There is no cipher instruction. The arithmetic set (4.2) is bitwise logic,
  shifts and an incremental checksum.
- A thread owns one 256-byte buffer (2.1). The DPI request channel returns
  four words, 16 bytes (1.2), and its address mapping is unresolved. An ESP
  payload of 1472 bytes is 92 blocks; one window reaches 16 of them.
- The instruction RAM holds 12,288 words. The stock main program uses 5,166,
  which leaves 7,040 words for new code. The measured GHASH model costs 6,280
  modeled instructions per 16-byte block, so one ESP packet needs about
  590,320 of them, 83.9 times the free budget, before AES or packet I/O.
- The stock SK-D840N program uses three lookup operations: idx 97, stat 112,
  hash 20. It issues no `dpi`, `ptr`, `ins` or `glock` lookup.

Together these say the NP cannot carry ESP in either direction: it cannot
reach the payload it must encrypt, it cannot write a crypto descriptor or a
doorbell, and it cannot fit a software GCM. The stock microcode does not try.
The factory driver traps IPv4 ESP and AH to the CPU with
`ACTION_REASON_IPV4_ESP`, `ACTION_REASON_IPV4_AH` and
`ZX_TM_TRAP_ESP_OVER_V4`, and `ffe.ko` hands those packets to
`xfrm4_rcv`. This says nothing about the crypto engine's own capabilities.

### The crypto engine does have GCM

Three independent sources agree that the engine at `ipsec@12000000` covers
AES in ECB, CBC, CTR, CCM and GCM, plus SM4, DES/3DES and the HMAC family.
The vendor handbook lists it under `ipsec@12000000` in the board table, and
NPU_MCODE.md lists the same set for `zxic_crypt` with no ChaCha20 and no
Poly1305. The factory module carries the strings `gcm(aes)` and
`rfc4106(gcm(aes))`, but registers only two AEADs, `ccm(aes)` and
`authenc(hmac(md5),cbc(aes))`, so nobody drives GCM mode today.

The mode code does not live in the enqueue path. `ipsec_khb_set` copies the
opcode into the key header from the request field at `+0xe0`
(`.text+0x12f6c4`), and that field comes from the algorithm table. The
table entries are `{u32 type; u32 mode; char name[]}` with a stride of
0xa8 at `.data+0x2c450`: `(1, 0x22)` xcbc-aes-zxic, `(1, 0x21)`
ccm-aes-zxic, `(2, 0x15)` authenc(hmac-md5-zxic, cbc-aes-zxic), and
`(2, 0x12)` cbc-aes. The KAT work adds 0x13 for AES-ECB, 0x12 for CBC and
0x11 for CTR. The mode byte reaches the hardware as KHB byte 1 and the queue
mode as QC offset 0x04. GCM's code is still unidentified; the unused codes
in 0x10 to 0x18 are the candidates.

The AEAD context is the 320-byte key area that `ciper_set_key` builds, and
`ipsec_key_ic_set` fills it from two append-only buffers, one holding the
ICV and one the key, with the IV and the AAD coming from the same request
structure. The GCM layout of that context is the open question for the next
experiment.

### The local build and board loop

The QEMU builder VM is the only local arm64 build path. It runs
`qemu-system-x86_64` with an SSH forward on `127.0.0.1:22283`, user
`ubuntu`, and the key `$TEMP/sk-d840n-ipsec-7.3.4/builder_ed25519`. Inside
it: `~/kbuild-arm-toolchain` with the aarch64 cross compiler,
`~/kbuild-ipsec` with the patched 7.3.4 tree and its vmlinux from
2026-11-29 01:51, and `~/sk-ipsec-live` with `kernel`, `board.config`
and `module-r6` through `module-r10`, the external module recipe that
produced the R6 to R10 live results.

The board ran the serial-only RAM diagnostic (the `rdinit=/bin/sh` image,
no `/proc/modules`, no `/sys/module`, no `/lib/modules`, only
`/bin/busybox`) until the power cycle of 2026-11-29.  It now runs the
image in flash, "SK-D840N 7.3.4 IPsec ECB test r2", whose kernel comes
from 0x88000000 and whose dtb from 0x88800000; it carries the KAT and
the provider, and the KAT passes and registers `ecb-aes-zx279133`.
That image does mount debugfs, read write (`debugfs on /sys/kernel/debug
type debugfs (rw,nosuid,nodev,noexec,noatime)`, `CONFIG_DEBUG_FS=y`), and
it carries three of this tree's consoles (`zx279133-wanid`, `zx279133-flows-19000000.ethernet`, `zx279133-uni-serdes`), but not `zx279133-9132`: the image was built before that console was in the tree, so the 9132's SPA window cannot be reached through it on this image.  A new image has to be booted from RAM through U-Boot after a physical OFF/ON, because 7.3's reboot
does not reset the board.
### The factory driver, the engine descriptor and the AES port id, 2026-11-29

This section records what the factory module `np_133.ko` shows about the
IPsec path. It is what turned "the NP cannot reach the crypto engine"
from a statement about the instruction set into a statement about the
shipped design. The gate is `tools/check-sk-ppu-esp-capability.py`; the
strings it reads are extracted by `tools/extract-sk-np-ipsec-strings.py`
into `pon/np-133-ipsec-strings.txt` (841 printable runs, module md5
`92b68212542930114769e3c69efe64b6`).

#### The scheduler in front of the search engine has 29 channels and none is a crypto engine

The SMCT is the block between the packet path and the search engine. The
factory driver names every channel in its status dump, so the list is read
out of the module rather than guessed:

```
ppu2smct_dpi_rsp_rdy   ppu2smct_logic_rsp_rdy  ppu2smct_rd_rsp_rdy
smct2ppu_logic_req_rdy smct2ppu_rd_req_rdy    smct2ppu_wb_rdy
smct2spa_rdy           smct2sipc_np1_fc       smct2sipc_prt_fc
smct2se_dpi_cmd_rdy    smct2sch_idm_cmd_ful   smct2sch_idmwifi_cmd_ful
smct2sch_np1_cmd_ful   smct2odma_cmd_fifo_ept smct2odma_cmd_ful
smct2odma_dat_ept      smct2dma_cmd_ful       smct2dma_sopc_cmd_ful
smct2dma_uopc_cmd_ful  smct2dma_dat_ept       smct2dma_sopc_dat_ept
smct2dma_uopc_dat_ept  smct2idm_dat_ept       smct2ssch_fc
smct2smct_pmau_fc_gen  spa2smct_pmau_rdy      idm2smct_aful
idmwifi2smct_woe_aful  np12smct_woe_aful
```

The destinations are spa, sipc, ssch, odma, dma, idm, sopc, uopc and se.
Here `se` is the search engine (`smct2se_dpi_cmd_rdy`), not the crypto
engine: the crypto engine lives at `ipsec@12000000` and the module drives
it through the queue controller at `0x12500000`, which no SMCT channel
names. The NP therefore has no path into the crypto engine, not even a
narrow one.

#### The engine hardware descriptor carries SPI and a sequence number

The driver prints the fields of the packet descriptor it hands to the
engine. The offsets below come out of the loads that feed those printks
in `ipsec_pd_set` (0x130150):

```
0x00 sip          0x04 dip         0x08 ip_len     0x0a ip_protocol_num
0x0b ip_pri       0x0c slic_flag  0x0e ip_id      0x10 gtpu_1ntbyte
0x11 msgtyp       0x12 vlanid     0x14 decrypt_sn 0x18 spi0
0x1c spi1         0x1e error_code 0x20 share_desc_pt
0x24 khb_addr    0x28 next_buf_descpt 0x2c buf_descpt 0x30 bb_size
0x31 debug_block 0x33 desc_fg    0x34 data_offset 0x36 data_len
0x38 qid          0x3a pre_len    0x3b prothead_len 0x3c pkt_info
0x3e total_len
```

`spi0`, `spi1` and `decrypt_sn` are the security association fields. The
engine can hold an SA and run the AEAD on its own; what is missing is a
producer. The KHB builder in the same module has a `ccm gcm gmac` path
that takes AAD and packet data separately, so the AEAD context of the
engine is not a CBC-only design.

#### The shipped IPsec path inside the NP driver is software

`driver_ipsec_up_send` (0xfab8) and `idm_ipsec_dn_send` (0x10718) call
`dump_desc_tx`, `dump_buff_data`, `kfree_skb` and `__dev_kfree_skb_any`,
and read `g_idm_tx_queue_num`, `g_idm_desc_tx_depth` and `g_wan_port`.
They build an IDM transmit descriptor from an skb and hand it to the CPU
transmit queue. `aes_encrypt_ctx` (0x134720) is a table lookup AES over
`crypto_ft_tab`, the classic T table, and it has no call at all: it is a
leaf function.

So the IPsec path that ships in the NP driver encrypts in software and
transmits from the CPU. The tables around it (`ipsec_up_out_info_table`,
`ipsec_up_mac_vlan_table`, `np_ipsec_l2_head_add`) are the L2 rewrite
tables of the tunnel, and the microcode branch that the counter
`ipsec process pkt cnt` marks only looks up and rewrites L2.

#### The switch side: one runtime fact and one name only

Two things in the factory module point at the switch side, and they do
not carry the same weight.

The runtime one is the action reason table. The trap manager names
`USDF_ACTION_REASON_IPSEC_LOOKUP_MISS_AFTER_DECRYPT` (the reason a packet
is raised after it was decrypted and the lookup missed), next to
`ACTION_REASON_IPV4_ESP` (0x26) and `ACTION_REASON_IPV4_AH` (0x27), and
the table it sits in is read at run time: `idm_ipsec_dn_send` loads
`.data+0x1b9d8`, the slot of that table. A reason named "lookup miss
after decrypt" only makes sense if something decrypted the packet first,
so the switch side of the design has a decrypt stage and a lookup after
it.

The name-only one is the port id. The register description data in
`.rodata` names a table `DN_PORTID_TABLE` and, inside it, a field
`PORT_ID_AES_EN` (two instances, at `.rodata+0x12ca8` and
`.rodata+0x12d00`). That block is not read by the driver: no relocation
in the whole module lands in `.rodata` 0x12b00..0x12f40, while the
neighbours from 0x12f50 on are referenced by `tm_acl_sfu_rule_add` and
others. It is a generated description, the kind of input a register
access generator eats, not a feature.

So the hardware may well have a downstream port id for the AES engine,
but the shipped driver never touches it, and nothing in the module says
the path is wired on this part. Whether such a path exists, what the
encoding is, and whether the engine on it is fed by hardware or by the
CPU all stay open. It is the only remaining route that could deliver
hardware ESP without the NP, and it needs the board.

#### The GCM mode code narrows to one candidate

The mode byte of a KHB is byte 3. The value is compared against `0x16`
right before it is stored (`cmp w26, #0x16` at 0x12faa4, then
`strb w26, [x23, #0x3]` at 0x12fad8), in the branch that also prints
`enter auth` and the `ccm gcm gmac input aad data` dump. The known codes
are 0x21 (ccm), 0x22 (xcbc), 0x15 (authenc hmac-md5 over cbc), 0x13 (ecb)
and 0x11 (ctr). 0x16 sits in that family and is the only code the AEAD
path treats specially, which makes it the GCM candidate. It is not proven:
the factory driver never registers a GCM algorithm, so nothing in the
module says that 0x16 is GCM.

#### What this changes and what it does not

It does not change the verdict on the NP. The NP still has no arbitrary
bus write, still sees one 256 byte window, still has no room for a custom
GHASH, and now also has no channel to the engine and no shipped software
path that reaches it. The gate reports five blockers and one open lead.

It does change what is worth doing next. The GCM primitive and the engine
descriptor are real, so a hardware offload that does not involve the NP
is still worth testing, and the switch side is where to look for it.

### The board's own port namespace has no crypto engine, 2026-11-29

The board was power cycled and the U-Boot prompt was taken.  The session
was read only: the loader prints, it was asked questions, and
`run bootcmd` handed the board back to the system it runs from flash.  The
whole session is committed as `pon/uboot-port-namespace-20261129.txt`,
cut out of the serial log by `tools/extract-sk-uboot-ports.py`, which
picks the session by an anchor command and drops the relay's own
bookkeeping markers without editing the board's text.

The commands were `help`, `spa_port_attr_op`, `idm_tx_outport`,
`pvt_133`, `spa_port_attr_op help`, three `md.l` reads, `zxvid getall`,
two `spa_port_attr_op get_port_attr` reads and two `fpga -r` reads.  The
loader is `U-Boot 2021.01-svn308776 (Apr 17 2025 - 16:09:35 +0800)`.

#### The names the hardware gives itself

`spa_port_attr_op help` answers with the whole namespace the 9132 uses,
and it is the only place where the board names its own ports:

```
PON0_MEMID=0        SMAC0_MEMID=1       SMAC1_MEMID=2
SMAC2_MEMID=3       SMAC3_MEMID=4       XMAC0_MEMID=5
XMAC1_MEMID=6       RGMII1_MEMID=7      LOOP_SOPC_MEMID=8
XMAC_B_MEMID=10     PON_PTL_MEMID=12    PON1_MEMID=14
CPU_MEMID=15        WIFI0_MEMID=16      WIFI33_MEMID=48
WOE0_MEMID=49 ...   WOE5_MEMID=54       VIR_ERR_PORT=63
PKT_TYPE_TABLE_MEMID=64
```

The second list holds the 74 port attributes, from `TLB_VLD=0` to
`LLC_EN=73`.  Neither list names a crypto engine: there is no AES port,
no security port, and no attribute that carries a cipher.  This is the
same namespace the vendor's own Linux driver prints, so the bootloader and
the driver agree on it.

The gate reads this list rather than searching the text for a word, and
that needs one care.  The board prints the attribute list without a
separator, so a name that ends in a digit and a name that starts with
one run together: `MAC_INFO=471_TPID_SEL0=48` is the attribute 47 named
`MAC_INFO` followed by the attribute 48 named `1_TPID_SEL0`.  The ids
run from 0 upwards, so the sequence is what decides where a name ends;
a parser that splits on the first digits it sees reads `MAC_INFO` as
attribute 471 and loses the rest of the list.  A list whose ids do not
follow the sequence fails the parse instead of being read anyway.

#### What the board left unnamed

The port ids run from 0 to 63 and the board names 22 of them.  The other
42 are unnamed: 9, 11, 13, 17 to 47 and 55 to 62.  A crypto engine port
could sit in one of those slots, but nothing offline says which slot or
at which register, so the honest statement is that the board names no
crypto destination, not that the hardware has none.  The gate reports
the first as a blocker and the second as an open lead.

#### The register readings of the same session

`md.l 0x192802c8 2` reads `00112233 06304922`.  The word at IDM+0x2c8
has the field bits[29:24] equal to 0x00, while the factory blob claims
that `idm_init` writes 0x12 there.  The board itself therefore agrees
with the correction docs/11 made from the static side: the vendor's own
claim about its own driver does not hold on this hardware.

`md.l 0x19280000 8` reads `03c30007 00000000 00000000 04000000` and
`00000020 00010001 00010001 00010001`, and `md.l 0x19000084 2` reads
`00000000 00000071`.  `idm_tx_outport` answers 4, which is the 9132's
own outport, and `spa_port_attr_op get_port_attr 5 5` and `... 15 5`
both answer 0, as docs/08 already recorded: those are state, not
specification.  `fpga -r 2 0x2802c8 1` reads 0, so the FPGA module does
not cover the IDM window and is not a second way in.

#### What this changes

The route that does not need the NP is now measured, not guessed.  The
board names no crypto engine port and no cipher attribute, the factory
driver never reads the AES port id that its own register description
mentions, and the vendor's own IPsec path is software.  Together with
the four NP-side blockers that is six independent reasons.

It does not close the route.  The trap manager's internal port id table
(`DN_PORTID_TABLE`, with the `PORT_ID_AES_EN` field) is not part of this
namespace at all, 42 port ids are unnamed, and the action reason
`USDF_ACTION_REASON_IPSEC_LOOKUP_MISS_AFTER_DECRYPT` is read at run time
by the shipped driver.  A decrypt stage that is wired but unnamed is
still the one thing that could deliver hardware ESP without the NP.

### The AES port id field has an address, 2026-11-29 (second U-Boot session)

The board was power cycled a second time and the loader was asked one
more question: where does the trap manager keep the downstream port id
table, and what is in it at reset?

#### The generated register description, decoded

The factory driver carries a generated description of the switch's
registers in its `.rodata`.  Nothing in the module reads that block, so
the numbers in it cannot be found anywhere else.  `tools/extract-sk-np-regdesc.py`
decodes it into `pon/np-133-register-description.txt`: the names of the
block with the numbers that follow each of them.  The two records that
matter are

```
DN_PORTID_TABLE   0x012ca8  0x00001000 0x00000001 0x00000001 0x00001000
PORT_ID_AES_EN    0x012cc0  0x00001000 0x00000001 0x00000001 0x00001000
DN_PORTID_TABLE   0x012d00  0x08000000 0x00000001 0x00000001 0x00010000
PORT_ID_AES_EN    0x012d18  0x08000000 0x00000001 0x00000001 0x00010000
```

So the description places a one bit wide `PORT_ID_AES_EN` field in the
`DN_PORTID_TABLE`, at two places: a table whose base is `0x00001000` with
the field at offset `0x00001000`, and one whose base is `0x08000000` with
the field at offset `0x00010000`.  What it does **not** say is which port
id value means the AES engine: the field record carries the base, a count,
the width and the offset, and nothing else.  That part has to come from
the hardware.

#### What the loader reads at reset

`pon/uboot-nppt-window-20261129.txt` is that session, cut out of the
serial log by the same extractor.  The reads were

```
19001000: 000000ff ffffffff 00002000 ffffffff
19001010: 00004146 00201000 00201000 00201000
19001020: 00201000 00a01000 00101000 00101000
19001030: 000001a0 00000000 00000000 00000000
19001050: 56009000 50000000
19008000: 68000000 00000000 00000000 00000000
19018000: ffffffff 0000003c 00000000 000000ff
19002000: 00000000 00000000 00000000 00000000   (and 0x19001100 too)
```

The candidate at NPPT+0x1000 is not a port id table: it holds pointers
(0x00201000, 0x00a01000, 0x00101000) into the switch's own blocks, the
same shape as the other blocks of that window.  The candidate at
NPPT+0x2000 and the words after NPPT+0x1100 read as zeros.  At reset the
switch is not programmed, so **the loader cannot answer the question**
either way: the field's value only exists once the tables are written,
which happens in the kernel.

#### Where the runtime read has to come from

The running system answers two questions that close this off and open
the next step:

* `/proc/pon` does not exist, so the vendor's own `tm_debug` console
  (the 4.19 system's `/proc/pon/tm_debug/module_reg`) is not in this
  image.  The bench's NPPT reader and its ERAM reader speak that
  console's vocabulary (`reg`, `eg`) and write to
  `/sys/kernel/debug/zx279133-9132`.
* `/sys/kernel/debug/zx279133-9132` does not exist on this image, and
  the reason is not that the image is old: the 7.3 line's patch series
  never carried that console.  It has `zx279133-wanid`,
  `zx279133-flows-<dev>` and the PHY's `zx279133-uni-serdes`, and the
  board shows exactly those three.

The console itself is not missing from the repository: the 6.18 overlay's
driver has it, and it already speaks the vendor's verbs - `reg <off>`,
`regs <off> <n>`, `eg <table> <index> <width>` and `es` to write - and it
reads the NPPT window and the ERAM tables by their own ids.  The 7.3
line's switch programming patch already has the ERAM bookkeeping
(`zx279133_eram_table_set_bits()`, the table base and bit length of every
table it creates), so what is missing on 7.3 is the read side and the
console, not the knowledge.

So the next measurement is a driver change first and a board run second:
port the console into the 7.3 line, boot a RAM image from it, and read
the AES port id field in a system where the tables are programmed.  A
port id that means the AES engine in a table the driver programs is the
proof that the path exists; a zero there is the proof that it does not.

#### Next measurements, in order of cost

1. Offline: nothing more to resolve on that one. The description block
   has no code reference, so the port id value cannot be read out of the
   module; it has to come from the hardware register itself.
2. On board, read only, done as far as the reset state allows: the
   board's own port namespace is read and it names no crypto engine,
   the generated register description places the AES port id field at
   two candidate bases, and the loader's reads of both candidates are
   a pointer table and zeros. The field's value only exists in a
   system where the switch tables are programmed, so the read has to
   happen in the kernel - and the 7.3 line has no console that can
   read the NPPT window or the ERAM tables. The driver change comes
   first: port the console the 6.18 overlay already has (`reg`,
   `regs`, `eg`, `es`) into the 7.3 line, then boot a RAM image and
   read the field there.
3. On board, one RAM boot: drive an ESP frame into the trap path with
   the port id set to the AES engine and watch the engine `spi0` and
   `decrypt_sn` counters. A SPI that the CPU never wrote is the proof
   that the path is hardware.
4. On board, one RAM boot: a GCM known answer with mode byte 0x16 and
   RFC 4106 vectors, to settle the mode code.

Item 1 needs no board at all. Item 2 needs the NPPT window reader or a
new image. Items 3 and 4 need a physical OFF/ON, because the reboot of
7.3 does not reset the board.

```powershell
$cache = Join-Path $env:TEMP 'sk-d840n-ipsec-7.3.4'
$env:PYTHONPATH = $cache
Set-Location C:\UGit\openwrt\SK-D840N\ci-build-repo
python tools/extract-sk-np-ipsec-strings.py ..\pon\vendor-modules\np_133.ko -o pon\np-133-ipsec-strings.txt
python tools/check-sk-ppu-esp-capability.py overlays-73/target/linux/zte/zx279133/firmware/zte/zx279133/mcode_intel.bin --factory-strings pon/np-133-ipsec-strings.txt
python tests/test_sk_ppu_esp_capability.py -v
```

### The 9132 console reads the switch, 2026-11-29 (third power cycle)

The bounded driver change of the previous section is done, and the
console is on the board.

#### The change, and the first image that had nothing to show

`kernel-patches/7.3-local/280-sk-9132-nppt-console.patch` brings the
6.18 generation's console into the 7.3 line: `zx279133_eram_table_get_bits()`
(the read side of the helper the write side already had), the console
itself at `/sys/kernel/debug/zx279133-9132` with the factory driver's
own vocabulary (`reg`, `regs`, `r`, `w`, `eg`, `es`), and the
NPPT window's bounds so that a mistyped offset is refused instead of
faulting the board.

The first RAM image built with it (r6) showed no console at all, and the
reason was not the patch: the diagnostic kernel configuration carried no
network stack whatsoever (`NETDEVICES` and `ETHERNET` were both off),
so the NP driver that carries the console was never in the image and the
console had nothing to register on.  The configuration was rebuilt from
the board's own production `.config` - the one with the NP driver, the
9132 switch driver and `CONFIG_DEBUG_FS=y` in it - with the RAM-only
bits applied on top (`CONFIG_INITRAMFS_SOURCE`, `CONFIG_INITRAMFS_COMPRESSION_NONE`,
the gate's command line).  The result is r7: a 16.9 MB kernel whose
`Image` passes the same gate as r6 (sha256
`34f8bcd38d86d183d6f3ef1b0d868451c38f2a2d11442cb2f088d3bd23dbfdfa`,
crc32 `018c0737`, 7,127,692 bytes).

One detail worth writing down: the patch as generated carried three
half-written tab placeholders into the C source, and the kernel build
failed on them.  The patch is generated, so the fix was in the
generator, not in the patch: the code blocks now live in
`work/patch-280/snippets/` as plain C and the generator reads them.

#### What the console printed

The ERAM table list is the first thing the board has ever said about
its own tables.  Forty-one tables, each with the base block the
allocator gave it and the width of one of its entries:

```
ERAM tables (id, base block, bits per entry)
  0x00   25089  128
  0x04   29185   16
  ...
  0x1f   19975   32
  0x6f   12288  128
  ...
  0x7d   24737  128
```

The widths are not a constant - the allocator hands the blocks out in
order - so a table read with the wrong width is read in the wrong place.
Table `0x1f` is the flood group table, allocated but empty (entries 0, 1
and 2 all read zero), which is what `docs/36` said the driver does;
table `0x18` reads 2 at both entry 0 and entry 128, so that one is
programmed.

The per-port attribute word, read back live over the SPA indirect
window for every block the console can name:

```
mem 0 (PON0)    word 19 = 0x00060000
mem 1..5        word 19 = 0x96040001
mem 6..9        word 19 = 0x00000000
mem 10 (XMAC_B) word 19 = 0x00042000
mem 11..13      word 19 = 0x00000000
mem 14 (PON1)   word 19 = 0x00060000
mem 15 (CPU)    word 19 = 0x00000000
```

The four jacks and the XMAC0 conduit carry the vendor's configuration
word (`0x96040001`), which is what the driver writes there; the CPU trap
carries zero, which is what a sink carries.  Nothing in those words
names a decrypt stage.

#### The AES port id field, read

The description puts the one bit wide `PORT_ID_AES_EN` field in the
port id table at two places.  One of them is inside the network
processing block's own 16 MiB window, so the console's `reg` command
can read it; the other is not.

* The reachable one, at NPPT+0x2000 (base 0x1000 plus the field offset
  0x1000), reads **zero** - on a board where the driver has programmed
  the switch's tables, with the port attribute words above showing that
  they are programmed.  It read zero at reset too, but that was the
  reset state and said nothing; this is the running state.
* The other one, at 0x08010000, is outside the 16 MiB the network
  processing block is mapped with (the factory device tree says
  `reg = <0x0 0x19000000 0x0 0x1000000>`, and so does the 7.3 tree),
  and outside every other window the device tree maps, so the board
  cannot read it at all.  There is no node at 0x08000000 in the factory
  device tree either; that base belongs to the switch's own block
  addressing, the same one the description's other bases
  (`0x08400000`, `0x08800000`, `0x0a000000`) use.

So of the two candidates, the one the board can reach is settled - it
does not name an AES destination - and the one it cannot reach stays
open, now with a reason that is not "the address is unknown" but "the
address is outside every mapping this board has".

#### What the console can reach, and what it cannot

The SPA indirect window's command word is `READ | mem_id << 20 | addr`,
and the hardware decodes only a small address field inside each block:
word 0 and word 19 are the entry program and the port attribute word,
words 32 and 33 read zero, and an address of 0x100 aliases word 0
again.  The per-block register space is about thirty-two words deep, so
a field at a block base plus 0x10000 is out of reach by construction.

The NPPT window is the other door: sixteen MiB at 0x19000000, of which
the first block (`+0x1000`) holds the live counters and the pointer
table into the switch's own blocks, and the second (`+0x2000`) is all
zeros in a running system.

#### Next measurements, in order of cost

1. Offline: the second candidate needs a mapping the board does not
   have.  Either the window grows (the device tree would have to map
   more than the factory maps) or the switch's block space needs a
   path of its own.  Both are driver work, and the first one is a
   device tree change the factory's own tree does not make.
2. On board, one RAM boot: the ESP frame experiment is unchanged -
   drive an ESP frame into the trap path and watch the engine's `spi0`
   and `decrypt_sn`.
3. On board, one RAM boot: the GCM known answer with mode byte 0x16.

### The console is in the board's flash, 2026-11-29 (fourth power cycle)

The console was a diagnostic until now: it lived in a RAM image that was
never written to a partition, so every measurement it produced was one
boot away from being lost.  It is in the board's flash now.

#### What was written, and what was not

Only the kernel partition was written.  The kit's device tree is
byte-identical to the one that is already in the flash (md5
`8a96133890981c92645ca9487594a0c5`), and the root filesystem was not
touched at all, so writing either of them would have changed nothing and
the 241 MiB root would have been the one irreversible step in the run.

The image is the r2 production configuration (the board's own command
line, no initramfs, `DEBUG_FS=y`) plus patch 280, so the console is the
only difference against the image that was in the flash before.  It was
padded out to whole pages and written:

| | |
| --- | --- |
| payload | `staging/trial/flash-uImage.run108`, 6,147,288 bytes, md5 `40b395aa2272b36c4a44d2b885738a92` |
| padded | 6,148,096 bytes, md5 `74177b92b8ceb5c76d8136e31e38bbf2`, crc32 `8123c714` |
| partition | `kernel`, at 0x200000, 32 MiB |
| rollback | `staging/trial/flash-uImage.run-r2-rollback` (the r2 image that was in the flash) |
| dtb | not written, identical to what is already there |
| root | not written |

The loader's own checks are the record:

* before the write, the first 4 KiB of the partition read back as
  `f154670a`, which is the crc32 of 4096 bytes of `0xff` - the erase
  check, and the same number the flashing script had in its own
  expectation file;
* the write wrote 6,148,096 bytes in 3002 pages;
* the read-back of the whole padded image was `8123c714`, equal to the
  checksum the flashing script computed locally before it started;
* the script left `mk=DONE-kernel` behind.

#### The cold boot out of that flash

`run bootcmd` reads the kernel partition into RAM and boots it, so the
boot is a real boot of what is in the flash and not of what is in a
download buffer:

```
Image Name:   SK-D840N 7.3.4 IPsec 9132 consol
Data Size:    6147224 Bytes = 5.9 MiB
Verifying Checksum ... OK
Linux version 7.3.4 (ubuntu@sk-builder) ... #13 SMP PREEMPT Sun Nov 29 04:52:49 UTC 2026
Kernel command line: console=ttyAMA0,115200n8 root=/dev/mtdblock5 rootfstype=jffs2 ro rootwait clk_ignore_unused pd_ignore_unused zx279133_ipsec_kat.enable=1 zx279133_ipsec_kat.provider=1
zx279133-ipsec-kat 12000000.crypto: IRQ KAT passed; registered ecb-aes-zx279133
VFS: Mounted root (jffs2 filesystem) readonly on device 31:5.
Run /sbin/init as init process
```

So the flashed image keeps the production command line (the root
filesystem on `mtdblock5`, the crypto self test on, the provider on),
the self test passes, the provider is in `/proc/crypto`, and the root
filesystem comes up and starts the init process.

#### The console, in the flashed image

`/sys/kernel/debug/zx279133-9132` is on the filesystem of the booted
image, and reading it prints the same forty-one tables the RAM
diagnostic image printed - the same ids, the same base blocks, the same
widths, item for item.  Two different kernels, the same switch.

#### The gate

The record of all of this is in
`pon/sk-d840n-flash-9132-console-r3-20261129.txt`, cut out of the
serial log by `tools/extract-sk-9132-flash-boot.py`, and the check is
`tests/test_sk_9132_flash_boot.py`.

The part worth pointing at is the cross-check: the board's own read-back
is compared against `pon/sk-d840n-flash-kit-run108.txt`, which is the
flashing script's own expectation record (`staging/ctl/ubflash-expected.txt`).
Two different sources, so the assertion is not one claim said twice.
The erase check is recomputed rather than believed: `f154670a` is
computed there as the crc32 of 4096 bytes of `0xff`.

The gate also runs the other way: the checker that the serial log went
through has to accept the committed record, and it has to refuse a
record whose read-back checksum, written length, erase check, marker,
self test, provider count or table list has been broken.  The console
being in the flash does not move any of the seven blockers: being able
to read the switch is not the same as finding the AES port id field.

