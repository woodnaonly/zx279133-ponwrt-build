# SK-D840N / Honk：只让确定直连的会话进入 flowtable

这是 7.3 **initramfs 的显式实验**，没有刷机、开服务、替用户修改路由或自动启用 UCI 卸载。
仅设 `SK_HONK=1` 仍是普通固件，不会得到这个隔离策略。原版 fw4 开启
flow offload 时有宽泛的 TCP/UDP 规则，不能当成 Honk 专用分流。

## 入口和约束

- 从全新 OpenWrt 构建目录开始，先按仓库通常步骤应用 overlays 和 overlays-73。复制并按测试网
  修改 `configs/sk-honk-direct.example.json`；示例使用文档保留地址，不会访问真实公网。
  使用固定的 br-lan、受管终端 IP 和 MAC、独占的单播服务 IP、TCP/UDP、目的端口和
  eth0 / eth0.VID / pppoe-wan。仅限已批准可永久直连的独占服务。不要用 CDN、共享出口、
  域名动态规则、Fake-IP 池、代理端点、管理服务、组播、PBR、多 WAN 或会动态切换策略的目标。
  一台客户端的标识必须在该实验期间独占；MAC/IP 过滤不是终端认证。
- 默认关闭。以下命令只配置构建目录，不下发到设备。工具仅允许 1–64 条精确匹配，
  生成的是配置候选行，不会装载。端口 53 不能选择。Python 3.9+。

```sh
policy="$PWD/configs/sk-honk-direct.example.json"
python3 tools/sk-honk-direct.py rules "$policy"
SK_HONK=1 SK_HONK_DIRECT=1 SK_HONK_DIRECT_POLICY="$policy" \
  sh scripts/configure-sk-d840n.sh "$PWD/openwrt" "$PWD/linux-7.3.8" initramfs
```

- configure 将带摘要的 008 补丁写到本次 OpenWrt 构建目录的 firewall4/sk-patches 中，
  不改源码叠加层、原有六个补丁、系统 UCI 或上游 Honk。未开启时仅清理本工具生成且摘要一致的
  008；不要复用曾构建过 fw4 的二进制缓存。入镜像后必须核对 `fw4 print` 与实际规则。
  严禁只加标记却继续使用宽泛的原版卸载规则。
- 在受控测试 LAN，手工把生成的 `direct(mark: 0x00190000, must)` 行放入 Honk 现有
  routing 小节，不能覆盖原有禁止或强制代理规则；如果无法安全保留优先级，就不要使用此条。
  不能给 fallback、代理 socket、其他 fwmark/路由或非终态规则复用这个值。原版
  [v0.1.0-beta.7 规则文档](https://github.com/daeuniverse/honk/blob/v0.1.0-beta.7/doc/en/reference/routing.md)
  与 [TC ingress](https://github.com/daeuniverse/honk/blob/v0.1.0-beta.7/crates/honk-ebpf/src/ingress.rs)
  表明：单独的 CLASSIFIED 位并不等于直连。只有组合值 `0x40190000`、ct mark 为零、
  原方向且已有回复的 established、匹配精确许可项才尝试卸载。不把该 skb 标记持久写入 ct。
  标记缺失/被改写、安全策略要求另一个 ct mark、未通过硬件探测、无 HW 请求时不入快路。
- 新链位于 forward 优先级 300，晚于通常的 fw4 filter/forward；不改变原链的允许/拒绝决定。
  本链拒绝 DNAT 和 expected 流，无 input/output 卸载。进入一个 flowtable 实际是双向缓存；
  不能同时使用晚于该位置的独立过滤器、需要逐包生效的策略、其他绕过规则、额外 tc 打标、
  mark 恢复规则或重复的 flowtable。仅在确定物理端口、TCX 绑定、载荷标记、策略路由和
  两个方向的返回路径均受控、无伪造入口时使用。默认没有当设备的硬件能力不足时自动替代的
  全局软件宽泛规则。内核在单个硬件流安装失败时仍可能仅做软件转发。

## 上板验证与回退

1. 先在隔离 RAM 环境、直连和代理测试终端断流下，确认 Honk 的 `honk-preflight`、
   LAN TCX 与 direct 标记、原有防火墙和正常回包。比较相同负载的 HW 关闭/开启组。
   fw4 的 `flow_offloading` 和 `flow_offloading_hw` 需在实验时明确启用且探测通过；
   本代码不会替操作员修改它们。实际设备构建后先检查：

   ```sh
   fw4 print
   nft list ruleset
   nft list chain inet fw4 sk_honk_direct
   nft list flowtable inet fw4 ft
   sk-npu-status
   ```

   确认只有 sk_honk_direct 的精确许可项向 ft 提交，flags offload 存在，双向下层端口都在 ft。
   若设备错误、任何宽泛的 flow add/offload 仍存在、Honk 未运行或有额外路径则停止实验。
2. 同一目的服务分别做直连、代理和拒绝对照。候选计数只表明通过筛选，不是硬件包数。
   独立保存 Honk 的代理目的端点日志、实际硬件表项、两方向计数、吞吐/CPU 和丢包。
   直连已建流后和持续传输期间，用下列只读命令各采集一次；回退并等异步销毁后再采一次。
   `# end` 用来区分截断和空快照。不要把包含私网地址的原始文件公开。

   ```sh
   cat /sys/kernel/debug/zx279133-acl164 && echo '# end'
   ```

   将三份完整输出保存为 before.txt / after.txt / cleared.txt，在构建机执行：

   ```sh
   python3 tools/check-sk-honk-direct.py before.txt after.txt cleared.txt \
     --direct udp 192.168.9.10 20001 192.0.2.80 5201 \
     --proxy  udp 192.168.9.10 20008 192.0.2.80 5201
   ```

   只检查采样时指定五元组、同一条目和 STAT49 增长。代理没出现在样本中不代表整段无泄漏；
   还要核查 SNAT 后的回程五元组、连接表和代理服务端证据。实际板未测试。
3. **不得热切换策略。** 原版 Honk 无法在退出时同步撤销独立硬件表项；软件/硬件已缓存流
   不会每包重复检查身份和策略。先暂停并隔离所有测试客户端，禁用 fw4 的两个卸载选项，
   在原 experimental 镜像内正常重载 fw4，确认旧 ft 已销毁、ACL164 中两方向均消失，
   再停止 Honk。若异常退出、变更策略、证据不齐、怀疑有旧 conntrack 或硬件项残留，
   保持物理隔离，冷启动到已知无卸载的基线，确认旧连接状态已清除再恢复网络。
   不要把停止 Honk 或单纯移除 mark 当成清表机制。本试验仅适合永久允许直连的静态服务，
   不提供自动失效或无人值守的策略切换。

## 复现

- `python3 tests/test_sk_honk_direct.py -v` 覆盖构建选择、输入拒绝、标记与硬件快照反例。
  将 `SK_FW4_TEST_ROOT` 设为基线 firewall4 3722eadc 已应用 002–007 的目录，PATH 中使用
  `scripts/check-sk-d840n-ucode.sh` 相同版本 ucode（85922056），可运行真实模板渲染用例；
  其模拟 UCI 硬件探测，不代表真实硬件。
- 在构建机先按 `tools/sk-honk-vm/` 说明准备离线虚拟机，再在仓库根执行：

```sh
python3 tests/prepare-sk-honk-direct-vm.py /tmp/sk-honk-direct-new
tools/sk-honk-vm/run.sh /tmp/sk-honk-direct-new
```

  只在一次性无外网 guest 内运行 test.sh。夹具强制装载与硬件分支相同的规则到软件 ft，
  **不是**固件里的自动降级。原版 Honk 真正运行 TC eBPF；禁用 NFQUEUE；使用 Linux
  6.12.117 x86_64、nft 1.1.3、两套网络命名空间、定长 UDP 回显和只接受固定测试报文的
  回环 SOCKS5 模拟端点（不转发）。20006=目的端口不匹配、20005=防火墙丢弃、20009=普通
  直连、20008=指定代理均应为零候选；20001=明确标记的直连仅一次候选。删除表后用同一
  五元组核对 5 包新过滤规则全部命中，再恢复回显。未验证实板驱动、完整镜像、IPv6/TCP 实流或性能。
