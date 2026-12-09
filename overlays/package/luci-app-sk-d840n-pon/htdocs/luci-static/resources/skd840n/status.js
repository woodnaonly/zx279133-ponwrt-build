'use strict';
'require baseclass';
'require rpc';
'require skd840n.ui as ui';
var callStatus = rpc.declare({object: 'luci.skd840n-pon', method: 'status', expect: {'': {}}, reject: true});
var MODE_LABELS = {
	auto: '自动（Auto）',
	gpon: 'GPON (2.5G/1.25G)',
	xgpon: 'XG-PON (10G/2.5G)',
	xgspon: 'XGS-PON (10G/10G)',
	epon: 'EPON (1.25G/1.25G)',
	'10gepon': '10G-EPON 非对称 (10G/1.25G)',
	'10gepon_asym': '10G-EPON 非对称 (10G/1.25G)',
	'10gepon_sym': '10G-EPON 对称 (10G/10G)'
};
function modeLabel(m) { return !m ? null : (MODE_LABELS[m] || m); }
function modeList(arr) {
	if (!arr || !arr.length) return null;
	return arr.map(function(m) { return MODE_LABELS[m] || m; }).join(' / ');
}
function formatPower(u01) {
	if (u01 == null) return '未提供';
	if (u01 <= 0) return '0.0 uW（无光）';
	return (u01 / 10).toFixed(1) + ' uW';
}
function ponCard(data) {
	var service = data.service, transport = data.transport, pon = data.pon || {}, oam = data.oam || {}, serdes = data.serdes, opt = pon.optical;
	var modeDesc = modeLabel(pon.active_mode || pon.configured_mode);
	if (pon.mode_compatible === false) modeDesc = (modeDesc || '未知') + '（超出当前 BOSA 物理波段）';
	var oamDesc = !service ? '未提供' : oam.engine_ready ? ((oam.operator || 'ieee').toUpperCase() + ' 就绪 · ' + (oam.discovery || 'passive-wait')) : '未启用（非 IEEE 制式或未配置身份）';
	var serdesDesc = !serdes ? '未提供' : (serdes.profile + ' · PLL ' + (serdes.pll_lock ? '锁定' : '未锁') + ' · ' + (serdes.rx_los ? '无光(LOS)' : '有光'));
	var optDesc = !opt ? '未检测到 BOSA I2C 器件' : (opt.chip + (opt.temp_mc != null ? ' · ' + (opt.temp_mc / 1000).toFixed(1) + ' ℃' : '') + (opt.vcc_mv != null ? ' · ' + (opt.vcc_mv / 1000).toFixed(2) + ' V' : '') + ' · TX ' + (opt.tx_disabled ? '关闭' : '开启'));
	return ui.card('PON 协议与线路', E('div', {}, [ui.grid([
		ui.tile('配置状态', !service ? '未提供有效服务状态' : !service.configuration_valid ? '配置校验失败' : '配置已保存'),
		ui.tile('PON 协议制式', modeDesc),
		ui.tile('通用 OMCI 引擎', !service ? '未提供' : (service.omci_engine_ready != null ? !!service.omci_engine_ready : !!service.engine_ready) ? '就绪（不代表已注册）' : service.enabled ? '身份未就绪或当前为 IEEE 制式' : '本地服务未启用'),
		ui.tile('IEEE / CTC OAM 引擎', oamDesc),
		ui.tile('PON SerDes', serdesDesc),
		ui.tile('BOSA 光学前端', optDesc),
		ui.tile('OMCI 发送实现', !transport ? null : transport.implemented ? '独立 IDM 队列 0' : '未提供'),
		ui.tile('OMCI 通道条件', !transport ? null : transport.channel_ready ? '满足发送前置条件（未做线路验收）' : '未满足 O5 / OMCC 前置条件'),
		ui.tile('光口收发', '硬件线路未接通'),
		ui.tile('软件状态机', pon.software_state)
	]), ui.note('芯片支持全部 6 种 PON SerDes 制式；光学波段受板载 BOSA 物理约束。本地软件 O 状态、SerDes PLL 锁定或网口 carrier 均不作为 OLT 注册成功的证据。')]));
}
function opticalCard(data) {
	var pon = data.pon || {}, opt = pon.optical, serdes = data.serdes;
	return ui.card('BOSA 光学前端与 PON SerDes', E('div', {}, [ui.grid([
		ui.tile('芯片支持制式', modeList(pon.chip_supported_modes) || 'GPON / XG-PON / XGS-PON / EPON / 10G-EPON'),
		ui.tile('BOSA 物理支持制式', opt ? (modeList(opt.supported_modes) || '未知（通用 SFF-8472）') : '未检测到 BOSA'),
		ui.tile('BOSA 型号 / PN', opt ? (opt.chip + (opt.part_number ? ' / ' + opt.part_number : '')) : '未检测到'),
		ui.tile('模块温度 / 电压', opt ? ((opt.temp_mc != null ? (opt.temp_mc / 1000).toFixed(1) + ' ℃' : '未提供') + ' / ' + (opt.vcc_mv != null ? (opt.vcc_mv / 1000).toFixed(2) + ' V' : '未提供')) : null),
		ui.tile('偏置电流 / 激光状态', opt ? ((opt.bias_ua != null ? (opt.bias_ua / 1000).toFixed(2) + ' mA' : '未提供') + ' / TX ' + (opt.tx_disabled ? '安全关闭' : '开启')) : null),
		ui.tile('光功率 (TX / RX)', opt ? (formatPower(opt.tx_01uw) + ' / ' + formatPower(opt.rx_01uw)) : null),
		ui.tile('SerDes Profile / Diff', serdes ? (serdes.profile + '（diff ' + (serdes.diff_words == null ? '-' : serdes.diff_words) + '/49）') : null),
		ui.tile('SerDes PLL / CDR / LOS', serdes ? ((serdes.pll_lock ? 'PLL 锁定' : 'PLL 未锁') + ' · ' + (serdes.cdr_lock ? 'CDR 锁定' : 'CDR 未锁') + ' · ' + (serdes.rx_los ? 'LOS' : '有光')) : null)
	]), ui.note('无光纤时驱动默认保持 BOSA TX 激光关闭以保证眼安全。')]));
}
function ports(data) {
	return ui.card('面板与数据侧接口', ui.grid((data.ports || []).map(function(p) {
		return ui.tile(p.name + ' · ' + p.role, p.carrier == null ? null : p.carrier ? '有链路' + (p.speed_mbps == null ? '' : ' · ' + p.speed_mbps + ' Mbps') : '无链路');
	})));
}
return baseclass.extend({callStatus: callStatus, ponCard: ponCard, opticalCard: opticalCard, ports: ports,
	modeLabel: modeLabel, modeList: modeList,
	card: function(title, ignored, body) { return ui.card(title, body); }});
