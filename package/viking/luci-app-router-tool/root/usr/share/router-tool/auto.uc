// Shared preset data is also used by the LuCI post-parse save callback.
import { readfile } from 'fs';
import { read_snapshot, check_snapshot, lan_context, equal, option_equal } from './snapshot.uc';

function sections(uci, config, type) {
	let result = [];
	uci.foreach(config, type, section => push(result, section));
	return result;
}

function array(value) {
	return type(value) == 'array' ? value : value == null ? [] : split(value, /\s+/);
}

function board_network() {
	return json(readfile('/etc/board.json') || '{}')?.network;
}

export function wan_names(board) {
	let names = (board ?? board_network())?.wan?.interfaces;
	return type(names) == 'array' && length(names) ? names : [ 'wan' ];
}

export function wan6_name(name) {
	return name == 'wan' ? 'wan6' : name + '_6';
}

// A repurposed LAN port must be outside all bridges and explicitly assigned
// to the WAN zone. It never selects the router role or gets factory defaults.
export function uplinks(config) {
	let board = board_network();
	let declared = wan_names(board);
	let ports = array(board?.lan?.ports || board?.lan?.device);
	let members = [], bridged = [];
	for (let _, zone in config.firewall)
		if (zone['.type'] == 'zone' && zone.name == 'wan') push(members, ...array(zone.network));
	for (let _, device in config.network)
		if (device['.type'] == 'device' && device.type == 'bridge') push(bridged, ...array(device.ports));
	let extra = filter(uniq(members), name => {
		let net = config.network[name];
		return name != 'lan' && index(declared, name) < 0 && net?.['.type'] == 'interface' &&
			index([ 'dhcp', 'static', 'pppoe' ], net.proto) >= 0 &&
			index(ports, net.device) >= 0 && index(bridged, net.device) < 0;
	});
	return { declared, extra, members };
}

function managed_v6(child) {
	return child?.proto == 'dhcpv6' && child.disabled != '1' && child.auto != '0';
}

function wan6_device(parent, name, child, tracked) {
	if (!parent || parent.proto == 'none' || tracked?.custom) return null;
	let device = parent.device;
	// A separate, pre-existing IPv6 binding does not belong to this preset.
	if (!tracked && child?.device && child.device != '@' + name && child.device != device) return null;
	// PPP needs its negotiated L3 device. DHCPv6 on Ethernet can start
	// before the matching IPv4 lease arrives.
	return index([ 'dhcp', 'static' ], parent.proto) >= 0 &&
		type(device) == 'string' && length(device) && !match(device, /\s/) ? device : '@' + name;
}

function ipv4(value) {
	let bytes = iptoarr(value);
	if (length(bytes) != 4) return null;
	return (bytes[0] << 24) | (bytes[1] << 16) | (bytes[2] << 8) | bytes[3];
}

function subnet(value, netmask) {
	let parts = split('' + value, '/');
	let address = ipv4(parts[0]);
	if (address == null || length(parts) > 2) return null;
	let mask = 0xffffffff;
	if (length(parts) == 2) {
		if (!match(parts[1], /^\d+$/) || int(parts[1]) > 32) return null;
		mask = (mask << (32 - int(parts[1]))) & 0xffffffff;
	}
	else if (netmask) {
		mask = ipv4(netmask);
		if (mask == null) return null;
		let host = ~mask & 0xffffffff;
		if (host & (host + 1)) return null;
	}
	return { address, mask };
}

function overlaps(a, b) {
	return !((a.address ^ b.address) & a.mask & b.mask);
}

export function wan_addresses(uci, bus, names) {
	let addresses = {};
	for (let name in names) {
		let status = bus?.call('network.interface.' + name, 'status', {});
		if (!status?.up || status.proto != uci.get('network', name, 'proto')) continue;
		// The LuCI draft may already point at a different Ethernet device.
		let device = uci.get('network', name, 'device');
		if (device && status.device && substr(device, 0, 1) != '@' && device != status.device) continue;
		let addresses4 = map(status['ipv4-address'] || [], a => subnet(`${a.address}/${a.mask}`));
		addresses4 = filter(addresses4, a => a != null);
		if (length(addresses4)) addresses[name] = addresses4;
	}
	return addresses;
}

export function synchronize(uci, data, get_leases, before) {
	let changed = {};
	if (uci.get_all('router-tool', 'main')?.['.type'] != 'settings')
		die('Invalid router-tool.main settings section');
	if (uci.get('router-tool', 'main', 'ap_mode') == '1') return [];
	let interfaces = before?.network || uci.get_all('network') || {};
	let layout = uplinks(before || { network: interfaces, firewall: uci.get_all('firewall') });
	let wans = layout.declared;
	let primary = wans[0];
	// A LAN-only board or a deleted uplink must not acquire a dummy WAN.
	if (!length(filter(wans, name => interfaces[name] || interfaces[wan6_name(name)]))) return [];
	let proto = interfaces[primary]?.proto;
	let role = proto == 'pppoe' ? 'main' : 'sub';
	let previous = uci.get('router-tool', 'main', 'auto_role');
	let saved = uci.get('router-tool', 'main', 'state');
	let lan = lan_context(uci);
	let state = previous || saved ? read_snapshot(saved, previous) :
		{ version: 2, options: [], created: [], manual_lan: length(array(lan.ipaddr)) > 1, checked_wans: [], lan };
	let dirty = previous != role || state.proto != proto;
	let original = check_snapshot(uci, state, before || { network: interfaces });
	// Index the current snapshot once. Missing sections retain the bindings
	// they had before deletion, even across multiple role changes.
	let owned = {}, missing = {};
	for (let o in state.options) {
		let id = o.config + '/' + o.sid;
		owned[id] ??= {};
		owned[id][o.key] = o;
		let section = original[o.config][o.sid];
		if (!section) {
			missing[id] = owned[id];
			continue;
		}
		let value = section[o.key];
		if (!option_equal(o, value, o.expected)) {
			o.custom = true;
			o.expected = value;
			dirty = true;
		}
	}
	function ensure(config, type_name, sid) {
		let section = uci.get_all(config, sid);
		if (section && section['.type'] != type_name) die(`Mode switch refused: section type changed at ${config}.${sid}`);
		if (!section) {
			if (missing[config + '/' + sid]) return null;
			if (!uci.set(config, sid, type_name)) die(`Cannot create ${config}.${sid}`);
			changed[config] = true;
		}
		return sid;
	}
	// Match by binding, even when a user has renamed the UCI section.
	function managed_section(config, kind, sid, binding, create) {
		let fields = keys(binding);
		let matches = filter(sections(uci, config, kind), s => {
			for (let k in fields) if (s[k] != binding[k]) return false;
			return true;
		});
		if (length(matches) > 1) die(`Mode switch refused: ambiguous matching sections in ${config}.${kind}`);
		if (length(matches)) return matches[0]['.name'];
		if (!create) return null;
		for (let _, options in missing) {
			let first = options[fields[0]];
			if (first?.config == config && first.type == kind &&
			    !length(filter(fields, k => options[k]?.expected != binding[k]))) return null;
		}
		if (uci.get_all(config, sid)) {
			if (config == 'dhcp') return null;
			die(`Mode switch refused: reserved section already exists at ${config}.${sid}`);
		}
		return ensure(config, kind, sid);
	}
	function write(config, sid, key, value) {
		if (equal(value, uci.get(config, sid, key))) return;
		let ok = value == null ? uci.delete(config, sid, key) : uci.set(config, sid, key, value);
		if (!ok) die(`Cannot set ${config}.${sid}.${key}`);
		changed[config] = true;
	}
	function set(config, sid, values) {
		if (sid == null) return;
		let id = config + '/' + sid;
		let kind = original[config]?.[sid]?.['.type'] ?? uci.get_all(config, sid)['.type'];
		if (config != 'router-tool') owned[id] ??= {};
		for (let key, value in values) {
			if (owned[id]) {
				let option = owned[id][key];
				if (option?.custom) continue;
				if (!option) {
					option = owned[id][key] = { config, sid, key, type: kind };
					push(state.options, option);
				}
				option.expected = value;
			}
			write(config, sid, key, value);
		}
	}
	if (!state.manual_lan && !equal(state.lan, lan)) {
		state.manual_lan = true;
		dirty = true;
	}
	if (previous != role) {
		state.mode = role;
		state.checked_wans = [];
		function apply(net, key, preset, parent) {
			let options = config => ({ ...data.common[config][key], ...(preset[config]?.[key] || {}) });
			let network = options('network');
			if (parent) {
				let v6 = interfaces[net];
				if (v6 && !managed_v6(v6)) return;
				let device = wan6_device(interfaces[parent], parent, v6, owned['network/' + net]?.device);
				if (device) network.device = device;
			}
			if (!ensure('network', 'interface', net)) return;
			set('network', net, network);
			let pool = managed_section('dhcp', 'dhcp', net, { interface: net }, true);
			set('dhcp', pool, { ...options('dhcp'), interface: net });
		}
		apply('lan', 'lan', data.roles[role]);
		let managed = [];
		for (let name in wans) {
			// Only the primary uplink can be the IPv6 relay master.
			let preset = data.roles[name == primary ? role : 'main'];
			if (interfaces[name]) {
				push(managed, name);
				apply(name, 'wan', preset);
			}
			let v6 = wan6_name(name);
			if (interfaces[v6] || (name == 'wan' && !missing['network/' + v6])) {
				push(managed, v6);
				apply(v6, 'wan6', preset, name);
			}
		}
		// Keep user-assigned zones intact. Add only unassigned networks to
		// their default zone, retaining any unrelated members and order.
		let assigned = [];
		for (let zone in sections(uci, 'firewall', 'zone')) push(assigned, ...array(zone.network));
		for (let name in [ 'lan', 'wan' ]) {
			let sid = managed_section('firewall', 'zone', 'router_tool_' + name, { name }, true);
			if (!sid) continue;
			let networks = array(uci.get('firewall', sid, 'network'));
			for (let net in name == 'lan' ? [ 'lan' ] : managed)
				if (index(assigned, net) < 0) push(networks, net);
			set('firewall', sid, { name, ...data.firewall.zones[name], network: length(networks) ? networks : null });
		}
		for (let section in sections(uci, 'firewall', 'defaults')) set('firewall', section['.name'], { disable_ipv6: null });
		let binding = { src: 'lan', dest: 'wan' };
		let forward = managed_section('firewall', 'forwarding', 'router_tool_lan_wan', binding, true);
		set('firewall', forward, { ...binding, enabled: '1', family: null });
		for (let name, values in data.firewall.rules) {
			let enabled = name != 'Router-Tool-DHCPv6-Relay' || role == 'sub';
			let rule = managed_section('firewall', 'rule', 'router_tool_' + replace(lc(name), /-/g, '_'), { name }, enabled);
			set('firewall', rule, enabled ? { name, enabled: '1', src: 'wan', target: 'ACCEPT', src_ip: null, dest_ip: null, ...values } : { enabled: '0' });
		}
		set('router-tool', 'main', { auto_role: role });
	}
	// A role change already applied the board presets above. Otherwise
	// follow a protocol switch only for an owned or explicitly paired client.
	for (let name in previous == role ? [ ...wans, ...layout.extra ] : layout.extra) {
		let parent = interfaces[name], v6 = wan6_name(name);
		let child = interfaces[v6];
		if (!managed_v6(child)) continue;
		let tracked = owned['network/' + v6]?.device;
		let manual = index(layout.extra, name) >= 0;
		if (manual ? (child['.type'] != 'interface' || !child.device || index(layout.members, v6) < 0 ||
		    parent.disabled == '1' || parent.ipv6 == '0') : !tracked) continue;
		let device = wan6_device(parent, name, child, tracked);
		if (!device) continue;
		if (manual) {
			// Automatic PPP IPv6 would create a dynamic interface with the
			// same name as the explicitly configured DHCPv6 client.
			if (parent.proto == 'pppoe' && parent.ipv6 == null)
				write('network', name, 'ipv6', '1');
			write('network', v6, 'device', device);
		}
		else if (device != tracked.expected) {
			set('network', v6, { device });
			dirty = true;
		}
	}
	// A PPPoE primary does not rule out a DHCP subnet on a second WAN.
	let checked = state.checked_wans;
	let active = filter([ ...wans, ...layout.extra ], name => interfaces[name]?.proto && interfaces[name].disabled != '1' &&
		index([ 'pppoe', 'none' ], interfaces[name].proto) < 0);
	let pending = filter(active, name => index(checked, name) < 0);
	let leases = lan.proto == 'static' && !state.manual_lan && length(pending) && get_leases ? get_leases(active) : {};
	let unchecked = filter(pending, name => length(leases[name]));
	if (length(unchecked)) {
		let upstream = [];
		for (let _, addresses in leases) push(upstream, ...addresses);
		let local = filter(map(array(lan.ipaddr), address => subnet(address, lan.netmask)), address => address != null);
		if (length(filter(local, a => length(filter(upstream, b => overlaps(a, b)))))) {
			let occupied = upstream;
			for (let name, section in interfaces)
				if (name != 'lan' && section['.type'] == 'interface')
					for (let address in array(section.ipaddr)) {
						let parsed = subnet(address, section.netmask);
						if (parsed) push(occupied, parsed);
					}
			let address = null;
			for (let i = 2; i < 255; i++) {
				let candidate = `192.168.${i}.1/24`;
				let parsed = subnet(candidate);
				if (!length(filter(occupied, b => overlaps(parsed, b)))) { address = candidate; break; }
			}
			if (!address) die('No non-overlapping IPv4 LAN subnet found');
			set('network', 'lan', { ipaddr: address, netmask: null });
		}
		push(checked, ...unchecked);
		dirty = true;
	}
	if (dirty) {
		state.lan = lan_context(uci);
		state.proto = proto;
		set('router-tool', 'main', { state: sprintf('%J', state) });
	}
	return keys(changed);
}
