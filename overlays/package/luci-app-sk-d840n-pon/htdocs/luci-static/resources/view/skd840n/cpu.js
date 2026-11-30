'use strict';
'require view';
'require rpc';
'require uci';
'require skd840n.ui as ui';
'require skd840n.cpufreq as cpufreq';

var callStatus = rpc.declare({
	object: 'luci.skd840n-system',
	method: 'status',
	expect: { '': {} },
	reject: true
});

var GOV_LABELS = {
	userspace: 'userspace（手动定频）',
	schedutil: 'schedutil（按负载自动调频）',
	performance: 'performance（最高性能）',
	ondemand: 'ondemand（按需动态调频）',
	conservative: 'conservative（保守动态调频）',
	powersave: 'powersave（最低功耗）'
};

function fmtMhz(khz) {
	if (khz == null || khz === '') return null;
	var n = Number(khz);
	if (!(n >= 0) || isNaN(n)) return null;
	var mhz = n / 1000;
	return (Math.round(mhz * 10) % 10 === 0 ? String(Math.round(mhz)) : mhz.toFixed(1)) + ' MHz';
}

function fmtGov(gov) {
	if (!gov) return null;
	return GOV_LABELS[gov] || gov;
}

function dropdown(options, selected, disabled) {
	var sel = E('select', { class: 'cbi-input-select' });
	if (disabled) sel.disabled = true;
	options.forEach(function(item) {
		var opt = E('option', { value: String(item[0]) }, item[1]);
		if (String(item[0]) === String(selected)) opt.selected = true;
		sel.appendChild(opt);
	});
	sel.value = String(selected);
	return sel;
}

function field(label, control, hint) {
	return E('div', { class: 'cbi-value' }, [
		E('label', { class: 'cbi-value-title' }, label),
		E('div', { class: 'cbi-value-field' }, [control, hint ? ui.note(hint) : ''])
	]);
}

function setFeedback(box, text, tone) {
	while (box.firstChild) box.removeChild(box.firstChild);
	if (!text) return;
	box.appendChild(E('div', { class: 'skd-badge ' + (tone || '') }, text));
}

function buildStatusCard(next) {
	var cpu = next.cpu || {};
	var rangeText = (cpu.scaling_min_khz != null && cpu.scaling_max_khz != null)
		? (fmtMhz(cpu.scaling_min_khz) + ' ~ ' + fmtMhz(cpu.scaling_max_khz))
		: null;
	var tiles = [
		ui.tile('在线核心数', cpu.cores),
		ui.tile('当前频率', fmtMhz(cpu.current_khz)),
		ui.tile('SoC 温度', next.temperature_mC == null ? null : (next.temperature_mC / 1000).toFixed(1) + ' °C'),
		ui.tile('核心电压 (PVT)', next.voltage_mV == null ? null : next.voltage_mV + ' mV'),
		ui.tile('当前调频策略', fmtGov(cpu.governor)),
		ui.tile('生效频率范围', rangeText),
		ui.tile('调频驱动', cpu.driver)
	];
	var body = [ui.grid(tiles)];
	if (cpu.frequency_control !== true) {
		body.push(ui.note('当前平台无可用的 cpufreq 调频接口，本页只读；没有频率数据时不假定为 1000 MHz。'));
	}
	return ui.card('ZX279133 CPU', E('div', {}, body));
}

function buildControlCard(initialSys, persisted) {
	var cpu = (initialSys && initialSys.cpu) || {};
	if (cpu.frequency_control !== true) return '';

	var govs = Array.isArray(cpu.available_governors) ? cpu.available_governors : [];
	var freqs = Array.isArray(cpu.available_frequencies) ? cpu.available_frequencies : [];
	if (!govs.length || !freqs.length) return '';

	var writable = L.hasViewPermission() !== false;
	var curGov = cpu.governor || govs[0];
	var curMin = cpu.scaling_min_khz != null ? cpu.scaling_min_khz : freqs[0];
	var curMax = cpu.scaling_max_khz != null ? cpu.scaling_max_khz : freqs[freqs.length - 1];
	var curSet = cpu.setspeed_khz != null ? cpu.setspeed_khz
		: (cpu.current_khz != null ? cpu.current_khz : curMax);

	var govOpts = govs.map(function(g) { return [g, fmtGov(g)]; });
	var freqOpts = freqs.map(function(f) { return [String(f), fmtMhz(f)]; });

	var govSel = dropdown(govOpts, curGov, !writable);
	var minSel = dropdown(freqOpts, curMin, !writable);
	var maxSel = dropdown(freqOpts, curMax, !writable);
	var setSel = dropdown(freqOpts, curSet, !writable);
	var persistBox = E('input', {
		type: 'checkbox',
		class: 'cbi-input-checkbox',
		checked: persisted && persisted.enabled === '1'
	});
	if (!writable) persistBox.disabled = true;

	var setRow = field('目标固定频率', setSel, '仅在 userspace（手动定频）策略下生效，且须位于最低与最高频率之间。');
	var feedback = E('div', { class: 'skd-note' });

	function syncVisibility() {
		setRow.style.display = (govSel.value === 'userspace') ? '' : 'none';
	}

	function clampRange(changed) {
		var lo = Number(minSel.value);
		var hi = Number(maxSel.value);
		if (lo > hi) {
			if (changed === 'min') maxSel.value = String(lo);
			else minSel.value = String(hi);
			lo = Number(minSel.value);
			hi = Number(maxSel.value);
		}
		var sp = Number(setSel.value);
		if (sp < lo) setSel.value = String(lo);
		else if (sp > hi) setSel.value = String(hi);
	}

	govSel.addEventListener('change', syncVisibility);
	minSel.addEventListener('change', function() { clampRange('min'); });
	maxSel.addEventListener('change', function() { clampRange('max'); });
	setSel.addEventListener('change', function() { clampRange('set'); });
	syncVisibility();

	var applyBtn = E('button', {
		type: 'button',
		class: 'cbi-button cbi-button-apply'
	}, '应用调频');
	var resetBtn = E('button', {
		type: 'button',
		class: 'cbi-button cbi-button-reset'
	}, '恢复默认（1000 MHz）');

	if (!writable) {
		applyBtn.disabled = true;
		resetBtn.disabled = true;
	}

	function setBusy(busy) {
		if (!writable) return;
		applyBtn.disabled = busy;
		resetBtn.disabled = busy;
		govSel.disabled = busy;
		minSel.disabled = busy;
		maxSel.disabled = busy;
		setSel.disabled = busy;
		persistBox.disabled = busy;
	}

	function syncFromReply(res) {
		if (!res) return;
		if (res.governor) govSel.value = String(res.governor);
		if (res.scaling_min_khz != null) minSel.value = String(res.scaling_min_khz);
		if (res.scaling_max_khz != null) maxSel.value = String(res.scaling_max_khz);
		if (res.setspeed_khz != null) setSel.value = String(res.setspeed_khz);
		if (res.persisted && typeof res.persisted.enabled === 'boolean')
			persistBox.checked = res.persisted.enabled;
		syncVisibility();
	}

	applyBtn.addEventListener('click', function() {
		clampRange('apply');
		setBusy(true);
		setFeedback(feedback, '正在向内核写入调频参数…', 'skd-warn');
		cpufreq.apply({
			governor: govSel.value,
			min_khz: Number(minSel.value),
			max_khz: Number(maxSel.value),
			setspeed_khz: govSel.value === 'userspace' ? Number(setSel.value) : null,
			persist: !!persistBox.checked
		}).then(function(res) {
			syncFromReply(res);
			var cur = fmtMhz(res.current_khz) || '已更新';
			setFeedback(feedback, '调频成功：当前策略 ' + (res.governor || govSel.value)
				+ '，实时频率 ' + cur + (persistBox.checked ? '（已保存开机自启）' : '（仅本次运行有效）'), 'skd-good');
		}).catch(function(err) {
			setFeedback(feedback, '调频失败：' + (err && err.message ? err.message : String(err)), 'skd-danger');
		}).finally(function() {
			setBusy(false);
		});
	});

	resetBtn.addEventListener('click', function() {
		setBusy(true);
		setFeedback(feedback, '正在恢复默认频率配置…', 'skd-warn');
		cpufreq.reset(true).then(function(res) {
			syncFromReply(res);
			setFeedback(feedback, '已恢复默认：' + (res.governor || 'userspace') + ' · '
				+ (fmtMhz(res.current_khz) || '1000 MHz') + '（开机自动应用已关闭）', 'skd-good');
		}).catch(function(err) {
			setFeedback(feedback, '恢复失败：' + (err && err.message ? err.message : String(err)), 'skd-danger');
		}).finally(function() {
			setBusy(false);
		});
	});

	var controls = [
		field('调频策略', govSel, '仅列出内核 cpufreq-dt 实际支持的策略。'),
		field('最低频率', minSel),
		field('最高频率', maxSel),
		setRow,
		field('开机自动应用', persistBox, '勾选后写入 /etc/config/sk_cpu，重启由 /etc/init.d/sk-cpufreq 自动恢复。'),
		E('div', { class: 'skd-actions' }, [applyBtn, resetBtn]),
		feedback,
		ui.note('说明：SK-D840N 采用固定核心供电（无动态 PWM 调压器），所有列出的 OPP 档位均位于固定供电裕量内；高频高负载运行时请留意上方实时 SoC 温度。')
	];

	if (!writable) {
		controls.unshift(ui.note('当前登录账户无写权限，本页调频控件处于只读状态。'));
	}

	return ui.card('CPU 频率调节', E('div', { class: 'skd-config' }, controls));
}

return view.extend({
	load: function() {
		return Promise.all([
			callStatus().catch(function() { return null; }),
			uci.load('sk_cpu').then(function() {
				return {
					enabled: uci.get('sk_cpu', 'cpu', 'enabled') || '0',
					governor: uci.get('sk_cpu', 'cpu', 'governor') || '',
					min_khz: uci.get('sk_cpu', 'cpu', 'min_khz') || '',
					max_khz: uci.get('sk_cpu', 'cpu', 'max_khz') || '',
					setspeed_khz: uci.get('sk_cpu', 'cpu', 'setspeed_khz') || ''
				};
			}).catch(function() { return { enabled: '0' }; })
		]);
	},
	render: function(loaded) {
		var initial = Array.isArray(loaded) ? loaded[0] : loaded;
		var persisted = Array.isArray(loaded) ? loaded[1] : { enabled: '0' };
		var hasCtrl = !!(initial && initial.cpu && initial.cpu.frequency_control === true);
		var subtitle = hasCtrl
			? '读取内核 cpufreq-dt 实时频率与温度，并仅在内核公布的策略和 OPP 档位内安全调频。'
			: '仅展示本机数据，不写入频率或时钟寄存器。';
		return ui.page('CPU 调频', subtitle, initial, callStatus, buildStatusCard,
			buildControlCard(initial, persisted));
	},
	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
