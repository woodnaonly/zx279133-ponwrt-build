# SK-D840N：单流 Honk TUN 验证

这是一个**手动、隔离、默认不选的实验包**，不是整个 LAN 的代理配置。它不修改
Honk ELF、不创建默认路由、不启用开机服务、不接管 DNS，不把按 IP 匹配等同于可信身份。
只能在有独立管理手段的 7.3 RAM 实验环境中评估。不能由这些结果推断硬件加速、游戏延迟或吞吐量。

## 实际路径

固定上游 [Honk v0.1.0-beta.7，f7415d0](https://github.com/daeuniverse/honk/tree/f7415d0ac505e330cf22bda562719d396e6b9a26)。
Honk 没有内置 TUN 入站。它的 UDP 接收循环依赖原始目的地址 cmsg、TCX 写入的路由决策和连接身份；
直接调用内部的 [dispatch_datagram_at](https://github.com/daeuniverse/honk/blob/f7415d0ac505e330cf22bda562719d396e6b9a26/crates/honk-core/src/control/udp_ingress.rs#L246)
不能凭原始 IP 包重建这些信息。这里让原版 Honk 自己分类，不伪造 BPF 表项：

1. **选择在前**。在可信 LAN 入站上，按策略和防火墙决定一条允许代理的完整 IPv4 UDP 五元组。
   仅该流到达 skhonk0 的 TX。缺少授权、TCP、其他 UDP 或分片等必须在选择阶段保留原始路径。
   软件测试用隔离来宾中的精确 ip rule；不向真实主机安装这个测试规则。
2. sk-honk-tun 独占两个非持久、单队列、MTU 1500 的 IFF_TUN | IFF_NO_PI 设备。
   从 skhonk0 读取原始 IPv4，校验长度、双方地址/端口、非零 UDP 校验和和 IP 校验和后，
   把同一报文写回 skhonk0 的 RX。Honk 的 lan_ingress_l3 按自身规则处理，经过
   dae0、daens、sk_lookup 到透明套接字。没有第二次发往原目标的直接拨号。
3. [dae0_ingress](https://github.com/daeuniverse/honk/blob/f7415d0ac505e330cf22bda562719d396e6b9a26/crates/honk-ebpf/src/ingress.rs#L1071)
   按 REDIRECT_TRACK 将回复送回最初的捕获接口，即 skhonk0 TX。桥接器只接受最近
   5 秒有成功写入请求的反向元组，经独立 skhret0 RX 进入普通 IP 转发和防火墙。
   限定授权的 LAN 出接口，不把回复再送给相同入口。这个时间窗不是加密身份验证。
4. 可选的 --run-xdp 仅改变已通过策略的 skhonk0 **投递方式**。它不改变路由或代理规则。
   与软件路径一样仍有 skb、用户态复制和 RX 再注入，不能称为端到端零拷贝。
   请求时间及大量 I/O 下的实际收益必须上板对测。

**为什么共享接口**：只在 lan_interface 配 skhonk0 会同时安装 lan_egress_l3；
它对投递到 TUN 的请求记录 [reverse_udp_available](https://github.com/daeuniverse/honk/blob/f7415d0ac505e330cf22bda562719d396e6b9a26/crates/honk-ebpf/src/egress.rs#L205)，
随后 RX 被当成已见过的本机回复。实测 LAN-only 能进 TUN，但无代理回复。将同一个
skhonk0 同时声明为 LAN 和 WAN 后，Honk 使用 lan_ingress_l3 + wan_egress_l3；
对来自受控 LAN 的转发报文不会做反向学习。保留其他接口原有角色，不能把真实 LAN 一概改成共享，
也不能让 skhret0 加入任何一侧。如果真实 LAN 已被 Honk 拦截，不能再为同一元组做二次转向。

## 隔离复现（推荐）

需要 [软件 VM 工具](../tools/sk-honk-vm/README.md)、x86_64 静态 libc 开发文件和 gcc；
可选 QUIC 需要该工具说明的 Go 依赖。只从工程根目录运行以下命令；**不要在主机上直接执行 guest test.sh**。

```sh
python3 tests/test_sk_honk_tun.py -v
tools/sk-honk-vm/build.sh
tests/sk-honk-tun-vm/run.sh udp
tests/sk-honk-tun-vm/run.sh quic
tests/sk-honk-tun-vm/run.sh stock-refusal
tests/sk-honk-tun-vm/run.sh control-loss
```

来宾网络只有 lo 与测试时创建的虚拟接口，QEMU 不接入任何网卡或虚拟磁盘。
测试客户端只路由一个模拟目的 1.1.1.1（不联系公网）。客户端向 Honk 查询 honk.test 的 A 记录，
Honk 从来宾 hosts 返回地址并投影到路由策略；唯一允许代理的规则是域名加 UDP/443，
不匹配时 block。没有 Fake-IP 插件或 DNS 重写器。198.18.0.0/15 等特殊地址被拒绝，
其他自设 Fake-IP 地址池也不得导入。上游的域名事实可全局共享，不能拿它作客户端认证。

* UDP：模拟端只在来宾 127.0.0.1 上响应 SOCKS5 UDP ASSOCIATE，核对目的 IP 和端口，
  返回三个各 1200 字节带序号的不同应答，确认没有重复交付。
* QUIC：同一个 SOCKS5 端仅把指定元组转给来宾本机 127.0.0.1:5443。
  实际 QUIC v1、TLS 1.3、honk.test 和临时叶证书校验，双向流回显 8192 随机字节。
  这不是 HTTP/3 业务测试。ACK 和重传会影响包计数；不要求两个方向相同。
* 两项会确认 TCP、其他源端口和 DNS 不使用测试 TUN；stock-refusal 确认未打补丁时 ioctl
  被拒绝且设备和专属表清理；control-loss 验证停掉 Honk 后桥接器关闭。
  成功需要 GUEST_TEST_STATUS=0 及该用例的 PASS 标记。所有协议测试都不代表 NPU 命中。

## 7.3 RAM 打包和运行边界

按 [原版 Honk 包](sk-honk.md) 准备构建树。保留原来的 SK_HONK 默认值；
只在配置命令前加 SK_HONK_TUN=1 才加入额外的 /usr/sbin/sk-honk-tun。
SK_HONK=0、非 7.3 或 flash 与该开关组合会退出。不会额外启用内核实验开关。

```sh
SK_HONK_TUN=1 sh scripts/configure-sk-d840n.sh "$PWD/openwrt" "$PWD/linux-7.3.8" initramfs
make -C openwrt package/network/services/pon-honk-tun/compile V=s
```

* **只读预览**：sk-honk-tun --check CLIENT SPORT REMOTE 443 LAN_IF 打印保护规则。
  CLIENT 必须是指定 LAN 的同网段 RFC1918 非本机地址，SPORT 为单一 1024–65535 端口，
  排除 1900、5353、5355。仅准入指定非特殊 IPv4 目的地址的 UDP/443。禁止 NAT 改写、
  MAC 依赖策略、需要 held-first-packet NFQUEUE 的规则、组播、分片、扩展头、
  IP 选项及错误校验和。TUN 不携带原始源 MAC。此单流用例不支持端口重绑定、QUIC 迁移或多用户。
* **仅限可丢弃的隔离测试网**：同样参数下 --run 启动前台软件模式。先审核要使用的
  Honk 配置、源身份和路由策略，运行 honk-preflight，确认两个设备名和 inet sk_honk_lab 表空闲。
  桥接器在抬起设备前独占创建该表，约束这两个接口、封堵未被 TCX 接管的包，不能代替系统原有防火墙。
  设备就绪后启动原版 Honk；等待 SK_HONK_HOOKS_READY。检查使用默认 bpffs 根目录中的
  DATAPATH_STATE_MAP、TCX 链和 LAN 接口，启动最长等 120 秒。程序名与就绪位不是身份认证。
  仅在原有防火墙仍能检查请求、反向路由/可信 LAN 已明确、无冲突授权、无 NAT 和双重捕获时
  才由测试人员另行选择单流；正常防火墙仍可能拒绝 skhret0 转发，不要为此全面放开转发或关闭设备保护。
  不在真实设备照抄无外网来宾中的路由、sysctl 或测试证书。未被选择的包保留原路径；
  错误转向的包在 TUN 后只能丢弃，不能无损回退。
* **硬件候选**：使用含 630 补丁和必要内核配置的 SK-D840N RAM 固件，另一次启动时
  才能显式改为 --run-xdp。SK_HONK_SET 是本实验私有文件描述符协议（非上游 UAPI），
  仅向自己持有的 skhonk0 fd 发送单一元组，失败立即关闭，不悄悄切到软件模式。
  读取 /proc/PID/fdinfo/FD 中 sk_honk_ifindex、sk_honk_xdp 和 sk_honk_skb_attempts，
  与用户态 SIGUSR1 打印的 requests/replies/rejected/errors 对照。需要相同负载下实际观察
  XDP 命中、软件回退、CPU、吞吐、丢包与响应延迟；只有请求计数不等于代理已转发或硬件成功。
* **停用**：先停用外部选择器和对应专用路由，排空连接，再向前台程序发 SIGTERM，
  最后恢复实验 Honk 配置。遇到控制丢失、Honk 重载、网络重配或清理防火墙时应先停流。
  轮询约 500ms，无法保证和特权管理员同时重配时的原子性；不要在会刷掉专属表的系统上运行。
  SIGKILL 不会执行清表，须在确认设备和进程都消失且表归属无误后手动检查和清理专属表。
