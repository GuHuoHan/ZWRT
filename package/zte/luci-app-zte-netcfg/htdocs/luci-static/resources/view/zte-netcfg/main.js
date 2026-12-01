'use strict';
'require view';
'require fs';
'require form';
'require uci';
'require ui';

var CSS_ID = 'zte-netcfg-css-v1';
var CTL = '/usr/sbin/zte-netcfg-ctl';
var LAN_FALLBACK = [ 'lan1', 'lan2', 'lan3', 'lan4' ];
var STATUS_STRING_FIELDS = [
	'mode', 'proto', 'device', 'wan_dev', 'ipaddr', 'gateway', 'dns',
	'vlan_id', 'br_lan_ports', 'pulled_ports', 'lan_port_pool',
	'bridge_members', 'dhcp_type', 'dhcp_start', 'dhcp_limit'
];
var STATUS_BOOL_FIELDS = [ 'enabled', 'active', 'up', 'bridge_present' ];

function ensureStylesheet() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = L.resource('zte-netcfg/zte-netcfg.css');
	document.head.appendChild(link);
}

function parseJsonSafe(text, fallback) {
	if (typeof text !== 'string')
		return fallback;
	var s = text.trim();
	if (!s)
		return fallback;
	try {
		return JSON.parse(s);
	} catch (e) {
		return fallback;
	}
}

function execCtl(subcmd) {
	return fs.exec(CTL, [ subcmd ]).then(function(res) {
		var code = (res && typeof res.code === 'number') ? res.code : 0;
		var out = (res && typeof res.stdout === 'string') ? res.stdout : '';
		var err = (res && typeof res.stderr === 'string') ? res.stderr.trim() : '';
		var parsed = parseJsonSafe(out, null);

		if (parsed && parsed.ok === false)
			throw new Error(parsed.error || err || (CTL + ' ' + subcmd + ' 执行失败'));
		if (code !== 0)
			throw new Error((parsed && parsed.error) || err || out.trim() || (CTL + ' 退出码 ' + code));

		return parsed || { ok: true, raw: out };
	});
}

function validVlan(section_id, value) {
	if (!value)
		return true;
	var n = Number(String(value).trim());
	if (isFinite(n) && Math.floor(n) === n && n >= 1 && n <= 4094)
		return true;
	return _('VLAN ID 必须是 1 到 4094 之间的数字。');
}

function validPcp(section_id, value) {
	if (!value)
		return true;
	var n = Number(String(value).trim());
	if (isFinite(n) && Math.floor(n) === n && n >= 0 && n <= 7)
		return true;
	return _('802.1p 优先级必须是 0 到 7 之间的数字。');
}

function validMac(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim().replace(/-/g, ':');
	if (!/^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$/.test(s))
		return _('请输入合法的 MAC 地址，例如 AA:BB:CC:DD:EE:FF。');
	if (/^(00:){5}00$/.test(s) || (parseInt(s.slice(0, 2), 16) & 1) !== 0)
		return _('MAC 地址必须是非零的单播地址。');
	return true;
}

function validIp4(section_id, value) {
	if (!value)
		return true;
	if (/^(\d{1,3}\.){3}\d{1,3}$/.test(String(value).trim()))
		return true;
	return _('请输入合法的 IPv4 地址。');
}

function modeLabel(mode) {
	if (mode === 'onu_dial')
		return _('宽带拨号');
	if (mode === 'router_dial')
		return _('路由器拨号（桥接）');
	if (mode === 'switch_dhcp')
		return _('交换机（DHCP）');
	return _('未启用');
}

function protoLabel(proto) {
	if (proto === 'pppoe')
		return 'PPPoE';
	if (proto === 'static')
		return _('静态 IP');
	return _('动态获取 (DHCP/IPoE)');
}

function splitWords(str) {
	var out = [];
	String(str || '').split(/[\s,]+/).forEach(function(w) {
		if (w)
			out.push(w);
	});
	return out;
}

/* PON config.js normalizes its status object before touching the form renderer.
 * netcfg must do the same because its status comes from an external ctl script. */
function normalizeStatus(st) {
	var out = {};

	if (st && typeof st === 'object')
		Object.keys(st).forEach(function(k) { out[k] = st[k]; });

	STATUS_STRING_FIELDS.forEach(function(k) {
		var v = out[k];
		out[k] = (v === null || v === undefined) ? '' : String(v);
	});

	STATUS_BOOL_FIELDS.forEach(function(k) {
		var v = out[k];
		out[k] = (v === true || v === 1 || v === '1' || v === 'true');
	});

	if (!Array.isArray(out.wan_candidates))
		out.wan_candidates = splitWords(out.wan_candidates);

	return out;
}

function normalizePortPool(st) {
	var pool = splitWords(st && st.lan_port_pool);
	if (!pool.length)
		pool = splitWords(st && st.br_lan_ports);
	if (!pool.length)
		pool = LAN_FALLBACK.slice();

	var seen = {};
	var out = [];
	pool.forEach(function(p) {
		p = String(p || '').trim();
		if (!p || seen[p])
			return;
		seen[p] = true;
		out.push(p);
	});
	return out;
}

function collectLeases() {
	/* Static DHCP bindings are stored as a flat UCI list of "mac=ip" items.
	 * LuCI renders one DynamicList row per binding. */
	var rows = [];
	var raw = uci.get('zte_netcfg', 'main', 'static_leases');

	if (Array.isArray(raw))
		rows = raw.slice();
	else if (typeof raw === 'string')
		rows = splitWords(raw);

	return rows.map(function(v) { return String(v); }).filter(function(v) { return !!v; });
}

return view.extend({
	statusData: null,
	leaseRows: [],
	loadError: null,

	load: function() {
		ensureStylesheet();
		var self = this;
		self.loadError = null;

		return Promise.all([
			uci.load('zte_netcfg'),
			execCtl('status').then(function(st) {
				return normalizeStatus(st);
			}).catch(function(err) {
				self.loadError = err && err.message ? err.message : String(err);
				return normalizeStatus(null);
			})
		]).then(function(res) {
			if (!uci.get('zte_netcfg', 'main'))
				uci.add('zte_netcfg', 'netcfg', 'main');
			self.statusData = normalizeStatus(res[1]);
			self.leaseRows = collectLeases();
			return self.statusData;
		});
	},

	buildStatusCard: function(st) {
		var self = this;
		st = st || {};

		var mode = st.mode || 'onu_dial';
		var enabled = st.enabled === true;
		var active = st.active === true;
		var up = st.up === true;
		var tone = (!enabled || !active) ? 'muted' : (up ? 'ok' : 'warn');
		var badge = !enabled ? _('未启用') : (!active ? _('未生效') : (up ? _('已连接') : _('等待链路')));

		var modeCards = [
			{ name: _('宽带拨号'), desc: _('本机在光口上完成 PPPoE / DHCP 拨号并负责 NAT，LAN 客户端直接上网。'), key: 'onu_dial' },
			{ name: _('路由器拨号（桥接）'), desc: _('把上网业务以二层桥接方式交给指定 LAN 口，由下挂路由器自己发起 PPPoE。'), key: 'router_dial' },
			{ name: _('交换机（DHCP）'), desc: _('指定 LAN 口组成独立交换网段，由本机充当 DHCP 服务器（动态池或静态绑定）。'), key: 'switch_dhcp' }
		].map(function(m) {
			var on = (mode === m.key);
			return E('div', { 'class': 'znet-mode-card' }, [
				E('div', { 'class': 'znet-mode-name' }, [
					m.name,
					' ',
					on ? E('span', { 'class': 'znet-pill znet-pill-info' }, _('当前'))
					  : E('span', { 'class': 'znet-pill znet-pill-muted' }, _('未选中'))
				]),
				E('div', { 'class': 'znet-mode-desc' }, m.desc)
			]);
		});

		return E('div', { 'class': 'znet-card' }, [
			this.loadError ? E('div', { 'class': 'znet-pill znet-pill-warn', 'style': 'margin-bottom:10px;' },
				_('状态读取失败: %s').format(this.loadError)) : '',
			E('div', { 'class': 'znet-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'znet-card-title' }, _('网络设置状态')),
					E('div', { 'class': 'znet-card-sub' },
						_('宽带业务的三种接入方式互斥生效。路由器拨号与交换机模式会把选中的 LAN 口从 br-lan 抽出，关闭后自动归还。'))
				]),
				E('div', { 'class': 'znet-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'znet-btn',
						'click': function() { window.location.reload(); }
					}, _('刷新状态')),
					E('button', {
						'type': 'button',
						'class': 'znet-btn znet-btn-danger',
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							execCtl('disable').then(function() {
								ui.addNotification(null, E('p', { 'class': 'znet-ok' },
									_('网络设置已停用，LAN 口已归还 br-lan。')));
								window.setTimeout(function() { window.location.reload(); }, 900);
							}).catch(function(err) {
								btn.disabled = false;
								ui.addNotification(null, E('p', { 'class': 'znet-err' },
									_('停用失败: %s').format(err && err.message ? err.message : String(err))));
							});
						}
					}, _('停用网络设置')),
					E('button', {
						'type': 'button',
						'class': 'znet-btn znet-btn-primary',
						'click': function(ev) { return self.handleSaveApply(ev); }
					}, _('保存并应用'))
				])
			]),

			E('div', { 'class': 'znet-hero-stats' }, [
				E('div', { 'class': 'znet-stat-tile' }, [
					E('div', { 'class': 'znet-stat-label' }, _('接入模式')),
					E('div', { 'class': 'znet-stat-val' }, modeLabel(mode))
				]),
				E('div', { 'class': 'znet-stat-tile' }, [
					E('div', { 'class': 'znet-stat-label' }, _('运行状态')),
					E('div', { 'class': 'znet-stat-val' },
						E('span', { 'class': 'znet-pill znet-pill-' + (tone === 'ok' ? 'ok' : (tone === 'warn' ? 'warn' : 'muted')) }, badge))
				]),
				E('div', { 'class': 'znet-stat-tile' }, [
					E('div', { 'class': 'znet-stat-label' }, _('拨号协议')),
					E('div', { 'class': 'znet-stat-val' },
						mode === 'router_dial' ? _('二层桥接（不拨号）')
						: mode === 'switch_dhcp' ? _('本机 DHCP 服务器')
						: protoLabel(st.proto))
				]),
				E('div', { 'class': 'znet-stat-tile' }, [
					E('div', { 'class': 'znet-stat-label' }, _('上游接口')),
					E('div', { 'class': 'znet-stat-val' }, st.device || st.wan_dev || '-')
				]),
				E('div', { 'class': 'znet-stat-tile' }, [
					E('div', { 'class': 'znet-stat-label' }, _('IPv4 地址')),
					E('div', { 'class': 'znet-stat-val' }, st.ipaddr || '-')
				]),
				E('div', { 'class': 'znet-stat-tile' }, [
					E('div', { 'class': 'znet-stat-label' }, _('默认网关')),
					E('div', { 'class': 'znet-stat-val' }, st.gateway || '-')
				])
			]),

			E('div', { 'class': 'znet-mode-list' }, modeCards),

			E('dl', { 'class': 'znet-kv' }, [
				E('dt', {}, _('br-lan 端口')),
				E('dd', {}, st.br_lan_ports || '-'),
				E('dt', {}, _('已抽离端口')),
				E('dd', {}, st.pulled_ports || '-'),
				E('dt', {}, _('可用 LAN 口池')),
				E('dd', {}, st.lan_port_pool || '-'),
				E('dt', {}, _('桥接成员')),
				E('dd', {}, st.bridge_members || '-'),
				E('dt', {}, _('业务 VLAN')),
				E('dd', {}, st.vlan_id ? ('VLAN ' + st.vlan_id) : _('不打 tag'))
			]),

			E('div', { 'class': 'znet-hint' }, [
				E('span', {}, _('提示：')),
				E('span', {}, _('IPTV 专网与本设置共用同一批物理 LAN 口，端口归属由系统统一仲裁，互不抢占。'))
			])
		]);
	},

	buildLeaseSection: function(s) {
		/*
		 * Static DHCP bindings are stored as a flat UCI list of "mac=ip"
		 * items. LuCI's DynamicList gives one row per list entry; each row
		 * holds a single text field, so the user types "MAC=IP" once. That
		 * keeps the on-disk format identical to what the backend parses
		 * and avoids a custom widget that would need its own save logic.
		 */
		var dl = s.taboption('dhcp', form.DynamicList, 'static_leases', _('静态地址绑定'),
			_('每行一条绑定，格式为 “MAC=IP”，例如 AA:BB:CC:DD:EE:01=192.168.88.50。仅在 DHCP 类型为「静态」时生效；未在表中出现的设备将拿不到地址。'));
		dl.placeholder = _('AA:BB:CC:DD:EE:01=192.168.88.50');
		dl.rmempty = true;
		dl.depends({ mode: 'switch_dhcp', dhcp_type: 'static' });
	},

	render: function(data) {
		var self = this;
		var st = normalizeStatus(data);
		var pool = normalizePortPool(st);

		var m = new form.Map('zte_netcfg', _('网络设置'),
			_('配置宽带上网业务：可由本机拨号上网，也可把业务桥接给下挂路由器，或让本机作为交换机与 DHCP 服务器。所有网络改动由后台脚本完成，保存后自动应用。'));

		var s = m.section(form.NamedSection, 'main', 'netcfg');
		s.anonymous = true;
		s.addremove = false;

		s.tab('basic', _('模式'));
		s.tab('dial', _('宽带拨号'));
		s.tab('bridge', _('路由器拨号'));
		s.tab('switch', _('交换机'));
		s.tab('dhcp', _('DHCP'));
		s.tab('advanced', _('VLAN 与高级'));

		var o;

		o = s.taboption('basic', form.ListValue, 'mode', _('网络接入模式'),
			_('三种模式互斥。「宽带拨号」由本机拨号并 NAT；「路由器拨号」把业务二层桥接给下挂路由器；「交换机」由本机在该网段充当 DHCP 服务器。'));
		o.value('onu_dial', _('宽带拨号（本机拨号并 NAT）'));
		o.value('router_dial', _('路由器拨号（业务桥接给下挂路由器）'));
		o.value('switch_dhcp', _('交换机（本机作为 DHCP 服务器）'));
		o.default = 'onu_dial';
		o.rmempty = false;

		o = s.taboption('basic', form.Flag, 'enabled', _('启用网络设置'),
			_('关闭后本设备不再改动网络配置，已抽离的 LAN 口会立即归还 br-lan。'));
		o.default = '0';
		o.rmempty = false;

		/* --- broadband dial-up --- */
		o = s.taboption('dial', form.ListValue, 'proto', _('拨号协议'),
			_('「动态获取」对应 IPoE/DHCP；「PPPoE」用于需要账号密码的宽带；「静态 IP」用于运营商给定了固定地址。'));
		o.value('dhcp', _('动态获取（DHCP / IPoE）'));
		o.value('pppoe', 'PPPoE');
		o.value('static', _('静态 IPv4'));
		o.default = 'dhcp';
		o.rmempty = false;
		o.depends('mode', 'onu_dial');

		o = s.taboption('dial', form.Value, 'username', _('PPPoE 用户名'));
		o.rmempty = true;
		o.depends({ mode: 'onu_dial', proto: 'pppoe' });

		o = s.taboption('dial', form.Value, 'password', _('PPPoE 密码'));
		o.password = true;
		o.rmempty = true;
		o.depends({ mode: 'onu_dial', proto: 'pppoe' });

		o = s.taboption('dial', form.Value, 'ipaddr', _('静态 IPv4 地址'));
		o.datatype = 'ip4addr';
		o.rmempty = true;
		o.depends({ mode: 'onu_dial', proto: 'static' });

		o = s.taboption('dial', form.Value, 'netmask', _('静态子网掩码'));
		o.placeholder = '255.255.255.0';
		o.rmempty = true;
		o.depends({ mode: 'onu_dial', proto: 'static' });

		o = s.taboption('dial', form.Value, 'gateway', _('静态默认网关'));
		o.datatype = 'ip4addr';
		o.rmempty = true;
		o.depends({ mode: 'onu_dial', proto: 'static' });

		o = s.taboption('dial', form.Value, 'dns', _('DNS 服务器'),
			_('多个 DNS 用逗号或空格分隔。动态获取与 PPPoE 建议保持默认由运营商下发。'));
		o.rmempty = true;
		o.depends({ mode: 'onu_dial', proto: 'static' });

		o = s.taboption('dial', form.Flag, 'peerdns', _('使用运营商下发的 DNS'));
		o.default = '1';
		o.rmempty = false;
		o.depends('mode', 'onu_dial');

		o = s.taboption('dial', form.Flag, 'defaultroute', _('添加默认路由'),
			_('开启后本机通过该业务访问互联网。'));
		o.default = '1';
		o.rmempty = false;
		o.depends('mode', 'onu_dial');

		o = s.taboption('dial', form.Value, 'metric', _('默认路由跃点数'));
		o.datatype = 'uinteger';
		o.default = '10';
		o.rmempty = true;
		o.depends('mode', 'onu_dial');

		o = s.taboption('dial', form.Value, 'mtu', _('WAN MTU'),
			_('PPPoE 常用 1492，普通 DHCP/IPoE 常用 1500；留空使用系统默认。'));
		o.datatype = 'uinteger';
		o.placeholder = '1492';
		o.rmempty = true;
		o.depends('mode', 'onu_dial');

		o = s.taboption('dial', form.Value, 'macaddr', _('克隆 MAC 地址'),
			_('用于满足运营商的 MAC 绑定要求；仅宽带拨号模式使用。'));
		o.validate = validMac;
		o.rmempty = true;
		o.depends('mode', 'onu_dial');

		/* --- router bridge --- */
		o = s.taboption('bridge', form.MultiValue, 'bridge_ports', _('桥接给路由器的 LAN 口'),
			_('只勾选接下挂路由器的物理 LAN 口。这些口会从 br-lan 抽离并加入业务网桥，由下挂路由器自行发起 PPPoE。至少保留 1 个 LAN 口在 br-lan。'));
		pool.forEach(function(p) {
			o.value(p, p);
		});
		o.rmempty = true;
		o.depends('mode', 'router_dial');

		/* --- switch --- */
		o = s.taboption('switch', form.MultiValue, 'switch_ports', _('交换网段的 LAN 口'),
			_('这些口会从 br-lan 抽离，组成独立的二层网段，由本机在该网段充当 DHCP 服务器。至少保留 1 个 LAN 口在 br-lan。'));
		pool.forEach(function(p) {
			o.value(p, p);
		});
		o.rmempty = true;
		o.depends('mode', 'switch_dhcp');

		o = s.taboption('switch', form.Value, 'switch_ipaddr', _('本机在该网段的管理地址'));
		o.datatype = 'ip4addr';
		o.default = '192.168.88.1';
		o.rmempty = true;
		o.depends('mode', 'switch_dhcp');

		o = s.taboption('switch', form.Value, 'switch_netmask', _('该网段的子网掩码'));
		o.default = '255.255.255.0';
		o.rmempty = true;
		o.depends('mode', 'switch_dhcp');

		/* --- DHCP --- */
		o = s.taboption('dhcp', form.ListValue, 'dhcp_type', _('DHCP 类型'),
			_('「动态」按地址池分配；「静态」只对下表中的 MAC 分配固定地址。'));
		o.value('dynamic', _('动态分配（地址池）'));
		o.value('static', _('静态绑定（MAC → IP）'));
		o.default = 'dynamic';
		o.rmempty = false;
		o.depends('mode', 'switch_dhcp');

		o = s.taboption('dhcp', form.Value, 'dhcp_start', _('地址池起始'));
		o.datatype = 'uinteger';
		o.default = '100';
		o.rmempty = true;
		o.depends({ mode: 'switch_dhcp', dhcp_type: 'dynamic' });

		o = s.taboption('dhcp', form.Value, 'dhcp_limit', _('地址池数量'));
		o.datatype = 'uinteger';
		o.default = '100';
		o.rmempty = true;
		o.depends({ mode: 'switch_dhcp', dhcp_type: 'dynamic' });

		o = s.taboption('dhcp', form.Value, 'dhcp_leasetime', _('租期'));
		o.placeholder = '12h';
		o.rmempty = true;
		o.depends('mode', 'switch_dhcp');

		self.buildLeaseSection(s);

		/* --- advanced --- */
		o = s.taboption('advanced', form.Value, 'vlan_id', _('业务 VLAN ID'),
			_('留空表示不打 VLAN tag，直接使用光口主接口。运营商为 INTERNET 业务分配了独立 VLAN 时填写，例如 1、10、41 等。'));
		o.datatype = 'uinteger';
		o.validate = validVlan;
		o.placeholder = _('留空 = 不打 VLAN tag');
		o.rmempty = true;
		o.depends('mode', /^(onu_dial|router_dial|switch_dhcp)$/);

		o = s.taboption('advanced', form.ListValue, 'vlan_prio', _('VLAN 802.1p 优先级'));
		o.value('', _('默认'));
		for (var p = 0; p <= 7; p++)
			o.value(String(p), _('优先级 %d').format(p));
		o.rmempty = true;
		o.depends({ mode: /^(onu_dial|router_dial|switch_dhcp)$/, vlan_id: /\d+/ });

		return m.render().then(function(mapNode) {
			return E('div', { 'class': 'znet-root' }, [
				self.buildStatusCard(st),
				E('div', { 'class': 'znet-card' }, [ mapNode ])
			]);
		});
	},

	handleSaveApply: function(ev) {
		return this.handleSave(ev).then(function() {
			return uci.apply();
		}).then(function() {
			return ui.changes.init();
		}).then(function() {
			return execCtl('apply');
		}).then(function() {
			ui.addNotification(null, E('p', { 'class': 'znet-ok' },
				_('网络设置已保存并应用。')));
			window.setTimeout(function() { window.location.reload(); }, 1000);
		}).catch(function(err) {
			ui.addNotification(null, E('p', { 'class': 'znet-err' },
				_('应用网络设置失败: %s').format(err && err.message ? err.message : String(err))));
		});
	}
});
