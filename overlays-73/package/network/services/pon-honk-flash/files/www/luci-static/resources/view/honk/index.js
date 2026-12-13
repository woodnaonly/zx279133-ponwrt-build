'use strict';
'require view';
'require rpc';
'require ui';

var callStatus = rpc.declare({
	object: 'luci.honk',
	method: 'status',
	expect: { '': {} }
});

var callPreflight = rpc.declare({
	object: 'luci.honk',
	method: 'preflight',
	expect: { '': {} }
});

var callGetConfig = rpc.declare({
	object: 'luci.honk',
	method: 'get_config',
	expect: { '': {} }
});

var callSaveConfig = rpc.declare({
	object: 'luci.honk',
	method: 'save_config',
	params: ['content'],
	expect: { '': {} }
});

var callControl = rpc.declare({
	object: 'luci.honk',
	method: 'control',
	params: ['action'],
	expect: { '': {} }
});

var callLogs = rpc.declare({
	object: 'luci.honk',
	method: 'logs',
	expect: { '': {} }
});

function fmtBytes(n) {
	if (n == null || isNaN(n)) return '-';
	if (n >= 1048576) return (n / 1048576).toFixed(2) + ' MiB';
	if (n >= 1024) return (n / 1024).toFixed(1) + ' KiB';
	return n + ' B';
}

function badge(ok, textOk, textFail) {
	return E('span', {
		style: 'display:inline-block;padding:2px 8px;border-radius:4px;font-weight:600;font-size:12px;' +
			(ok ? 'background:#e6f4ea;color:#137333;' : 'background:#fce8e6;color:#c5221f;')
	}, ok ? textOk : textFail);
}

return view.extend({
	load: function() {
		return Promise.all([
			callStatus(),
			callGetConfig(),
			callLogs()
		]);
	},

	render: function(data) {
		var st = data[0] || {};
		var cfg = data[1] || {};
		var logData = data[2] || {};

		var statusBox = E('div', { class: 'cbi-section-node' });
		var feedbackBox = E('div', { style: 'margin:10px 0;' });
		var openUiBtn = E('a', {
			class: 'btn cbi-button cbi-button-positive',
			target: '_blank',
			rel: 'noopener noreferrer',
			href: st.web_url || 'http://192.168.9.1:9527/'
		}, '打开 Honk Web UI (doona)');
		var preflightPre = E('pre', {
			style: 'background:#1e1e1e;color:#dcdcdc;padding:10px;border-radius:6px;max-height:200px;overflow:auto;font-size:12px;display:none;'
		});
		var configArea = E('textarea', {
			style: 'width:100%;min-height:300px;font-family:monospace;font-size:13px;line-height:1.45;padding:10px;box-sizing:border-box;'
		}, cfg.content || '');
		var logPre = E('pre', {
			style: 'background:#1e1e1e;color:#dcdcdc;padding:10px;border-radius:6px;max-height:260px;overflow:auto;font-size:12px;white-space:pre-wrap;'
		}, logData.content || '（暂无运行日志）');

		function showMsg(msg, isErr) {
			feedbackBox.innerHTML = '';
			feedbackBox.appendChild(E('div', {
				class: 'alert-message ' + (isErr ? 'warning' : 'notice'),
				style: 'padding:8px 12px;border-radius:4px;'
			}, msg));
		}

		function renderStatusTable(s) {
			statusBox.innerHTML = '';
			if (s.web_url) {
				openUiBtn.href = s.web_url;
				openUiBtn.style.display = s.running ? '' : 'none';
			} else {
				openUiBtn.style.display = 'none';
			}
			var webCell;
			if (s.web_enabled && s.web_url) {
				webCell = E('span', {}, [
					badge(!!(s.running && s.doona_installed), '已就绪 (doona)', s.doona_installed ? '服务未运行' : '缺少 doona 前端'),
					E('a', {
						href: s.web_url,
						target: '_blank',
						rel: 'noopener noreferrer',
						style: 'margin-left:10px;font-family:monospace;font-weight:600;'
					}, s.web_url)
				]);
			} else {
				webCell = badge(false, '', '未在 config.dae 中启用 native_api');
			}
			var rows = [
				['运行状态', s.running ? badge(true, '运行中 (PID ' + s.pid + ')') : badge(false, '', '已停止')],
				['Honk Web UI (doona)', webCell],
				['Honk 版本', s.version || '未安装'],
				['开机自启', s.enabled ? badge(true, '已启用') : badge(false, '', '未启用（默认）')],
				['外部原始 BTF', E('span', {}, [
					badge(!!s.btf_ok, '就绪 (' + fmtBytes(s.btf_size) + ')', '缺失或格式错误'),
					E('code', { style: 'margin-left:8px;' }, s.btf_path || '')
				])],
				['内核运行前置', E('span', { style: 'display:inline-flex;gap:8px;flex-wrap:wrap;' }, [
					badge(!!s.bpffs_mounted, 'bpffs 已挂载', 'bpffs 未挂载'),
					badge(!!s.cgroup2_mounted, 'cgroup2 已挂载', 'cgroup2 未挂载'),
					badge(!!s.ca_ok, '系统 CA 就绪', '缺少系统 CA')
				])],
				['配置文件', E('span', {}, [
					E('code', {}, s.config_path || '/etc/honk/config.dae'),
					E('span', { style: 'margin-left:8px;opacity:0.8;' }, s.config_exists ? ('(' + fmtBytes(s.config_size) + ')') : '（不存在）')
				])]
			];
			var tbl = E('table', { class: 'table' });
			rows.forEach(function(r) {
				tbl.appendChild(E('tr', { class: 'tr' }, [
					E('td', { class: 'td left', style: 'width:190px;font-weight:600;' }, r[0]),
					E('td', { class: 'td left' }, r[1])
				]));
			});
			statusBox.appendChild(tbl);
		}

		renderStatusTable(st);

		function refreshAll() {
			return Promise.all([callStatus(), callLogs()]).then(function(res) {
				renderStatusTable(res[0] || {});
				logPre.textContent = (res[1] && res[1].content) ? res[1].content : '（暂无运行日志）';
			});
		}

		function doControl(action, label) {
			showMsg('正在执行：' + label + ' ...', false);
			return callControl(action).then(function(res) {
				if (res && res.ok) {
					showMsg(label + ' 成功。' + (res.output ? (' ' + res.output) : ''), false);
				} else {
					showMsg(label + ' 失败 (rc=' + (res ? res.rc : '?') + ')：' + ((res && res.output) || ''), true);
				}
				return new Promise(function(resolve) { setTimeout(resolve, 1200); }).then(refreshAll);
			}).catch(function(err) {
				showMsg(label + ' 请求出错：' + err, true);
			});
		}

		var ctrlBar = E('div', { style: 'display:flex;gap:8px;flex-wrap:wrap;margin:12px 0;align-items:center;' }, [
			openUiBtn,
			E('button', { class: 'btn cbi-button cbi-button-apply', click: function() { doControl('start', '启动 Honk'); } }, '启动'),
			E('button', { class: 'btn cbi-button cbi-button-reset', click: function() { doControl('stop', '停止 Honk'); } }, '停止'),
			E('button', { class: 'btn cbi-button cbi-button-action', click: function() { doControl('restart', '重启 Honk'); } }, '重启'),
			E('button', { class: 'btn cbi-button', click: function() { doControl('reload', '重载配置'); } }, '重载配置'),
			E('button', { class: 'btn cbi-button', click: function() { doControl('enable', '开启开机自启'); } }, '开启自启'),
			E('button', { class: 'btn cbi-button', click: function() { doControl('disable', '关闭开机自启'); } }, '关闭自启'),
			E('button', {
				class: 'btn cbi-button cbi-button-neutral',
				click: function() {
					showMsg('正在运行 honk-preflight --without-nfqueue ...', false);
					callPreflight().then(function(res) {
						preflightPre.style.display = 'block';
						preflightPre.textContent = (res && res.output) ? res.output : '（无输出）';
						if (res && res.rc === 0) {
							showMsg('预检通过 (rc=0)。外部 BTF 与内核运行环境就绪。', false);
						} else {
							showMsg('预检失败 (rc=' + (res ? res.rc : '?') + ')，请查看下方详情。', true);
						}
					});
				}
			}, '运行环境预检'),
			E('button', { class: 'btn cbi-button', click: function() { refreshAll().then(function() { showMsg('状态与日志已刷新。', false); }); } }, '刷新状态')
		]);

		var saveBtn = E('button', {
			class: 'btn cbi-button cbi-button-save',
			style: 'margin-top:8px;',
			click: function() {
				showMsg('正在保存 /etc/honk/config.dae ...', false);
				callSaveConfig(configArea.value).then(function(res) {
					if (res && res.ok) {
						showMsg('配置已保存（' + fmtBytes(res.size) + '，权限 0600）。修改 native_api 需点击「重启」，普通规则改动可点「重载配置」。', false);
						refreshAll();
					} else {
						showMsg('保存失败：' + ((res && res.error) || '未知错误'), true);
					}
				}).catch(function(err) {
					showMsg('保存出错：' + err, true);
				});
			}
		}, '保存配置');

		return E('div', { class: 'cbi-map' }, [
			E('h2', {}, 'Honk 透明代理 (eBPF + 外部 BTF + doona Web UI)'),
			E('div', { class: 'cbi-map-descr' },
				'使用官方 stock-native-api 二进制 + 同构外部 BTF（/usr/lib/debug/boot/vmlinux）+ 独立 doona 前端（/usr/share/doona）。当前 8 MiB Flash 内核未编入 NFQUEUE，配置中请保持 nfqueue_enable: false。'),
			feedbackBox,
			E('div', { class: 'cbi-section' }, [
				E('h3', {}, '服务与环境状态'),
				statusBox,
				ctrlBar,
				preflightPre
			]),
			E('div', { class: 'cbi-section' }, [
				E('h3', {}, '配置文件 (/etc/honk/config.dae)'),
				configArea,
				E('div', {}, [saveBtn])
			]),
			E('div', { class: 'cbi-section' }, [
				E('h3', {}, '运行日志'),
				logPre
			])
		]);
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
