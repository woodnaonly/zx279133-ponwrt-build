# Honk 的离线 Linux 软件验收

仅在普通用户下运行。这里没有虚拟 ZX279133：TCG 模拟的是 x86_64 CPU，不能提供
NPU/PPU 命中、ARM64 固件可启动性、真实 PON 收发或速度证据。整个目录都不属于固件覆盖层。

## 运行

Debian 13 amd64，带常规动态库、Bash、coreutils、GNU find/tar、dpkg-deb、curl、dash、
ca-certificates 及 ldd。仓库放在无空格的路径。预留 600 MiB 空间和约 1 GiB 内存。
不需要 root、KVM、主机 TUN、容器网络权限或主机防火墙修改。若缺 QEMU 共享库，
构建会指出缺少的 soname；应使用有完整 Debian 13 依赖的测试环境。

从仓库根目录执行：

```sh
vm=tools/sk-honk-vm
"$vm/build.sh"
"$vm/run.sh" "$vm/smoke"
```

build.sh 只在初始化时下载清单中固定的公开发布物，每项 SHA-256 通过才解包；
dpkg-deb -x 不安装包或执行维护脚本。网络不可用时手工把同名文件放入
.cache/downloads/，用 VM_OFFLINE=1 运行 build.sh。重建请使用干净副本；
.cache 包含二进制文件，不应提交。共享库、dash、标准 ISRG Root X1 公共 CA 证书
由 Debian 13 主机提供；不拷贝系统证书集合、账号或网络配置。不同主机上的内存盘
不会逐字节一致。默认不挂载宿主文件系统、不接网卡、不带虚拟磁盘、没有端口转发。
每次运行使用独立内存盘，用完关机；QEMU_TIMEOUT 可覆盖默认 165 秒超时。

内置 smoke 检查内核 BTF、真实 TUN、独立命名空间、veth、nftables 计数规则，
并启动原版 Honk（非 mock），要求日志确认 eBPF 加载、skhonk0 接口绑定和
dae0peer ingress。成功须正常退出并看到 HONK_REAL_EBPF_SMOKE_PASS 与
GUEST_TEST_STATUS=0。这只是软件栈启动检查，并不代表任一流量用例已通过。

## 添加流量用例

```sh
"$vm/run.sh" /path/to/fixture-dir [可选的静态x86_64版sk-honk-tun]
```

只传入审阅过的、仅含该测试所需脚本和数据的目录；其全部内容会进入来宾 /opt，
在该目录由 /bin/sh (dash) 执行 test.sh。禁止传入任何密钥、个人配置或不受信任的程序。
可执行文件为 /bin/honk-core、/usr/sbin/{ip,nft,tc}、BusyBox 命令以及可选 /bin/sk-honk-tun。
启动命令行含 sk_honk_test=1，初始只有 lo。测试应先验证这两个条件，超时和非零退出均为失败。
不要在宿主运行 init.sh 或来宾测试脚本。另行用例须自行断言收发、回退、拒绝计数和清理结果。

## 来源

* [Debian trixie](https://deb.debian.org/debian/dists/trixie/) 2026-11-21 的
  InRelease 经 sqv 和 debian-archive-keyring.gpg 验证；签名文件 SHA-256
  bfacad4ca61899ce20d4a0d439f29339f66541561b67506364efb88e27dee870。
  main/binary-amd64/Packages.xz 的 SHA-256 为
  be3d7d96a040eda0505c1808cccc67f183bbc05dff0842c50f88e6c396557412，
  清单用其中各包的 Filename、SHA256，包括 Debian Linux 6.12.117 cloud、QEMU 10.0.13。
  若 Debian 镜像轮换，使用同一版本的 Debian snapshot 缓存，切勿取消摘要校验。
* [Honk v0.1.0-beta.7](https://github.com/daeuniverse/honk/releases/tag/v0.1.0-beta.7)
  官方 x86_64 musl stock-native-api，其签发版本对应源码 f7415d0ac505e330cf22bda562719d396e6b9a26；
  assets.sha256 固定发布页 SHA256SUMS 中该压缩包的哈希。
