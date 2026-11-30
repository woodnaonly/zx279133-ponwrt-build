'use strict';
'require view';
'require skd840n.ui as ui';
'require skd840n.status as status';
return view.extend({
	load: function() { return status.callStatus().catch(function() { return null; }); },
	render: function(data) {
		return ui.page('加速与防火墙', '软件转发、防火墙配置与硬件卸载不是同一件事。', data, status.callStatus, function(next) {
			var state = next.acceleration || {};
			var acl = state.acl164 || null;
			var rxh = state.rx_hash || null;
			var aclEngine = acl == null ? '未读取（需挂载 debugfs）'
				: acl.initialized === true ? (acl.onu_active === true ? '已初始化（ONU 活跃）' : '已初始化（待机）')
				: '未初始化';
			var aclMem = acl == null ? null
				: 'ZCAM ' + (acl.acl164_zcam != null ? acl.acl164_zcam : 0)
					+ '（总 ' + (acl.zcam_used != null ? acl.zcam_used : 0) + '） / DDR '
					+ (acl.acl164_ddr != null ? acl.acl164_ddr : 0);
			var aclStat = acl == null ? null
				: (acl.total_pkts != null ? acl.total_pkts : 0) + ' 包 / '
					+ (acl.total_bytes != null ? acl.total_bytes : 0) + ' 字节';
			var rxCpu0 = rxh == null ? 0 : ((rxh.rx_cpu0 || 0) + (rxh.local_cpu0 || 0));
			var rxCpu1 = rxh == null ? 0 : ((rxh.rx_cpu1 || 0) + (rxh.local_cpu1 || 0));
			var rxTotal = rxh == null ? 0 : ((rxh.rx_total || 0) + (rxh.local_total || 0));
			var bothQueues = rxh != null && rxh.rx_total != null && rxh.local_total != null &&
				rxh.rx_total > 0 && rxh.local_total > 0;
			var bothCpus = rxCpu0 > 0 && rxCpu1 > 0;
			var rxMode = rxh == null ? null
				: rxTotal === 0 ? '待流量激活'
				: (bothQueues && bothCpus) ? '双队列活跃（CPU0 + CPU1）'
				: bothQueues ? '双队列活跃'
				: '单队列活跃';
			var rxMain = rxh && rxh.rx_total != null
				? ('总计 ' + rxh.rx_total + '（CPU0: ' + (rxh.rx_cpu0 || 0) + ' / CPU1: ' + (rxh.rx_cpu1 || 0) + '）') : null;
			var rxLocal = rxh && rxh.local_total != null
				? ('总计 ' + rxh.local_total + '（CPU0: ' + (rxh.local_cpu0 || 0) + ' / CPU1: ' + (rxh.local_cpu1 || 0) + '）') : null;
			return E('div', {}, [
				ui.card('当前能力与防火墙卸载配置', ui.grid([
					ui.tile('firewall4', state.firewall4 == null ? null : state.firewall4 ? '已安装' : '未安装'),
					ui.tile('软件流卸载 (flow_offloading)', state.flow_offloading == null ? null : state.flow_offloading ? '已开启' : '未开启'),
					ui.tile('硬件流卸载 (flow_offloading_hw)', state.flow_offloading_hw == null ? null : state.flow_offloading_hw ? '已开启' : '未开启'),
					ui.tile('硬件卸载实机验收', state.hardware_verified === true ? '已完成' : '尚未完成'),
					ui.tile('ACL #164 实时规则数', state.flows)
				])),
				ui.card('NPU ACL #164 硬件流表', ui.grid([
					ui.tile('ACL #164 引擎', aclEngine),
					ui.tile('活跃规则数', acl ? acl.rule_count : null),
					ui.tile('ZCAM / DDR 占用', aclMem),
					ui.tile('MAC #50 表项', acl ? acl.mac50_count : null),
					ui.tile('STAT #49 命中统计', aclStat),
					ui.tile('PPU 微码 CRC32', acl ? acl.ppu_crc32 : null)
				])),
				ui.card('双队列 RX-Hash 中断分布', ui.grid([
					ui.tile('分流状态', rxMode),
					ui.tile('主 RX 队列 (eth0)', rxMain),
					ui.tile('第二 RX 队列 (idm-local)', rxLocal)
				])),
				ui.note('本页只读。开关配置和驱动接口存在，不等于流量已经进入硬件；可在终端运行 sk-npu-status 查看完整 NPU 诊断。'),
				ui.link('原生防火墙配置', 'admin/network/firewall')
			]);
		});
	},
	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
