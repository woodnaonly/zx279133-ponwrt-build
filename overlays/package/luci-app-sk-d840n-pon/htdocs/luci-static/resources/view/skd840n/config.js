'use strict';
'require view';
'require form';
'require uci';
'require skd840n.ui as ui';
'require skd840n.status as status';
function bytes(limit) {
	return function(section, value) { return !/[\x00-\x1f\x7f]/.test(value) && new TextEncoder().encode(value).length <= limit || '不能包含控制字符，最多 ' + limit + ' 字节。'; };
}
function normalizeUnicastMac(value) {
	var hex = String(value || '').replace(/[:.-]/g, '').toLowerCase();
	if (!/^[0-9a-f]{12}$/.test(hex)) return null;
	if (hex === '000000000000' || hex === 'ffffffffffff') return null;
	if (parseInt(hex.slice(0, 2), 16) & 1) return null;
	return hex.match(/.{2}/g).join(':');
}
function findEth0Device() {
	var devices = uci.sections('network', 'device') || [];
	for (var i = 0; i < devices.length; i++)
		if (devices[i] && devices[i].name === 'eth0') return devices[i];
	return null;
}
return view.extend({
	load: function() {
		return Promise.all([
			uci.load('pon'),
			uci.load('network').catch(function() { return null; }),
			status.callStatus().catch(function() { return null; })
		]);
	},
	render: function(data) {
		var live = data[2] || {}, pon = live.pon || {};
		var eth0Port = (live.ports || []).filter(function(p) { return p && p.name === 'eth0' && p.mac; })[0];
		var m = new form.Map('pon', '全协议 PON 本地配置', '保存并应用更新本地协议配置、PON SerDes 制式及 OMCI/OAM 引擎，不代表光链路已向 OLT 注册。');
		m.readonly = !L.hasViewPermission();
		var s = m.section(form.NamedSection, 'pon', 'pon'), o;
		s.addremove = false;
		s.tab('identity', '制式与身份认证');
		s.tab('advanced', 'ITU-T OMCI 参数');
		s.tab('oam', 'IEEE / CTC OAM 参数');

		o = s.taboption('identity', form.Flag, 'enabled', '启用本地协议服务');
		o.rmempty = false;
		o.description = '启动 zxpond 并切换 PON SerDes 制式、加载 OMCI/OAM 引擎；不代表设备已向 OLT 注册。';

		o = s.taboption('identity', form.ListValue, 'pon_mode', 'PON 协议制式');
		o.value('xgpon', 'XG-PON（G.987，10G/2.5G，1577/1270 nm）');
		o.value('xgspon', 'XGS-PON（G.9807.1，10G/10G，1577/1270 nm）');
		o.value('gpon', 'GPON（G.984，2.5G/1.25G，1490/1310 nm）');
		o.value('10gepon_asym', '10G-EPON 非对称（802.3av，10G/1.25G，1577/1270 nm）');
		o.value('10gepon_sym', '10G-EPON 对称（802.3av，10G/10G，1577/1270 nm）');
		o.value('epon', 'EPON（802.3ah，1.25G/1.25G，1490/1310 nm）');
		o.value('auto', '自动模式（按 BOSA 能力选择默认制式）');
		o.default = 'xgpon';
		o.rmempty = false;
		o.description = '芯片硅片支持全部 6 制式 SerDes 切换；物理光学波段受当前焊接的 BOSA 器件约束。';

		o = s.taboption('identity', form.DummyValue, '_caps', '硬件能力对照');
		o.cfgvalue = function() {
			var bosa = pon.optical && pon.optical.supported_modes ? status.modeList(pon.optical.supported_modes) : '未检测到 BOSA 或通用 SFF-8472';
			return '芯片支持：全部 6 制式 | 当前 BOSA 物理支持：' + bosa;
		};

		o = s.taboption('identity', form.Value, 'serial_number', 'ONU 序列号（SN）');
		o.retain = true;
		o.validate = function(section, value) { return value === '' || /^(?:[\x20-\x7e]{4}[0-9a-fA-F]{8}|[0-9a-fA-F]{16})$/.test(value) || '请输入 12 字符 SN 或 16 位十六进制。'; };
		o.description = 'ITU-T 与 CTC OAM 通用 SN；留空时若已填写 ONU MAC 则按 Vendor ID + MAC 后 4 字节自动推导。';

		o = s.taboption('identity', form.Value, 'vendor_id', '厂商 ID（Vendor ID）');
		o.retain = true;
		o.placeholder = 'OWRT';
		o.validate = function(section, value) { return value === '' || /^(?:[\x20-\x7e]{4}|[0-9a-fA-F]{8})$/.test(value) || '请输入 4 位 ASCII 字符或 8 位十六进制。'; };

		o = s.taboption('identity', form.Value, 'mac_address', 'ONU MAC 地址');
		o.retain = true;
		o.placeholder = eth0Port ? eth0Port.mac : '留空沿用 eth0 默认 MAC';
		o.cfgvalue = function(section) {
			var dev = findEth0Device();
			if (dev && dev.macaddr) return dev.macaddr;
			return uci.get('pon', section, 'mac_address') || '';
		};
		o.validate = function(section, value) {
			return value === '' || normalizeUnicastMac(value) !== null || '请输入合法的单播 MAC 地址（不可为全零、广播或组播地址）。';
		};
		o.write = function(section, value) {
			var mac = normalizeUnicastMac(value);
			if (!mac) return;
			var dev = findEth0Device();
			var sid = dev ? dev['.name'] : uci.add('network', 'device');
			if (!dev) uci.set('network', sid, 'name', 'eth0');
			uci.set('network', sid, 'macaddr', mac);
			uci.unset('pon', section, 'mac_address');
		};
		o.remove = function(section) {
			var dev = findEth0Device();
			if (dev) uci.unset('network', dev['.name'], 'macaddr');
			uci.unset('pon', section, 'mac_address');
		};
		o.description = '持久化写入 /etc/config/network（eth0 设备），同步生效于 eth0、oam 网卡、EPON/10G-EPON OAM 源地址及 SN 自动推导。';

		o = s.taboption('identity', form.Value, 'gpon_password', 'GPON 认证密码（10 字节）');
		o.password = true;
		o.retain = true;
		o.depends('pon_mode', 'gpon');
		o.depends('pon_mode', 'auto');
		o.validate = function(section, value) {
			if (value === '') return true;
			if (/^[0-9a-fA-F]{20}$/.test(value)) return true;
			return bytes(10)(section, value);
		};
		o.description = 'GPON（G.984）PLOAM 密码：最多 10 字节文本或 20 位十六进制。';

		o = s.taboption('identity', form.ListValue, 'registration_id_format', 'Registration ID 输入格式');
		o.value('hex', '十六进制（36 字节／72 位）');
		o.value('text', '文本（最多 36 字节）');
		o.default = 'hex';
		o.rmempty = false;
		o.retain = true;
		o.depends('pon_mode', 'xgpon');
		o.depends('pon_mode', 'xgspon');
		o.depends('pon_mode', 'auto');

		o = s.taboption('identity', form.Value, 'registration_id', 'Registration ID（XG-PON / XGS-PON）');
		o.password = true;
		o.retain = true;
		o.depends('pon_mode', 'xgpon');
		o.depends('pon_mode', 'xgspon');
		o.depends('pon_mode', 'auto');
		o.validate = function(section, value) {
			var format = this.section.formvalue(section, 'registration_id_format') || uci.get('pon', section, 'registration_id_format') || 'hex';
			return format === 'text' ? bytes(36)(section, value) : value === '' || /^[0-9a-fA-F]{72}$/.test(value) || '请输入 72 位十六进制，或留空使用全零值。';
		};

		[['loid', 'LOID', 24], ['loid_password', 'LOID 密码', 12], ['equipment_id', '设备型号', 20],
			['hardware_version', '硬件版本', 14], ['software_version', '软件版本', 14], ['operator_id', '运营商 ID', 4]].forEach(function(field) {
			o = s.taboption('identity', form.Value, field[0], field[1]);
			o.validate = bytes(field[2]);
			o.retain = true;
			o.password = field[0] === 'loid_password';
		});

		o = s.taboption('advanced', form.ListValue, 'omcc_version', 'OMCC 版本');
		o.value('0xb0', '0xb0（默认）');
		o.value('0x86', '0x86（兼容模式）');
		o.default = '0xb0';
		o.rmempty = false;
		o.retain = true;
		o.depends('pon_mode', 'gpon');
		o.depends('pon_mode', 'xgpon');
		o.depends('pon_mode', 'xgspon');
		o.depends('pon_mode', 'auto');

		o = s.taboption('advanced', form.Flag, 'disable_enhanced_security', '禁用增强认证（Class 332）');
		o.default = '0';
		o.rmempty = false;
		o.retain = true;
		o.depends('pon_mode', 'gpon');
		o.depends('pon_mode', 'xgpon');
		o.depends('pon_mode', 'xgspon');
		o.depends('pon_mode', 'auto');

		o = s.taboption('advanced', form.Value, 'omci_psk', 'OMCI PSK');
		o.password = true;
		o.retain = true;
		o.depends('pon_mode', 'gpon');
		o.depends('pon_mode', 'xgpon');
		o.depends('pon_mode', 'xgspon');
		o.depends('pon_mode', 'auto');
		o.validate = function(section, value) { return value === '' || /^[0-9a-fA-F]{32}$/.test(value) || '请输入 32 位十六进制或留空。'; };
		o.description = '协议配置与硬件密钥下发状态分开显示。';

		o = s.taboption('oam', form.ListValue, 'oam_mode', 'IEEE / CTC OAM 引擎模式');
		o.value('auto', '自动（EPON/10G-EPON 启用 CTC，ITU-T 制式关闭）');
		o.value('ctc', '强制启用 CTC 扩展 OAM');
		o.value('ieee', '仅标准 IEEE 802.3ah OAM');
		o.value('off', '关闭 OAM 引擎');
		o.default = 'auto';
		o.rmempty = false;
		o.retain = true;
		o.depends('pon_mode', 'epon');
		o.depends('pon_mode', '10gepon_asym');
		o.depends('pon_mode', '10gepon_sym');
		o.depends('pon_mode', 'auto');

		o = s.taboption('oam', form.ListValue, 'ctc_version', 'CTC OAM 协议版本');
		o.value('30', 'CTC 3.0（兼容 2.1）');
		o.value('21', '仅 CTC 2.1');
		o.default = '30';
		o.rmempty = false;
		o.retain = true;
		o.depends('pon_mode', 'epon');
		o.depends('pon_mode', '10gepon_asym');
		o.depends('pon_mode', '10gepon_sym');
		o.depends('pon_mode', 'auto');

		return m.render().then(function(formEl) {
			return ui.page('线路与认证', '支持全部 6 种 PON 协议制式配置与 OMCI/OAM 双协议引擎；配置态与实际光链路状态独立。',
				data[2], status.callStatus, status.ponCard, E('section', {class: 'skd-config'}, formEl));
		});
	}
});
