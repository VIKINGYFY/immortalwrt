'use strict';
'require view';
'require form';
'require uci';
'require rpc';
'require poll';
'require ui';

const CONFIG = 'qca-ppe-qos';
const callStatus = rpc.declare({
	object: 'luci.qca-ppe-qos',
	method: 'status',
	expect: { '': {} }
});

const errors = {
	'invalid-configuration': _('Invalid configuration. Check the port, rate and queue size.'),
	'invalid-rule': _('Invalid address, port, protocol or DSCP class.'),
	'invalid-rule-priority': _('Select a rule priority from 0 to 11 or follow the DSCP map.'),
	'invalid-flow-rule': _('Invalid flow priority rule. The previous flow rules were kept.'),
	'flow-update-failed': _('Unable to apply the flow priority rules. Check the system log.'),
	'invalid-map': _('Invalid or duplicate DSCP mapping.'),
	'invalid-small-packet': _('Invalid small packet length or priority.'),
	'missing-uplink': _('Select a PPE uplink port for marking rules.'),
	'too-many-filters': _('Too many hardware filters. Reduce the number of matches.'),
	'dcb-unavailable': _('DSCP mapping is unavailable.'),
	'map-conflict': _('Another service manages this DSCP mapping.'),
	'map-failed': _('Unable to update the DSCP map.'),
	'filter-conflict': _('Another filter uses the same preference.'),
	'filter-rejected': _('Filter rejected. Check the system log and available classifier space.'),
	'small-packet-failed': _('The driver rejected the small packet settings.'),
	'hardware-status-unavailable': _('Hardware status is unavailable; no limit was applied.'),
	'sqm-conflict': _('SQM manages this port. Disable its queue before enabling port limiting.'),
	'qdisc-conflict': _('Another queue configuration manages this port; it was kept.'),
	'ownership-conflict': _('Queue ownership changed; the existing queue was kept.'),
	'qdisc-unavailable': _('Unable to read the port queue.'),
	'qdisc-rejected': _('The port rejected the requested queue settings.'),
	'hardware-rejected': _('Hardware did not accept the limit; the previous settings were restored.'),
	'remove-failed': _('Unable to remove a managed queue or filter.'),
	'hardware-remove-failed': _('Hardware still reports an active limit after removal.'),
	'rollback-failed': _('Unable to restore the previous settings. Check the device before retrying.')
};

function flag(section, tab, option, title, value, description) {
	const o = section.taboption(tab, form.Flag, option, title, description);
	o.default = value;
	o.rmempty = false;
	return o;
}

function subsection(section, tab, type, widget, description, title) {
	const s = section.taboption(tab, form.SectionValue, '_' + type, widget, type, title, description).subsection;
	s.anonymous = true;
	s.addremove = true;
	s.nodescriptions = true;
	return s;
}

function priorityLabel(value, be) {
	if (be && +value == 0)
		return _('0 - inherit packet classification');
	if (+value < 4)
		return _('%d - bulk band').format(value);
	if (+value < 8)
		return _('%d - priority band').format(value);
	return _('%d - highest priority band').format(value);
}

function priorities(o, { flow = false, follow = false } = {}) {
	if (follow)
		o.value('', _('Follow DSCP map'));
	for (let i = 0; i <= (flow || follow ? 11 : 7); i++)
		o.value(String(i), priorityLabel(i, flow));
	o.default = follow ? '' : '5';
	o.rmempty = follow;
}

function shaperState(p) {
	if (!p.limit_available)
		return _('Hardware status unavailable');
	if (p.verified)
		return _('Hardware limit active');
	if (p.active && !p.managed)
		return _('Managed by another service');
	if (p.active || p.managed)
		return _('Hardware state does not match configuration');
	return p.conflict ? _('Another queue configuration is active') : _('No hardware limit');
}

// Keep the tab strip outside the sections. LuCI themes render each
// top-level cbi-section with its own heading, border and spacing.
function group(title, children, table = false) {
	return E('div', { 'class': table ? 'cbi-section cbi-tblsection' : 'cbi-section' }, [
		E('h3', {}, title), ...children
	]);
}

const PolicySection = form.NamedSection.extend({
	renderContents([ , tabs ]) {
		return E('div', { 'class': 'cbi-map-tabbed', 'data-section-id': this.section }, tabs);
	},

	async renderOptions(tab, sid) {
		const fields = await this.renderChildren(tab, sid, false);
		const sections = E([]);
		let body;
		for (const field of fields) {
			const key = field.getAttribute('data-name');
			const title = this.groups[key];
			if (title) {
				body = E('div', { 'class': 'cbi-section-node' });
				const section = group(title, [ body ]);
				if (field.classList.contains('hidden'))
					section.classList.add('hidden');
				sections.appendChild(section);
			}
			// SectionValue and the live status provide their own sections.
			if (key.startsWith('_') && key != '_service')
				body = null;
			(body || sections).appendChild(field);
		}
		return sections;
	}
});

// Keep dependency events and the widget on the original form field.
const GroupedList = form.ListValue.extend({
	setActive(sid, active) {
		const changed = this.super('setActive', [ sid, active ]);
		const field = this.map.findElement('data-field', this.cbid(sid));
		field?.closest('.cbi-section')?.classList.toggle('hidden', !active);
		return changed;
	}
});

function policyGroup(title, rows) {
	return group(title, [
		E('dl', { style: 'display:grid;grid-template-columns:auto minmax(0,1fr);gap:.6rem 1rem;margin:0' },
			rows.flatMap(([label, value]) => [
				E('dt', { style: 'font-weight:normal' }, label),
				E('dd', { style: 'margin:0;overflow-wrap:anywhere' }, value)
			]))
	]);
}

function renderStatus(g, initial, be) {
	const table = new ui.Table([ _('Physical port'), _('Hardware status'), _('Configured limit'), _('Applied limit'),
		...(be ? [ _('Burst / hardware queue (bytes)') ] : [])
	], { id: 'qca-ppe-qos-hardware-status' });
	const warnings = E('div');
	const state = E('strong', { 'role': 'status', 'aria-live': 'polite' });
	const serviceState = (text, color) => {
		state.style.color = color;
		state.textContent = text;
	};
	const groups = E('div', { id: 'qca-ppe-qos-policy-status',
		style: 'display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,19rem),1fr));column-gap:1rem' });
	const limits = E('span', { style: 'font-weight:normal;margin-inline-start:1rem' });
	const live = E('div', {}, [
		warnings, groups, group([ _('Port rate limits'), limits ], [ table.render() ], true)
	]);
	const rate = (value) => value ? '%s kbit/s'.format(value) : '—';
	const update = (data) => {
		if (data.platform != initial.platform || !Array.isArray(data.ports)) {
			warnings.replaceChildren(E('p', { 'class': 'alert-message warning' }, _('Unable to read hardware status.')));
			serviceState(_('Unavailable'), 'var(--warn, #b45309)');
			for (const node of [ groups, limits ])
				node.replaceChildren();
			table.update([]);
			return;
		}
		const messages = Object.entries(data.errors || {}).map(([key, error]) =>
			E('p', { 'class': 'alert-message warning' }, [ E('strong', key), ' ', errors[error] || error ]));
		const mismatch = data.active != data.running || data.installed !== data.expected || data.mismatch;
		if (mismatch && !messages.length)
			messages.push(E('p', { 'class': 'alert-message warning' }, _('The running policy differs from the requested settings.')));
		warnings.replaceChildren(...messages);
		if (messages.length)
			serviceState(_('Check warnings'), 'var(--warn, #b45309)');
		else if (data.running)
			serviceState(_('Running'), 'var(--ok, #15803d)');
		else
			serviceState(_('Stopped'), 'var(--err, #c62828)');

		const status = (value) => data.running ? value : '—';
		const rules = [
			[ _('Rule switch'), data.rules_enabled ? _('Enabled') : _('Disabled') ],
			[ _('Selected rules'), _('%d of %d').format(data.rules_selected, data.rules_total) ],
			[ be ? _('Flow entries') : _('Hardware filters'),
				status(data.expected || data.installed ? _('%s/%d entries installed').format(data.installed ?? '—', data.expected) : _('No active rules')) ]
		];
		if (!be)
			rules.push([ _('Marking direction'), data.mark_upload ? _('Download and upload') : _('Download only') ]);
		const panels = [ policyGroup(be ? _('Flow priority') : _('Marking rules'), rules) ];
		if (!be) {
			panels.push(policyGroup(_('Switch classification'), [
				[ _('DSCP map'), data.running ? _('%s/%d mappings verified').format(data.mappings ?? '—', data.map_expected)
					: _('%d mappings').format(data.map_configured) ],
				[ _('Small packets'), data.small_length ? _('%d bytes · priority %d').format(data.small_length, data.small_priority) : _('Disabled') ],
				...data.ports.map((p) => [ p.device, status(p.available ? _('%d filters').format(p.installed) : '—') ])
			]));
		}
		const wifi = [
			[ _('Flow priority'), !data.wifi_configured ? _('Disabled') : data.wifi_requested < 0
				? _('Follow rule priority') : priorityLabel(data.wifi_requested, be) ],
			[ _('Classification'), status(!data.wifi_enabled ? _('Disabled') : data.wifi_shared ? _('Shares flow rules')
				: data.wifi_rule_target || data.wifi_rule_count
					? _('%s/%d entries on %d interfaces').format(data.wifi_rule_count ?? '—', data.wifi_rule_target, data.wifi_devices)
					: data.expected ? _('No eligible Wi-Fi interface') : _('No active rules')) ]
		];
		if (!be) {
			wifi.push([ _('Small packets'), data.hint_requested == 'off' || !data.wifi_configured ? _('Disabled')
				: data.hint_requested == null ? _('Follow small packet priority') : String(data.hint_requested) ]);
			wifi.push([ _('Egress filters'), status(data.wifi_expected
				? _('%d/%d installed · priority %d').format(data.wifi_installed, data.wifi_expected, data.wifi_hint)
				: data.wifi_hint == null ? _('Disabled') : _('No eligible Wi-Fi interface')) ]);
		}
		groups.replaceChildren(...panels, policyGroup(_('Wi-Fi priority'), wifi));
		limits.textContent = data.running && data.limit_count ? _('%d/%d hardware limits verified').format(data.limit_verified, data.limit_count)
			: _('%d limits enabled').format(data.limit_count);
		table.update(data.ports.filter((p) => !p.conduit).map((p) => [ p.device, shaperState(p), rate(p.requested),
			p.managed && p.active ? rate(p.rate) : '—',
			...(be ? [ p.managed && p.active ? '%s / %s'.format(p.burst, p.buffers * 256) : '—' ] : [])
		]));
	};

	g.tab('status', _('Status'));
	flag(g, 'status', 'active', _('Enable hardware QoS'), '0',
		_('Turning this off stops all functions managed here and keeps their settings.'));
	const service = g.taboption('status', form.DummyValue, '_service');
	service.renderWidget = () => E('div', {
		style: 'display:flex;align-items:center;gap:1rem;white-space:nowrap'
	}, [ E('span', { style: 'width:var(--label-w,auto);max-width:50%' }, _('Service status')), state ]);
	const o = g.taboption('status', form.DummyValue, '_status');
	o.renderWidget = () => live;
	update(initial);
	poll.add(() => callStatus().then(update).catch(() => update({})), 5);
}

function renderLimits(g, ports) {
	g.tab('limits', _('Port rate limits'));
	const s = subsection(g, 'limits', 'shaper', form.TableSection,
		_('Limit traffic leaving each physical port. A WAN limit controls upload. A LAN limit also affects local traffic. SQM and other queues take precedence.'), _('Egress limits'));
	let o = s.option(form.Flag, 'enabled', _('Enable'));
	o.default = '0';
	o.rmempty = false;
	o = s.option(form.ListValue, 'device', _('Physical port'));
	ports.filter((p) => p.limit_available).forEach((p) => o.value(p.device));
	o.rmempty = false;
	o.validate = function(sid, value) {
		const duplicate = s.formvalue(sid, 'enabled') == '1' && s.cfgsections().some((id) =>
			id != sid && s.formvalue(id, 'enabled') == '1' && this.formvalue(id) == value);
		return duplicate ? _('Only one enabled limit is allowed per port') : true;
	};
	for (const [ key, title, range, value ] of [
		[ 'rate', _('Rate (kbit/s)'), '64,10000000' ],
		[ 'burst', _('Burst (bytes)'), '2048,1048576', '65536' ],
		[ 'limit', _('Requested queue limit (bytes)'), '4096,4194304', '131072' ]
	]) {
		o = s.option(form.Value, key, title);
		o.datatype = 'and(uinteger,range(%s))'.format(range);
		o.rmempty = false;
		if (key == 'rate')
			o.placeholder = '100000';
		else
			o.default = value;
		if (key == 'limit')
			o.validate = (sid, size) => +size >= +(s.formvalue(sid, 'burst') || 65536)
				? true : _('Queue limit must be at least the burst size');
	}
}

function values(value) {
	return L.toArray(value).flatMap((v) => String(v).split(/[\s,]+/)).filter(Boolean);
}

function ruleMatch(sid) {
	const get = (key) => uci.get(CONFIG, sid, key);
	const proto = get('proto') || 'tcpudp';
	const lines = [ proto == 'tcpudp' ? 'TCP + UDP' : proto.toUpperCase() ];
	for (const [ side, title ] of [ [ 'src', _('From') ], [ 'dest', _('To') ] ]) {
		const hosts = values(get(side + '_ip')), ports = values(get(side + '_port'));
		if (hosts.length || ports.length)
			lines.push(E('br'), title + ' ', E('var', hosts.join(', ') || _('any host')),
				ports.length ? ' ' + _('port') + ' ' + ports.join(', ') : '');
	}
	return E('small', lines);
}

function classNumber(classes, value) {
	if (Object.hasOwn(classes, value))
		return classes[value];
	return /^[0-9]{1,2}$/.test(value) && +value <= 63 ? +value : null;
}

// Saving a grid dialog reloads the parent map without parsing its other tabs.
// Keep those edits in LuCI's client-side draft until the user saves.
const RuleSection = form.GridSection.extend({
	async renderMoreOptionsModal(sid, ev) {
		const map = this.map;
		map.checkDepends();
		try {
			await map.parse();
		}
		catch (err) {
			if (map.addedSection == sid) {
				map.data.remove(map.config, sid);
				delete map.addedSection;
			}
			ui.addNotification(null, E('p', {}, err.message), 'error');
			return;
		}
		finally {
			// Compare subsequent edits against the draft, including after Cancel.
			await map.load();
		}
		return this.super('renderMoreOptionsModal', [ sid, ev ]);
	}
});

function renderRules(g, status, be) {
	const title = be ? _('Flow priority') : _('Marking rules');
	g.tab('rules', title);
	flag(g, 'rules', be ? 'flow_enabled' : 'enabled', be ? _('Enable flow priority rules') : _('Enable marking rules'),
		be ? '0' : '1', be
			? _('Match new connections in both directions, including NAT. Offloaded connections keep their priority until they expire.')
			: _('Mark replies on the uplink switch port. For new Wi-Fi client connections routed through the uplink, NSS uses one flow priority in both directions without rewriting DSCP.'));
	if (!be) {
		const wan = g.taboption('rules', form.ListValue, 'wan_port', _('Uplink switch port'));
		wan.value('', _('Automatic'));
		status.ports.forEach((p) => wan.value(p.device));
		wan.rmempty = true;
		flag(g, 'rules', 'mark_upload', _('Mark upload'), '0',
			_('Also mark uploads entering other PPE switch ports. This uses additional hardware entries and does not control NSS flow priority.'));
	}
	const s = subsection(g, 'rules', be ? 'flow_rule' : 'rule', RuleSection, be
		? _('First match wins. Priority 0 keeps packet classification. Values 2, 4 and 6 use 3, 5 and 7 in the same band to avoid IPv4 TOS conflicts. DSCP stays unchanged.')
		: _('Specify the connection from the client side. The switch reverses source and destination for replies.'), _('Classification rules'));
	s.sortable = true;
	s.cloneable = true;
	s.sectiontitle = (sid) => uci.get(CONFIG, sid, 'name') || _('Unnamed rule');
	s.modaltitle = (sid) => title + ' » ' + s.sectiontitle(sid);
	const classes = status.classes || {};
	const action = be ? 'priority' : 'class';

	let o = s.option(form.Value, 'name', _('Name'));
	o.placeholder = _('Unnamed rule');
	o.modalonly = true;
	o = s.option(form.DummyValue, '_match', _('Match'));
	o.modalonly = false;
	o.textvalue = ruleMatch;
	o = s.option(form.DummyValue, '_action', be ? _('Priority') : _('Class'));
	o.modalonly = false;
	o.textvalue = (sid) => {
		const value = uci.get(CONFIG, sid, action);
		if (be)
			return priorityLabel(value ?? '0', true);
		const dscp = classNumber(classes, value);
		if (dscp == null)
			return _('Invalid class');
		const priority = uci.get(CONFIG, sid, 'priority');
		const manual = priority != null && priority !== '';
		const mapped = uci.sections(CONFIG, 'dscp').find((entry) => +entry.dscp == dscp);
		const label = manual ? _('Manual: %s').format(priorityLabel(priority, false))
			: mapped ? _('Mapped: %s').format(priorityLabel(mapped.prio, false)) : _('Unmapped - bulk band');
		return E('span', [ String(value).toUpperCase(), E('br'), E('small', label) ]);
	};
	o = s.option(form.Flag, 'enabled', _('Enable'));
	o.default = '0';
	o.rmempty = false;
	o.editable = true;
	o = s.option(form.ListValue, 'proto', _('Protocol'));
	o.value('tcpudp', 'TCP + UDP');
	o.value('tcp', 'TCP');
	o.value('udp', 'UDP');
	o.default = 'tcpudp';
	o.modalonly = true;
	const matches = [
		[ 'src_ip', _('Source address') ], [ 'src_port', _('Source port') ],
		[ 'dest_ip', _('Destination address') ], [ 'dest_port', _('Destination port') ]
	];
	for (const [ key, label ] of matches) {
		o = s.option(form.DynamicList, key, label);
		o.datatype = key.endsWith('_ip') ? 'or(ipaddr(1),cidr)' : 'portrange';
		o.placeholder = key.endsWith('_ip') ? _('IPv4 or IPv6 address or prefix') : _('Port or range, e.g. 5000-5500');
		o.modalonly = true;
		o.cfgvalue = (sid) => values(uci.get(CONFIG, sid, key));
	}
	o = s.option(be ? form.ListValue : form.Value, action, be ? _('Flow priority') : _('DSCP class'));
	o.modalonly = true;
	o.rmempty = false;
	if (be)
		priorities(o, { flow: true });
	else {
		for (const [ name, dscp ] of Object.entries(classes))
			o.value(name, '%s (%d)'.format(name.toUpperCase(), dscp));
	}
	o.validate = function(sid, value) {
		if (!be && classNumber(classes, value) == null)
			return _('Expecting a class name or a DSCP value from 0 to 63');
		const get = (key) => values(this.section.formvalue(sid, key));
		if (!matches.some(([ key ]) => get(key).length))
			return _('Enter at least one address or port.');
		const src = get('src_ip'), dst = get('dest_ip');
		if (src.length && dst.length && !src.some((a) => dst.some((b) => a.includes(':') == b.includes(':'))))
			return _('Source and destination must share an address family.');
		return true;
	};
	if (!be) {
		o = s.option(form.ListValue, 'priority', _('Rule priority'),
			_('Override the DSCP map for this rule only. Zero selects the bulk band. If IPv4 TOS would mask priority 2, 4 or 6, NSS uses 3, 5 or 7 in the same band.'));
		o.modalonly = true;
		priorities(o, { follow: true });
	}
}

function renderMap(g, classes) {
	g.tab('dscp', _('DSCP map'));
	const s = subsection(g, 'dscp', 'dscp', form.TableSection,
		_('Map DSCP values to switch priorities 0 to 7. A manual priority in a marking rule takes precedence.'), _('DSCP to priority'));
	let o = s.option(form.Value, 'dscp', _('DSCP'));
	for (const [ name, dscp ] of Object.entries(classes))
		o.value(String(dscp), '%d (%s)'.format(dscp, name.toUpperCase()));
	o.datatype = 'and(uinteger,range(0,63))';
	o.rmempty = false;
	o.validate = function(sid, value) {
		const dup = s.cfgsections().some((id) => id != sid && value !== '' &&
			this.formvalue(id) != null && this.formvalue(id) !== '' && +this.formvalue(id) == +value);
		return dup ? _('This DSCP is already mapped') : true;
	};
	priorities(s.option(form.ListValue, 'prio', _('Priority')));
}

function renderWifi(g, be) {
	g.tab('wifi', _('Wi-Fi'));
	flag(g, 'wifi', 'wifi_enabled', _('Enable Wi-Fi priority'), '1', be
		? _('Apply flow rules to new connections from Wi-Fi clients. Port limits still apply when this is off.')
		: _('Apply marking rules to new NSS Wi-Fi connections through the uplink and enable Wi-Fi small packet settings. Switch rules and port limits work independently.'));
	let o = g.taboption('wifi', GroupedList, 'wifi_priority', _('Wi-Fi flow priority'),
		_('Override the priority for matching connections in both directions. Unmatched traffic keeps its classification. This does not set a Wi-Fi speed limit or change the radio scheduler.'));
	o.depends('wifi_enabled', '1');
	o.retain = true;
	o.value('', _('Follow rule priority'));
	for (let i = 0; i <= 11; i++)
		o.value(String(i), priorityLabel(i, be));
	o.default = '';
	o.rmempty = true;
	if (!be) {
		o = g.taboption('wifi', GroupedList, 'wifi_small_prio', _('Wi-Fi small packet priority'),
			_('Applies only to software egress below 256 bytes, excluding TCP PSH. Set a nonzero length on the Small packets tab to enable it.'));
		o.depends('wifi_enabled', '1');
		o.retain = true;
		o.value('', _('Follow small packet priority'));
		o.value('off', _('Disabled'));
		for (let i = 0; i <= 7; i++)
			o.value(String(i), String(i));
		o.default = '';
		o.rmempty = true;
	}
}

function renderSmallPackets(g) {
	g.tab('small', _('Small packets'));
	let o = g.taboption('small', form.Value, 'small_pkt_len', _('Small packet length (bytes)'),
		_('Set the maximum IP length for switch priority. Zero disables small packet priority. Wi-Fi software filters match length fields below 256 bytes and skip TCP PSH.'));
	o.datatype = 'and(uinteger,range(0,1500))';
	o.default = '1000';
	o.rmempty = false;
	o = g.taboption('small', form.ListValue, 'small_pkt_prio', _('Small packet priority'));
	priorities(o);
}

return view.extend({
	load() {
		return Promise.all([ uci.load(CONFIG), L.resolveDefault(callStatus(), {}) ]);
	},

	render([ config, status ]) {
		if (![ 'ax', 'be' ].includes(status.platform) || !Array.isArray(status.ports)) {
			this.handleSaveApply = this.handleSave = this.handleReset = null;
			return E('p', { 'class': 'alert-message warning' }, _('PPE QoS capabilities are unavailable. Check the service and reload this page.'));
		}

		const be = status.platform == 'be';
		const m = new form.Map(CONFIG, _('PPE Hardware QoS'));
		const g = m.section(PolicySection, 'global', 'global');
		g.groups = {
			active: _('General Settings'),
			flow_enabled: _('General Settings'),
			enabled: _('General Settings'),
			wan_port: _('Switch ports and direction'),
			wifi_enabled: _('General Settings'),
			wifi_priority: _('Connection classification'),
			wifi_small_prio: _('Software egress'),
			small_pkt_len: _('Small packets')
		};
		renderStatus(g, status, be);
		renderRules(g, status, be);
		if (!be) {
			renderMap(g, status.classes || {});
			renderSmallPackets(g);
		}
		renderLimits(g, status.ports);
		renderWifi(g, be);
		return m.render();
	}
});
