'use strict';
'require baseclass';
'require poll';
'require rpc';
// Card layout and refresh interaction adapted from the donor; see UPSTREAM.
var callInterfaces = rpc.declare({object: 'network.interface', method: 'dump', expect: {'interface': []}, reject: true});
function value(v) { return v == null || v === '' ? '未提供' : String(v); }
function note(text) { return E('p', {class: 'skd-note'}, text); }
function tile(label, text) { return E('div', {class: 'skd-tile'}, [E('span', {class: 'skd-note'}, label), E('strong', {}, value(text))]); }
function grid(children) { return E('div', {class: 'skd-grid'}, children); }
function card(title, body) { return E('section', {class: 'skd-card'}, [E('h3', {}, title), body]); }
function link(label, path) { return E('a', {class: 'cbi-button', href: L.url(path)}, label); }
function networks(data) {
	return card('接口实时状态', grid((data || []).map(function(n) {
		return tile(n.interface, n.up === true ? '已连接' : n.up === false ? '未连接' : null);
	})));
}
function services() { return note('当前 ZX279133 光口收发尚未接通，未提供可验证的 OLT GEM/组播业务通道。'); }
function page(title, description, initial, refresh, render, extra) {
	if (!document.querySelector('link[data-skd840n]')) document.head.appendChild(E('link', {rel: 'stylesheet', href: L.resource('skd840n/status.css'), 'data-skd840n': '1'}));
	var live = E('div', {class: 'skd-live'}), updated = E('span', {class: 'skd-updated'}), refreshSeq = 0;
	function display(data) {
		domContent(live, data == null ? card('状态不可用', note('状态读取失败或服务尚未启动。')) : render(data));
		updated.textContent = data == null ? '读取失败' : '已读取当前快照';
	}
	function reload() {
		var seq = ++refreshSeq;
		return refresh().then(function(data) {
			if (seq !== refreshSeq) return;
			display(data);
		}).catch(function() {
			if (seq !== refreshSeq) return;
			display(null);
		});
	}
	display(initial);
	poll.add(reload, 5);
	var nodes = [
		E('div', {class: 'skd-page-header'}, [
			E('div', {class: 'skd-page-title'}, [E('h2', {}, title), E('span', {class: 'skd-eyebrow'}, 'SK-D840N · ZX279133')]),
			E('div', {class: 'skd-refresh-controls'}, [updated, E('button', {type: 'button', class: 'cbi-button', click: reload}, '刷新')])
		])
	];
	if (description) nodes.push(E('p', {class: 'cbi-map-descr skd-page-descr'}, description));
	nodes.push(live);
	if (extra) nodes.push(extra);
	return E('div', {class: 'skd-pon'}, nodes);
}
function domContent(node, child) { while (node.firstChild) node.removeChild(node.firstChild); node.appendChild(child); }
function diagnostics(data) {
	// A second allowlist protects exports even if future RPC methods grow fields.
	if (!data) return '状态不可用';
	var platform = data.platform || {}, capabilities = data.capabilities || {}, acceleration = data.acceleration || {}, transport = data.transport;
	var pon = data.pon || {}, opt = pon.optical, serdes = data.serdes, oam = data.oam;
	return JSON.stringify({schema: data.schema, queried_at: data.queried_at, platform: {model: platform.model, soc: platform.soc},
		capabilities: {identity_configuration: capabilities.identity_configuration, generic_omci: capabilities.generic_omci,
			oam_engine: capabilities.oam_engine, all_pon_modes: capabilities.all_pon_modes,
			pon_transport: capabilities.pon_transport, hardware_offload_control: capabilities.hardware_offload_control,
			cpu_frequency_control: capabilities.cpu_frequency_control}, service: data.service && {
			live: data.service.live, enabled: data.service.enabled, configuration_valid: data.service.configuration_valid,
			identity_configured: data.service.identity_configured, engine_ready: data.service.engine_ready,
			omci_engine_ready: data.service.omci_engine_ready, oam_engine_ready: data.service.oam_engine_ready,
			pon_mode: data.service.pon_mode, active_mode: data.service.active_mode, mode_error: data.service.mode_error,
			transport_ready: data.service.transport_ready, error: data.service.error, kernel_identity_error: data.service.kernel_identity_error
		}, transport: transport && {implemented: transport.implemented, channel_ready: transport.channel_ready,
			rx_ready: transport.rx_ready, mic_ready: transport.mic_ready, submitted: transport.submitted, completed: transport.completed, error: transport.error},
		oam: oam && {engine_ready: oam.engine_ready, operator: oam.operator, discovery: oam.discovery,
			ctc_version: oam.ctc_version, auth: oam.auth, rx_frames: oam.rx_frames, tx_frames: oam.tx_frames},
		serdes: serdes && {profile: serdes.profile, mode: serdes.mode, pll_lock: serdes.pll_lock,
			cdr_lock: serdes.cdr_lock, rx_los: serdes.rx_los, diff_words: serdes.diff_words},
		pon: {software_state: pon.software_state, configured_mode: pon.configured_mode, active_mode: pon.active_mode,
			chip_supported_modes: pon.chip_supported_modes, bosa_supported_modes: pon.bosa_supported_modes,
			mode_compatible: pon.mode_compatible, transport_ready: false,
			optical: opt && {chip: opt.chip, part_number: opt.part_number, temp_mc: opt.temp_mc, vcc_mv: opt.vcc_mv,
				bias_ua: opt.bias_ua, tx_01uw: opt.tx_01uw, rx_01uw: opt.rx_01uw, tx_disabled: opt.tx_disabled, rx_los: opt.rx_los}},
		acceleration: {firewall4: acceleration.firewall4, hardware_verified: acceleration.hardware_verified, flows: acceleration.flows}, ports: (data.ports || []).map(function(p) {
			return {name: p.name, carrier: p.carrier, speed_mbps: p.speed_mbps, rx_packets: p.rx_packets, tx_packets: p.tx_packets, rx_errors: p.rx_errors, rx_dropped: p.rx_dropped};
		})}, null, 2);
}
return baseclass.extend({value: value, note: note, tile: tile, grid: grid, card: card, page: page,
	link: link, snapshot: callInterfaces, networks: networks, services: services, diagnostics: diagnostics});
