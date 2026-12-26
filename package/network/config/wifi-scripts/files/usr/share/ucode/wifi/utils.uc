'use strict';

import { readfile, realpath, lsdir } from "fs";
import * as nl80211 from "nl80211";

const nl80211_bands = [ '2g', '5g', '60g', '6g' ];

export function wiphy_info(phy) {
	let idx = readfile(`/sys/class/ieee80211/${phy}/index`);
	if (idx == null)
		return null;
	return nl80211.request(nl80211.const.NL80211_CMD_GET_WIPHY, nl80211.const.NLM_F_DUMP, {
		wiphy: +idx,
		split_wiphy_dump: true
	});
};

export function wiphy_band(info, band) {
	let idx = index(nl80211_bands, band);
	return idx >= 0 ? info?.wiphy_bands?.[idx] : null;
};

export function set_wiphy_country(phy, country) {
	let idx = readfile(`/sys/class/ieee80211/${phy}/index`);
	if (idx == null)
		return false;

	return nl80211.request(nl80211.const.NL80211_CMD_REQ_SET_REG, 0, {
		wiphy: +idx,
		reg_alpha2: country
	});
};

export function wiphy_country(phy) {
	let args = {};
	if (phy != null) {
		let idx = readfile(`/sys/class/ieee80211/${phy}/index`);
		if (idx == null)
			return null;
		args.wiphy = +idx;
	}
	let reg = nl80211.request(nl80211.const.NL80211_CMD_GET_REG, 0, args);
	return reg?.reg_alpha2;
};

function phy_filename(phy, name) {
	return `/sys/class/ieee80211/${phy}/${name}`;
}

function phy_file(phy, name) {
	return trim(readfile(phy_filename(phy, name)));
}

function phy_index(phy) {
	return +phy_file(phy, "index");
}

function phy_order(phy) {
	return +(readfile(phy_filename(phy, "device_index")) ??
		phy_file(phy, "index"));
}

// Siblings can probe out of order. Use the physical index in both
// discovery and setup, and only accept slots declared by the board.
export function indexed_phy_path(phy, path, slots) {
	let idx = trim(readfile(phy_filename(phy, "device_index")) ?? "");
	if (!match(idx, /^(0|[1-9][0-9]*)$/))
		return null;

	let id = idx == "0" ? path : path + "+" + idx;
	return index(slots, id) >= 0 ? id : null;
}

function phy_path_match(phy, path) {
	let phy_path = realpath(phy_filename(phy, "device"));
	return substr(phy_path, -length(path)) == path;
}

function phy_paths(path) {
	return type(path) == "array" ? path : [ path ];
}

function phy_path_match_any(phy, paths) {
	for (let path in phy_paths(paths)) {
		if (!path)
			continue;
		if (phy_path_match(phy, split(path, "+")[0]))
			return true;
	}

	return false;
}

function __find_phy_by_path(phys, paths) {
	if (!paths)
		return null;

	for (let path in phy_paths(paths)) {
		if (!path)
			continue;
		path = split(path, "+");
		let match = filter(phys, (phy) => phy_path_match(phy, path[0]));
		match = sort(match, (a, b) => phy_order(a) - phy_order(b));
		match = match[+path[1]];
		if (match)
			return match;
	}

	return null;
}

function find_phy_by_macaddr(phys, macaddr) {
	macaddr = lc(macaddr);
	return filter(phys, (phy) => phy_file(phy, "macaddress") == macaddr)[0];
}

export function json_file_read(path) {
	let data = readfile(path);
	if (!data)
		return null;

	try {
		return json(data);
	} catch (e) {
		warn(`${path}: ${e.message}\n`);
		return null;
	}
}

// Expand board declarations once per detection pass. A WSI group lists
// its members in link order. Each member keeps a slot even when absent.
export function radio_layout(wlan) {
	if (!wlan?.wl0)
		return;

	let group = wlan.wl0.mlo;
	let first = wlan.wl0;
	let slots = [];
	for (let i = 0; group ? i < length(first.path) : wlan['wl' + i]; i++) {
		let key = 'wl' + i;
		let entry = group ? { ...first, path: first.path[i] } : wlan[key];
		if (entry.path_only) {
			push(slots, entry.path);
			delete wlan[key];
		} else {
			push(slots, key);
			wlan[key] = entry;
		}
	}
	wlan.defaults ??= {};
	wlan.defaults.radio_slots = slots;
	if (group)
		wlan.defaults.radio_group = true;
}

export function board_wlan() {
	return json_file_read("/etc/board.json")?.wlan;
}

function rename_phy_by_name(phys, name, rename) {
	let data = board_wlan();
	if (!data)
		return;

	data = data[name];
	if (!data)
		return;

	let prev_name = __find_phy_by_path(phys, data.path);
	if (!prev_name)
		return;

	if (!rename)
		return true;

	let idx = phy_index(prev_name);
	nl80211.request(nl80211.const.NL80211_CMD_SET_WIPHY, 0, {
		wiphy: idx,
		wiphy_name: name
	});

	let prev_idx = index(phys, prev_name);
	if (prev_idx >= 0)
		phys[prev_idx] = name;

	return true;
}

function find_phy_by_path(phys, path) {
	let name = __find_phy_by_path(phys, path);
	if (!name)
		return;

	let data = board_wlan();
	if (!data || data[name])
		return name;

	for (let cur_name, cur_data in data) {
		if (!phy_path_match_any(name, cur_data.path))
			continue;

		let idx = phy_index(name);
		nl80211.request(nl80211.const.NL80211_CMD_SET_WIPHY, 0, {
			wiphy: idx,
			wiphy_name: cur_name
		});

		return cur_name;
	}

	return name;
}

function find_phy_by_name(phys, name, rename) {
	if (index(phys, name) >= 0)
		return name;

	if (!rename_phy_by_name(phys, name, rename))
		return;

	if (!rename)
		return name;

	return index(phys, name) < 0 ? null : name;
}

// Resolve a logical group member against the current wiphy inventory.
// Only a shared wiphy accepts a radio mask. Separate wiphys have their
// own paths and use the whole device.
export function resolve_radio(config, rename) {
	let phys = lsdir("/sys/class/ieee80211") ?? [];
	let radio = config.radio;

	let wlan = board_wlan();
	let slots = wlan?.defaults?.radio_slots;
	let id = config.path || config.phy;
	if (slots && id) {
		if (index(slots, id) < 0)
			return {};
		if (wlan.defaults.radio_group && id == slots[0] && radio != null && +radio >= 0) {
			let root = config.path
				? filter(values(wlan), entry => entry.path == id)[0]
				: wlan[id];
			if (!slots[+radio])
				return {};
			if (!length(root?.info?.radios)) {
				id = slots[+radio];
				radio = -1;
			}
		}

		if (config.phy)
			return { phy: find_phy_by_name(phys, id, rename), radio };

		let path = split(id, "+")[0];
		if (index(slots, path + "+1") >= 0) {
			let phy = filter(phys, p => phy_path_match(p, path) &&
				indexed_phy_path(p, path, slots) == id)[0];
			return { phy, radio };
		}
		return { phy: filter(phys, p => phy_path_match(p, id))[0], radio };
	}

	let phy = find_phy_by_path(phys, config.path) ??
	          find_phy_by_macaddr(phys, config.macaddr) ??
	          find_phy_by_name(phys, config.phy, rename);
	return { phy, radio };
};

export function find_phy(config, rename) {
	return resolve_radio(config, rename).phy;
};
