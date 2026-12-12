# SK-D840N 的 npu_tun 诊断接口（实验，v0）

**不转发流量。** 本目录不在内核补丁清单或固件覆盖目录中，不会随发布版安装。
目标版本 `2701db8` 的 `offload_info` 及 ACL #164 不是 TUN 后端。即使可选
TUN 接收函数编译成功，也没有从 RX 队列到它的绑定，更没有经过验证的 PPU
标记。不要用 `ready=1`、空闲指令槽或设备名作为开启依据。

参考 [ZWRT 406](https://github.com/fxfall/ZWRT/blob/48b6629/target/linux/zte/patches-7.3/406-net-zx279133-direct-multiport-wan.patch#L1918-L2032)
的属性名和状态概念，以及 [Prism 控制脚本](https://github.com/fxfall/ZWRT/blob/48b6629/package/fxfall/luci-app-prism/root/usr/libexec/prism/prism-ctl#L274-L309)
的发现流程。这里是独立编写的 GPL-2.0-only 诊断实现，**不兼容** Prism 旧写入格式，
没有内存工具兜底、UCI、热插拔、开机任务，也不修改固件、路由、DNS、TCX 或防火墙。

## 主机验收与试验边界

在仓库根运行 `python3 tests/test_sk_npu_tun_control.py -v`（Python 3、git、cc、
POSIX sh）。测试在临时目录重建实际 offload-api 驱动和相关 Kconfig 片段，检查
补丁正反向应用，用主机替身编译、运行两个 sysfs 回调，并在临时文件中覆盖 CLI
的成功和拒绝路径。测试不会访问真实 sysfs；不能代替完整内核编译或实机验收。

仅在独立试验内核树上，按原仓库 7.3 和 7.3-local 两套补丁之后的状态检查
`git apply --check /absolute/path/to/npu-tun-diag.patch`。补丁应用后仍默认关闭。
只有明确选中 `CONFIG_ZTE_ZX279133_TUN_DIAG=y` 才随现有设备组注册
`/sys/bus/platform/devices/19000000.ethernet/npu_tun`，移除驱动时由 devm
清理，不持有设备引用。权限 0600，检查机型，写入额外要求 CAP_NET_ADMIN。
唯一接受的写入是幂等的 `enable=0`（可带一个换行）；任何开启命令均失败。
`tun_xdp` 仅表示编译选项 `CONFIG_TUN_ZX279133_XDP`，并非运行能力。

`sk-npu-tun.sh` 仅作只读检查：

| 命令 | 结果 |
| --- | --- |
| `status` | 只认可 v0、无后端、全关闭的精确状态 |
| `disable` | 只确认 v0 已停用，不会接管其他控制器 |
| `check lab_tun0 198.18.7.0/24` | 校验显式设备和保留测试网段；即使参数合法也返回非零 |
| `enable lab_tun0 198.18.7.0/24` | 与 check 相同，拒绝激活，无写入 |

返回码：0 仅为诊断成功；2 参数错误；3 非 root；4 属性不存在、机型或 ABI 不符；
5 非保守候选设备；6 输入合法但后端不可用。候选限于 ARPHRD_NONE、carrier=1、
纯 IFF_TUN | IFF_NO_PI 和 198.18.0.0/15 中的单个规范 /24；该网段仅用于离线
参数检查，**不假定 Honk 采用 Fake-IP**。移除本目录或反向应用试验补丁即可回退，
无持久配置需要清理。

## 后续接入条件（未实现）

新 ABI 必须单独审查，禁止把 v0 改成默认开启。先为目标固件证明描述符和硬件
门限，或明确声明独立 CPU 模式；两者都必须实现受策略约束的 RX 绑定，保留既有
ACL、TC/XDP、Honk DNS 和网络命名空间决策，存在冲突或策略不明时走原协议栈。
内核须在 RTNL 下重查设备身份、队列、所有者及存活状态，限制单个显式目标，
发布/撤销以同步的生命周期为准，关闭、改名、断链、重置或策略变化时先停止新包、
排空在途引用再释放。不得只根据 CLI 预检结果接管流量。
