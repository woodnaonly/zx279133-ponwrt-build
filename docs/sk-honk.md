# SK-D840N：Honk 实验包（7.3 RAM 镜像）

不设置 `SK_HONK` 时，只在 **7.3 initramfs** 中默认加入 `pon-honk`。设 `SK_HONK=0` 可从 RAM 镜像中移除它；显式设 `SK_HONK=1` 只允许用于 7.3 initramfs，其他构建会报错。默认打包不是默认启动：未添加 init、hotplug、UCI、定时器或防火墙脚本。安装包只放置 `/usr/bin/honk-core`、`/usr/sbin/honk-preflight` 和 GPL 许可证，不会启动服务、挂载文件系统、写 sysctl 或接管流量。它和上游 feed 的 `honk` 包互斥。

这是上游 [Honk v0.1.0-beta.7](https://github.com/daeuniverse/honk/releases/tag/v0.1.0-beta.7) 的静态 AArch64 musl stock/native-api 包，内嵌 eBPF，不含 UI、Clash API 或 jemalloc。使用的是发行版，不是浮动 main 或普通 `cargo build`，也不是从通用 OpenWrt feed 引入其他目标的内核模块。真实路径是 CPU 上的 TCX、cgroup 和 netkit/veth；它不是 Prism 的 Fake-IP/TUN 接口，**没有启用或证明 NPU 加速**。

## 构建与验收

按 [7.3 构建流程](../.github/workflows/build-sk-d840n-73.yml) 准备锁定的 ImmortalWrt、Linux 树、feeds 和 overlay（包括 `cp -a overlays-73/. openwrt/`）。在单独的构建目录，从项目根目录运行：

```sh
sh scripts/prepare-sk-d840n-ui.sh "$PWD/openwrt"
sh scripts/configure-sk-d840n.sh "$PWD/openwrt" "$PWD/linux-7.3.8" initramfs
make -C openwrt package/network/services/pon-honk/download V=s
make -C openwrt package/network/services/pon-honk/compile V=s
```

用正常 RAM 构建流程完成整镜像。仅有包不能证明已进入根文件系统。对本次生成的 **Linux** `.config` 和实际 rootfs 运行以下检查（`ROOTFS` 指向本次 `openwrt/build_dir/target-*/root-zte`，不要传 `openwrt/.config`）：

```sh
python3 tools/check-sk-honk.py --kernel-config linux-7.3.8/.config --root "$ROOTFS"
```

检查含所有必需项、内置 BTF 选项、程序和预检脚本的字节与权限、许可证和 Honk 启动入口。它不验证运行时挂载、内存容量、BPF 加载或硬件。先核对实际 FIT 大小和可用 RAM，再考虑单独的实验机测试。`SK_HONK=1` 拒绝 flash：内核分区只有 8 MiB，内置 BTF 和额外代码存在超限风险。不要用改分区或跳过大小校验来绕过限制。

## 来源与离线复核

[上游归档校验清单](https://github.com/daeuniverse/honk/releases/download/v0.1.0-beta.7/SHA256SUMS) 的归档名和 SHA-256 固定在 [包定义](../overlays-73/package/network/services/pon-honk/Makefile)。归档 12,318,069 字节；解包后的 `honk-core` 为 27,203,912 字节，另有独立 SHA-256 校验。离线时将相同归档放入 `openwrt/dl/`。不要使用其他包改名替换。若向他人分发，须遵循 GPL-3.0-only，并提供该发行版的完整对应源码及构建材料（[版本源码](https://github.com/daeuniverse/honk/tree/v0.1.0-beta.7)）。

```sh
archive=honk-core-v0.1.0-beta.7-aarch64-unknown-linux-musl-stock-native-api.tar.gz
HONK_ARCHIVE="$PWD/openwrt/dl/$archive" python3 tests/test_sk_honk.py -v
```

这里用主机桩替代 OpenWrt 的宏层，实际运行包内的 prepare、compile（验证预编译文件）和 install 配方，检查 AArch64 与内嵌 BPF ELF、篡改失败路径、模拟 rootfs 和预检。不会运行目标二进制。缺少 `HONK_ARCHIVE` 时跳过真实归档测试，不能当作完整打包验收。

## 内核和板上前置检查

- 7.3 的 `pon-honk` 显式依赖 [该版本 OpenWrt 的 ca-bundle](https://github.com/cnjn/ImmortalWrt/blob/31e2ac4ded9c8896c7aefd3dcb9a46ef77440fbd/package/system/ca-certificates/Makefile)，其中包括 `/etc/ssl/certs/ca-certificates.crt`。真实 Honk 即使只配本机 SOCKS 测试出口，系统没有 CA 也会在启动时退出。预检仅验证证书块存在；完整性和证书链仍由发行包和系统信任库负责。

- [上游锁定的 ZX279133 片段](https://github.com/cnjn/ImmortalWrt/blob/31e2ac4ded9c8896c7aefd3dcb9a46ef77440fbd/target/linux/zte/zx279133/config-7.3) 已请求 BPF、BPF_SYSCALL、BPF_JIT、CGROUP_BPF、NET_NS，但 `DEBUG_INFO_BTF`、`NETFILTER_NETLINK_QUEUE` 关闭，未见 `NFT_QUEUE=y`。本项目的 [offload 配置](../configs/sk-d840n-offload.config) 已要求 NET_SCHED、NET_CLS_ACT、NET_XGRESS、VETH、NF_TABLES、NF_TABLES_INET 和 NFT_CT。片段不是最终配置。
- RAM 选项通过 OpenWrt 选择 DEBUG_INFO、DEBUG_INFO_BTF（需要 pahole）、cgroup 和 namespace，包的 `KCONFIG` 补全 BPF 和内置队列。`honk-preflight` 默认要求 NFQUEUE 两项内置；只有在自行配置 `global.nfqueue_enable: false` 时，才用 `honk-preflight --without-nfqueue` 做简化检查。该选项只改变检查，不会改配置。默认队列 320 是否可用需另验。
- 在实验机上先执行只读的 `/usr/sbin/honk-preflight`。它核对 AArch64、Linux ≥6.12、内核配置、JIT 开关（若存在）、`/sys/fs/bpf` 的 bpffs、`/sys/fs/cgroup` 的 cgroup v2、原始 BTF 头。手动核对 BTF 和当前内核的匹配性、根 cgroup 的 socket 与 `sock_ops` 挂点是否可用，不能同时运行 dae。检查不会尝试加载 BPF。
- 若独立评估不含内置 BTF 的镜像，必须使用**同一次构建**生成的原始 BTF，而非 ELF 或其他路由器的 `vmlinux-btf`。查找顺序是 `HONK_VMLINUX_BTF` 指定路径，否则 `/sys/kernel/btf/vmlinux`，不可读时才用 `/usr/lib/debug/boot/vmlinux`。外部 BTF 不是本 RAM 配置的验收替代品。可选 fentry/fexit 跟踪还需内置 BTF 与 ftrace。
- 真实运行需要 root，会改动网络挂点、网络命名空间和 sysctl。先保留串口等带外管理手段，按 [该版本启动文档](https://github.com/daeuniverse/honk/blob/v0.1.0-beta.7/doc/zh/how-to-start.md) 独立配置和验证；不要在唯一的远程管理通道上试。配置、代理节点、密钥和引导启动均不随包交付。

## 可选单流软件 TUN 实验

见 [SK_HONK_TUN=1 的适用范围、软件 VM 复现和退回方法](sk-honk-tun.md)。默认关闭，不改变上述原版程序。
