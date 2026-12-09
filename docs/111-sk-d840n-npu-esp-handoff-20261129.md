# SK-D840N NPU ESP 卸载交接

> **后续状态更新（7.3.8 发布线）**：独立加密引擎侧已合入完整的 **32-slot 异步 Linux Crypto API 驱动**（`kernel-overlays-73/drivers/crypto/zx279133-ipsec.c` + `kernel-patches/7.3-local/550-sk-zx279133-ipsec-crypto.patch`，经 `configs/sk-d840n-offload.config` 启用 `CONFIG_CRYPTO_DEV_ZX279133_IPSEC=y`），支持 AES-CBC/CTR/GCM/authenc/HMAC，且实测确认硬件 **GCM 模式码为 `0x14`**（并非下文历史推测的 `0x16`）。NPU 侧 XFRM `packet offload` 仍维持下文 7 条阻塞／3 条待查线索的机器门禁结论。原 6.18 线工作流 `build-sk-d840n.yml`、`diagnose-config.yml` 及 `docs/112-the-6-18-line-is-retired-20261129.md` 均已删除，`reference/6.18/` 已更名为 `reference/vendor-9132-sdt/`。

交接日期：2026 年 11 月 29 日（当日续作修订）。仓库：`ci-build-repo`，分支 `main`，本机 `HEAD` 为 `3864615a`。**双向 NPU ESP 卸载尚未实现。** 详细地址、反汇编和实机记录见 [bring-up notes](111-ipsec-port-bringup-notes.md)；[最初的加密引擎计划](111-the-ipsec-crypt-engine-port-20261128.md)是参考资料，不等于已完成的 NPU 方案。

> **2026-11-29：6.18 线已退役** —— 不再维护、不再构建、不再发布；7.3 线与 `main` 是唯一的维护线与发布线。下文提到的「6.18 overlay」不再参与任何构建：那一代作为冻结参照件留在 `reference/vendor-9132-sdt/zx279133-np.c`，**不编译、也不拷进任何树**。下文说「把 6.18 overlay 已有的 console 搬进 7.3 线」的那一步**已经做完**（`kernel-patches/7.3-local/280-sk-9132-nppt-console.patch`，console 已在板上可用，见上文第 11、12 条）。原 6.18 工作流 `build-sk-d840n.yml` 已从仓库删除。

## 交付标准

首版走 Linux XFRM `packet offload`，支持 IPv4 隧道、AES-GCM-128、128 位认证标签；明确拒绝 ESN、NAT-T 和分片卸载。Linux 负责安装、删除和清理 SA 与策略，可以处理异常；稳态不能逐包由 CPU 发 AEAD 请求。错误认证、错误 SPI、重放或状态更新失败时，不得放行明文或计作成功。独立加密引擎的 Crypto API 加速、软件 ESP、NPU 转发已加密报文均不算交付。

## 已验证与未验证

| 项目 | 证据与结论 |
| --- | --- |
| 引擎的 GCM 能力 | 厂商手册的整机表把 `ipsec@12000000` 列为 AES（ECB／CBC／CTR／CCM／**GCM**）、SM4、DES/3DES、HMAC；`NPU_MCODE.md` 对 `zxic_crypt` 列同一组，并注明没有 ChaCha20 与 Poly1305。工厂模块里有 `gcm(aes)`、`rfc4106(gcm(aes))` 字符串，但只注册 `ccm(aes)` 与 `authenc(hmac(md5),cbc(aes))` 两个 AEAD，**没有人驱动过 GCM 模式**，其模式码仍未定。 |
| 独立加密引擎 | 本板 RAM 诊断镜像通过 AES-ECB 加解密已知答案；两个完成报文描述符的 `PD+0x1e` 都读到 `0xffff`，并记录两个 `zx279133-ipsec` 中断。没有验证硬件 GCM、ESP 或由 PPU 持有的完成路径。 |
| NP 的能力边界 | 按厂商指令参考（手册 4.2–4.5）逐条核对：PPU 的写操作只有包头窗口、key 区、索引缓冲三处，**没有任意总线写，也没有加密指令**；一个线程只有 256 字节缓冲，DPI 通道只回 16 字节；指令 RAM 12,288 字、原厂主程序占 5,166 字，余 7,040 字，而实测 GHASH 模型每包要约 590,320 条建模指令（83.9 倍）。机器可查：`tools/check-sk-ppu-esp-capability.py`。 |
| NP 的既有行为 | 原厂驱动把 IPv4 ESP/AH 按 `ACTION_REASON_IPV4_ESP`、`ACTION_REASON_IPV4_AH`、`ZX_TM_TRAP_ESP_OVER_V4` 送 CPU，`ffe.ko` 再交给 `xfrm4_rcv`。本板 SK-D840N 微码只用 idx 97、stat 112、hash 20 三种查表，不用 dpi／ptr／ins／glock。 |
| 厂商 ESP 路径 | 两套原厂内核的可见路径仍由 Linux XFRM 调用 AEAD；发送侧 `ipsec_up_send` 在 `esp_output_done` 之后。SG350H 检查到的 PD1 完成也由 CPU 读队列、返回 credit。没有找到从 PPU 提交 QC 或认证成功后回注 NPPT 的证据。 |
| NP 到加密引擎的硬件通道 | 原厂 NP 驱动把 SMCT（查表引擎前的调度器）的 **29 条通道**逐条列出：PPU 侧只有 `smct2ppu_{logic,rd,wb}_*` 与三个 `ppu2smct_*` 响应，下游只有 spa／sipc／ssch／odma／dma／idm／sopc／uopc／se（查表引擎）。**没有任何一条通道指向加密引擎**，NP 既提交不了 PD，也敲不了门铃。 |
| 加密引擎的硬件描述符 | 工厂模块的调试打印给出硬件 PD 的 29 个字段：`decrypt_sn@0x14`、`spi0@0x18`、`spi1@0x1c`、`khb_addr@0x24`、`bb_size@0x30`、`qid@0x38`、`total_len@0x3e` 等。**引擎硬件本身带 SPI 与序号**，有能力按 SA 自己做 AEAD；缺的是谁把包喂给它。 |
| 厂商 NP 侧的 IPsec 实现 | `driver_ipsec_up_send`／`idm_ipsec_dn_send` 调用 `g_idm_tx_queue_num`、`dump_desc_tx`、`kfree_skb`，把 skb 交给 CPU 发送队列；`aes_encrypt_ctx` 用 `crypto_ft_tab`（软件 T 表 AES）。**厂商那条 IPsec 通路是软件实现**，从不向引擎提交包。 |
| 交换机侧的解密迹象 | 工厂模块的寄存器描述数据里出现 `DN_PORTID_TABLE` 表与 `PORT_ID_AES_EN` 字段，但**该段数据没有任何代码引用**（`.rodata` 0x12b00–0x12f40 的引用数为 0，而相邻的 0x12f50 起都有引用），属于生成式描述块，不是运行期功能。真正在运行期被引用的是动作原因表：`USDF_ACTION_REASON_IPSEC_LOOKUP_MISS_AFTER_DECRYPT`（解密后再查表未中）就在 `idm_ipsec_dn_send` 用到的表里。**交换机侧存在解密后再查表的处理模型**，但"不经 NP 的硬件解密通路"目前只是设计线索，不是已证实的功能。 |
| 板子自己的端口命名空间 | 2026-11-29 物理断电后在 U-Boot 里读出 `spa_port_attr_op help` 的完整回答：端口 MEMID 命名了 64 个端口号里的 22 个（`PON0=0`、`SMAC0..3=1..4`、`XMAC0=5`、`XMAC1=6`、`RGMII1=7`、`LOOP_SOPC=8`、`XMAC_B=10`、`PON_PTL=12`、`PON1=14`、`CPU=15`、`WIFI0=16`、`WIFI33=48`、`WOE0..5=49..54`、`VIR_ERR_PORT=63`，外加 `PKT_TYPE_TABLE=64`），端口属性共 74 项（`TLB_VLD=0` 到 `LLC_EN=73`）。**两份名单里没有任何加密引擎**：没有 AES 端口、没有安全端口、没有承载密码算法的属性。与厂商 Linux 驱动打印的表一致。但 64 个端口号里有 42 个没有名字（9、11、13、17–47、55–62），硬件寄存器地址也无法离线推出，所以「板子没有命名加密目的地」不等于「硬件没有」。 |
| AES 端口 id 字段的位置 | 工厂模块里那块「生成式寄存器描述」（`.rodata` 0x12b00–0x12f40，运行期零引用）被解出来了：`DN_PORTID_TABLE` 与 `PORT_ID_AES_EN` 各出现两次，字段宽 1 bit，两个候选位置分别是「表基址 0x00001000、字段偏移 0x00001000」和「表基址 0x08000000、字段偏移 0x00010000」。**描述只给位置，不给取值**：哪个端口号代表加密引擎，模块里没有。第二次 U-Boot 会话在复位态读了 NPPT+0x1000（是一张指针表，不是端口 id 表）、NPPT+0x2000（全是 0）、NPPT+0x8000（0x68000000，SPA 窗口寄存器）；复位态交换机没被配置，这个字段的值只在内核里表被写好之后才存在。**2026-11-29 第三次断电后已在运行态读到：**候选一（基址 0x00001000＋字段偏移 0x00001000 ＝ NPPT+0x2000）在交换机表被驱动写好的运行态读回 **0**（复位态也是 0，但那时说明不了任何事）；候选二（基址 0x08000000＋字段偏移 0x00010000 ＝ 0x08010000）落在 NP 自己 16 MiB 窗口之外——工厂 DT 与 7.3 树都是 `reg = <0x0 0x19000000 0x0 0x1000000>`——板上读不到，工厂 DT 里 0x08000000 也没有节点。 |
| 运行期读取这条路 | **已通。** `kernel-patches/7.3-local/280-sk-9132-nppt-console.patch` 把 6.18 overlay 已有的 console（`reg`／`regs`／`r`／`w`／`eg`／`es`）与 ERAM 读侧搬进 7.3 线；2026-11-29 第三次断电后 RAM 起 r7 镜像，板上 `/sys/kernel/debug/zx279133-9132` 已可用，读出 **41 张 ERAM 表**（id／基址块／每项位数）、**16 个块的活动端口属性字**与若干表项（flood 组表 0x1f 已分配但为空，两比特表 0x18 已写入）。通道的边界也一并量到：SPA 间接窗口的命令字是 `READ｜mem_id<<20｜addr`，硬件只解每块约 32 个字的地址字段；NP 窗口是 0x19000000 起的 16 MiB。厂商 4.19 的 `/proc/pon`（`tm_debug`）仍不在镜像里，但本树已有自己的 console。**2026-11-29 第四次断电后，这套 console 已经进了 flash**：kernel 分区写入的是 r3 uImage（r2 的生产配置＋280 补丁），冷启动后 `/sys/kernel/debug/zx279133-9132` 在位，读出的 41 张 ERAM 表与 RAM 诊断镜像逐项一致。 |
| 微码版本 | `cnjn/zx279133_npu` 固定提交 `65436a3383e5e64e9caf30debcd660313d2afaef` 的 `mcode_intel.named.s` 重汇编后，与 SG350H 内核中 103,456 字节的微码逐字节相同；`mcode_133.named.s` 是另一版。两份不能互换实验结果。 |
| 核心 SDT | SG350H 有 71 项，本板有效驱动有 56 项；31 个同 ID 的描述符冲突，3 个相同描述符的 ERAM 基址也不同。`0x00` 在 SG350H 从 `0x3000` 起，在本板从 `0x6201` 起；`0xc0` 不在任一静态核心表。提取结果只作离线参考，不整表覆盖。 |
| `lkup.op19` | 57 条都能逐字节往返，54 条编码 ID 为 `0xc0`、3 条为 `0`，无一可按相邻指令直接定位到本板。4 条位于快速哈希命中分支，不能当作加密提交。公开实验 88 的裸 opcode 探针破坏了 IDM 送 CPU，重载原微码未恢复；不要重做随机注入。 |
| DPI `op6` | SG350H PC 3339 的请求可由 `h3+28`、`h3+64` 和当时的 `h1+16` 重建；窗口中的 `h1+16` 不等于固定线缆偏移。PC 3359、3362 把名义结果 `r40..r43` 写入包窗口，PC 3365 写的是另一个寄存器 `r44`。公开实验 97 的 25 个请求没有一个返回与已知长包载荷完整匹配。该实验没有执行原 PC 3339，不能排除其描述符派生键。 |

**板卡边界：**2026 年 11 月 29 日物理断电后上电，做了两次 U-Boot 只读会话（第一次读端口命名空间与几个寄存器，第二次读 NPPT 窗口的候选地址），每次都以 `run bootcmd` 把板子交还系统。**第四次断电后，板子跑的是 flash 里的 r3 镜像**：kernel 分区已写入带 9132 console 的 uImage（**只写 kernel**，dtb 与 rootfs 未动；套件里的 dtb 与板上原有 dtb 逐字节相同），冷启动后 `/sys/kernel/debug/zx279133-9132` 在位、41 张 ERAM 表与 RAM 诊断镜像逐项一致，KAT 通过、`ecb-aes-zx279133` 在 `/proc/crypto` 里，rootfs（jffs2）挂载正常、init 起来。四轮都没有做 NPPT 转发或 XFRM 测试。

## 本轮（2026-11-29 续）新增结论

1. **NP 侧路线在当前硬件与微码下走不通，三条互相独立的理由都有数字：**没有任意总线写（写不了加密描述符、敲不了门铃）；载荷只有 256 字节窗口（读不到要加密的载荷）；指令容量差 83.9 倍（塞不下软件 GCM）。这不等于"物理上不可能"：它只说明**现有 ISA 与现有微码**做不到，需要新的硬件通道或新的微码模型。
2. **加密引擎具备 AES-GCM 硬件原语**，但工厂从未驱动过 GCM 模式，模式码与上下文布局未知。这是目前唯一有硬件支撑的原语。
3. **模式码的来源已定位：**算法表项是 `{u32 type; u32 mode; char name[]}`，步长 0xa8，起点 `.data+0x2c450`；已知 (1,0x22) xcbc、(1,0x21) ccm、(2,0x15) authenc(hmd5,cbc)、(2,0x12) cbc，另加 0x13=ECB、0x11=CTR。模式字节落到 KHB 的第 1 字节，队列模式落到 QC+0x04。
4. **本机构建路径已打通：**QEMU 构建机（`127.0.0.1:22283`，用户 ubuntu，密钥 `$TEMP/sk-d840n-ipsec-7.3.4/builder_ed25519`）里有 aarch64 交叉编译器、已构建的 7.3.4 内核树 `~/kbuild-ipsec`，以及产出 R6–R10 实机结果的外部模块配方 `~/sk-ipsec-live`。本机无 arm64 交叉工具链，内核树也未配置，所以本机不能出模块。
5. **NP→加密引擎的硬件闭环在工厂设计里不存在，而且双向可查：**SMCT 的 29 条通道没有任何加密目的地；厂商自己的 IPsec 通路是软件（`crypto_ft_tab` 的 T 表 AES）并把缓冲交给 CPU 发送队列。这条与前三条理由互相独立，是从厂商自己怎么做的这一侧得到的。
6. **引擎硬件带 SA 语义，缺的是喂包的人：**硬件 PD 有 `spi0`／`spi1`／`decrypt_sn`，KHB 构造器里有 `ccm gcm gmac` 的 AAD 路径。引擎能自己按 SPI 跑 AEAD，但没有任何硬件通路把包自动送进它的队列。
7. **GCM 模式码收敛到一个候选：**KHB 第 3 字节是模式字节，写入前紧邻 `cmp w26, #0x16`；0x16 与已知的 0x21(ccm)、0x22(xcbc)、0x15(authenc)、0x13(ECB)、0x11(CTR) 同族。**仍未证明 0x16 就是 GCM**，要一次硬件已知答案才能定。
8. **交换机侧有一条设计线索，但证据要分层看：**`PORT_ID_AES_EN` 这个名字只存在于工厂模块的生成式寄存器描述块里，**运行期没有任何代码引用它**；而"解密后再查表未中"这个动作原因是运行期真在用的（`idm_ipsec_dn_send` 读它所在的表）。所以"交换机曾设计过不经 NP 的解密阶段"有据，"这条路今天还在"没有据。要定案只能上板读寄存器。
9. **上板之后，这条线索被削弱了一层：**板子自己的命名空间（端口 MEMID 与 74 项端口属性）里没有任何加密引擎端口或属性，与厂商 Linux 驱动打印的表一致；同一会话还读到 `IDM+0x2c8 = 0x00112233`，即厂商 blob 声称 `idm_init` 写入的 bits[29:24]=0x12 在硬件上并不存在，厂商对自己驱动的说法在这块板子上不成立。但 64 个端口号里有 42 个未命名，陷阱管理器内部的 `DN_PORTID_TABLE` 也不在这个命名空间里，所以「不经 NP 的硬件解密」既没被证实，也没被排除。
10. **第二次断电把线索从「一个名字」推进到「一个地址」：**工厂模块的生成式寄存器描述解出来后，`PORT_ID_AES_EN` 是 `DN_PORTID_TABLE` 里 1 bit 宽的字段，落在两个候选位置（表基址 0x00001000／字段偏移 0x00001000，表基址 0x08000000／字段偏移 0x00010000）；描述**不**给取值。复位态读不到值（候选处是指针表或全 0），运行态又缺读取通道：厂商 `tm_debug` 不在镜像里，7.3 线没有 9132 console（bench 那套 `reg`／`eg` 因此用不了）。**下一步是一个有界的驱动改动**：把 6.18 overlay 已有的 console（`reg`／`regs`／`eg`／`es`）搬进 7.3 线，再起一个 RAM 镜像读那个字段——表里有代表加密引擎的端口号就是通路存在的证明，读到 0 就是不存在的证明。
11. **第三次断电把「一个地址」变成「一个读数」：**console 搬进 7.3 线并上板读数之后，AES 端口 id 字段两个候选里**可读的那个**（NPPT+0x2000）在交换机表已写好的运行态**读回 0**（复位态也是 0，但那时说明不了任何事）；**另一个候选在 0x08010000，落在 NP 自己 16 MiB 窗口之外**、也不在工厂 DT 的任何节点里，板上根本读不到。板子还第一次说出了自己的表：41 张 ERAM 表（id／基址块／每项位数）、16 个块的端口属性字（四个网口与 XMAC0 是 `0x96040001`，CPU trap 是 0），没有任何一处指向解密阶段。**交换机侧那条线索现在只剩一个读不到的地址**：不再是「不知道在哪」，而是「不在任何映射里」——要定案要么扩大窗口（工厂 DT 自己都没这么做），要么给交换机块空间另找一条通路。**门禁相应从 6 条阻塞变 7 条**：新增的那条是「可读的候选在运行态读回 0」。
12. **console 已经进了 flash，板子跑的就是带它的镜像：**2026-11-29 第四次断电后，kernel 分区写入 r3 uImage（r2 的生产配置＋280 补丁，只写 kernel，dtb 与 rootfs 未动），回读校验 `8123c714` 与刷机脚本自己的期望一致，`mk=DONE-kernel`；`run bootcmd` 从 flash 起内核，`Image Name: SK-D840N 7.3.4 IPsec 9132 consol`、checksum OK、`Linux version 7.3.4 ... #13 SMP PREEMPT Sun Nov 29 04:52:49 UTC 2026`，KAT 通过并注册 `ecb-aes-zx279133`（`/proc/crypto` 里能数到），rootfs（jffs2）挂载、init 起来，`/sys/kernel/debug/zx279133-9132` 在位且读出的 41 张 ERAM 表与 RAM 诊断镜像**逐项相同**。这一条不改变 7 条阻塞／3 条线索的门禁结论：console 通只说明「能读」，AES 端口 id 字段仍然读不到加密引擎。

## 文件与复现

本地 `3864615a` 只提供可选的 AES-ECB provider；后续完成状态检查、PPU/DPI/SDT 分析脚本和测试尚在工作区，部分是未跟踪文件。接手应保留当前工作区，不能只检出该提交后假定分析工具已经存在。固件样本和诊断镜像在仓库父目录，不随 Git 保存。

- `别的人固件/SG350H-extracted/sysupgrade/kernel.Image` 和同目录 `rootfs/lib/modules/7.3.4/npu.ko`：SG350H 基线。微码在 `kernel.Image` 偏移 `0xb238c0`，SHA-256 为 `056da8ecb66d8aa13248eb974a87b81ad97d96507fc5c526edbe2b98cc992b40`。
- `pon/vendor-modules/{np_133,ffe,switch}.ko`：本机工作区根目录下的原厂驱动基线。`ci-build-repo/overlays-73/target/linux/zte/zx279133/firmware/zte/zx279133/mcode_intel.bin` 是本板用于比较的微码。
- `staging/ipsec-ram-pd-status-20261129/`：已测 RAM FIT 和 `boot-manifest.json`，FIT SHA-256 `4aa98831bf4d7bc9ca761d08f43c5c66a226a0a0c403feff594330823648d9b6`。不要拿它跑转发验收。
- `tools/check-sk-ppu-esp-capability.py`（新增）与 `tests/test_sk_ppu_esp_capability.py`（新增）：把上面第 1 条的三条理由做成机器可查的门禁；解码器没在 PYTHONPATH 上时仍能跑 ISA 与预算两项。本轮又接上工厂侧证据：SMCT 通道、引擎 PD 字段、厂商软件 IPsec 通路，合计 **7 条阻塞**加 **3 条待查线索**：在工厂侧证据之上，又接上板子自己的端口命名空间（板子没有命名任何加密引擎端口或属性＝阻塞；64 个端口号里有 42 个未命名＝待查线索），工厂模块解出来的寄存器描述（AES 端口 id 字段有两个候选位置，但描述不给取值＝待查线索），以及本轮上板的读数（可读的那个候选在运行态读回 0＝新增阻塞）。
- `tools/extract-sk-np-ipsec-strings.py`（新增）与 `pon/np-133-ipsec-strings.txt`（新增）：从工厂模块抽出 841 条与 IPsec 证据相关的可打印串，带 md5／sha256 出处与可复现命令，让门禁在没有 5 MB 模块的 checkout 里也能跑同一批断言。
- `tools/extract-sk-uboot-ports.py`（新增）与 `pon/uboot-port-namespace-20261129.txt`（新增）：从串口日志里切出 2026-11-29 那次 U-Boot 只读会话的原文（按锚点命令选会话，只去掉 relay 的记账标记，不改板子的字），里面是板子自己的端口命名空间与寄存器读数。门禁按 id 序列解析属性表（`MAC_INFO=471_TPID_SEL0=48` 这种「名字带数字、下一个名字也带数字」的粘连必须按序列切），不是按关键词 grep。
- `tools/extract-sk-np-regdesc.py`（新增）与 `pon/np-133-register-description.txt`（新增）：把工厂模块里那块「生成式寄存器描述」解成可读的名单——每个名字和跟在它后面的数字。`DN_PORTID_TABLE` 与 `PORT_ID_AES_EN` 各出现两次，字段宽 1 bit，位置是「表基址 0x00001000／字段偏移 0x00001000」和「表基址 0x08000000／字段偏移 0x00010000」；**描述只给位置不给取值**。
- `pon/uboot-nppt-window-20261129.txt`（新增）：第二次 U-Boot 会话的原文，复位态下的 NPPT 窗口读数（NPPT+0x1000 是指针表、+0x2000 全 0、+0x8000 是 0x68000000）。
- `kernel-patches/7.3-local/280-sk-9132-nppt-console.patch`（新增）：把 6.18 overlay 已有的 9132 console（`reg`／`regs`／`r`／`w`／`eg`／`es`）与 ERAM 读侧 `zx279133_eram_table_get_bits()` 搬进 7.3 线，落在 `/sys/kernel/debug/zx279133-9132`；同时给出 NPPT 窗口的边界常量，使越界或未对齐的偏移被拒绝而不是把板子打挂（这个总线读未映射地址不是读 0，是 fault）。补丁由 `work/patch-280/gen.py` 生成，代码块在 `work/patch-280/snippets/`，**不要再在补丁里手改制表位**。
- `tools/extract-sk-9132-console.py`（新增）与 `pon/sk-d840n-9132-console-20261129.txt`（新增）：把串口日志里这次 console 会话切出来（41 张 ERAM 表、16 个块的端口属性字、NPPT 窗口读数、ERAM 表项），带源日志的 sha256。门禁据此把「可读的候选读回 0」写成阻塞。
- `staging/ipsec-ram-9132-console-r7-20261129/`（新增，在仓库父目录，不随 Git 保存）：带 console 的 RAM 诊断 FIT，SHA-256 `34f8bcd38d86d183d6f3ef1b0d868451c38f2a2d11442cb2f088d3bd23dbfdfa`，crc32 `018c0737`。它的配置来自板子自己的生产 `.config`（带网络栈与 NP／9132 驱动）＋ RAM 专用位；**只读用途，没有 provider 注册，不写任何持久分区**。
- `tools/extract-sk-9132-flash-boot.py`（新增）、`pon/sk-d840n-flash-9132-console-r3-20261129.txt`（新增）、`pon/sk-d840n-flash-kit-run108.txt`（新增）与 `tests/test_sk_9132_flash_boot.py`（新增）：把「刷进 flash」这件事本身做成机器可查的门禁。抽取器从串口日志里切出那一次会话（写入、擦除校验、回读校验、冷启动、console 读数），**板子回读的校验值要与刷机脚本自己的期望记录（`ubflash-expected.txt` 的副本）逐项相等**——两处是不同来源，不是同一个说法说两遍；擦除校验 `f154670a` 则被离线重算成 4096 字节 `0xff` 的 crc32。测试还要求 flash 镜像读出的 41 张 ERAM 表与 RAM 诊断镜像的**逐项相同**，并反过来检查门禁本身：改坏回读校验、写入长度、标志位、provider 计数或表清单，检查器必须报红。
- `.github/workflows/check-sk-ppu-esp.yml`（新增）：一条快速门禁，跑四个测试、门禁本身和重放模型；`paths:` 覆盖它跑的每一个文件和记录结论的每一份文档，并把「7 条阻塞 + 3 条待查线索」写成断言——证据变了而文档没改，CI 会红。它的 `paths:` 面由仓库自己的门禁查：`python3 tools/check-sk-workflow-paths.py --workflow .github/workflows/check-sk-ppu-esp.yml`（这条门禁当场抓到漏掉的 `.gitattributes`）。
- `tools/check-sk-ppu-ghash.py`、`tools/check-sk-ppu-replay.py` 是离线模型。前者的 AES 在主机上执行；后者把认证结果作为输入。两者都不是可加载微码，也不能代替失败路径的实机验收。

从 `ci-build-repo` 执行。解码器取上述固定提交的 `build/npu-re/npisa.py`；下面用本机已有的临时副本，换机时改为接手机器上的实际路径。`$np` 必须是补丁全部应用后的本板 7.3.4 驱动，不要拿旧 overlay 代替。

```powershell
$cache = Join-Path $env:TEMP 'sk-d840n-ipsec-7.3.4'
$env:PYTHONPATH = $cache
$sg = '..\别的人固件\SG350H-extracted\sysupgrade'
$np = Join-Path $cache 'verified-linux-7.3.4\drivers\net\ethernet\zte\zx279133-np.c'
$board = 'overlays-73/target/linux/zte/zx279133/firmware/zte/zx279133/mcode_intel.bin'
python tools/audit-sk-esp-ppu.py $board --sg350h-kernel "$sg\kernel.Image"
python tools/extract-sg350h-core-sdt.py "$sg\rootfs\lib\modules\7.3.4\npu.ko" $np
python tools/check-sk-ppu-dpi-capture.py "$cache\exp97.json"
python tools/extract-sk-uboot-ports.py ..\staging\ctl\serial.log -o pon\uboot-port-namespace-20261129.txt
python tools/extract-sk-np-regdesc.py ..\pon\vendor-modules\np_133.ko -o pon\np-133-register-description.txt
python tools/extract-sk-uboot-ports.py ..\staging\ctl\serial.log --anchor "md.l 0x19001000" -o pon\uboot-nppt-window-20261129.txt
python tools/check-sk-ppu-esp-capability.py $board --factory-strings pon/np-133-ipsec-strings.txt --board-ports pon\uboot-port-namespace-20261129.txt --register-description pon/np-133-register-description.txt --nppt-window pon\uboot-nppt-window-20261129.txt
python tools/extract-sk-np-ipsec-strings.py ..\pon\vendor-modules\np_133.ko -o pon\np-133-ipsec-strings.txt
python tests/test_sg350h_core_sdt.py -v
python tests/test_sk_ppu_dpi_capture.py -v
python tests/test_sk_ppu_esp_capability.py -v
python tools/check-sk-workflow-paths.py --workflow .github/workflows/check-sk-ppu-esp.yml
python tools/extract-sk-9132-flash-boot.py ..\staging\flash-r3\serial-flash-boot-20261129.log --expect pon\sk-d840n-flash-kit-run108.txt -o pon\sk-d840n-flash-9132-console-r3-20261129.txt
python tests/test_sk_9132_flash_boot.py -v
```

`exp97.json` 来自固定提交的 `build/npu-exp/oracle/runs/exp97.json`。如需复验版本一致性，用同提交 `npasm.py` 汇编 `mcode_intel.named.s`，将输出传给审计脚本的 `--sg350h-reference`。

## 接手后的工作顺序

1. **先定方向，再动代码。** 交付标准里的"稳态不能逐包由 CPU 发 AEAD 请求"有两种读法，指向完全不同的实现：A 是 NP 自己完成 ESP（硬件闭环，本轮证据显示在现有 ISA 与现有微码下走不通）；B 是加密引擎在硬件里做 AES-GCM，Linux 以 XFRM 卸载设备的方式一次装 SA、逐包只交出缓冲（这就是标准 XFRM 卸载模型，NP 只当数据面）。需要负责人明确选哪一条，否则后面所有实测的方向都会错。
2. **若选 B，先证明硬件 GCM。** 顺序是：从 `ciper_set_key` 与 `ipsec_key_ic_set` 解出 320 字节 AEAD 上下文的 GCM 布局（key／IV／AAD／ICV 的位置与长度），定出 GCM 的模式码（候选是 0x10、0x14、0x16、0x17、0x18），用 `sk-ipsec-live/module-r*` 那套外部模块配方在构建机上出一个 GCM 已知答案模块，再一次 RAM 启动上板量。离线门禁先行：上下文布局、模式码、往返字节都要能在主机上比对。
3. **若走交换机侧那条路（不经 NP），先补上运行期的读取通道。** 6.18 overlay 的驱动里已经有那个 console（`/sys/kernel/debug/zx279133-9132`，命令是 `reg`／`regs`／`eg`／`es`，读 NPPT 窗口与 ERAM 表），7.3 线没有；把读侧与 console 搬进 `kernel-patches/7.3-local/`（复用 `150-sk-9132-switch-programming.patch` 已有的 ERAM 表簿记），再起一个 RAM 镜像，在表被写好之后读 `DN_PORTID_TABLE` 里那 1 bit：读到一个代表加密引擎的端口号就是通路存在的证明，读到 0 就是不存在的证明。这是唯一能把「不经 NP 的硬件解密」从设计线索变成事实或否证的实验，所以它排在 A 路线之前。
4. **若仍保留 A，先证明同一帧的缓冲区身份。** 采集两帧不同图样的长包，给每帧关联线缆字节、PPU `h3+28`/`h3+64`、PC 3292 当时的 `h1+16`、同一线程的 BP 样本和 DPI 返回。先确认缓冲区归属及采样时序，不用 `h3+28` 直接推 DMA 地址；原厂与本板 7.3.4 的 BMU 池大小和步长不同。用 `check-sk-ppu-dpi-capture.py --descriptor-captures capture.json` 校验请求键和两帧各自完整的 16 字节。同一长包偏移通过只证明读取，不证明写回或加密。**别再做随机微码注入**：实验 88 已经证明裸 opcode 探针会切断送 CPU 的通路且重载原微码也救不回来；任何自写微码都必须给出入口状态、请求路径、结果寄存器和 IDM 恢复办法，再上板。
5. **证据够再接 XFRM、集中上板。** 没有可执行并可审计的数据路径前，不注册 `NETIF_F_HW_ESP`。先完成微码原样往返、ESP 已知答案、完成状态、换钥和队列异常的离线门禁，再在隔离链路用一次 RAM 启动集中验收。双向对照抓包、已认证的硬件完成计数、Linux AEAD 跟踪；分别验错误标签、错误 SPI、重放、换钥、删 SA 和停用硬件。确认稳态没有逐包 CPU 加解密提交、失败不放明文之后，才考虑持久更新。
6. **上板前把本地可复现的部分补齐。** 门禁本身已经进了 CI（`.github/workflows/check-sk-ppu-esp.yml`）：它跑三个测试、门禁本身和重放模型，`paths:` 按仓库的规矩覆盖了它跑的每个文件和记录结论的每份文档，阻塞数也写成了断言——证据变了而文档没改，CI 会红。还没进 CI 的是 `audit-sk-esp-ppu.py` 与 `check-sk-ppu-ghash.py` 两个工具：它们要固定提交的解码器和 SG350H 基线，这个 checkout 里没有，只能在留着那些文件的机器上跑。新工具和测试也还没进版本库。
