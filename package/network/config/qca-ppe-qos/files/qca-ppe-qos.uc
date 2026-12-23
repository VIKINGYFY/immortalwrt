#!/usr/bin/ucode
// SPDX-License-Identifier: GPL-2.0-only
// BE flow priority and port shaping share the configuration and service with the AX classifier.
import * as fs from 'fs';
import { cursor } from 'uci';

const CONFIG = 'qca-ppe-qos';
const PARAM = '/sys/module/qca_ppe/parameters/';
const AX = fs.access(PARAM + 'small_pkt_len');
const STATE = AX ? '/var/run/qca-ppe-qos-ax.json' : '/var/run/qca-ppe-qos-tbf.json';
const DEBUG = '/sys/kernel/debug/ppe/tbf_queues';
const HANDLE = '7ffe:';
const HW_HANDLE = '0x7ffe0000';
let uci = cursor();

function read_json(path) {
	try { return json(fs.readfile(path) || '{}'); }
	catch (e) { return {}; }
}

function quote(value) {
	return "'" + replace('' + value, "'", "'\\''") + "'";
}

function command(args) {
	let pipe = fs.popen(join(' ', map(args, quote)) + ' 2>&1', 'r');
	if (!pipe)
		return { ok: false, output: 'command-unavailable' };
	let output = trim(pipe.read('all') || '');
	return { ok: pipe.close() == 0, output };
}

function inspect(args) {
	let result = command(args);
	if (result.ok) {
		try { return json(result.output); } catch (e) {}
	}
	return null;
}

function hardware() {
	let ports = {};
	let lines = split(trim(fs.readfile(DEBUG) || ''), '\n');
	let header = split(lines[0] || '', /\s+/);
	for (let line in slice(lines, 1)) {
		if (!match(line, /^[0-9]+ /))
			continue;
		let values = split(line, /\s+/);
		let row = {};
		for (let i = 0; i < length(header); i++)
			row[header[i]] = values[i];
		ports[row.port] = row;
	}
	return ports;
}

function devices() {
	let ports = [];
	for (let path in fs.glob('/sys/class/net/*')) {
		// EDMA exposes a physical PPE port directly. DSA downlinks and virtual
		// devices must not accidentally shape an entire switch trunk.
		let driver = fs.basename(fs.readlink(path + '/device/driver') || '');
		let name = fs.basename(path);
		if (!match(name, /^[a-zA-Z0-9_][a-zA-Z0-9_.-]{0,14}$/))
			continue;
		if (AX) {
			if (driver == 'qca-ppe' && fs.access(path + '/phys_switch_id'))
				push(ports, { device: name, carrier: trim(fs.readfile(path + '/carrier') || '') == '1' });
			continue;
		}
		if (driver != 'qcom_ppe')
			continue;
		let reg = fs.readfile(path + '/of_node/reg');
		if (length(reg) != 4)
			continue;
		let port = 0;
		for (let i = 0; i < 4; i++)
			port = port * 256 + ord(reg, i);
		if (port > 0 && port <= 7)
			push(ports, { device: name, port, carrier: trim(fs.readfile(path + '/carrier') || '') == '1' });
	}
	return ports;
}

function root_qdisc(device, dump) {
	let result = dump != null ? { ok: true, output: dump } :
		command([ 'tc', 'qdisc', 'show', 'dev', device ]);
	if (!result.ok)
		return null;
	let root = null;
	let custom_child = false;
	for (let line in split(result.output, '\n')) {
		let fields = split(line, /\s+/);
		if (fields[0] != 'qdisc')
			continue;
		if (dump != null && fields[index(fields, 'dev') + 1] != device)
			continue;
		if (index(fields, 'root') >= 0)
			root = { kind: fields[1], handle: fields[2] };
		else if (fields[2] != '0:' && fields[1] != 'ingress' && fields[1] != 'clsact')
			custom_child = true;
	}
	if (root)
		root.custom_child = custom_child;
	return root;
}

function owned(root, record) {
	return record != null && root?.kind == 'tbf' && root?.handle == HANDLE;
}

function accepted(port, settings, rows) {
	let row = (rows || hardware())['' + port];
	return row?.active == '1' && row?.handle == HW_HANDLE &&
		int(row.rate_bytes_ps) == settings.rate * 125 &&
		int(row.burst_bytes) == settings.burst &&
		int(row.requested_bytes) == settings.limit && int(row.last_result) == 0;
}

function install(device, settings, replace_existing) {
	return command([ 'tc', 'qdisc', replace_existing ? 'replace' : 'add', 'dev', device,
		'root', 'handle', HANDLE, 'tbf', 'rate', settings.rate + 'kbit',
		'burst', settings.burst, 'limit', settings.limit ]);
}

function remove(device, record) {
	let root = root_qdisc(device);
	if (!root)
		return fs.access('/sys/class/net/' + device) ? 'qdisc-unavailable' : null;
	if (!owned(root, record)) {
		let row = hardware()['' + record.port];
		if (row?.active == '1' && row?.handle == HW_HANDLE)
			return 'hardware-remove-failed';
		return root.handle == HANDLE ? 'ownership-conflict' : null;
	}
	let result = command([ 'tc', 'qdisc', 'del', 'dev', device, 'root', 'handle', HANDLE ]);
	if (!result.ok)
		return 'remove-failed';
	let row = hardware()['' + record.port];
	return row?.active == '1' && row?.handle == HW_HANDLE ? 'hardware-remove-failed' : null;
}

function integer(value, fallback, low, high) {
	if (value == null || value == '')
		return fallback;
	let num = int(value, 10);
	return match('' + value, /^[0-9]+$/) && num >= low && num <= high ? num : null;
}

function enabled(value) {
	return index([ '1', 'true', 'yes', 'on' ], value) >= 0;
}

function save(state) {
	if (fs.writefile(STATE + '.new', sprintf('%J\n', state)) == null)
		die('Cannot write PPE QoS state\n');
	fs.chmod(STATE + '.new', 0o600);
	if (!fs.rename(STATE + '.new', STATE))
		die('Cannot save PPE QoS state\n');
}

// Accept UCI lists and the space/comma separated values used by the AX rules.
// Only validated numbers and IP literals are interpolated into the nft batch.
function items(value) {
	if (value == null || value === '')
		return [];
	return split(trim(type(value) == 'array' ? join(' ', value) : value), /[,[:space:]]+/);
}

function addresses(value) {
	let by_family = { ip: [], ip6: [] };
	for (let item in items(value)) {
		let parts = split(item, '/');
		let addr = iptoarr(parts[0]);
		if (!addr || length(parts) > 2)
			return null;
		let prefix = parts[1];
		if (prefix != null) {
			if (!match(prefix, /^[0-9]{1,3}$/) || int(prefix, 10) > 8 * length(addr))
				return null;
			item = parts[0] + '/' + int(prefix, 10);
		}
		push(by_family[length(addr) == 4 ? 'ip' : 'ip6'], item);
	}
	return by_family;
}

function ports(value) {
	let list = [];
	for (let item in items(value)) {
		let m = match(item, /^([0-9]{1,5})(-([0-9]{1,5}))?$/);
		if (!m)
			return null;
		let lo = int(m[1], 10), hi = int(m[3] || m[1], 10);
		if (lo > hi || hi > 65535)
			return null;
		push(list, lo == hi ? '' + lo : lo + '-' + hi);
	}
	return list;
}

function operand(list) {
	return length(list) == 1 ? list[0] : '{ ' + join(', ', list) + ' }';
}

function matches(rule) {
	let proto = rule.proto || 'tcpudp';
	let src = addresses(rule.src_ip), dst = addresses(rule.dest_ip);
	let sport = ports(rule.src_port), dport = ports(rule.dest_port);
	if (!src || !dst || !sport || !dport ||
	    index([ 'tcp', 'udp', 'tcpudp' ], proto) < 0)
		return null;

	let has_src = length(src.ip) || length(src.ip6);
	let has_dst = length(dst.ip) || length(dst.ip6);
	if (!has_src && !has_dst && !length(sport) && !length(dport))
		return null;

	let families = [];
	for (let family in [ 'ip', 'ip6' ]) {
		if ((!has_src || length(src[family])) && (!has_dst || length(dst[family])))
			push(families, family);
	}
	return length(families) ? { proto, src, dst, sport, dport, has_src, has_dst, families } : null;
}

// DSCP bits corresponding to ip_tos2prio[] in net/ipv4/route.c.
const TOS_PRIORITY = { '2': 2, '4': 6, '6': 4 };

function flow_rules(m, pri) {
	// IPv4 flowtable ignores the priority derived from TOS. Avoid collisions
	// while staying in the requested queue band.
	if (!AX && (pri == 2 || pri == 4 || pri == 6))
		pri++;
	let rules = [];
	for (let family in (m.has_src || m.has_dst ? m.families : [ null ])) {
		let expr = [ 'meta l4proto', m.proto == 'tcpudp' ? '{ tcp, udp }' : m.proto ];
		if (family)
			push(expr, 'meta nfproto', family == 'ip' ? 'ipv4' : 'ipv6');
		if (m.has_src)
			push(expr, 'ct original', family, 'saddr', operand(m.src[family]));
		if (m.has_dst)
			push(expr, 'ct original', family, 'daddr', operand(m.dst[family]));
		if (length(m.sport))
			push(expr, 'ct original proto-src', operand(m.sport));
		if (length(m.dport))
			push(expr, 'ct original proto-dst', operand(m.dport));
		// AX preserves the exact value except when IPv4 would drop it
		// as TOS-derived. In that case stay within the same queue band.
		if (AX && family != 'ip6' && TOS_PRIORITY[pri] != null)
			push(rules, join(' ', expr) + ' ip dscp & 6 == ' + TOS_PRIORITY[pri] +
				' meta priority set ' + (pri + 1) + ' return');
		// BE zero inherits. AX explicit zero clears a prior classification.
		if (pri || (AX && pri != null))
			push(expr, 'meta priority set', pri);
		push(expr, 'return');
		push(rules, join(' ', expr));
	}
	return length(rules) ? rules : null;
}

function nft_batch(batch) {
	let pipe = fs.popen('nft -f -', 'w');
	if (!pipe)
		return 'flow-update-failed';
	let written = pipe.write(batch);
	let rc = pipe.close();
	if (written != length(batch) || rc != 0)
		return 'flow-update-failed';
	return null;
}

function apply_flows(stop, state) {
	let rules = [];
	if (!stop && enabled(uci.get(CONFIG, 'global', 'flow_enabled'))) {
		let invalid = false;
		uci.foreach(CONFIG, 'flow_rule', (rule) => {
			if (!enabled(rule.enabled))
				return;
			let m = matches(rule);
			let pri = integer(rule.priority, 0, 0, 11);
			let lines = m && pri != null ? flow_rules(m, pri) : null;
			if (!lines) {
				warn('PPE QoS: invalid flow rule ' + rule['.name'] + '\n');
				invalid = true;
				return;
			}
			push(rules, ...lines);
		});
		if (invalid)
			return 'invalid-flow-rule';
	}

	// Replace only our own table in one transaction. Run before fw4's
	// forward hook (priority 0) which installs the connection in the PPE.
	let batch = 'destroy table inet qca_ppe_qos\n';
	if (length(rules))
		batch += 'table inet qca_ppe_qos {\nchain forward {\n' +
			'type filter hook forward priority -1; policy accept;\n' +
			join('\n', rules) + '\n}\n}\n';
	let err = nft_batch(batch);
	if (err)
		return err;
	state.installed = length(rules);
	return null;
}

function apply_be(stop, state, ports) {
	let previous = state.owned || {};
	let desired = {};
	let errors = {};
	let present = {};
	for (let port in ports)
		present[port.device] = port;
	if (!stop) {
		let rows = hardware();
		uci.foreach(CONFIG, 'shaper', (section) => {
			if (!enabled(section.enabled))
				return;
			let device = section.device || '';
			let port = present[device];
			let rate = integer(section.rate, null, 64, 10000000);
			let burst = integer(section.burst, 65536, 2048, 1048576);
			let limit = integer(section.limit, 131072, 4096, 4194304);
			if (!port || desired[device] || rate == null || burst == null || limit == null || limit < burst) {
				errors[section['.name']] = 'invalid-configuration';
				return;
			}
			if (!rows['' + port.port]) {
				errors[device] = 'hardware-status-unavailable';
				return;
			}
			desired[device] = { port: port.port, rate, burst, limit };
		});
		if (length(errors))
			return errors;
	}
	let flow_error = apply_flows(stop, state);
	if (flow_error) {
		errors.flow_rule = flow_error;
		if (!stop)
			return errors;
	}
	for (let device, record in previous) {
		if (desired[device])
			continue;
		let error = remove(device, record);
		if (error)
			errors[device] = error;
		else
			delete previous[device];
	}
	let sqm_ports = {};
	uci.foreach('sqm', 'queue', (section) => {
		if (enabled(section.enabled))
			sqm_ports[split(section.interface || '', '.')[0]] = true;
	});
	for (let device, settings in desired) {
		let before = previous[device];
		let root = root_qdisc(device);
		let ours = owned(root, before);
		if (sqm_ports[device]) {
			errors[device] = 'sqm-conflict';
			continue;
		}
		if (!root || (!ours && (root.kind != 'mq' || root.handle != '0:' || root.custom_child))) {
			errors[device] = 'qdisc-conflict';
			continue;
		}
		if (ours && sprintf('%J', before) == sprintf('%J', settings) && accepted(settings.port, settings))
			continue;
		let result = install(device, settings, ours);
		if (result.ok && accepted(settings.port, settings)) {
			previous[device] = settings;
			continue;
		}
		errors[device] = result.ok ? 'hardware-rejected' : 'qdisc-rejected';
		// A successful tc exit alone may describe a software-only qdisc. Do
		// not leave it installed or claim that offloaded flows are shaped.
		if (ours && before) {
			let restored = install(device, before, true);
			if (!restored.ok || !accepted(before.port, before))
				errors[device] = 'rollback-failed';
		}
		else {
			let error = remove(device, settings);
			if (error)
				errors[device] = error;
		}
	}
	state.owned = previous;
	state.running = !stop;
	return errors;
}

function nft_count(name) {
	let nft = inspect([ 'nft', '-j', 'list', 'tables' ]);
	let found = filter(nft?.nftables || [], (e) => e.table?.family == 'inet' && e.table?.name == 'qca_ppe_qos');
	let installed = nft ? 0 : null;
	if (length(found)) {
		let chain = inspect([ 'nft', '-j', 'list', 'chain', 'inet', 'qca_ppe_qos', name ]);
		installed = chain ? length(filter(chain.nftables, (e) => e.rule != null)) : null;
	}
	return installed;
}

function be_status(ports, state) {
	let rows = hardware();
	let qdiscs = command([ 'tc', 'qdisc', 'show' ]);
	for (let port in ports) {
		let row = rows['' + port.port];
		let root = qdiscs.ok ? root_qdisc(port.device, qdiscs.output) : null;
		port.available = row != null;
		port.active = row?.active == '1';
		port.managed = owned(root, state.owned?.[port.device]);
		port.rate = int(row?.rate_bytes_ps || '0') / 125;
		port.burst = int(row?.burst_bytes || '0');
		port.limit = int(row?.requested_bytes || '0');
		port.buffers = int(row?.total_buffers || '0');
		port.handle = row?.handle || '';
		port.last_result = int(row?.last_result || '0');
		port.verified = port.managed && accepted(port.port, state.owned[port.device], rows);
		port.qdisc = root?.kind || '';
		port.conflict = !port.managed && (root?.kind != 'mq' || root?.handle != '0:' || root?.custom_child);
	}
	let installed = nft_count('forward');
	let mismatch = length(filter(ports, (p) => state.owned?.[p.device] && !p.verified)) > 0;
	return { installed, expected: state.installed || 0, tbf: length(rows) > 0, mismatch };
}

// AX uses an ingress flower ACL and one switch-wide DSCP table. Each
// preference belongs to a single protocol/family in configured rule order.
const CLASSES = {
	cs0: 0, cs1: 8, cs2: 16, cs3: 24, cs4: 32, cs5: 40, cs6: 48, cs7: 56,
	af11: 10, af12: 12, af13: 14, af21: 18, af22: 20, af23: 22,
	af31: 26, af32: 28, af33: 30, af41: 34, af42: 36, af43: 38,
	ef: 46, va: 44, le: 1
};

function uplink(ports, dev) {
	dev ??= uci.get(CONFIG, 'global', 'wan_port') || uci.get('network', 'wan', 'device');
	let links = {}, seen = {};
	uci.foreach('network', 'device', (d) => {
		if (d.type == '8021q' || d.type == '8021ad')
			links[d.name] = d.device || d.ifname;
		else if (d.type)
			links[d.name] = null;
	});
	while (dev && !seen[dev]) {
		seen[dev] = true;
		for (let port in ports)
			if (port.device == dev)
				return dev;
		let vlan = match(dev, /^(.+)\.([0-9]{1,4})$/);
		dev = exists(links, dev) ? links[dev] :
			(vlan && int(vlan[2], 10) <= 4094 ? vlan[1] : null);
	}
	return null;
}

function any(list) {
	return length(list) ? list : [ null ];
}

function ax_rule(rule, plan, targets) {
	let m = matches(rule);
	let dscp = CLASSES[rule.class] ?? integer(rule.class, null, 0, 63);
	if (!m || dscp == null)
		return 'invalid-rule';
	if (!plan.wan)
		return 'missing-uplink';

	// The ACL can select all three bands independently of the DCB map.
	// An explicit zero selects the bulk band even for a mapped DSCP.
	let prio = integer(rule.priority, plan.map[dscp], 0, 11);
	if (rule.priority != null && rule.priority !== '' && prio == null)
		return 'invalid-rule-priority';
	push(plan.flows, ...flow_rules(m, prio));
	for (let proto in (m.proto == 'tcpudp' ? [ 'tcp', 'udp' ] : [ m.proto ])) {
		for (let family in m.families) {
			let pref = plan.next++;
			let src = any(m.src[family]), dst = any(m.dst[family]);
			let sport = any(m.sport), dport = any(m.dport);
			// Four ECN variants per match. The hardware may use extra
			// slices for IPv6 and has a nine-bit filter preference.
			plan.count += 4 * length(targets) * length(src) * length(dst) * length(sport) * length(dport);
			if (pref > 509 || plan.count > 512)
				return 'too-many-filters';
			for (let dev in targets) {
				let down = dev == plan.wan;
				let groups = plan.filters[dev] ??= {};
				let group = groups[pref] = [];
				for (let a in src)
				for (let b in dst)
				for (let c in sport)
				for (let d in dport) {
					let keys = [];
					if (a) push(keys, down ? 'dst_ip' : 'src_ip', a);
					if (b) push(keys, down ? 'src_ip' : 'dst_ip', b);
					if (c) push(keys, down ? 'dst_port' : 'src_port', c);
					if (d) push(keys, down ? 'src_port' : 'dst_port', d);
					for (let ecn = 0; ecn < 4; ecn++) {
						let args = [ 'protocol', family == 'ip' ? 'ip' : 'ipv6',
							'flower', 'skip_sw', 'ip_proto', proto,
							'ip_tos', ecn + '/0x3', ...keys, 'action', 'pedit', 'ex', 'munge',
							family, family == 'ip' ? 'tos' : 'traffic_class', 'set', dscp * 4 + ecn ];
						if (prio != null)
							push(args, 'action', 'skbedit', 'priority', sprintf('%x', prio));
						push(group, args);
					}
				}
			}
		}
	}
	return null;
}

function ax_plan(ports, stop, errors) {
	let plan = { flows: [], filters: {}, map: {}, len: 0, prio: 5, count: 0, next: 256, wan: uplink(ports) };
	if (stop)
		return plan;
	let global = uci.get_all(CONFIG, 'global');
	plan.len = integer(global.small_pkt_len, 1000, 0, 1500);
	plan.prio = integer(global.small_pkt_prio, 5, 0, 7);
	if (plan.len == null || plan.prio == null)
		errors.global = 'invalid-small-packet';
	uci.foreach(CONFIG, 'dscp', (s) => {
		let d = integer(s.dscp, null, 0, 63), p = integer(s.prio, null, 0, 7);
		if (d == null || p == null || exists(plan.map, '' + d))
			errors[s['.name']] = 'invalid-map';
		else
			plan.map[d] = p;
	});
	if (enabled(global.enabled ?? '1')) {
		let targets = [];
		for (let port in ports)
			if (port.device == plan.wan || enabled(global.mark_upload))
				push(targets, port.device);
		uci.foreach(CONFIG, 'rule', (s) => {
			if (!enabled(s.enabled) || length(errors))
				return;
			let error = ax_rule(s, plan, targets);
			if (error)
				errors[s['.name']] = error;
		});
	}
	return plan;
}

// A Wi-Fi egress mark is a local 802.1d hint. Skip TCP PSH to avoid
// reordering segments. The u32 test covers a length field below 256.
function wifi_filters(prio) {
	let stamp = ' action skbedit priority ' + sprintf('%x', 256 + prio);
	return {
		'254': [ split('protocol ip u32 match u8 0x45 0xff at 0 match u8 0x06 0xff at 9 match u8 0x08 0x08 at 33 action ok', ' ') ],
		'255': [ split('protocol ipv6 u32 match u8 0x06 0xff at 6 match u8 0x08 0x08 at 53 action ok', ' ') ],
		'256': [ split('protocol ip u32 match u16 0x0000 0xff00 at 2' + stamp, ' ') ],
		'257': [ split('protocol ipv6 u32 match u16 0x0000 0xff00 at 4' + stamp, ' ') ]
	};
}

function wifi_devices() {
	let result = [];
	for (let path in fs.glob('/sys/class/net/*/phy80211'))
		if (match(split(path, '/')[4], /^[a-zA-Z0-9_][a-zA-Z0-9_.-]{0,14}$/))
			push(result, split(path, '/')[4]);
	return result;
}

function mappings(dev) {
	let data = inspect([ 'dcb', '-j', 'app', 'show', 'dev', dev, 'dscp-prio' ]);
	if (data == null)
		return null;
	let map = {};
	for (let pair in data.dscp_prio || [])
		map[pair[0]] = pair[1];
	return map;
}

// Do not flush mappings owned by another service. AX exposes the same
// DSCP table through every native switch port.
function sync_map(dev, desired, state) {
	let current = mappings(dev);
	let ours = state.map ??= {};
	if (!current)
		return length(desired) || length(ours) ? 'dcb-unavailable' : null;
	for (let d, p in desired)
		if (current[d] != null && current[d] != p && ours[d] != current[d])
			return 'map-conflict';
	for (let d, p in ours) {
		if (current[d] == p && desired[d] == p)
			continue;
		if (current[d] == p) {
			if (!command([ 'dcb', 'app', 'del', 'dev', dev, 'dscp-prio', d + ':' + p ]).ok)
				return 'map-failed';
			delete current[d];
		}
		delete ours[d];
	}
	for (let d, p in desired) {
		if (current[d] == p)
			continue;
		if (!command([ 'dcb', 'app', 'add', 'dev', dev, 'dscp-prio', d + ':' + p ]).ok)
			return 'map-failed';
		ours[d] = p;
	}
	return null;
}

function filters(dev, wifi) {
	return inspect([ 'tc', '-j', 'filter', 'show', 'dev', dev, wifi ? 'egress' : 'ingress' ]);
}

// Use explicit flower handles. A shared ingress block can also contain
// another service's filters with the same preference.
const FLOWER_BASE = 0x71010000;
const WIFI_NODE = 0x701;

function managed_filter(f, prefs, wifi) {
	let count = prefs?.[f.pref];
	if (!count || f.chain)
		return false;
	if (wifi)
		return f.kind == 'u32' && f.options?.order == WIFI_NODE;
	let handle = f.options?.handle;
	return f.kind == 'flower' && handle > FLOWER_BASE && handle <= FLOWER_BASE + count;
}

// Batch only validated addresses, numbers and kernel interface names.
// -force continues after a rejected entry so rollback can reconcile all prefs.
function tc_batch(lines) {
	if (!length(lines))
		return true;
	let batch = join('\n', lines) + '\n';
	let pipe = fs.popen('tc -force -batch -', 'w');
	if (!pipe)
		return false;
	let written = pipe.write(batch);
	let rc = pipe.close();
	return written == length(batch) && rc == 0;
}

function sync_filters(dev, wifi, desired, state) {
	let dir = wifi ? 'egress' : 'ingress';
	let qdisc = wifi ? 'clsact' : 'ingress';
	let prev = state.filters[dev] || {};
	if (!length(desired) && !length(prev) && !state.qdiscs[dev])
		return null;
	let current = filters(dev, wifi);
	if (!current)
		return 'qdisc-unavailable';

	let remove = [], add = [], counts = {};
	for (let f in current) {
		if (f.chain || !f.options || f.options.ht_divisor)
			continue;
		if (!managed_filter(f, prev, wifi)) {
			if (desired[f.pref] || (wifi && prev[f.pref]))
				return 'filter-conflict';
			continue;
		}
		let line = sprintf('filter del dev %s %s pref %d', dev, dir, f.pref);
		// Remove the empty u32 hash table as well as its single node.
		if (!wifi)
			line += sprintf(' protocol %s handle 0x%x flower', f.protocol, f.options.handle);
		push(remove, line);
	}
	if (!tc_batch(remove))
		return 'remove-failed';

	if (length(desired) && command([ 'tc', 'qdisc', 'add', 'dev', dev, qdisc ]).ok)
		state.qdiscs[dev] = qdisc;
	for (let pref, group in desired) {
		counts[pref] = length(group);
		let id = 0;
		for (let args in group) {
			let handle = wifi ? sprintf('::%x', WIFI_NODE) : sprintf('0x%x', FLOWER_BASE + ++id);
			push(add, sprintf('filter add dev %s %s pref %d protocol %s handle %s %s',
				dev, dir, pref, args[1], handle, join(' ', slice(args, 2))));
		}
	}
	if (length(add)) {
		state.filters[dev] = counts;
		return tc_batch(add) ? null : 'filter-rejected';
	}

	delete state.filters[dev];
	if (state.qdiscs[dev]) {
		let ingress = filters(dev, false);
		let egress = wifi ? filters(dev, true) : [];
		if (!ingress || !egress)
			return 'qdisc-unavailable';
		if (!length(ingress) && !length(egress) &&
		    !command([ 'tc', 'qdisc', 'del', 'dev', dev, qdisc ]).ok)
			return 'remove-failed';
		delete state.qdiscs[dev];
	}
	return null;
}

function sync_ax(plan, ports, state) {
	let errors = {};
	state.filters ??= {};
	state.qdiscs ??= {};
	let error = sync_map(ports[0].device, plan.map, state);
	if (error)
		errors.dscp = error;
	for (let key, val in { small_pkt_prio: plan.prio, small_pkt_len: plan.len }) {
		if (trim(fs.readfile(PARAM + key) || '') != '' + val &&
		    fs.writefile(PARAM + key, '' + val) == null)
			errors[key] = 'small-packet-failed';
	}
	let wifi = wifi_devices();
	let present = {};
	for (let dev in [ ...map(ports, (p) => p.device), ...wifi ]) {
		present[dev] = true;
		let radio = index(wifi, dev) >= 0;
		let desired = radio && plan.len ? wifi_filters(plan.prio) : plan.filters[dev] || {};
		let error = sync_filters(dev, radio, desired, state);
		if (error)
			errors[dev] = error;
	}
	for (let dev in state.filters) {
		if (!present[dev]) {
			delete state.filters[dev];
			delete state.qdiscs[dev];
		}
	}
	return errors;
}

// fw4 sees the bridge master at forward. Remember the original tuple on
// Wi-Fi ingress after the flowtable fast path, without using packet marks.
// A reply can create the offload, so match the conntrack original in both
// directions, including across SNAT. The cache is bounded and short-lived.
function nss_policy(plan) {
	let rules = plan?.flows || [];
	if (!length(rules) || !int(fs.readfile('/sys/module/nss_wifi_drv/parameters/wlan') || '0'))
		return null;
	let radios = wifi_devices();
	if (!length(radios))
		return null;

	let links = { [plan.wan]: true };
	let net = inspect([ 'ubus', 'call', 'network.interface', 'dump' ]);
	for (let iface in net?.interface || []) {
		let dev = iface.l3_device;
		if (dev && match(dev, /^[a-zA-Z0-9_][a-zA-Z0-9_.-]{0,14}$/) &&
		    iface.device && uplink([ { device: plan.wan } ], iface.device) == plan.wan)
			links[dev] = true;
	}
	return { radios, links: keys(links), count: length(rules) };
}

function sync_nss(plan, state, links_only) {
	let policy = nss_policy(plan);
	// Keep pending tuples across address renewals on unchanged devices.
	if (links_only && !state.errors?.nss && sprintf('%J', policy) == sprintf('%J', state.nss))
		return null;
	let batch = 'destroy table inet qca_ppe_qos\n';
	if (policy) {
		let devices = join(', ', map(policy.radios, (dev) => '"' + dev + '"'));
		let wan = operand(map(policy.links, (dev) => '"' + dev + '"'));
		let sets = [], learn = [], check = [];
		for (let family in [ 'ip', 'ip6' ]) {
			let name = 'sta' + (family == 'ip' ? '4' : '6');
			let addr = family == 'ip' ? 'ipv4' : 'ipv6';
			push(sets, sprintf('set %s { type %s_addr . %s_addr . inet_proto . inet_service . inet_service; size 4096; flags dynamic,timeout; timeout 30s; }',
				name, addr, addr));
			push(learn, sprintf('meta l4proto { tcp, udp } update @%s { %s saddr . %s daddr . meta l4proto . th sport . th dport }',
				name, family, family));
			push(check, sprintf('meta nfproto %s ct original %s saddr . ct original %s daddr . meta l4proto . ct original proto-src . ct original proto-dst @%s jump classify',
				addr, family, family, name));
		}
		batch += join('\n', [
			'table inet qca_ppe_qos {', ...sets,
			'chain wifi {',
			'type filter hook ingress devices = { ' + devices + ' } priority 1; policy accept;',
			...learn, '}',
			'chain forward {',
			'type filter hook forward priority -1; policy accept;',
			'iifname != ' + wan + ' oifname != ' + wan + ' return',
			'meta l4proto != { tcp, udp } return',
			...check, '}',
			'chain classify {', ...plan.flows, '}', '}', ''
		]);
	}
	let err = nft_batch(batch);
	if (!err)
		state.nss = policy;
	return err;
}

function apply_ax(stop, state, ports) {
	let errors = {};
	let plan = ax_plan(ports, stop, errors);
	if (length(errors))
		return errors;
	let previous = state.plan || ax_plan(ports, true, {});
	errors = sync_ax(plan, ports, state);
	// Commit the atomic nft batch last. A rejection leaves the old table intact.
	if (!length(errors) || stop) {
		let err = sync_nss(plan, state);
		if (err)
			errors.nss = err;
	}
	if (!length(errors)) {
		state.plan = plan;
		state.running = !stop;
	}
	else if (!stop && length(sync_ax(previous, ports, state)))
		errors.global = 'rollback-failed';
	return errors;
}

function ax_status(ports, state) {
	let map = mappings(ports[0].device);
	let size = int(fs.readfile(PARAM + 'small_pkt_len'));
	let prio = int(fs.readfile(PARAM + 'small_pkt_prio'));
	let mismatch = size != (state.plan?.len || 0) || (size > 0 && prio != state.plan?.prio);
	for (let d, p in state.plan?.map || {})
		if (map?.[d] != p)
			mismatch = true;
	let installed = 0;
	let wan = uplink(ports);
	for (let port in ports) {
		let list = filters(port.device, false);
		port.uplink = port.device == wan;
		port.available = list != null;
		port.installed = 0;
		for (let f in list || [])
			if (managed_filter(f, state.filters?.[port.device], false) && f.options.in_hw && f.options.skip_sw)
				port.installed++;
		installed += port.installed;
	}
	// These are software egress filters, separate from the switch ACL.
	let wifi_installed = 0, wifi_expected = 0;
	if (state.plan?.len) {
		let per_device = length(wifi_filters(state.plan.prio));
		for (let dev in wifi_devices()) {
			wifi_expected += per_device;
			for (let f in filters(dev, true) || [])
				if (managed_filter(f, state.filters?.[dev], true))
					wifi_installed++;
		}
	}
	if (wifi_installed != wifi_expected)
		mismatch = true;
	let nss_expected = state.nss?.count || 0;
	let nss_installed = nft_count('classify');
	if (nss_installed !== nss_expected || state.errors?.nss)
		mismatch = true;
	return { nss_expected, nss_installed, installed, expected: state.plan?.count || 0, wan, classes: CLASSES, mismatch,
		wifi_installed, wifi_expected,
		mappings: map == null ? null : length(map),
		small_pkt_len: size, small_pkt_prio: prio };
}

let ports_list = devices();
let supported = length(ports_list) > 0;
if (ARGV[0] == 'status') {
	let state = read_json(STATE);
	let details = !supported ? {} : AX ? ax_status(ports_list, state) : be_status(ports_list, state);
	printf('%J\n', { ...details, platform: !supported ? 'unsupported' : AX ? 'ax' : 'be',
		classifier: !!AX, ports: ports_list, running: !!state.running,
		active: enabled(uci.get(CONFIG, 'global', 'active')), errors: state.errors || {}, updated: state.updated || 0 });
	exit(0);
}

if (index([ 'apply', 'stop', 'wifi', 'links' ], ARGV[0]) < 0)
	die('Usage: qca-ppe-qos.uc status|apply|stop|links|wifi <device>\n');
if (!supported)
	exit(0);
let lock = fs.open('/var/lock/qca-ppe-qos.lock', 'w', 0o600);
if (!lock || lock.lock('x') !== true)
	die('Cannot lock PPE QoS configuration\n');

let state = read_json(STATE);
let stop = ARGV[0] == 'stop';
if (ARGV[0] == 'wifi' || ARGV[0] == 'links') {
	if (!AX || !state.running || !state.plan)
		exit(0);
	let dev = ARGV[1];
	if (ARGV[0] == 'wifi' && state.plan.len && index(wifi_devices(), dev) >= 0) {
		let error = sync_filters(dev, true, wifi_filters(state.plan.prio), state);
		if (error)
			state.errors[dev] = error;
		else
			delete state.errors[dev];
	}
	if (length(state.plan.flows) || state.nss) {
		let error = sync_nss(state.plan, state, ARGV[0] == 'links');
		if (error)
			state.errors.nss = error;
		else
			delete state.errors.nss;
	}
}
else if (!stop && (!uci.load(CONFIG) || uci.get(CONFIG, 'global') != 'global'))
	state.errors = { config: 'invalid-configuration' };
else {
	stop = stop || !enabled(uci.get(CONFIG, 'global', 'active'));
	state.errors = AX ? apply_ax(stop, state, ports_list) : apply_be(stop, state, ports_list);
}
state.updated = time();
save(state);
for (let key, err in state.errors)
	warn('PPE QoS: ' + key + ': ' + err + '\n');
exit(length(state.errors) ? 1 : 0);
