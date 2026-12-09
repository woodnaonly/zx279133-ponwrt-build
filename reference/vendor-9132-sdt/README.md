# Frozen vendor 9132 SDT reference baseline

`zx279133-np.c` here is a frozen reference copy of the board-verified ZX279133
9132 switch engine NP driver carrying the vendor's 53-entry `g_core_sdt_info`
table set and ERAM allocator order.

**It is not compiled and it is never copied into any build tree.** It exists
strictly as an independent offline comparison baseline for
`tools/check-sk-9132-sdt-set.py`.

`tools/check-sk-9132-sdt-set.py` compares the Linux 7.3 tree's `zx279133-np.c`
against this frozen baseline item for item in the vendor's allocation order,
and verifies the computed ERAM bases against the board measurements (`docs/31`).

Rules for this directory:

  * Do not edit `zx279133-np.c` when modifying the Linux 7.3 kernel tree;
    keeping the baseline frozen prevents the gate from silently drifting with
    the code it checks.
  * Do not copy files from `reference/` into any kernel or OpenWrt build tree.
  * `.github/workflows/build-sk-d840n-73.yml` includes `reference/**` in its
    push `paths:` filter so any change to the comparison baseline re-runs the
    CI gates.
