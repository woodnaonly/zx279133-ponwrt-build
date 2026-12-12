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

## 可选 QUIC v1 端到端用例

仅适用于带有 SOCKS5 本地回环夹具和 sk-honk-tun 侧车的入站用例，**不放入 smoke**。
在该用例已生成 test.sh 与 echo-sk 的目录上追加一个静态测试程序：

```sh
tools/sk-honk-vm/quic/build.sh /path/to/guest-case
tools/sk-honk-vm/run.sh /path/to/guest-case /path/to/sk-honk-tun
```

构建使用 Go 1.24.4（Debian 13 的 golang-1.24-go 与 golang-1.24-src），首次编译需取
go.mod / go.sum 固定的模块；已有模块缓存可加 GOPROXY=off。不会在来宾联网获取任何内容。
测试只在带 sk_honk_test=1 的隔离来宾内运行，不加入路由器固件。quic-go v0.54.1
仅用作离线测试依赖，使用单一客户端 UDP 源端口 45123，关闭路径 MTU 探测，
不暴露 UDP 分段卸载接口。发往 1.1.1.1:443 的合成目的地址只能经测试命名空间中的
精确规则到达本地夹具；没有外部网卡。SOCKS5 夹具按固定目标把 QUIC 数据送到
127.0.0.1:5443，不提供通用转发。

服务端临时生成 Ed25519 密钥，只有其公开证书写入来宾内存盘。客户端正常验证 TLS 1.3、
honk.test 主机名和本次运行的叶证书，要求 QUIC v1 与 sk-honk-lab/1 ALPN。
客户端对比同一条双向 QUIC 流返回的 8192 个随机字节，服务器须收到客户端确认。
成功标记为 QUIC_CLIENT_PASS、QUIC_SERVER_PASS，以及外层测试通过。这个用例是
QUIC 传输层验证，不是 HTTP/3、互联网吞吐测试或硬件加速验证。
