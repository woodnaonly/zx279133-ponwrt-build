# SK-D840N ONU management port

The image selects the ONU/WAN/CPU LuCI views (`luci-app-sk-d840n-pon`), the
single-track pure-C11 PON daemon and control CLI (`zte-pon-tools`), Argon, and
firewall4. This is not a live-OLT ISP certification report: end-to-end carrier
optical registration and real-traffic hardware offload acceptance remain
separate hardware verification milestones.

## Architecture and scope

- **Kernel PON MAC driver**: `zx279133-pon-hw` (`kernel-overlays-73/drivers/net/ethernet/zte/zx279133-pon-hw.c`)
  exposes `/dev/zte-pon` (ABI v2, `CAP_NET_ADMIN`, mode `0600`) for all six PON
  modes (GPON, XG-PON, XGS-PON, EPON, `10gepon_asym`, `10gepon_sym`), eye-safe
  deferred laser TX (`zte,defer-tx-until-configured`, `txp-gpios` low, BOSA
  `SOFT_TX_DIS=1`), and Queue 0 OMCI/OAM transport integration with the NPU.
- **Userspace PON package (`zte-pon-tools`)**: packaged at
  `overlays/package/utils/zte-pon-tools/` and built single-source from
  `tools/zte-pon-tools/src/` against `kernel-overlays-73/include/uapi/linux/zte_pon.h`.
  It installs `/usr/sbin/zte-pond`, `/usr/sbin/zte-ponctl`,
  `/etc/init.d/zte-pond` (`START=96`), `/etc/pon/identity` (`0600`), and
  `/lib/upgrade/keep.d/zte-pon-tools`. `zte-pond` handles ITU-T G.988 OMCI
  (including constant-time ME 332 MIC verification and G.988 Table 9.3.11-1 ME 84
  filtering), IEEE 802.3ah / CTC 2.0/2.1/3.0 EPON OAM, BOSA DDM telemetry,
  UNIX IPC (`/var/run/zte-pond.sock`), and atomic status publication to
  `/var/run/zte-pond-status.json`.
- **LuCI management (`luci-app-sk-d840n-pon`)**: keeps `admin/onu` and uses
  `skd840n` modules for status, hardware, authentication/config, WAN port
  (`admin/onu/wanport`), internet, IPTV, acceleration, diagnostics, and CPU
  views. Internet/IPTV forms edit existing WAN/bridge sections only.
- **Argon theme**: pinned to `1917d2f0c02d084bf1311310d0fe55f1803ae121`
  (v3.2.0) as the sole shipped theme, with a one-time first-boot marker
  (`95-skd840n-argon`) that auto-creates `luci.main=core` if missing, defaults
  only empty/`auto` language to `zh_cn`, and preserves later user theme/language
  choices.

## Configuration and security boundaries

- `/etc/config/pon` owns local identity and protocol settings. First-boot and
  service startup invoke `/usr/sbin/zte-pond --migrate`, which safely parses
  (never sources) `/etc/pon/identity`, validates strict hex lengths, creates
  `/etc/config/pon` atomically with mode `0600`, defaults incomplete
  credentials to `enabled '0'`, and never overwrites an existing UCI file.
- When `enabled '0'`, `zte-pond.init` calls `/usr/sbin/zte-ponctl apply` on
  `/dev/zte-pon` with `ZTE_PON_CFG_F_STOP_LASER` to keep optical TX disabled.
- `luci.skd840n-pon.status`, `luci.skd840n-pon.wan_status`, and
  `luci.skd840n-system.status` are strictly read-only. Read ACL roles grant
  zero `file.exec` privileges; `wan_status` validates strict IPv4/IPv6 client
  literals before invoking `/usr/libexec/sk-wan-switch status`.
- Missing sysfs/debugfs nodes and stale daemon/PID markers produce unavailable
  values rather than fabricated zeros. `service.transport_ready` requires both
  a live `/var/run/zte-pond-status.json` and kernel `zx279133-pon-hw` presence.
- Diagnostic exports include only an explicit field allowlist and never expose
  SN, REGID, PSK, GPON/LOID passwords, or raw register dumps.
- Firewall4 replaces the legacy single-rule NAT service. Hardware offload
  remains read-only in the ONU UI and requires separate operator verification.

## Verification

- `tests/test_sk_pon_ui.js`: renders every LuCI view across platform/error
  fixtures, menu routes, WAN port tri-state UI, read-only RPCs, and credential
  redaction.
- `tests/test_sk_pon_host.sh`: compiles `tools/zte-pon-tools/src/` (standalone
  and multicall including `zte_core_pon.c`) with
  `-std=c11 -Wall -Wextra -Wshadow -Wformat=2 -Werror`, executes pure-C11 unit
  tests for UCI/SN derivation, OMCI MIB, and EPON OAM, and exercises
  `zte-pond --version`, `zte-ponctl --help`, and atomic `0600` `--migrate`.
- `tests/test_sk_pon_rpc.py`: executes the shipped ucode RPCs with isolated
  `/proc`, `/sys`, and mock `popen` fixtures (including `pon-hw-owned` and
  IPv4/IPv6 `wan_status` validation).
- `tests/test_sk_pon_firstboot.py`: checks one-time Argon defaults and
  conservative legacy NAT rule matching.
- `tests/test_sk_pon_target.py`: runs the staged AArch64/musl `/usr/sbin/zte-pond`
  and `/usr/sbin/zte-ponctl` binaries under QEMU to validate `--version`,
  `--help`, and atomic `0600` `--migrate` without hardware.
- `scripts/check-sk-d840n-management.sh`: verifies the staged rootfs and
  manifest (`zte-pon-tools`, `S96zte-pond`, `sk-wan-switch`, `sk-wan-adapt`,
  `94-skd840n-pon`, all LuCI views/assets including `wanport`,
  `keep.d/zte-pon-tools`, Argon-only theme, and upstream firewall4 tests).
