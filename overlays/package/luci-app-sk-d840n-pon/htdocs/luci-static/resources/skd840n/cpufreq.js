'use strict';
'require baseclass';
'require rpc';

// Bounded privileged bridge for the sk-cpu-freq helper.
// The binary path is fixed here and allowlisted in rpcd ACL; the helper itself
// validates every governor and frequency against the live cpufreq sysfs tables.
var exec = rpc.declare({
	object: 'file',
	method: 'exec',
	params: ['command', 'params'],
	expect: { '': {} },
	reject: true
});

var HELPER = '/usr/libexec/sk-cpu-freq';

function run(args) {
	return exec(HELPER, args).then(function(res) {
		var out = (res && typeof res.stdout === 'string') ? res.stdout : '';
		var err = (res && typeof res.stderr === 'string') ? res.stderr : '';
		var code = (res && typeof res.code === 'number') ? res.code : 1;
		var parsed = null;
		try { parsed = JSON.parse(out); } catch (e) { parsed = null; }
		if (code !== 0 || !parsed || parsed.ok !== true) {
			var why = (parsed && parsed.error) ? parsed.error : (err || out || ('exit ' + code));
			return Promise.reject(new Error(String(why).trim() || '调频命令执行失败'));
		}
		return parsed;
	});
}

function status() {
	return run(['status']);
}

function apply(opts) {
	var args = ['set', '--governor', String(opts.governor || '')];
	if (opts.min_khz != null && opts.min_khz !== '')
		args.push('--min', String(opts.min_khz));
	if (opts.max_khz != null && opts.max_khz !== '')
		args.push('--max', String(opts.max_khz));
	if (opts.governor === 'userspace' && opts.setspeed_khz != null && opts.setspeed_khz !== '')
		args.push('--setspeed', String(opts.setspeed_khz));
	args.push('--persist', opts.persist ? '1' : '0');
	return run(args);
}

function reset(persist) {
	return run(['reset', '--persist', persist === false ? '0' : '1']);
}

return baseclass.extend({
	status: status,
	apply: apply,
	reset: reset
});
