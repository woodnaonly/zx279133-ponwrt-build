# 112 — 6.18 线退役：决定、处置与门禁迁移

> 本文记录的是**6.18 线的退役**：它不再维护、不再构建、不再发布，7.3 线与 `main`
> 是唯一的维护线与发布线。
>
> **这不是把历史改写成「从未存在」。** 6.18 线存在过、构建过、也发布过；
> 它最后一批 Release 仍在 Releases 页上，作为存档保留。退役是**把既有事实升级成
> 显式状态**，不是抹掉它。
>
> 上一轮的决定记在 `docs/109-the-release-line-and-the-remote-cleanup-20261127.md`：
> 「7.3 线是唯一的发布线，6.18 线只构建、只出构件」。本文记的是那之后发生的事 ——
> 6.18 线连「只构建」也不再做了。

---

## 一、判决

1. **6.18 线已退役**：不再维护、不再构建、不再发布。
2. **7.3 线（Linux 7.3.4）与 `main` 是唯一的维护线与发布线。**
3. **依据**：`docs/109` 已定「7.3 是唯一发布线」；本轮把「6.18 只构建只传 artifact」
   这条**事实上已经成立、但只以门禁和文档形式存在**的状态，变成了仓库里**写在明处**
   的状态 —— 工作流文件、版本锁、专属源码与门禁，全部按「已退役」处置。
4. **退役是显式的、可验证的**，不是靠记性：`tests/test_sk_workflows.py` 现在断言
   6.18 线没有 `push:` 触发、没有发布步骤、没有发布开关，且**7.3 线是唯一一个
   被 push 触发的 SK-D840N 线**。有人把触发加回去，这条门禁立刻变红。

---

## 二、为什么不是「直接删掉」

两件事同时成立，所以不能一刀切：

1. **6.18 线本来就不发版。** `docs/109` 已经把发布线判给 7.3 线，6.18 线只出构件。
   所以「退役」不是新增一条限制，而是把**既有的事实升级成显式的状态** —— 删掉
   6.18 线的一切，等于删掉一段**仍然有人引用的历史**（最后一批 Release 的出处、
   `skd840n_…` 标签前缀的含义、`archive/*` 标签）。
2. **6.18 专属资产与 7.3 线有四处耦合**，先处置才不打断 7.3 构建。

### 四处耦合

**① 板级层与 6.18 驱动代同处一个目录。**
`kernel-overlays/` 里同时装着两样东西：7.3 线要拷的板级文件（设备树、Unim NAND
驱动、DSA transport-VID 头），和 7.3 线**绝不能**拷的 6.18 驱动代。所以
`tools/apply-sk-overlay-73.sh` 是**从两个目录里读、再从第一个目录里挑出来**的。
直接删掉 `kernel-overlays/`，会连带把 7.3 线的板级层一起删掉。

**② Uni SerDes PHY 这个 6.18 的文件，7.3 线一直在用。**
排除项写的是 `./drivers/net/phy/zte`，而这个文件一直躺在 `drivers/phy/zte`。
于是那条排除**从来没排除掉任何东西**，而本该证明「6.18 的 PHY 没进 7.3 树」的
检查，看的是一个谁也不写的路径。文件一直在树里，7.3 线一直带着它编译、一直带着它
上板跑。它也**不能删**：树自带的 7.3 PHY 只带厂商的 10G profile，本仓库这份带的是
**从板子上量出来的 49 词 1G profile**（`docs/17`）。`docs/17` 记着板上那次启动的
原话：`zx279133-uni-serdes 16100000.phy: Uni SerDes 1G inherited ... image differs
in 0/49 word(s)`，紧接着 `zx279133-eth ... eth0: Link is Up - 1Gbps/Full` ——
**这份 PHY 就是 eth0 在 1G 上起来的那一个**，去掉它，7.3 线就没有这份 1G profile 了。
所以它是「7.3 线要留、但住在 6.18 的目录里」的那一个。

**③ 版本锁 `configs/sk-d840n-stable.json` 是 7.3 线的门禁要读的。**
`tools/check-sk-release-line.py` 从两份锁里读两条线的版本：发布正文里必须出现本线的
版本，且**不许出现另一条线的版本**。删掉 6.18 那份锁，这条门禁就没有「另一条线是哪个
版本」可读了。

**④ 两条「两边都跑、但都不是自己的」测试文件。**
`tests/test_sk_kernel.py` 每一行都在测 6.18 的 prepare 工具（锁、下载、打补丁、
rebase）—— 7.3 线跑它，等于跑一个自己不用的工具的测试；而里面唯一关于**另一块板**
的东西（SR1010 自己的 6.18 内核版本）在文件被删之后**就没有守门人了**。
`tests/test_sk_tcp_optimization.py` 是一个文件两件事：7.3 线的发布条件（关于这条线）
和 6.18 驱动的 TX 契约（不关于）。

---

## 三、处置：三步

### 第一步：板级层迁目录，删掉 6.18 那一代（提交 `da88af42`）

- 7.3 线要的一切搬进 `kernel-overlays-73/`：四个板级文件（设备树与它的 Makefile、
  Unim SPI-NAND 驱动、DSA transport-VID 头）**加上** Uni SerDes PHY —— 也就是耦合 ①②
  的处置结果。板级层从此**只有一个目录**。
- 6.18 世代的 `reference/6.18/zx279133-np.c` 作为**冻结参照件**存到 `reference/6.18/`。它与被删
  的那份**逐字节相同**（blob `754ca6906fdff5efacf3fe0d8e18a5d2dfa7d220`），
  但**不参与任何构建**：`tools/check-sk-9132-sdt-set.py` 拿它当**对照物**
  （门禁自带一份厂商表集，等于什么都没证）。
- `tools/apply-sk-overlay-73.sh` 改为**只 tar `kernel-overlays-73/`**；比对从写死
  8 个文件改成**全量动态枚举 + 逐字节 `cmp`**（旧版只比 8 个文件，板级层自己的文件
  一个都没比）。
- `.gitattributes`、`tools/prepush.py` 及若干工具与测试改指新目录。

### 第二步：归档两个工作流（提交 `f12d0418`）

- `.github/workflows/build-sk-d840n.yml` 与 `.github/workflows/diagnose-config.yml`：
  **去掉 `push:` 触发**（只留 `workflow_dispatch`），**删掉 build 与 bootweb 作业**，
  改成两个作业：
  - `retired`（名字 `retired (6.18)`）：打印退役说明，然后跑**三个仍然适用的门禁**
    —— `tools/check-sk-release-line.py`、`tests/test_sk_workflows.py`、
    `tests/test_sk_release_line.py`；
  - `check-led-gates`（名字 `LED CI regression`）：跑共享的 LED/DTS 门禁。
- `tools/check-sk-release-line.py`、`tools/check-sk-workflow-paths.py`、
  `tests/test_sk_workflows.py`、`tests/test_sk_release_line.py`、
  `tests/test_sk_workflow_paths.py` 相应改写。
- **删除 6.18 专属源码与门禁**（清单见第五节）。
- 归档后的 `.github/workflows/build-sk-d840n.yml` **文件本身留着**：一份没人看得见的
  退役，没人会相信。它同时是「这条线是什么」的记录，也仍可手动跑。
  它的 `env` 块也留着 —— 发布线门禁从**归档工作流自己的 `KVER`** 里读另一代的
  版本号（门禁自带版本号，对一条线是对的，对别的线就是错的）。

### 第三步：共享用户态门禁与 bootweb 候选包迁到 7.3 线（提交 `26089d8f`）

6.18 线的 build 作业是**一部分共享门禁唯一跑过的地方**。它一删，那些门禁就会
**静默地不再运行** —— 而没人会注意到，因为「没跑」和「跑过」在日志上长得一样。
所以这一步把这些门禁接到 7.3 线上。

**防止门禁静默消失的守门**：

- `tests/test_sk_workflows.py` 新增 `MIGRATED_GATES` 清单，逐条断言这些门禁
  **确实出现在 7.3 线的工作流命令里**。清单从这条线上取（`check-gates` 与 `build`
  两个作业的命令拼起来），不是从某个副本抄 —— 少一条就红。
- `tools/check-sk-workflow-paths.py` 兜底断言「工作流跑到的每个仓库文件都在
  `paths:` 里」，否则改了它不会触发构建，等于这个门禁从此没人跑。
  **没有 `push:` 触发的工作流跳过这条检查**：没人能启动的工作流，`paths:` 列表
  没有意义。

---

## 四、迁移映射表

| 门禁 | 7.3 线上的位置 |
| --- | --- |
| `tests/test_sk_pon_contract.py` | check-gates |
| `tests/test_sk_pon_firstboot.py` | check-gates |
| `tests/test_sk_pon_theme.py` | check-gates |
| `tests/test_sk_lan1_led.py` | check-gates（7.3 原本就在 build 作业里带 `--dtb` 跑） |
| `tests/test_sk_lan1_phy_led.py` | check-gates |
| `tests/test_sk_led_probe.py` | check-gates |
| `tests/test_sk_serdes_diag.py --require-compiler` | check-gates |
| `tests/test_sk_offload.py` | check-gates |
| `tests/test_mtd_rw.py` | check-gates |
| `tests/test_sk_pon_ui.js`、`tests/test_sk_led_ui.js` | check-gates（新增 node 22 运行时） |
| `tests/test_sysupgrade.py` | build 作业（用固件 venv 的 python，因为要 zopfli） |
| `tests/test_sk_pon_host.sh` | build 作业（要 Rust 1.96.1 的 cargo 与 gcc） |
| `scripts/check-sk-d840n-ucode.sh` | build 作业（要 cmake 与网络） |
| `scripts/check-sk-d840n-management.sh` | build 作业，镜像产出之后 |
| `tools/check-sk-offload.py --kernel-tree` | build 作业，Prepare the Linux 7.3.4 tree 之后 |
| `tools/check-sk-offload.py --kernel-config` | build 作业，合并 config 之后 |
| `tests/test_sk_led_triggers.py` | build 作业，板级层落进树之后（`--tree "$KERNEL_TREE"`） |
| bootweb 候选包作业 | 7.3 线新增 `bootweb` 作业（windows-2022，无 `needs`，新增 `workflow_dispatch.inputs.bootweb` 布尔输入；push 时总是跑，手动时要勾上） |

**bootweb 为什么单开一个作业**：它不需要内核、不需要 OpenWrt 树、不碰板子。
固件构建失败不该把候选包一起带走，候选包也不该把固件构建拖住。

---

## 五、被删的文件

**41 个文件**，全部随 6.18 线一起退役。

**配置与补丁**

- `configs/sk-d840n-stable.json`
- `kernel-patches/6.18.55-nf-flow-table-offload.patch`
- `kernel-patches/6.18.56-nf-flow-table-offload.patch`
- `kernel-patches/6.18.56-spinand.patch`
- `kernel-patches/6.18.56-spinand-qe-prerequisite.patch`

**工具**

- `tools/prepare-sk-kernel.py`
- `tools/macrocheck.py`
- `tools/test-macrocheck.py`
- `tools/check-sk-kconfig.sh`

**门禁与夹具**

- `tests/test_kernel_version_single_source.py`
- `tests/test_kernel_version_single_source.sh`
- `tests/test_sk_lan1_power.py`
- `tests/sk_lan1_power_harness.h`
- `tests/fixtures/phy-core-power.inc`
- `tests/test_sk_led_kconfig.py`
- `tests/test_sk_kernel.py`
- `tests/test_sk_tcp_optimization.py`
- `tests/sk_tcp_harness.h`

**整个 `kernel-overlays/` 目录（23 个文件）**

- `kernel-overlays/arch/arm64/boot/dts/zte/Makefile`
- `kernel-overlays/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts`
- `kernel-overlays/drivers/mtd/nand/spi/unim.c`
- `kernel-overlays/drivers/net/ethernet/zte/Kconfig`
- `kernel-overlays/drivers/net/ethernet/zte/Makefile`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-idm.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-lan.h`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-lan1-led.h`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-mac.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-main.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-netdev.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-np.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-omci-wire.h`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-omci.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-pon.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-rgmii.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-switch.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133-tm.c`
- `kernel-overlays/drivers/net/ethernet/zte/zx279133.h`
- `kernel-overlays/drivers/net/ethernet/zte/zxpon.c`
- `kernel-overlays/drivers/net/ethernet/zte/zxpon.h`
- `kernel-overlays/drivers/phy/zte/phy-zx279133-uni-serdes.c`
- `kernel-overlays/include/net/dsa_zx279133_rtl8372n.h`

**另外** `.github/workflows/diagnose-config.yml` **不是被删，是被归档**：它诊断的是
6.18 的内核树、用 6.18 的版本锁准备、叠加 6.18 的驱动树 —— 这些都没了，
**一个不能复现自己所诊断之树的诊断不是诊断**。它现在同样只留 `workflow_dispatch`，
只报告 6.18 线当时是什么。7.3 线自己的诊断在
`.github/workflows/build-sk-d840n-73.yml` 里。

---

## 六、被保留的资产，以及为什么

| 资产 | 为什么留 |
| --- | --- |
| `reference/6.18/zx279133-np.c` | 6.18 世代的 9132 交换机驱动。`tools/check-sk-9132-sdt-set.py` 拿它当**对照物** —— 门禁自带一份厂商表集，等于什么都没证。冻结为参照件，**不参与任何构建**。 |
| `tools/check-sk-offload.py`、`configs/sk-d840n-offload.config` | 两条线共用的用户态资产，7.3 线仍在用（见第四节的两处调用）。 |
| `tools/jffs2names.py`、`scripts/configure-sk-d840n.sh`、`overlays/` | 两条线共用的用户态资产，7.3 线仍在用。 |
| `tests/fixtures/sk-73-artifact-files.txt`、`.github/workflows/build-sr1010.yml` | 另一块板（SR1010）的东西，不动。SR1010 的 `KVER == 6.18.38` 守门搬到了 `tests/test_sk_workflows.py`（那里正是检查退役这件事的地方）。 |
| `.github/workflows/build-sk-d840n.yml`（归档后） | 留着，作为「这条线是什么」的记录，也仍可手动跑。它的 `env` 块是发布线门禁读「另一代版本号」的地方。 |

---

## 七、回滚

**三个提交都是普通提交，`git revert <sha>` 即可**：

- `da88af42` —— 板级层迁目录；
- `f12d0418` —— 归档两个工作流、删 6.18 专属源码与门禁；
- `26089d8f` —— 共享用户态门禁与 bootweb 候选包迁到 7.3 线。

**但回滚不是一键的**，原因有三：

1. **顺序有讲究。** 第二步删掉了 `kernel-overlays/`，而第一步把 apply 脚本改成**只读**
   `kernel-overlays-73/` —— 所以必须**先回退第二步、再回退第一步**；反过来，
   `kernel-overlays/` 还没回来，apply 脚本就先退回去找一个不存在的目录了。
2. **第三步与前两步会冲突。** 第三步改了 `tests/test_sk_workflows.py`（加
   `MIGRATED_GATES`），而第二步也改过同一个文件 —— 回退时要手工解冲突。
   另外，**先回退第三步会让 bootweb 候选包在 7.3 线上消失**，而 6.18 线那边的
   bootweb 作业已经随第二步归档了：想保住候选包，第二步必须先回退。
3. **要回到「6.18 线仍可构建」，光 revert 不够。** 归档的工作流要**恢复 `push:`
   触发**，删掉的文件要取回来。单个文件可以从退役前的提交里取，例如：

   ```sh
   git show f12d0418^:kernel-overlays/drivers/net/ethernet/zte/zx279133-np.c
   git show f12d0418^:configs/sk-d840n-stable.json
   ```

   `git show <commit>:<path>` 只能**读出内容**，要放回工作树得再写回去；
   整棵树用 `git checkout f12d0418^ -- kernel-overlays/`。

   而 6.18 线「仍可构建」的完整含义还包括：6.18 的 prepare 工具、版本锁、稳定补丁
   与那些 6.18 专属门禁**全部回来**，以及 `tools/check-sk-release-line.py` 重新去读
   6.18 那份锁（而不是归档工作流的 `env`）。

---

## 八、遗留项与风险

1. **6.18 线最后一批 Release 仍在 Releases 页上，作为存档保留。** 这是**有意**的
   存档，不是漏清理。要动它，得先确认没人再从那儿取 6.18 的固件。
2. **归档线的 `check-led-gates` 作业仍会跑共享 LED 门禁。** 归档不是「什么都不跑」：
   那道作业还在，只是不再被 push 触发，只能手动跑。共享 LED/DTS 门禁在 7.3 线的
   `check-gates` 里也有，所以门禁本身没有丢。
3. **`scripts/check-sk-d840n-management.sh` 在 7.3 线上是首次实跑，需要 CI 复核。**
   它按 `build_dir` 下名为 `root-zte` 的目录和 `firewall4-*` 目录来找东西，
   这两条假设是**按 6.18 线的镜像布局写的**；7.3 线的镜像目录名、内核 release 路径
   若不同，这道门会在找文件时失败，而那**不代表镜像坏了**。首次实跑要人看一眼
   失败是「布局不同」还是「管理面真的缺件」。
4. **SR1010 仍是另一条独立的 6.18 线，不受本次退役影响。**
   `.github/workflows/build-sr1010.yml` 照旧构建它自己的 6.18.38 内核。
   本次退役只针对 **SK-D840N 这一块板** 的 6.18 线。
5. **`reference/6.18/` 是冻结参照件，不许改。** 改它等于换掉对照物，
   门禁会开始拿一个改过的副本比自己 —— 那就等于什么都没证。
   `reference/**` 在 7.3 线的 `paths:` 里，所以改它会触发一次构建，这是对的。
6. **README 已跟上，但 `tests/` 下有一批死脚本仍在读 6.18 线的工作流。**
   README 与文档索引已经改成一条线（见同一批里的 `docs(retire)` 提交）。但 `tests/`
   里有一批更早轮次留下的脚本（`test_gate_endtoend.sh`、`test_eth0_reachability.sh`、
   `test_release_body_claims.sh`、`test_zrec_contract.py`、`regress_round_backup.sh` 等）
   仍然读 `.github/workflows/build-sk-d840n.yml`，其中几个还写死了 `/mnt/c/...`
   这样的 WSL 绝对路径。**没有任何工作流调用它们**，所以它们不是门禁，只是死代码 ——
   归档之后它们读到的那个文件里已经没有 build 作业了，真去跑它们会红。删它们是另一件事，
   不在本次范围内。

---

## 相关文档

- `docs/109-the-release-line-and-the-remote-cleanup-20261127.md` —— 发布线的上一轮决策与远端清理。
- `docs/101-the-7-3-4-baseline-and-the-migration-surface-20261122.md` —— 7.3 线的起点与迁移面；第六节记了本次退役的边界与遗留项。
- `docs/17-9132-dsa-ports-and-ci-tree-identity-20261021.md` —— 那份 1G profile 的来源与板上实测。
