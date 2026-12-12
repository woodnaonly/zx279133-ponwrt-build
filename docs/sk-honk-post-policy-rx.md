# SK-D840N Honk：已路由 UDP 报文的实验性 TUN 页交接

**这不是 PPU 直送，不是免 skb，也不是吞吐承诺。** 原来的网卡、DSA、TC、路由和防火墙仍决定报文能否送到 TUN。补丁 630 只在原本就要发往专用 TUN 的报文经过其发送过滤后，尝试早点释放 skb，把同一页的 XDP frame 排进同一条 TUN 队列。用户态读取仍要复制。没有重写流量策略、新增默认路由、装载微码、启用硬件校验和信任、绕过策略、处理加密或修改正式固件配置。

## 路径和拒绝条件

* 使用 SK 的 `rx_hash_v2` 原生语义。仅在驱动先确认 L4 hash（`metadata[3].bit31`）和传输头布局、板级固件与生成头匹配且 CRC 为 `0x4bf7b70b` 的分支中，记录对应原始页首地址；bit30 仅作**拒绝**条件，绝非 TUN 提示位。队列限 0–6，排除 OMCI、WAN、AF_XDP、非活动 LAN/DSA、无替换页、非本池页、回退拷贝、无 hash 或非标准 0x80 收包偏移。地址只作相等比较，不解引用已存指针。没有把这个标记当成代理授权。
* `__copy_skb_header` 清理新副本和克隆的标记，`pskb_expand_head` 和 `skb_scrub_packet` 清除旧标记。原包也拒绝 cloned/shared、非线性、GSO、VLAN、跨命名空间、已重定向、硬件转发标记、部分校验和、非原页及不独占的 page/page-pool 引用。只有明确匹配的**正向** RFC1918 IPv4 客户端临时端口 → 单一真实公网 IPv4 UDP/443 可尝试交接。逐包核对 IPv4/UDP 长度、非零 UDP 校验和与双重校验、TTL、地址及端口；无分片和 IP 选项。此处不是 QUIC 协议鉴别器。应答、DNS、TCP、IPv6、Fake-IP 都不会走这个实验队列分支。
* 只有 TUN 发送路径已选中的一个队列能接收，不按名称寻找或劫持设备。与 620 使用相同的 `tun_zx279133_queue` 存活检查、XDP frame 指针编码、ring 和 TUN 读取/清理器。这里已持有目标队列的生产者锁，**不要**再次调用其内部会取锁的 `tun_zx279133_xdp_xmit`；此版本逐帧入队，未做 NAPI 批量发送。无效或满队列退回原 skb 发送路径，后者本身仍可能在拥塞时丢包。
* 发布前取得一个独立 page-pool 引用，发布成功后原 skb 仍通过 `consume_skb` 交还初始引用；用户读取或队列清空时由 `xdp_return_frame` 交还另一引用，两种次序均可。若发布失败，先交还额外引用并恢复原头部，原 skb 继续由 TUN 唯一持有。不跨轮询保存设备、页池或用户指针。

## 实验接口

仅适用于完全重编的独立 Linux 7.3.8 RAM 镜像；补丁和运行时均**默认关闭**。保留正常版本作为对照。只有对照设备、隔离网络和可回退启动方式均可用时再考虑试验。此变更没有提供独立的一键固件构建开关。实验内核的配置前提为：

```text
CONFIG_ARM64=y
CONFIG_INET=y
CONFIG_ZTE_ZX279133_ETH=y
CONFIG_TUN=y
CONFIG_TUN_ZX279133_XDP=y
CONFIG_TUN_ZX279133_HONK_RX=y
# CONFIG_TUN_ZX279133_XDP_CSUM is not set
```

**ABI 与成本：** 实验选项开启后，`struct sk_buff` 多一个指针，并改变布局。下述 ARM64 最小构建中 sizeof 从 208 B 增至 224 B（含填充），即全系统每个 skb 结构 +16 B，实际分配开销取决于配置和 slab；这不是仅对已登记流收费。必须清理重编内核、BTF、全部内核模块和依赖内核布局的组件，不能混用旧模块。额外校验和生产者锁内检查可能抵消收益。未在同板测得净收益前，不建议开启或发布。

专用用户态进程须先确认普通 TUN 模式、TCX 与出入站隔离策略符合预期，再以所属 TUN 文件描述符、初始网络命名空间下的 CAP_NET_ADMIN 通过本地实验 ioctl 登记。要求 `skhonk0` 已 UP、carrier 正常、MTU 1500、单队列非持久、纯 `IFF_TUN | IFF_NO_PI`，无 virtio/XDP/过滤/背压扩展，板型 `skyworth,sk-d840n`。不登记回包口 `skhret0`。

```c
struct sk_honk_v1 {
    __be32 src, dst;
    __be16 sport, dport;
    __u32 ifindex;  /* skhonk0 的本机序接口索引 */
};
#define SK_HONK_SET _IOW(0xb7, 0x61, struct sk_honk_v1)
```

16 字节（ARM64 请求号 `0x4010b761`）。全零为撤销；非空时禁止覆盖已有登记。只影响该文件的 TX 队列，不安装路由，不代替 Honk 或防火墙。网卡 down 亦撤销登记，关闭文件后不能继承。撤销不清空已排队的数据；换策略或元组前，停止输入并排空或关闭旧文件，再为新的会话重新验证。若其他配置变化使队列不再适用则回退；恢复原状态时未撤销的登记可再次生效，故策略、链路、命名空间和服务变更前都应显式撤销。

`/proc/<pid>/fdinfo/<fd>`（需 PROC_FS）可查看 `sk_honk_ifindex`（0 表示未登记）、`sk_honk_xdp`（成功入队）和 `sk_honk_skb_attempts`（登记时尝试原路径，含可能失败的 skb）。计数随文件生命周期累计。它们不是 PPU 命中数、Honk 代理成功数或硬件卸载计数。

## 可复核的构建与测试边界

* 基于 `5e362e768bc0ec72b46274066ad885424d5233e8`。官方 linux-7.3.8.tar.xz SHA-256 `92e118f37ec9971bb20f91144cc5907fac4af7899f60109681ce2462e0e22eec`。7.3（上游 `31e2ac4ded9c8896c7aefd3dcb9a46ef77440fbd`）39 项，随后 7.3-local 54 项，均为 MANIFEST.json 列出的顺序；各清单 SHA-256 分别为 `8ba482ba2c914c0feb182440555ccd408d21d6548d07733cae284782a99c0e8b` 和 `877f67b85816e30e8dd318b9616741d28e38fd6cde3d1e2624a52294d72840db`（此孤立提交时）。测试解包省略无关 GPU 源文件和大部分文档，补回补丁引用的 DSA 索引。应用前 92 个补丁，复制 `kernel-overlays-73/`、用本仓 `npu-mcode/build_mcode.py --out-header` 生成板级头。对 630 的五个目标文件，独立检查正反向应用及还原无差异，最终以 `git apply --whitespace=error-all` 复验。630 SHA-256 `d5193b877814a1c8409272509a101f97d2c7c92b00673af89a6e789aed4dc0c4`。
* ARM64 GCC 14.2.0、binutils 2.44，`make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- allnoconfig` 后置位 NET、INET、IPV6、NETDEVICES、NET_CORE、TUN、TUN_ZX279133_XDP、ETHERNET、NET_VENDOR_ZTE、COMMON_CLK_ZX279133、MFD_SYSCON、PHY_ZX279133_PON_SERDES、PCS_XPCS、ZTE_ZX279133_ETH、NET_DSA、PHYLIB、OF、NET_SCHED、NET_CLS_ACT，再 olddefconfig。分别构建补丁前、新选项关闭和开启的三个对象；另测 COMPAT、PROC_FS 打开。sizeof 通过编译 `const unsigned char sk_honk_size[sizeof(struct sk_buff)] = {0};` 后读取符号大小。三个对象均编译通过；补丁关闭后的 `aarch64-linux-gnu-objdump -d | tail -n+3` 与基准逐字节一致，仅指反汇编，不是 ELF 文件完全一致。

| 对象 | 基准及关闭时反汇编 SHA-256 | 实验开启时 ELF SHA-256（最小配置） |
| --- | --- | --- |
| drivers/net/tun.o | `b3a01743dd5bb41ad01f3dc4caf7d91bc67f71bd499ab54e7702b5fa34cdc4f0` | `aa5c9b35cb7774f35763fa33e4757649480cb3f1e5932ff3cf9cd3df865ba2c0` |
| drivers/net/ethernet/zte/zx279133-idm.o | `ae79297411beb27645a4f2cf32a2efbd7c5eb1ea4fbd816b71eaa11a65ab5878` | `f895760159c7ce4bd940d3f4c478e687e3a9707681cd99987948bb28aeb07794` |
| net/core/skbuff.o | `716856b39a904ba60fe4273b777c6cb97a057d2dd014edbf2efb860e21e233fd` | `899f2ffdb81909ae4d9b72c022674a20ed69700bb6b86319b397ad6a589579de` |

在仓库根目录运行 `python3 tests/test_sk_honk_rx.py -v`。提取补丁的真实 C 接口、IDM 条件、元组判定、校验和调用和排队函数，验证 29–1500 的 1472 种长度、错误字段、反向/未知元组、设备和队列失效、发布失败及两种释放顺序。**主机替身**模拟 checksum helper、RCU、ring 和 page-pool 引用计数；实际驱动锁竞争、NAPI、DMA、BTF、完整固件和板卡未运行，不能据此推断吞吐。另跑 `tests/test_sk_tun_xdp.py`、`tests/test_sk_zfp_tun_port.py` 验证基线与禁止移植条件。

后续验收必须同一设备、相同链路和隔离策略，先普通模式，再同一授权流实验模式，再回退。分别记录上述计数、Honk 接收与返回、完整性、CPU、吞吐和丢包；额外确认撤销/重开、满队列、混入 DNS/TCP、普通流与硬件流表隔离。若 `sk_honk_xdp` 不增长，普通模式能通不等于本交接被命中。
