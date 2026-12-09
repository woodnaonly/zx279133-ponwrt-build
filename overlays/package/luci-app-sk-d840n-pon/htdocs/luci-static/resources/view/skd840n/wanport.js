'use strict';
'require view';
'require rpc';
'require uci';
'require poll';
'require dom';
'require skd840n.ui as ui';
'require skd840n.wanport as wanport';
'require skd840n.status as ponStatus';

var PANEL = ['lan1', 'lan2', 'lan3', 'lan4'];
var PROTO = [['dhcp', 'DHCP / IPoE'], ['pppoe', 'PPPoE'], ['static', '静态地址']];
var PRIMARY = [['wan', '光口 (WAN1) 优先'], ['wan2', '电口 (WAN2) 优先']];

var PORTS = [
	{ id: 'eth0', label: 'PON',  tag: 'PON [光口]',  physType: '光口 · eth0',     isPon: true },
	{ id: 'lan1', label: 'LAN1', tag: 'LAN1 [2.5G]', physType: '2.5G 电口 · lan1', isPon: false },
	{ id: 'lan2', label: 'LAN2', tag: 'LAN2 [1G]',   physType: '千兆电口 · lan2',  isPon: false },
	{ id: 'lan3', label: 'LAN3', tag: 'LAN3 [1G]',   physType: '千兆电口 · lan3',  isPon: false },
	{ id: 'lan4', label: 'LAN4', tag: 'LAN4 [1G]',   physType: '千兆电口 · lan4',  isPon: false }
];

// The window the board waits in before it puts the old configuration back.
var DEADLINE = 90;
// How many rounds of three seconds the board has to answer before the
// change is taken for good.
var CONFIRM_AFTER = 6;

function domContent(node, child) {
	while (node.firstChild) node.removeChild(node.firstChild);
	if (Array.isArray(child)) {
		child.forEach(function(c) { if (c != null) node.appendChild(c); });
	} else if (child != null) {
		node.appendChild(child);
	}
}

function dropdown(list, value, disabled) {
	var attrs = { class: 'cbi-input-select' };
	if (disabled) attrs.disabled = true;
	var s = E('select', attrs);
	list.forEach(function(o) {
		var optAttrs = { value: String(o[0]) };
		if (String(o[0]) === String(value)) optAttrs.selected = true;
		var opt = E('option', optAttrs, o[1]);
		if (String(o[0]) === String(value)) opt.selected = true;
		s.appendChild(opt);
	});
	s.value = String(value);
	s.disabled = !!disabled;
	return s;
}

function mkInput(type, placeholder, disabled) {
	var attrs = { type: type, class: 'cbi-input-text', value: '' };
	if (placeholder) attrs.placeholder = placeholder;
	if (disabled) attrs.disabled = true;
	var el = E('input', attrs);
	el.value = '';
	el.disabled = !!disabled;
	return el;
}

function mkBtn(cls, label, disabled, onClick, title) {
	var attrs = { type: 'button', class: cls };
	if (disabled) attrs.disabled = true;
	if (title) attrs.title = title;
	var btn = E('button', attrs, label);
	btn.disabled = !!disabled;
	if (onClick) btn.addEventListener('click', onClick);
	return btn;
}

function facts(pairs) {
	var d = E('dl', { class: 'skd-facts' });
	pairs.forEach(function(p) {
		d.appendChild(E('dt', {}, p[0]));
		d.appendChild(E('dd', {}, p[1]));
	});
	return d;
}

function parseExclude(str) {
	var map = { lan1: false, lan2: false, lan3: false, lan4: false };
	String(str || '').trim().split(/\s+/).forEach(function(tok) {
		if (Object.prototype.hasOwnProperty.call(map, tok)) map[tok] = true;
	});
	return map;
}

function buildConfig(status, policy) {
	var ad = (status && status.adaptive) || {};
	var w2 = (status && status.wan2) || {};
	var rawDev = w2.device || 'none';
	var wan2Dev = PANEL.indexOf(rawDev) >= 0 ? rawDev : 'none';
	var rawProto = w2.proto || 'dhcp';
	var proto = (rawProto === 'pppoe' || rawProto === 'static') ? rawProto : 'dhcp';
	var rawPrimary = (status && status.primary) || (policy && policy.primary) || 'wan';
	var primary = (rawPrimary === 'wan2') ? 'wan2' : 'wan';
	var rawAuto = (ad.auto != null && ad.auto !== '') ? String(ad.auto)
		: ((policy && policy.auto != null) ? String(policy.auto) : '1');
	var rawExclude = (ad.exclude != null) ? String(ad.exclude)
		: ((policy && policy.exclude != null) ? String(policy.exclude) : '');
	return {
		wan2: wan2Dev,
		proto: proto,
		primary: primary,
		auto: rawAuto === '1',
		excluded: parseExclude(rawExclude)
	};
}

function cloneConfig(cfg) {
	return {
		wan2: cfg.wan2,
		proto: cfg.proto,
		primary: cfg.primary,
		auto: !!cfg.auto,
		excluded: {
			lan1: !!cfg.excluded.lan1,
			lan2: !!cfg.excluded.lan2,
			lan3: !!cfg.excluded.lan3,
			lan4: !!cfg.excluded.lan4
		}
	};
}

function effectiveRole(cfg, portId, mgmt) {
	if (portId === 'eth0') return 'wan';
	if (cfg.wan2 === portId) return 'wan';
	if (cfg.auto && !cfg.excluded[portId] && portId !== mgmt) return 'blind';
	return 'lan';
}

function buildExcludeString(cfg, mgmt) {
	var list = [];
	PANEL.forEach(function(p) {
		if (p === mgmt || cfg.excluded[p]) list.push(p);
	});
	return list.join(' ');
}

function findPonPort(ponSnap, name) {
	var list = (ponSnap && Array.isArray(ponSnap.ports)) ? ponSnap.ports : [];
	for (var i = 0; i < list.length; i++) {
		if (list[i] && list[i].name === name) return list[i];
	}
	return null;
}

function getOpticalRxLos(ponSnap) {
	if (!ponSnap) return null;
	if (ponSnap.pon && ponSnap.pon.optical && typeof ponSnap.pon.optical.rx_los === 'boolean')
		return ponSnap.pon.optical.rx_los;
	if (ponSnap.serdes && typeof ponSnap.serdes.rx_los === 'boolean')
		return ponSnap.serdes.rx_los;
	return null;
}

function portTelemetry(port, status, ponSnap) {
	var pInfo = findPonPort(ponSnap, port.id);
	var hasLivePorts = !!(ponSnap && Array.isArray(ponSnap.ports) && ponSnap.ports.length > 0);
	var w1 = (status && status.wan1) || {};
	var w2 = (status && status.wan2) || {};
	if (port.isPon) {
		var wan1Up = w1.up === true;
		var rxLos = getOpticalRxLos(ponSnap);
		var carrier = pInfo && typeof pInfo.carrier === 'boolean' ? pInfo.carrier : null;
		var active = (rxLos === false) || wan1Up;
		var connected = wan1Up || carrier === true;
		return {
			hasLivePorts: hasLivePorts,
			isUp: wan1Up,
			connected: connected,
			active: active,
			rxLos: rxLos,
			carrier: carrier,
			speed: null
		};
	}
	var lanCarrier = pInfo && typeof pInfo.carrier === 'boolean' ? pInfo.carrier : null;
	var lanSpeed = (pInfo && typeof pInfo.speed_mbps === 'number' && !isNaN(pInfo.speed_mbps) && pInfo.speed_mbps > 0)
		? pInfo.speed_mbps : null;
	var isServerWan2Up = (w2.device === port.id && w2.up === true);
	var up = (lanCarrier === true) || (lanCarrier === null && isServerWan2Up);
	return {
		hasLivePorts: hasLivePorts,
		isUp: up,
		connected: up,
		active: up,
		rxLos: null,
		carrier: lanCarrier,
		speed: lanSpeed
	};
}

// Probe the board with client addresses to identify which panel jack the
// management browser is connected to.
function probe(addrs) {
	var best = null;
	var hitAddr = null;
	return (addrs || []).reduce(function(chain, addr) {
		return chain.then(function() {
			if (best && best.mgmt_port) return null;
			return wanport.status(addr).then(function(s) {
				if (!best) best = s;
				if (s && s.mgmt_port) {
					best = s;
					hitAddr = addr;
				}
			}).catch(function() { return null; });
		});
	}, Promise.resolve(null)).then(function() {
		if (best) return { status: best, clientAddr: hitAddr };
		return wanport.status().then(function(s) {
			return { status: s, clientAddr: null };
		}).catch(function() {
			return { status: null, clientAddr: null };
		});
	});
}

return view.extend({
	load: function() {
		return Promise.all([
			wanport.clientAddresses().then(probe),
			uci.load('sk_wan').then(function() {
				return {
					auto: uci.get('sk_wan', 'wan', 'auto') || '1',
					primary: uci.get('sk_wan', 'wan', 'primary') || 'wan',
					exclude: uci.get('sk_wan', 'wan', 'exclude') || ''
				};
			}).catch(function() { return { auto: '1', primary: 'wan', exclude: '' }; }),
			ponStatus.callStatus().catch(function() { return null; })
		]);
	},

	render: function(data) {
		var probed = (data && data[0]) || { status: null, clientAddr: null };
		var liveStatus = probed.status || null;
		var clientAddr = probed.clientAddr || null;
		var policy = (data && data[1]) || { auto: '1', primary: 'wan', exclude: '' };
		var livePon = (data && data[2]) || null;

		var writable = L.hasViewPermission() !== false;
		var knownMgmtPort = (liveStatus && liveStatus.mgmt_port) ? liveStatus.mgmt_port : null;

		var serverCfg = buildConfig(liveStatus, policy);
		var draft = cloneConfig(serverCfg);
		var hasSyncedServer = !!liveStatus;
		var userEdited = false;
		var selectedPort = null;

		var pending = !!(liveStatus && liveStatus.pending === true && liveStatus.confirmed !== true);
		var remaining = 0;
		var streak = 0;
		var probeTimer = null;
		var countdownTimer = null;
		var busy = false;
		var refreshSeq = 0;

		function currentMgmt() {
			if (liveStatus && liveStatus.mgmt_port) return liveStatus.mgmt_port;
			return knownMgmtPort;
		}

		function isDirty() {
			var mgmt = currentMgmt();
			if (draft.wan2 !== serverCfg.wan2) return true;
			if (draft.primary !== serverCfg.primary) return true;
			if (draft.auto !== serverCfg.auto) return true;
			if (draft.proto !== serverCfg.proto) return true;
			for (var i = 0; i < PANEL.length; i++) {
				var p = PANEL[i];
				if (effectiveRole(draft, p, mgmt) !== effectiveRole(serverCfg, p, mgmt)) return true;
			}
			if (draft.proto === 'pppoe' && (userBox.value || passBox.value)) return true;
			if (draft.proto === 'static' && (ipBox.value || maskBox.value || gwBox.value)) return true;
			return false;
		}

		// Persistent controls
		var updated = E('span', { class: 'skd-updated' },
			(liveStatus || livePon) ? '已读取当前快照' : '等待实时快照');
		var banner = E('div', { class: 'skd-wp-banner' },
			!writable ? '当前登录账户无写权限，本页处于只读状态。'
				: pending ? '检测到有待确认的配置变更，请点击「确认保留」以保留改动，或点击「撤销上次修改」立即回滚。'
				: '');

		var autoAttrs = { type: 'checkbox' };
		if (draft.auto) autoAttrs.checked = true;
		if (!writable) autoAttrs.disabled = true;
		var autoBox = E('input', autoAttrs);
		autoBox.checked = !!draft.auto;
		autoBox.disabled = !writable;

		var primarySel = dropdown(PRIMARY, draft.primary, !writable);
		var protoSel = dropdown(PROTO, draft.proto, !writable);

		var userBox = mkInput('text', '宽带账号', !writable);
		var passBox = mkInput('password', '宽带密码', !writable);
		var ipBox = mkInput('text', '例如 192.168.100.2', !writable);
		var maskBox = mkInput('text', '例如 255.255.255.0', !writable);
		var gwBox = mkInput('text', '例如 192.168.100.1', !writable);

		function protoField(label, input) {
			return E('div', { class: 'skd-wp-proto-field' }, [
				E('label', {}, label),
				input
			]);
		}

		var pppoeUserField = protoField('PPPoE 用户名', userBox);
		var pppoePassField = protoField('PPPoE 密码', passBox);
		var staticIpField = protoField('IP 地址', ipBox);
		var staticMaskField = protoField('子网掩码', maskBox);
		var staticGwField = protoField('网关', gwBox);

		var protoPanel = E('div', { class: 'skd-wp-proto-panel' }, [
			pppoeUserField, pppoePassField,
			staticIpField, staticMaskField, staticGwField
		]);

		function refreshProtoPanel() {
			var p = draft.proto;
			protoPanel.style.display = (p === 'dhcp') ? 'none' : '';
			pppoeUserField.style.display = (p === 'pppoe') ? '' : 'none';
			pppoePassField.style.display = (p === 'pppoe') ? '' : 'none';
			staticIpField.style.display = (p === 'static') ? '' : 'none';
			staticMaskField.style.display = (p === 'static') ? '' : 'none';
			staticGwField.style.display = (p === 'static') ? '' : 'none';
		}

		function syncControlsFromDraft() {
			autoBox.checked = !!draft.auto;
			primarySel.value = draft.primary;
			protoSel.value = draft.proto;
			refreshProtoPanel();
		}

		// Dynamic container slots updated via domContent() and E()
		var panelPillWrap = E('span', {});
		var portsWrap = E('div', {});
		var configPillWrap = E('span', {});
		var tableWrap = E('div', { class: 'skd-wp-table-wrap' });
		var warnWrap = E('div', {});
		var foldBody = E('div', {});

		function updateConfirmButton() {
			confirmBtn.disabled = !writable || busy || !pending;
			confirmBtn.textContent = (pending && remaining > 0)
				? ('确认保留 (' + remaining + '秒)')
				: '确认保留';
		}

		function clearPendingTimers() {
			if (probeTimer) { clearInterval(probeTimer); probeTimer = null; }
			if (countdownTimer) { clearInterval(countdownTimer); countdownTimer = null; }
		}

		function setBusy(next) {
			busy = !!next;
			var locked = !writable || busy;
			applyBtn.disabled = locked;
			rollbackBtn.disabled = locked;
			resetBtn.disabled = locked;
			autoBox.disabled = locked;
			primarySel.disabled = locked;
			protoSel.disabled = locked;
			userBox.disabled = locked;
			passBox.disabled = locked;
			ipBox.disabled = locked;
			maskBox.disabled = locked;
			gwBox.disabled = locked;
			updateConfirmButton();
			renderTable();
		}

		function renderPanelCard() {
			var mgmt = currentMgmt();
			var hasLivePorts = !!(livePon && Array.isArray(livePon.ports) && livePon.ports.length > 0);
			var connectedCount = 0;

			var portNodes = PORTS.map(function(port) {
				var tel = portTelemetry(port, liveStatus, livePon);
				if (tel.connected) connectedCount += 1;
				var role = effectiveRole(draft, port.id, mgmt);
				var isMgmt = (port.id === mgmt);

				var cardCls = 'skd-wp-port';
				if (role === 'wan') cardCls += ' skd-wp-port--wan';
				else if (role === 'blind') cardCls += ' skd-wp-port--blind';
				else if (tel.isUp) cardCls += ' skd-wp-port--lan-up';
				else cardCls += ' skd-wp-port--down';
				if (selectedPort === port.id) cardCls += ' skd-wp-port--selected';

				var jack;
				if (port.isPon) {
					jack = E('div', {
						class: 'skd-wp-jack skd-wp-jack--pon' + (tel.active ? ' skd-wp-jack--active' : '')
					});
				} else {
					jack = E('div', { class: 'skd-wp-jack skd-wp-jack--rj45' }, [
						E('span', { class: 'skd-wp-led skd-wp-led--left ' + (tel.isUp ? 'skd-wp-led--amber' : 'skd-wp-led--off') }),
						E('span', { class: 'skd-wp-led skd-wp-led--right ' + (tel.isUp ? 'skd-wp-led--green' : 'skd-wp-led--off') })
					]);
				}

				var nameText;
				if (port.isPon) {
					nameText = 'PON (光口 · eth0)';
				} else if (isMgmt && role === 'wan') {
					nameText = port.label + ' (管理口 🔒 · 备WAN)';
				} else if (isMgmt) {
					nameText = port.label + ' (管理口 🔒)';
				} else if (role === 'wan') {
					nameText = port.label + ' (备WAN)';
				} else {
					nameText = port.label;
				}

				var dotCls = 'skd-wp-dot ';
				if (role === 'wan') dotCls += 'skd-wp-dot--wan';
				else if (role === 'blind') dotCls += 'skd-wp-dot--blind';
				else if (tel.isUp) dotCls += 'skd-wp-dot--up';
				else dotCls += 'skd-wp-dot--down';

				var subText;
				if (port.isPon) {
					var w1Tag = draft.primary === 'wan2' ? 'WAN1 (备)' : 'WAN1 (主)';
					subText = w1Tag + ' · ' + (tel.isUp ? '已连接' : '未连接');
				} else {
					var roleLabel = role === 'wan'
						? (draft.primary === 'wan2' ? 'WAN2 (主)' : 'WAN2 (备)')
						: (role === 'blind' ? '智能盲插' : 'LAN');
					var linkLabel = tel.isUp
						? (tel.speed ? (tel.speed + 'M 已连接') : '已连接')
						: (hasLivePorts ? '未连接' : '等待快照');
					subText = roleLabel + ' · ' + linkLabel;
				}

				var portBtn = E('button', { type: 'button', class: cardCls }, [
					E('span', { class: 'skd-wp-port-tag' }, port.tag),
					jack,
					E('div', { class: 'skd-wp-port-name' }, nameText),
					E('div', { class: 'skd-wp-port-sub' }, [
						E('span', { class: dotCls }),
						E('span', {}, subText)
					])
				]);
				portBtn.addEventListener('click', function() {
					selectedPort = (selectedPort === port.id) ? null : port.id;
					renderPanelCard();
					renderTable();
				});
				return portBtn;
			});

			var pillText = hasLivePorts ? (connectedCount + '/5 口已连接') : '等待实时快照';
			var pillCls = 'skd-wp-pill' + (hasLivePorts && connectedCount > 0 ? ' skd-wp-pill--good' : '');
			domContent(panelPillWrap, E('span', { class: pillCls }, pillText));
			domContent(portsWrap, E('div', { class: 'skd-wp-ports' }, portNodes));
		}

		function renderConfigPill() {
			if (!writable) {
				domContent(configPillWrap, E('span', { class: 'skd-wp-pill' }, '只读模式'));
			} else if (isDirty()) {
				domContent(configPillWrap, E('span', { class: 'skd-wp-pill skd-wp-pill--dirty' }, '有未应用改动'));
			} else {
				domContent(configPillWrap, E('span', { class: 'skd-wp-pill skd-wp-pill--good' }, '配置已同步'));
			}
		}

		function renderWarnings() {
			var nodes = [];
			if (!writable) {
				nodes.push(ui.note('当前登录账户无写权限，本页开关、三态切换与操作按钮已锁定为只读。'));
			}
			var mgmt = currentMgmt();
			if (mgmt && draft.wan2 === mgmt) {
				nodes.push(E('div', { class: 'skd-wp-warn-box' },
					'注意：' + mgmt.toUpperCase() + ' 就是当前访问管理页面的网口。将其切换为 WAN 后管理连接会中断，'
					+ DEADLINE + ' 秒内未确认保留，系统将自动回滚恢复。'));
			}
			domContent(warnWrap, nodes);
		}

		function setPortRole(portId, targetRole) {
			if (!writable || busy || portId === 'eth0') return;
			var mgmt = currentMgmt();
			if (targetRole === 'blind' && (!draft.auto || portId === mgmt)) return;

			if (targetRole === 'lan') {
				if (draft.wan2 === portId) draft.wan2 = 'none';
				draft.excluded[portId] = true;
			} else if (targetRole === 'blind') {
				if (draft.wan2 === portId) draft.wan2 = 'none';
				draft.excluded[portId] = false;
			} else if (targetRole === 'wan') {
				draft.wan2 = portId;
			}
			userEdited = true;
			renderAll();
		}

		function renderTable() {
			var mgmt = currentMgmt();
			var rows = PORTS.map(function(port) {
				var tel = portTelemetry(port, liveStatus, livePon);
				var role = effectiveRole(draft, port.id, mgmt);
				var isMgmt = (port.id === mgmt);

				var dotCls = 'skd-wp-dot ';
				if (role === 'wan') dotCls += 'skd-wp-dot--wan';
				else if (role === 'blind') dotCls += 'skd-wp-dot--blind';
				else if (tel.isUp) dotCls += 'skd-wp-dot--up';
				else dotCls += 'skd-wp-dot--down';

				var connText;
				if (port.isPon) {
					if (tel.isUp) connText = '已连接';
					else if (tel.rxLos === false) connText = '未连接（光信号正常）';
					else if (tel.rxLos === true) connText = '未连接（光信号丢失）';
					else connText = '未连接';
				} else {
					if (tel.isUp) connText = tel.speed ? (tel.speed + 'M · 已连接') : '已连接';
					else if (tel.carrier === false || tel.hasLivePorts) connText = '未连接';
					else connText = '等待快照';
				}

				var badge;
				if (port.isPon) {
					badge = E('span', { class: 'skd-wp-tag-badge skd-wp-tag-badge--fixed' }, '★ 主 WAN (固定)');
				} else if (isMgmt) {
					badge = E('span', { class: 'skd-wp-tag-badge skd-wp-tag-badge--mgmt' }, '🔒 管理口防断网保护');
				} else if (role === 'wan') {
					badge = E('span', { class: 'skd-wp-tag-badge skd-wp-tag-badge--wan2' }, '☆ 备用 WAN');
				} else if (role === 'blind') {
					badge = E('span', { class: 'skd-wp-tag-badge skd-wp-tag-badge--blind' }, '⚡ 参与盲插');
				} else {
					badge = E('span', { class: 'skd-wp-tag-badge' }, '—');
				}

				var segBtns;
				if (port.isPon) {
					segBtns = [
						mkBtn('skd-wp-seg-btn', 'LAN', true, null, '光口固定作为主 WAN'),
						mkBtn('skd-wp-seg-btn', '智能盲插', true, null, '光口固定作为主 WAN'),
						mkBtn('skd-wp-seg-btn skd-wp-seg-btn--wan', 'WAN', true, null, '光口固定作为主 WAN')
					];
				} else {
					var locked = !writable || busy;
					var blindDisabled = locked || !draft.auto || isMgmt;
					var blindTitle = isMgmt
						? '当前管理口已自动排除盲插，防止失联'
						: (!draft.auto ? '请先开启全局盲插防断网保护' : '插拔网线自动协商 WAN/LAN');
					segBtns = [
						mkBtn('skd-wp-seg-btn' + (role === 'lan' ? ' skd-wp-seg-btn--lan' : ''),
							'LAN', locked, function() { setPortRole(port.id, 'lan'); }),
						mkBtn('skd-wp-seg-btn' + (role === 'blind' ? ' skd-wp-seg-btn--blind' : ''),
							'智能盲插', blindDisabled, function() { setPortRole(port.id, 'blind'); }, blindTitle),
						mkBtn('skd-wp-seg-btn' + (role === 'wan' ? ' skd-wp-seg-btn--wan' : ''),
							'WAN', locked, function() { setPortRole(port.id, 'wan'); })
					];
				}

				var trAttrs = {};
				if (selectedPort === port.id) trAttrs.class = 'skd-wp-row--highlight';
				var tr = E('tr', trAttrs, [
					E('td', {}, [E('span', { class: dotCls }), E('strong', {}, port.label)]),
					E('td', {}, port.physType),
					E('td', {}, connText),
					E('td', {}, badge),
					E('td', {}, E('div', { class: 'skd-wp-seg' }, segBtns))
				]);
				return tr;
			});

			var table = E('table', { class: 'skd-wp-table' }, [
				E('thead', {}, E('tr', {}, [
					E('th', {}, '端口'),
					E('th', {}, '物理类型'),
					E('th', {}, '连接状态'),
					E('th', {}, '保护 / 优先级'),
					E('th', {}, '三态智能角色切换')
				])),
				E('tbody', {}, rows)
			]);
			domContent(tableWrap, table);
		}

		function renderTechDrawer() {
			if (!liveStatus) {
				domContent(foldBody, ui.note('特权状态接口暂不可用，未读取到桥内网口与 NPPT 硬件端口类型。'));
				return;
			}
			var w1 = liveStatus.wan1 || {};
			var w2 = liveStatus.wan2 || {};
			var npu = liveStatus.npu || {};
			var ad = liveStatus.adaptive || {};
			var mgmt = currentMgmt();
			var w1Metric = (w1.metric != null && w1.metric !== '') ? String(w1.metric) : '-';
			var w2Metric = (w2.metric != null && w2.metric !== '') ? String(w2.metric) : '-';
			var w1Desc = (w1.device || 'eth0') + ' · 协议 ' + (w1.proto || '-')
				+ ' · 跃点 ' + w1Metric + ' · ' + (w1.up ? '已连接' : '未连接');
			var w2Desc = w2.device
				? (w2.device + ' · 协议 ' + (w2.proto || '-') + ' · 跃点 ' + w2Metric + ' · ' + (w2.up ? '已连接' : '未连接'))
				: '未配置（仅使用光口）';
			var npuDesc = 'wan_ports: ' + (npu.wan_ports || '（空）') + ' / wan_type: ' + (npu.wan_type || '未知');
			var adDesc = (ad.auto === '1' ? '开启' : '关闭') + (ad.exclude ? (' · 排除 ' + ad.exclude) : ' · 无排除口');

			domContent(foldBody, facts([
				['桥内网口', (liveStatus.bridge || []).join('、') || '（无）'],
				['NPPT 端口类型 (wan_ports / wan_type)', npuDesc],
				['当前识别管理口', mgmt ? (mgmt.toUpperCase() + ' (' + mgmt + ')') : '（未识别）'],
				['WAN1 逻辑协议与跃点', w1Desc],
				['WAN2 逻辑协议与跃点', w2Desc],
				['自适应盲插策略', adDesc]
			]));
		}

		function renderAll() {
			renderPanelCard();
			renderConfigPill();
			renderTable();
			renderWarnings();
			renderTechDrawer();
		}

		// Actions & confirmation workflow
		function doConfirm() {
			if (!pending || busy || !writable) return;
			pending = false;
			remaining = 0;
			clearPendingTimers();
			setBusy(true);
			banner.textContent = '正在确认保留改动…';
			wanport.confirmChange().then(function() {
				banner.textContent = '已确认，改动保留。';
				return reloadStatus(false);
			}).catch(function(err) {
				pending = true;
				banner.textContent = '确认没有成功：' + (err && err.message ? err.message : String(err));
			}).finally(function() {
				setBusy(false);
			});
		}

		function armPending() {
			pending = true;
			streak = 0;
			remaining = DEADLINE;
			clearPendingTimers();
			updateConfirmButton();
			banner.textContent = '改动已提交。' + remaining + ' 秒内未确认保留，系统将自动回滚。';

			countdownTimer = setInterval(function() {
				if (!pending) {
					clearPendingTimers();
					return;
				}
				remaining = Math.max(0, remaining - 1);
				updateConfirmButton();
				if (remaining > 0) {
					banner.textContent = '改动已提交，请确认连接正常（' + remaining + ' 秒后自动回滚）。';
				} else {
					pending = false;
					clearPendingTimers();
					updateConfirmButton();
					banner.textContent = '确认窗口已结束，若未确认系统将自动还原。';
					reloadStatus(true);
				}
			}, 1000);

			probeTimer = setInterval(function() {
				if (!pending) return;
				wanport.status(clientAddr || undefined).then(function() {
					streak += 1;
					if (streak >= CONFIRM_AFTER) doConfirm();
				}).catch(function() {
					streak = 0;
				});
			}, 3000);
		}

		function apply() {
			if (busy || !writable) return;
			var device = draft.wan2;
			var proto = draft.proto;
			var needProtoRequired = (draft.wan2 !== serverCfg.wan2 || draft.proto !== serverCfg.proto);
			if (device !== 'none' && needProtoRequired) {
				if (proto === 'pppoe' && !userBox.value.trim()) {
					banner.textContent = 'PPPoE 方式需要填写用户名。';
					return;
				}
				if (proto === 'static' && !ipBox.value.trim()) {
					banner.textContent = '静态地址方式需要填写 IP 地址。';
					return;
				}
			}
			var mgmt = currentMgmt();
			if (mgmt && device === mgmt && typeof window !== 'undefined' && window.confirm &&
				!window.confirm('注意：' + mgmt.toUpperCase() + ' 是当前管理口，切换后管理连接会中断。' + DEADLINE + ' 秒内未确认保留，系统将自动还原。确认继续？')) {
				return;
			}

			var excludeStr = buildExcludeString(draft, mgmt);
			setBusy(true);
			banner.textContent = '正在保存策略并应用端口角色…';
			wanport.applyWan2({
				device: device,
				proto: proto,
				username: userBox.value,
				password: passBox.value,
				ipaddr: ipBox.value,
				netmask: maskBox.value,
				gateway: gwBox.value,
				primary: draft.primary,
				auto: draft.auto,
				exclude: excludeStr
			}).then(function(res) {
				serverCfg = cloneConfig(draft);
				userEdited = false;
				if (res && res.changed === true) {
					armPending();
				} else {
					pending = false;
					remaining = 0;
					clearPendingTimers();
					updateConfirmButton();
					banner.textContent = '配置未发生变化，无需重新应用。';
				}
				renderConfigPill();
				reloadStatus(false);
			}).catch(function(err) {
				banner.textContent = '应用失败：' + (err && err.message ? err.message : String(err));
			}).finally(function() {
				setBusy(false);
			});
		}

		function rollback() {
			if (busy || !writable) return;
			clearPendingTimers();
			pending = false;
			remaining = 0;
			setBusy(true);
			banner.textContent = '正在撤销上次修改…';
			wanport.rollbackChange().then(function() {
				banner.textContent = '已撤销上次修改。';
				return reloadStatus(true);
			}).catch(function(err) {
				banner.textContent = '撤销失败：' + (err && err.message ? err.message : String(err));
			}).finally(function() {
				setBusy(false);
			});
		}

		function reset() {
			if (busy || !writable) return;
			clearPendingTimers();
			pending = false;
			remaining = 0;
			setBusy(true);
			banner.textContent = '正在恢复默认（仅使用光口）…';
			wanport.resetWan().then(function() {
				banner.textContent = '已恢复默认：光口作为唯一 WAN，面板电口全部回归 LAN 桥。';
				return reloadStatus(true);
			}).catch(function(err) {
				banner.textContent = '恢复默认失败：' + (err && err.message ? err.message : String(err));
			}).finally(function() {
				setBusy(false);
			});
		}

		function reloadStatus(forceSyncDraft) {
			var seq = ++refreshSeq;
			return Promise.all([
				wanport.status(clientAddr || undefined).catch(function() { return null; }),
				ponStatus.callStatus().catch(function() { return null; })
			]).then(function(res) {
				if (seq !== refreshSeq) return;
				var nextStatus = res[0];
				var nextPon = res[1];
				liveStatus = nextStatus;
				livePon = nextPon;

				if (nextStatus && nextStatus.mgmt_port) {
					knownMgmtPort = nextStatus.mgmt_port;
				}

				if (nextStatus) {
					var wasDirty = userEdited || isDirty();
					serverCfg = buildConfig(nextStatus, policy);
					if (forceSyncDraft === true || (!hasSyncedServer && !wasDirty) || !wasDirty) {
						draft = cloneConfig(serverCfg);
						if (forceSyncDraft === true) {
							userEdited = false;
							userBox.value = '';
							passBox.value = '';
							ipBox.value = '';
							maskBox.value = '';
							gwBox.value = '';
						}
						syncControlsFromDraft();
					}
					hasSyncedServer = true;
					var srvPending = (nextStatus.pending === true && nextStatus.confirmed !== true);
					if (!srvPending && pending) {
						pending = false;
						remaining = 0;
						clearPendingTimers();
						updateConfirmButton();
					} else if (srvPending && !pending) {
						pending = true;
						updateConfirmButton();
					}
				}

				updated.textContent = (nextStatus || nextPon) ? '已读取当前快照' : '读取失败';
				renderAll();
			});
		}

		// Control listeners
		autoBox.addEventListener('change', function() {
			if (!writable || busy) return;
			draft.auto = !!autoBox.checked;
			userEdited = true;
			renderAll();
		});

		primarySel.addEventListener('change', function() {
			if (!writable || busy) return;
			draft.primary = primarySel.value === 'wan2' ? 'wan2' : 'wan';
			userEdited = true;
			renderAll();
		});

		protoSel.addEventListener('change', function() {
			if (!writable || busy) return;
			draft.proto = (protoSel.value === 'pppoe' || protoSel.value === 'static') ? protoSel.value : 'dhcp';
			userEdited = true;
			refreshProtoPanel();
			renderConfigPill();
		});

		[userBox, passBox, ipBox, maskBox, gwBox].forEach(function(inp) {
			inp.addEventListener('input', function() {
				userEdited = true;
				renderConfigPill();
			});
			inp.addEventListener('change', function() {
				userEdited = true;
				renderConfigPill();
			});
		});

		// Footer buttons (4 buttons)
		var applyBtn = mkBtn('cbi-button cbi-button-action', '保存并应用', !writable, apply);
		var confirmBtn = mkBtn('cbi-button', '', !writable || !pending, doConfirm);
		var rollbackBtn = mkBtn('cbi-button', '撤销上次修改', !writable, rollback);
		var resetBtn = mkBtn('cbi-button cbi-button-remove', '恢复默认', !writable, reset);

		// Header refresh button
		var refreshBtn = mkBtn('cbi-button skd-wp-head-btn', '刷新', false, function() {
			reloadStatus(false);
		});

		// Assemble Card 1: Hardware Port Visualization
		var panelCard = E('section', { class: 'skd-card' }, [
			E('div', { class: 'skd-card-head' }, [
				E('h3', {}, '物理硬件面板仿真与实时状态'),
				panelPillWrap
			]),
			portsWrap
		]);

		// Assemble Card 2: Port Role Configuration & Tri-State Controls
		var toolbar = E('div', { class: 'skd-wp-toolbar' }, [
			E('div', { class: 'skd-wp-global-guard' }, [
				E('div', {}, [
					E('strong', {}, '全局盲插防断网保护'),
					E('label', { class: 'skd-wp-switch' }, [
						autoBox,
						E('span', { class: 'skd-wp-switch-track' })
					])
				]),
				E('div', { class: 'skd-wp-subtext' }, '插拔网线自动协商，当前访问的管理端口自动防断网保护，防止失联')
			]),
			E('div', { class: 'skd-wp-selects' }, [
				E('div', { class: 'skd-wp-inline-field' }, [
					E('label', {}, '主备策略'),
					primarySel
				]),
				E('div', { class: 'skd-wp-inline-field' }, [
					E('label', {}, '上网方式'),
					protoSel
				])
			])
		]);

		var footer = E('div', { class: 'skd-wp-footer' }, [
			banner,
			E('div', { class: 'skd-actions' }, [applyBtn, confirmBtn, rollbackBtn, resetBtn])
		]);

		var configCard = E('section', { class: 'skd-card' }, [
			E('div', { class: 'skd-card-head' }, [
				E('h3', {}, '端口角色配置与三态智能控制'),
				configPillWrap
			]),
			toolbar,
			protoPanel,
			tableWrap,
			warnWrap,
			footer
		]);

		// Bottom collapsed technical drawer
		var techDrawer = E('details', { class: 'skd-fold' }, [
			E('summary', {}, '高级状态：桥内网口与 NPPT 硬件端口类型'),
			foldBody
		]);

		if (!document.querySelector('link[data-skd840n]'))
			document.head.appendChild(E('link', { rel: 'stylesheet', href: L.resource('skd840n/status.css'), 'data-skd840n': '1' }));

		refreshProtoPanel();
		updateConfirmButton();
		renderAll();
		poll.add(function() { return reloadStatus(false); }, 5);

		return E('div', { class: 'skd-pon' }, [
			E('div', { class: 'skd-page-header' }, [
				E('div', { class: 'skd-page-title' }, [
					E('h2', {}, 'WAN 接入口'),
					E('span', { class: 'skd-eyebrow' }, 'SK-D840N · ZX279133')
				]),
				E('div', { class: 'skd-refresh-controls' }, [
					updated,
					refreshBtn,
					E('a', { class: 'cbi-button skd-wp-head-btn', href: L.url('admin/onu/status') }, '运行状态')
				])
			]),
			E('p', { class: 'cbi-map-descr skd-page-descr' }, '管理光口主 WAN 与面板电口备用 WAN / 智能盲插角色。光口恒作为主入口，当前管理口自动防断网保护。'),
			panelCard,
			configCard,
			techDrawer
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
