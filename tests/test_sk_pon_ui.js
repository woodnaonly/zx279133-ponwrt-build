// SPDX-License-Identifier: GPL-2.0-only
// Execute the actual LuCI view renderers with a small DOM/UCI/RPC fixture.
// No browser framework or network dependency is needed for these regression tests.
'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const root = path.resolve(__dirname, '..');
const resources = path.join(root, 'overlays/package/luci-app-sk-d840n-pon/htdocs/luci-static/resources');
const menu = JSON.parse(fs.readFileSync(path.join(root, 'overlays/package/luci-app-sk-d840n-pon/root/usr/share/luci/menu.d/luci-app-sk-d840n-pon.json'), 'utf8'));

class Element {
	constructor(tag, attrs = {}, children = []) {
		this.tag = tag; this.attrs = attrs; this.children = []; this.textContent = '';
		this.style = {}; this.handlers = {};
		for (const child of [children].flat(Infinity)) if (child != null) this.appendChild(child);
	}
	appendChild(child) { this.children.push(child); return child; }
	removeChild(child) { this.children.splice(this.children.indexOf(child), 1); }
	get firstChild() { return this.children[0]; }
	addEventListener(type, handler) { this.handlers[type] = handler; }
}
function content(node) {
	return node instanceof Element ? [node.textContent, ...node.children.map(content)].join(' ') : String(node);
}
function hasTag(node, tag) {
	if (!(node instanceof Element)) return false;
	return node.tag === tag || node.children.some(child => hasTag(child, tag));
}
function hasClass(node, cls) {
	if (!(node instanceof Element)) return false;
	const names = String((node.attrs && node.attrs.class) || '').split(/\s+/);
	return names.includes(cls) || node.children.some(child => hasClass(child, cls));
}

function fixture(scenario) {
	const modules = {}, maps = [], polls = [], execCalls = [], uciCalls = [];
	const pkgConfigs = {network: scenario.network || {}, pon: scenario.ponUci || {}, sk_wan: scenario.skWan || {}};
	let addSeq = 0;
	const uci = {
		load: async () => {},
		get: (config, section, option) => ((pkgConfigs[config] || pkgConfigs.network)[section] || {})[option],
		add: (config, type) => {
			const sid = `cfg_${config}_${++addSeq}`;
			uciCalls.push(['add', config, type, sid]);
			return sid;
		},
		set: (config, section, option, val) => { uciCalls.push(['set', config, section, option, val]); },
		unset: (config, section, option) => { uciCalls.push(['unset', config, section, option]); },
		save: async () => { uciCalls.push(['save']); },
		apply: async () => { uciCalls.push(['apply']); },
		sections: (config, type) => Object.entries(pkgConfigs[config] || pkgConfigs.network).filter(([, s]) => s['.type'] === type).map(([name, s]) => ({'.name': name, ...s}))
	};
	const form = {Map: class {
		constructor(...args) { this.args = args; this.sections = []; maps.push(this); }
		section(type, ...args) {
			const section = {args, options: [], tab() {}, formvalue() {}, option(type, name, title) {
				const option = {name, title, section: this, values: [], deps: [], value(...v) { this.values.push(v); }, depends(...d) { this.deps.push(d); }};
				this.options.push(option); return option;
			}, taboption(tab, ...args) { return this.option(...args); }};
			this.sections.push(section); return section;
		}
		render() { return Promise.resolve(new Element('form', {}, this.args)); }
	}};
	const rpc = {declare: ({object, method}) => async (...args) => {
		if (scenario.failRPC) throw Error('unavailable');
		if (object === 'luci.skd840n-pon') {
			if (method === 'wan_status') {
				const raw = typeof scenario.wanStatus === 'function' ? scenario.wanStatus(args)
					: (scenario.wanStatus || (typeof scenario.exec === 'function' ? scenario.exec(['/usr/libexec/sk-wan-switch', args[0] ? ['status', args[0]] : ['status']]) : (scenario.exec || JSON.stringify(wanStatus))));
				return typeof raw === 'string' ? JSON.parse(raw) : raw;
			}
			return scenario.pon;
		}
		if (object === 'luci.skd840n-system') return scenario.system;
		if (object === 'system') return {};
		if (object === 'file' && method === 'exec') {
			execCalls.push(args);
			if (args[0] === '/usr/libexec/sk-cpu-freq') {
				return {code: 0, stdout: scenario.cpuExec || JSON.stringify(cpuReply), stderr: ''};
			}
			return {code: 0, stdout: typeof scenario.exec === 'function' ? scenario.exec(args) : (scenario.exec || JSON.stringify(wanStatus)), stderr: ''};
		}
		if (object === 'luci-rpc' && method === 'getHostHints') return scenario.hints || {'84:47:09:5b:bd:2c': {ipaddrs: ['192.168.9.25'], ip6addrs: []}};
		if (object === 'uci' && method === 'commit') { uciCalls.push(['commit', args[0]]); return {}; }
		if (method === 'get_proto_handlers') return scenario.protocols || {};
		if (method === 'dump') return [];
		throw Error('unexpected RPC: ' + object + '.' + method);
	}};
	const context = vm.createContext({
		E: (tag, attrs, children) => new Element(tag, attrs, children),
		L: {url: x => '/cgi-bin/luci/' + x, resource: x => '/luci-static/resources/' + x,
			hasViewPermission: () => scenario.writable !== false, toArray: x => x == null ? [] : [].concat(x)},
		document: {head: new Element('head'), querySelector() { return null; }},
		window: scenario.confirm ? {confirm: scenario.confirm} : undefined,
		TextEncoder, JSON, Object, String, Array, Promise, Blob, URL, setTimeout, setInterval, clearInterval
	});
	function load(name) {
		if (modules[name]) return modules[name];
		const source = fs.readFileSync(path.join(resources, name + '.js'), 'utf8');
		const dependencies = [];
		const code = source.replace(/'require ([^']+)';/g, (_, dependency) => {
			const [module, alias] = dependency.split(' as ');
			dependencies.push([module, alias || module.split('.').at(-1)]); return '';
		});
		const builtins = {baseclass: {extend: x => x}, view: {extend: x => x}, poll: {add: f => polls.push(f)}, rpc, uci, form, dom: {}, 'tools.widgets': {}};
		const names = [], values = [];
		for (const [module, alias] of dependencies) {
			names.push(alias); values.push(builtins[module] || load(module.replaceAll('.', '/')));
		}
		return modules[name] = vm.runInContext('(function(' + names.join(',') + '){' + code + '\n})', context, {filename: name})(...values);
	}
	return {load, maps, polls, execCalls, uciCalls};
}

// The answer of the privileged command that moves the second WAN around.
const wanStatus = {ok: true, wan1: {device: 'eth0', proto: 'dhcp', metric: '10', up: true},
	wan2: {device: 'lan2', proto: 'dhcp', metric: '20', up: false, disabled: ''},
	bridge: ['lan1', 'lan3', 'lan4'], primary: 'wan',
	adaptive: {auto: '1', exclude: ''}, npu: {wan_ports: '', wan_type: 'N'},
	mgmt_port: 'lan1', pending: false, confirmed: false};
const cpuReply = {ok: true, applied: true, governor: 'userspace', current_khz: 1200000,
	min_khz: 500000, max_khz: 1400000, scaling_min_khz: 500000, scaling_max_khz: 1400000,
	setspeed_khz: 1200000, available_governors: ['userspace', 'performance', 'schedutil'],
	available_frequencies: [500000, 688128, 900000, 1000000, 1100000, 1200000, 1300000, 1400000],
	persisted: {enabled: true, governor: 'userspace', min_khz: 500000, max_khz: 1400000, setspeed_khz: 1200000}};
const state = {schema: 1, platform: {model: 'SK-D840N', soc: 'ZX279133'}, capabilities: {},
	service: {live: true, enabled: true, configuration_valid: true, engine_ready: true},
	pon: {software_state: 'O1'}, ports: [], acceleration: {firewall4: false, flows: null}};
const views = Object.values(menu).filter(m => m.action.type === 'view').map(m => 'view/' + m.action.path);
assert.equal(views.length, 9);

(async function main() {
	let renders = 0;
	for (const scenario of [
		{pon: state, system: {cpu: {cores: 2, current_khz: null}, temperature_mC: null}},
		{pon: {...state, service: null, acceleration: {firewall4: true}}, system: {cpu: {cores: null}}},
		{failRPC: true},
		{pon: state, system: {cpu: {cores: 2}}, writable: false}
	]) {
		for (const name of views) {
			const test = fixture(scenario), page = test.load(name);
			const dom = await page.render(await page.load());
			assert.ok(dom instanceof Element, name);
			assert.ok(!hasTag(dom, 'header'), name + ': must not render bare <header> (collides with Argon 3 header::after)');
			assert.ok(hasClass(dom, 'skd-page-header'), name + ': must render floating .skd-page-header card');
			assert.ok(hasClass(dom, 'skd-page-descr'), name + ': must render .skd-page-descr below header card');
			const text = content(dom);
			assert.ok(!/NaN|undefined|已生效/.test(text), name + ': fabricated or invalid display');
			if (name.endsWith('overview') && !scenario.failRPC) assert.match(text, /硬件线路未接通/);
			if (name.endsWith('cpu') && !scenario.failRPC) assert.match(text, /只读/);
			if (scenario.writable === false) assert.ok(test.maps.every(m => m.readonly));
			for (const poll of test.polls) await poll();
			renders++;
		}
	}
	const wan = {'.type': 'interface', device: 'eth0', proto: 'dhcp'};
	for (const protocols of [{}, {dhcp: {}}, {dhcp: {}, pppoe: {}, static: {}}]) {
		const test = fixture({pon: state, protocols, network: {wan}}), page = test.load('view/skd840n/internet');
		await page.render(await page.load());
		const sections = test.maps[0].sections;
		assert.equal(sections.length, protocols.dhcp ? 1 : 0);
		if (sections.length) assert.deepEqual(sections[0].options[0].values.map(v => v[0]), Object.keys(protocols));
	}
	const test = fixture({pon: state}), ui = test.load('skd840n/ui');
	const cfgTest = fixture({pon: {...state, pon: {software_state: 'O1', configured_mode: 'xgpon', active_mode: 'xgpon',
		chip_supported_modes: ['gpon', 'xgpon', 'xgspon', 'epon', '10gepon_asym', '10gepon_sym'],
		bosa_supported_modes: ['xgpon', '10gepon_asym'], mode_compatible: true,
		optical: {chip: 'GN28L95', part_number: 'GN28L95', supported_modes: ['xgpon', '10gepon_asym'],
			temp_mc: 40000, vcc_mv: 3300, bias_ua: 0, tx_01uw: 0, rx_01uw: 0, tx_disabled: true, rx_los: true}},
		serdes: {profile: 'xgpon', mode: 2, pll_lock: true, cdr_lock: false, rx_los: true, diff_words: 0},
		oam: {engine_ready: false, operator: 'off', discovery: 'passive-wait'}}});
	const cfgPage = cfgTest.load('view/skd840n/config');
	await cfgPage.render(await cfgPage.load());
	const modeOpt = cfgTest.maps[0].sections[0].options.find(o => o.name === 'pon_mode');
	assert.ok(modeOpt, 'pon_mode option present in config.js');
	assert.deepEqual(modeOpt.values.map(v => v[0]), ['xgpon', 'xgspon', 'gpon', '10gepon_asym', '10gepon_sym', 'epon', 'auto']);
	const sensitive = {...state, password: 'SECRET', registration_id: 'SECRET', psk: 'SECRET',
		platform: {...state.platform, password: 'SECRET'}, capabilities: {password: 'SECRET'},
		service: {...state.service, password: 'SECRET'}, acceleration: {password: 'SECRET'}, ports: [{name: 'eth0', mac: 'SECRET', regid: 'SECRET'}]};
	assert.ok(!ui.diagnostics(sensitive).includes('SECRET'), 'recursive diagnostic field allowlists');
	assert.match(ui.diagnostics(sensitive), /SK-D840N/);

	// P1-9: opticalCard must render '未提供' (never fabricated 0.0) when debugfs fallback leaves temp/vcc/bias null,
	// and modeLabel must recognize '10gepon' alias as 10G-EPON 非对称.
	const statusMod = test.load('skd840n/status');
	assert.match(statusMod.modeLabel('10gepon'), /10G-EPON 非对称/);
	const optNullDom = statusMod.opticalCard({
		pon: {optical: {present: true, chip: 'UX3361', temp_mc: null, vcc_mv: null, bias_ua: null, tx_01uw: null, rx_01uw: null, tx_disabled: true, rx_los: true}},
		serdes: {profile: 'xgpon', pll_lock: true, cdr_lock: false, rx_los: true, diff_words: 0}
	});
	const optNullText = content(optNullDom);
	assert.ok(!/0\.0 ℃|0\.00 V|0\.00 mA/.test(optNullText), 'opticalCard must not fabricate 0.0 for null telemetry: ' + optNullText);
	assert.match(optNullText, /未提供 \/ 未提供/);

	// Interactive cpufreq control test: active cpufreq renders controls and invokes /usr/libexec/sk-cpu-freq
	const cpuSystem = {
		cpu: {
			cores: 2, current_khz: 1000000, min_khz: 500000, max_khz: 1400000,
			scaling_min_khz: 500000, scaling_max_khz: 1400000, setspeed_khz: 1000000,
			governor: 'userspace', driver: 'cpufreq-dt',
			available_governors: ['userspace', 'performance', 'schedutil'],
			available_frequencies: [500000, 688128, 900000, 1000000, 1100000, 1200000, 1300000, 1400000],
			frequency_control: true
		},
		temperature_mC: 50200, voltage_mV: 926
	};
	const cpuTest = fixture({pon: state, system: cpuSystem});
	const cpuPage = cpuTest.load('view/skd840n/cpu');
	const cpuDom = await cpuPage.render(await cpuPage.load());
	const cpuText = content(cpuDom);
	assert.match(cpuText, /CPU 频率调节/);
	assert.match(cpuText, /926 mV/);
	assert.match(cpuText, /应用调频/);
	assert.ok(!/无可用的 cpufreq/.test(cpuText), 'must not show unavailable banner when cpufreq is active');
	function findButton(node, label) {
		if (!(node instanceof Element)) return null;
		if (node.tag === 'button' && content(node).includes(label)) return node;
		for (const child of node.children) {
			const hit = findButton(child, label);
			if (hit) return hit;
		}
		return null;
	}
	const applyBtn = findButton(cpuDom, '应用调频');
	assert.ok(applyBtn && typeof applyBtn.handlers.click === 'function', 'apply button present');
	applyBtn.handlers.click();
	await new Promise(r => setTimeout(r, 10));
	assert.equal(cpuTest.execCalls.length, 1);
	assert.equal(cpuTest.execCalls[0][0], '/usr/libexec/sk-cpu-freq');
	assert.equal(cpuTest.execCalls[0][1][0], 'set');

	// Read-only account keeps cpufreq controls disabled
	const roCpuTest = fixture({pon: state, system: cpuSystem, writable: false});
	const roCpuPage = roCpuTest.load('view/skd840n/cpu');
	const roCpuDom = await roCpuPage.render(await roCpuPage.load());
	assert.match(content(roCpuDom), /只读/);
	assert.equal(findButton(roCpuDom, '应用调频').disabled, true);
	assert.equal(roCpuTest.execCalls.length, 0, 'P1-18: read-only cpu page must not invoke file.exec');

	// CSS regression checks: guard against Argon 3 header::after overlay and inline tile gluing
	const statusCss = fs.readFileSync(path.join(resources, 'skd840n/status.css'), 'utf8');
	assert.match(statusCss, /--skd-raised:\s*var\(--surface-raised/, 'status.css must bind --skd-raised to Argon --surface-raised');
	assert.match(statusCss, /\.skd-page-header\s*\{[^}]*margin:\s*0;[^}]*background:\s*var\(--skd-raised\)/s, 'status.css must render .skd-page-header as opaque top card');
	assert.match(statusCss, /\.skd-page-header::after\s*\{[^}]*content:\s*none/, 'status.css must disable .skd-page-header::after');
	assert.match(statusCss, /\.skd-tile\s*>\s*strong/, 'status.css must style .skd-tile > strong');

	// ZWRT round-2 frontend hardening checks
	const internetSrc = fs.readFileSync(path.join(resources, 'view/skd840n/internet.js'), 'utf8');
	assert.ok(!/o\.depends\('proto',\s*'pppoe'\);\s*o\.retain\s*=\s*true/.test(internetSrc),
		'internet.js ipv6 option must not retain stale PPPoE ipv6 value after switching to DHCP/static');
	const uiSrc = fs.readFileSync(path.join(resources, 'skd840n/ui.js'), 'utf8');
	assert.match(uiSrc, /refreshSeq/, 'ui.js reload() must guard against stale out-of-order poll responses');
	const wanportSrc = fs.readFileSync(path.join(resources, 'view/skd840n/wanport.js'), 'utf8');
	assert.match(wanportSrc, /refreshSeq/, 'wanport.js reloadStatus() must guard against out-of-order responses');
	assert.match(wanportSrc, /setBusy\(/, 'wanport.js action buttons must lock while submitting');
	assert.match(wanportSrc, /handleSaveApply:\s*null/, 'view/skd840n/wanport.js must suppress default footer buttons');

	// ZWRT #40 regression: savePolicy() must save + commit single sk_wan package, never uci.apply()
	const wanportApiSrc = fs.readFileSync(path.join(resources, 'skd840n/wanport.js'), 'utf8').replace(/\/\/.*$/gm, '');
	assert.ok(!/uci\.apply\s*\(/.test(wanportApiSrc), 'skd840n/wanport.js must not call uci.apply() without confirm loop');
	const wpFix = fixture({pon: state, system: cpuSystem});
	const wpApi = wpFix.load('skd840n/wanport');
	await wpApi.savePolicy(true, 'lan3');
	assert.deepEqual(wpFix.uciCalls, [
		['set', 'sk_wan', 'wan', 'auto', '1'],
		['set', 'sk_wan', 'wan', 'exclude', 'lan3'],
		['save'],
		['commit', 'sk_wan']
	]);
	wpFix.uciCalls.length = 0;
	await wpApi.savePolicy(false, '');
	assert.deepEqual(wpFix.uciCalls, [
		['set', 'sk_wan', 'wan', 'auto', '0'],
		['unset', 'sk_wan', 'wan', 'exclude'],
		['save'],
		['commit', 'sk_wan']
	]);

	// ZWRT round-5: config.js PON MAC single source of truth in /etc/config/network (eth0 device)
	const macFixNew = fixture({
		pon: {...state, ports: [{name: 'eth0', mac: '02:aa:bb:cc:dd:ee'}]},
		network: {},
		ponUci: {pon: {mac_address: '02:11:22:33:44:66'}}
	});
	const macPageNew = macFixNew.load('view/skd840n/config');
	await macPageNew.render(await macPageNew.load());
	const macOptNew = macFixNew.maps[0].sections[0].options.find(o => o.name === 'mac_address');
	assert.equal(macOptNew.placeholder, '02:aa:bb:cc:dd:ee');
	assert.equal(macOptNew.cfgvalue('pon'), '02:11:22:33:44:66');
	assert.equal(macOptNew.validate('pon', ''), true);
	assert.equal(macOptNew.validate('pon', '02-11-22-33-44-55'), true);
	assert.notEqual(macOptNew.validate('pon', '00:00:00:00:00:00'), true);
	assert.notEqual(macOptNew.validate('pon', 'ff:ff:ff:ff:ff:ff'), true);
	assert.notEqual(macOptNew.validate('pon', '01:22:33:44:55:66'), true);
	macOptNew.write('pon', '02-11-22-33-44-55');
	assert.deepEqual(macFixNew.uciCalls, [
		['add', 'network', 'device', 'cfg_network_1'],
		['set', 'network', 'cfg_network_1', 'name', 'eth0'],
		['set', 'network', 'cfg_network_1', 'macaddr', '02:11:22:33:44:55'],
		['unset', 'pon', 'pon', 'mac_address']
	]);

	const macFixExist = fixture({
		pon: state,
		network: {dev_eth0: {'.type': 'device', name: 'eth0', macaddr: '02:de:ad:be:ef:01'}},
		ponUci: {pon: {mac_address: '02:11:22:33:44:66'}}
	});
	const macPageExist = macFixExist.load('view/skd840n/config');
	await macPageExist.render(await macPageExist.load());
	const macOptExist = macFixExist.maps[0].sections[0].options.find(o => o.name === 'mac_address');
	assert.equal(macOptExist.cfgvalue('pon'), '02:de:ad:be:ef:01');
	macOptExist.write('pon', '02:aa:bb:cc:dd:ff');
	assert.deepEqual(macFixExist.uciCalls, [
		['set', 'network', 'dev_eth0', 'macaddr', '02:aa:bb:cc:dd:ff'],
		['unset', 'pon', 'pon', 'mac_address']
	]);
	macFixExist.uciCalls.length = 0;
	macOptExist.remove('pon');
	assert.deepEqual(macFixExist.uciCalls, [
		['unset', 'network', 'dev_eth0', 'macaddr'],
		['unset', 'pon', 'pon', 'mac_address']
	]);

	// ZWRT round-6: config.js mode-specific option.depends('pon_mode', ...) + retain
	const cfgOpts = new Map(cfgTest.maps[0].sections[0].options.map(o => [o.name, o]));
	const expectedDepends = {
		gpon_password: [['pon_mode', 'gpon'], ['pon_mode', 'auto']],
		registration_id_format: [['pon_mode', 'xgpon'], ['pon_mode', 'xgspon'], ['pon_mode', 'auto']],
		registration_id: [['pon_mode', 'xgpon'], ['pon_mode', 'xgspon'], ['pon_mode', 'auto']],
		omcc_version: [['pon_mode', 'gpon'], ['pon_mode', 'xgpon'], ['pon_mode', 'xgspon'], ['pon_mode', 'auto']],
		disable_enhanced_security: [['pon_mode', 'gpon'], ['pon_mode', 'xgpon'], ['pon_mode', 'xgspon'], ['pon_mode', 'auto']],
		omci_psk: [['pon_mode', 'gpon'], ['pon_mode', 'xgpon'], ['pon_mode', 'xgspon'], ['pon_mode', 'auto']],
		oam_mode: [['pon_mode', 'epon'], ['pon_mode', '10gepon_asym'], ['pon_mode', '10gepon_sym'], ['pon_mode', 'auto']],
		ctc_version: [['pon_mode', 'epon'], ['pon_mode', '10gepon_asym'], ['pon_mode', '10gepon_sym'], ['pon_mode', 'auto']]
	};
	for (const [optName, wantDeps] of Object.entries(expectedDepends)) {
		const opt = cfgOpts.get(optName);
		assert.ok(opt, `config.js option ${optName} present`);
		assert.equal(opt.retain, true, `config.js option ${optName} must set retain = true`);
		assert.deepEqual(opt.deps, wantDeps, `config.js option ${optName} depends mismatch`);
	}

	// ZWRT round-7: wanport.js hardware panel visualization, tri-state roles, mgmt guard, confirm flow & read-only
	function findAll(node, pred, out = []) {
		if (!(node instanceof Element)) return out;
		if (pred(node)) out.push(node);
		for (const child of node.children) findAll(child, pred, out);
		return out;
	}
	function nodeHasClass(node, cls) {
		return node instanceof Element && String((node.attrs && node.attrs.class) || '').split(/\s+/).includes(cls);
	}
	const wpPonLive = {
		...state,
		pon: {software_state: 'O5', optical: {rx_los: false}},
		ports: [
			{name: 'eth0', carrier: true, speed_mbps: 1000},
			{name: 'lan1', carrier: true, speed_mbps: 2500},
			{name: 'lan2', carrier: false, speed_mbps: null},
			{name: 'lan3', carrier: true, speed_mbps: 1000},
			{name: 'lan4', carrier: true, speed_mbps: 1000}
		]
	};
	const wpInitialStatus = {
		ok: true,
		wan1: {device: 'eth0', proto: 'dhcp', metric: '10', up: true},
		wan2: {device: 'lan2', proto: 'dhcp', metric: '20', up: false, disabled: ''},
		bridge: ['lan1', 'lan3', 'lan4'],
		primary: 'wan',
		adaptive: {auto: '1', exclude: ''},
		npu: {wan_ports: 'eth0 lan2', wan_type: 'N'},
		mgmt_port: 'lan1',
		pending: false,
		confirmed: false
	};
	let wpCurrentStatus = JSON.parse(JSON.stringify(wpInitialStatus));
	const wpTest = fixture({
		pon: wpPonLive,
		skWan: {wan: {auto: '1', primary: 'wan', exclude: ''}},
		exec: (args) => {
			const sub = args[1] && args[1][0];
			if (sub === 'status') return JSON.stringify(wpCurrentStatus);
			if (sub === 'apply-wan2') {
				const argv = args[1];
				const dev = argv[argv.indexOf('--device') + 1];
				const proto = argv.includes('--proto') ? argv[argv.indexOf('--proto') + 1] : 'dhcp';
				const primary = argv.includes('--primary') ? argv[argv.indexOf('--primary') + 1] : 'wan';
				wpCurrentStatus = {
					...wpCurrentStatus,
					wan2: {...wpCurrentStatus.wan2, device: dev === 'none' ? '' : dev, proto},
					primary,
					adaptive: {
						auto: argv.includes('--auto') ? argv[argv.indexOf('--auto') + 1] : wpCurrentStatus.adaptive.auto,
						exclude: argv.includes('--exclude') ? argv[argv.indexOf('--exclude') + 1] : wpCurrentStatus.adaptive.exclude
					},
					pending: true,
					confirmed: false
				};
				return JSON.stringify({ok: true, changed: true});
			}
			if (sub === 'confirm') {
				wpCurrentStatus = {...wpCurrentStatus, pending: false, confirmed: true};
				return JSON.stringify({ok: true});
			}
			return JSON.stringify({ok: true});
		}
	});
	const wpPage = wpTest.load('view/skd840n/wanport');
	const wpDom = await wpPage.render(await wpPage.load());

	// 1. 5-port hardware panel rendering, live speeds & connected pill
	const portCards = () => findAll(wpDom, n => n.tag === 'button' && nodeHasClass(n, 'skd-wp-port'));
	assert.equal(portCards().length, 5, 'wanport must render 5 hardware port cards');
	const cardTexts = portCards().map(content);
	assert.match(cardTexts[0], /PON \[光口\].*WAN1 \(主\) · 已连接/);
	assert.match(cardTexts[1], /LAN1 \[2\.5G\].*2500M 已连接/);
	assert.match(cardTexts[2], /LAN2 \[1G\].*未连接/);
	assert.match(cardTexts[3], /LAN3 \[1G\].*1000M 已连接/);
	assert.match(cardTexts[4], /LAN4 \[1G\].*1000M 已连接/);
	assert.ok(hasClass(portCards()[0], 'skd-wp-jack--active'), 'PON SC jack must glow when optical/wan1 active');
	assert.ok(hasClass(portCards()[1], 'skd-wp-led--amber') && hasClass(portCards()[1], 'skd-wp-led--green'), 'connected RJ45 must light amber+green LEDs');
	assert.ok(hasClass(portCards()[2], 'skd-wp-led--off'), 'disconnected RJ45 must show off LEDs');
	const wpText = content(wpDom);
	assert.match(wpText, /4\/5 口已连接/, 'panel pill must show dynamic connected port count');
	assert.ok(!/NaN|undefined|已生效/.test(wpText), 'wanport must not render invalid text');

	// 2. Clicking a port card highlights both card (.skd-wp-port--selected) and matching table row (.skd-wp-row--highlight)
	const tableRows = () => findAll(wpDom, n => n.tag === 'tbody')[0].children;
	const rowSegBtns = (idx) => findAll(tableRows()[idx], n => n.tag === 'button' && nodeHasClass(n, 'skd-wp-seg-btn'));
	portCards()[3].handlers.click();
	assert.ok(nodeHasClass(portCards()[3], 'skd-wp-port--selected'), 'clicked port card must gain .skd-wp-port--selected');
	assert.ok(nodeHasClass(tableRows()[3], 'skd-wp-row--highlight'), 'matching table row must gain .skd-wp-row--highlight');
	assert.ok(!nodeHasClass(tableRows()[1], 'skd-wp-row--highlight'), 'non-selected row must not be highlighted');
	portCards()[3].handlers.click();
	assert.ok(!nodeHasClass(portCards()[3], 'skd-wp-port--selected'), 'second click toggles port selection off');

	// 3. Management port (lan1) disables blind-plug; switching lan1 to WAN triggers .skd-wp-warn-box
	assert.equal(rowSegBtns(1)[1].disabled, true, 'mgmt port (lan1) must disable 智能盲插 button');
	assert.equal(findAll(wpDom, n => nodeHasClass(n, 'skd-wp-warn-box')).length, 0, 'no mgmt warning before selecting lan1 as WAN');
	rowSegBtns(1)[2].handlers.click();
	const warnBoxes = findAll(wpDom, n => nodeHasClass(n, 'skd-wp-warn-box'));
	assert.equal(warnBoxes.length, 1, 'switching mgmt port (lan1) to WAN must show .skd-wp-warn-box');
	assert.match(content(warnBoxes[0]), /LAN1.*管理/);

	// 4. Single-select WAN2 mutual exclusion & LAN/blind calculation -> savePolicy + applyWan2 arguments
	// Switch lan3 to WAN: exits lan1/lan2 from WAN2 automatically; switch lan4 to LAN; switch primary to wan2
	rowSegBtns(3)[2].handlers.click();
	assert.equal(findAll(wpDom, n => nodeHasClass(n, 'skd-wp-warn-box')).length, 0, 'moving WAN2 off lan1 clears mgmt warning');
	assert.ok(nodeHasClass(rowSegBtns(3)[2], 'skd-wp-seg-btn--wan'), 'lan3 becomes active WAN2');
	assert.ok(!nodeHasClass(rowSegBtns(2)[2], 'skd-wp-seg-btn--wan'), 'lan2 automatically exits WAN2');
	assert.ok(nodeHasClass(rowSegBtns(2)[1], 'skd-wp-seg-btn--blind'), 'lan2 returns to 智能盲插');
	rowSegBtns(4)[0].handlers.click();
	assert.ok(nodeHasClass(rowSegBtns(4)[0], 'skd-wp-seg-btn--lan'), 'lan4 switches to LAN');
	const wpSelects = findAll(wpDom, n => n.tag === 'select');
	wpSelects[0].value = 'wan2';
	wpSelects[0].handlers.change();

	wpTest.uciCalls.length = 0;
	wpTest.execCalls.length = 0;
	const wpApplyBtn = findButton(wpDom, '保存并应用');
	wpApplyBtn.handlers.click();
	await new Promise(r => setTimeout(r, 20));
	assert.equal(wpTest.uciCalls.length, 0, 'P2-34: apply must pass --auto/--exclude atomically to sk-wan-switch without pre-mutating sk_wan');
	const applyCall = wpTest.execCalls.find(c => c[0] === '/usr/libexec/sk-wan-switch' && c[1][0] === 'apply-wan2');
	assert.ok(applyCall, 'apply-wan2 must be invoked');
	assert.deepEqual(Array.from(applyCall[1]), ['apply-wan2', '--device', 'lan3', '--proto', 'dhcp', '--primary', 'wan2', '--auto', '1', '--exclude', 'lan1 lan4']);

	// 5. After apply, confirm button enters 90s countdown and clicking invokes confirm
	const wpConfirmBtn = findButton(wpDom, '确认保留');
	assert.equal(wpConfirmBtn.disabled, false, 'confirm button must be enabled during 90s countdown');
	assert.match(content(wpConfirmBtn), /确认保留\s*\(90秒\)/, 'confirm button must display 90s countdown');
	wpTest.execCalls.length = 0;
	wpConfirmBtn.handlers.click();
	await new Promise(r => setTimeout(r, 20));
	const confirmCall = wpTest.execCalls.find(c => c[0] === '/usr/libexec/sk-wan-switch' && c[1][0] === 'confirm');
	assert.ok(confirmCall, 'clicking 确认保留 must invoke sk-wan-switch confirm');
	assert.equal(wpConfirmBtn.disabled, true, 'confirm button disables again after confirmation');
	assert.equal(wpConfirmBtn.textContent, '确认保留');

	// 6. Disabling global blind-plug switch disables 智能盲插 on all non-WAN (and all) electric ports
	const autoCheckbox = findAll(wpDom, n => n.tag === 'input' && n.attrs.type === 'checkbox')[0];
	assert.ok(autoCheckbox && autoCheckbox.checked === true, 'global blind-plug switch starts enabled');
	autoCheckbox.checked = false;
	autoCheckbox.handlers.change();
	for (const idx of [1, 2, 3, 4]) {
		assert.equal(rowSegBtns(idx)[1].disabled, true, `port row ${idx} must disable 智能盲插 when global guard is off`);
	}
	assert.ok(nodeHasClass(rowSegBtns(2)[0], 'skd-wp-seg-btn--lan'), 'non-WAN port falls back to LAN when global blind-plug is off');

	// 7. Bottom default-collapsed <details class="skd-fold"> technical drawer contains NPPT & bridge info
	const folds = findAll(wpDom, n => n.tag === 'details' && nodeHasClass(n, 'skd-fold'));
	assert.equal(folds.length, 1, 'wanport must render bottom <details class="skd-fold"> technical drawer');
	assert.ok(!folds[0].attrs.open, 'technical drawer must be collapsed by default');
	const foldText = content(folds[0]);
	assert.match(foldText, /NPPT/, 'technical drawer must include NPPT info');
	assert.match(foldText, /eth0 lan2/, 'technical drawer must display npu.wan_ports');
	assert.match(foldText, /桥内网口.*lan1、lan3、lan4/, 'technical drawer must display bridge ports');

	// 8. Read-only account (writable: false) locks switch, selects, all tri-state buttons and all 4 footer actions
	const roWpTest = fixture({
		pon: wpPonLive,
		skWan: {wan: {auto: '1', primary: 'wan', exclude: ''}},
		exec: JSON.stringify(wpInitialStatus),
		writable: false
	});
	const roWpPage = roWpTest.load('view/skd840n/wanport');
	const roWpDom = await roWpPage.render(await roWpPage.load());
	assert.match(content(roWpDom), /只读模式/);
	const roCheckboxes = findAll(roWpDom, n => n.tag === 'input' && n.attrs.type === 'checkbox');
	assert.equal(roCheckboxes[0].disabled, true, 'read-only must disable global switch');
	const roSelects = findAll(roWpDom, n => n.tag === 'select');
	assert.equal(roSelects.length, 2);
	for (const sel of roSelects) assert.equal(sel.disabled, true, 'read-only must disable dropdowns');
	const roSegBtns = findAll(roWpDom, n => n.tag === 'button' && nodeHasClass(n, 'skd-wp-seg-btn'));
	assert.equal(roSegBtns.length, 15, 'all 5 ports * 3 tri-state buttons rendered');
	for (const btn of roSegBtns) assert.equal(btn.disabled, true, 'read-only must disable all tri-state buttons');
	for (const label of ['保存并应用', '确认保留', '撤销上次修改', '恢复默认']) {
		const b = findButton(roWpDom, label);
		assert.ok(b, `footer button ${label} must exist`);
		assert.equal(b.disabled, true, `read-only must disable footer button ${label}`);
	}
	assert.equal(roWpTest.execCalls.length, 0, 'P1-18: read-only wanport page must use wan_status RPC and never call file.exec');

	// 9. P1-17: apply-wan2 returning changed=false must NOT arm 90s pending countdown
	const noopWpTest = fixture({
		pon: wpPonLive,
		skWan: {wan: {auto: '1', primary: 'wan', exclude: ''}},
		wanStatus: JSON.stringify(wpInitialStatus),
		exec: () => JSON.stringify({ok: true, changed: false})
	});
	const noopWpPage = noopWpTest.load('view/skd840n/wanport');
	const noopWpDom = await noopWpPage.render(await noopWpPage.load());
	findButton(noopWpDom, '保存并应用').handlers.click();
	await new Promise(r => setTimeout(r, 20));
	const noopConfirmBtn = findButton(noopWpDom, '确认保留');
	assert.equal(noopConfirmBtn.disabled, true, 'P1-17: changed=false must not enable confirm button');
	assert.match(content(noopWpDom), /配置未发生变化/);

	// 10. P2-32: confirmed=true must not render stale pending banner even if pending=true
	const confWpTest = fixture({
		pon: wpPonLive,
		skWan: {wan: {auto: '1', primary: 'wan', exclude: ''}},
		wanStatus: JSON.stringify({...wpInitialStatus, pending: true, confirmed: true})
	});
	const confWpPage = confWpTest.load('view/skd840n/wanport');
	const confWpDom = await confWpPage.render(await confWpPage.load());
	assert.equal(findButton(confWpDom, '确认保留').disabled, true, 'P2-32: confirmed state must not enable confirm button');
	assert.ok(!/待确认的配置变更/.test(content(confWpDom)), 'P2-32: confirmed state must not show pending banner');

	// 11. P2-33: every L.url('admin/onu/...') link in wanport.js must match an actual menu.d route
	const menuRoutes = new Set(Object.keys(menu));
	for (const m of wanportSrc.matchAll(/L\.url\(\s*['"](admin\/onu\/[^'"]+)['"]\s*\)/g)) {
		assert.ok(menuRoutes.has(m[1]), `P2-33: wanport.js references nonexistent menu route ${m[1]}`);
	}
	assert.ok(wanportSrc.includes("L.url('admin/onu/status')"), 'P2-33: wanport.js header button must link to admin/onu/status');

	console.log(`PASS: ${renders} view renders, menu routes, refresh, protocol discovery, cpufreq control, wanport tri-state UI, read-only and credential redaction`);
})().catch(error => { console.error(error); process.exitCode = 1; });
