#!/usr/bin/ucode

'use strict';

import { set_default, log } from 'wifi.common';
import { validate, dump_options } from 'wifi.validate';
import * as supplicant from 'wifi.supplicant';
import * as hostapd from 'wifi.hostapd';
import * as netifd from 'wifi.netifd';
import * as iface from 'wifi.iface';
import { resolve_radio, wiphy_info, wiphy_band, wiphy_country, set_wiphy_country } from 'wifi.utils';
import { ap_channel_plan, dfs_idle_upgrade_allowed } from 'wifi.channels';
import * as fs from 'fs';

global.radio = ARGV[2];

const mesh_param_list = [
	"mesh_retry_timeout", "mesh_confirm_timeout", "mesh_holding_timeout", "mesh_max_peer_links",
	"mesh_max_retries", "mesh_ttl", "mesh_element_ttl", "mesh_hwmp_max_preq_retries",
	"mesh_path_refresh_time", "mesh_min_discovery_timeout", "mesh_hwmp_active_path_timeout",
	"mesh_hwmp_preq_min_interval", "mesh_hwmp_net_diameter_traversal_time", "mesh_hwmp_rootmode",
	"mesh_hwmp_rann_interval", "mesh_gate_announcements", "mesh_sync_offset_max_neighor",
	"mesh_rssi_threshold", "mesh_hwmp_active_path_to_root_timeout", "mesh_hwmp_root_interval",
	"mesh_hwmp_confirmation_interval", "mesh_awake_window", "mesh_plink_timeout",
	"mesh_auto_open_plinks", "mesh_fwding", "mesh_nolearn", "mesh_power_mode"
];

function phy_suffix(radio, sep) {
	if (radio == null || radio < 0)
		return "";
	return sep + radio;
}

function reset_config(phy, radio) {
	let name = phy + phy_suffix(radio, ".");
	let prev_config = `/var/run/hostapd-${name}.conf`;

	global.ubus.call('hostapd', 'config_set', { phy, radio, config: '', prev_config });
	global.ubus.call('wpa_supplicant', 'config_set', { phy, radio, config: []});

	name = phy + phy_suffix(radio, ":");
	system(`ucode /usr/share/hostap/wdev.uc ${name} set_config '{}'`);
}

function get_channel_frequency(band, channel) {
	if (channel < 1)
		return null;

	switch (band) {
	case '2g':
		if (channel == 14)
			return 2484;
		return 2407 + channel * 5;
	case '5g':
		if (channel >= 182 && channel <= 196)
			return 4000 + channel * 5;
		return 5000 + channel * 5;
	case '6g':
		if (channel == 2)
			return 5935;
		return 5950 + channel * 5;
	case '60g':
		return 56160 + channel * 2160;
	}
}

function set_txpower(scope, name, power) {
	let args = power == null ? [ 'auto' ] : [ 'fixed', '' + int(power) * 100 ];
	if (system([ 'iw', scope, name, 'set', 'txpower', ...args ]))
		log(`Failed to set transmit power on ${name}`);
}

function setup_phy(phy, config, data) {
	set_default(config, 'rxantenna', 0xffffffff);
	set_default(config, 'txantenna', 0xffffffff);

	if (config.txantenna == 'all')
		config.txantenna = 0xffffffff;
	if (config.rxantenna == 'all')
		config.rxantenna = 0xffffffff;

	let antenna_changed = (config.txantenna != data?.txantenna || config.rxantenna != data?.rxantenna);

	if (antenna_changed)
		reset_config(phy, config.radio);

	netifd.set_data({
		phy,
		radio: config.radio,
		country: config.country_code,
		channel_plan: config.channel_plan,
		txantenna: config.txantenna,
		rxantenna: config.rxantenna
	});

	log(`Configuring '${phy}' distance: ${config.distance}`);
	if (antenna_changed) {
		log(`Setting antenna for '${phy}' txantenna: ${config.txantenna}, rxantenna: ${config.rxantenna}`);
		system(`iw phy ${phy} set antenna ${config.txantenna} ${config.rxantenna} >/dev/null 2>&1`);
	}
	system(`iw phy ${phy} set distance ${config.distance} >/dev/null 2>&1`);
	if (config.radio == null || config.radio < 0)
		set_txpower('phy', phy, config.txpower);

	if (config.frag)
		system(`iw phy ${phy} set frag ${config.frag}`);
	if (config.rts)
		system(`iw phy ${phy} set rts ${config.rts}`);
}

function iw_htmode(config) {
	let suffix = substr(config.htmode, 3);
	if (suffix == "40+" || suffix == "40-")
		return "HT" + suffix;

	switch (config.htmode ?? "NONE") {
	case "HT20":
	case "VHT20":
	case "HE20":
	case "EHT20":
		return "HT20";
	case "HT40":
	case "VHT40":
	case "HE40":
	case "EHT40":
		switch (config.band) {
		case "2g":
			return (+config.channel < 7) ? "HT40+" : "HT40-";
		case "6g":
			let ch = +config.channel;
			let c_base = int((ch - 1) / 8) * 8 + 1;
			return "40 " + (5950 + (c_base + 2) * 5);
		default:
			return ((+config.channel / 4) % 2) ? "HT40+" : "HT40-";
		}
	case "VHT80":
	case "HE80":
	case "EHT80":
	case "HE160":
	case "EHT160":
	case "EHT320":
		return "80MHZ";
	case "NONE":
	case "NOHT":
		return "NOHT";
	}

	return null;
}

function config_add(config, name, val) {
	if (val != null)
		config[name] = val;
}

function config_add_mesh_params(config, data) {
	for (let param in mesh_param_list)
		config_add(config, param, data[param]);
}

function setup() {
	let data = json(ARGV[3]);

	let binding = resolve_radio(data.config, true);
	data.phy = binding.phy;
	if (binding.radio != null)
		data.config.radio = binding.radio;
	if (!data.phy) {
		log('No PHY for configured radio');
		netifd.setup_failed('PHY_NOT_FOUND');
		return 1;
	}
	data.phy_suffix = phy_suffix(data.config.radio, ":");
	data.vif_phy_suffix = phy_suffix(data.config.radio, ".");
	data.ifname_prefix = data.config.ifname_prefix;
	if (!data.ifname_prefix)
		data.ifname_prefix = data.phy + data.vif_phy_suffix + "-";

	log('Starting');

	let config = data.config;

	if (!config.band) {
		switch (config.hwmode) {
		case 'a':
		case '11a':
			config.band = '5g';
			break;
		case 'ad':
		case '11ad':
			config.band = '60g';
			break;
		case 'b':
		case 'g':
		case '11b':
		case '11g':
		default:
			config.band = '2g';
			break;
		}
	}
	delete config.hwmode;

	// Match the shell backend's channel-list precedence without writing UCI.
	let chanlist = config.channels ?? config.channel_list ?? config.chanlist;
	delete config.channels;
	delete config.channel_list;
	if (chanlist != null) {
		let text = type(chanlist) == 'array' ? join(' ', chanlist) : chanlist;
		config.chanlist = filter(split(text, /[ ,\t]+/), channel => length(channel));
	}
	validate('device', config);
	let modes = map(values(data.interfaces || {}), v => v.config.mode);
	let has_ap = 'ap' in modes;
	let ap_only = has_ap && !length(filter(modes, mode => mode != 'ap'));
	let plan_ap = ap_only && config.band in [ '2g', '5g', '6g' ] &&
	              !config.chanbw && !length(config.hostapd_options);
	let country = uc(config.country_code || '');
	let effective = country ? wiphy_country(data.phy) : null;
	let change_country = country && effective != country;
	// Another radio may have switched the shared wiphy before this setup.
	// A matching live domain alone does not validate the previous AP.
	let retain_ap = !change_country && (!data.phy_suffix ||
		(country && data.data?.country == country));
	if (config.band == '6g' && has_ap && !match(country, /^[A-Z]{2}$/)) {
		netifd.setup_failed('REGULATORY_COUNTRY_REQUIRED', true);
		return 1;
	}
	if (country) {
		if (!match(country, /^([A-Z]{2}|00)$/) ||
		    (change_country && !set_wiphy_country(data.phy, country))) {
			netifd.setup_failed('REGULATORY_COUNTRY_FAILED', true);
			return 1;
		}
		config.country_code = country;
	}
	let phy;
	// Shared STA/AP radios follow the supplicant's negotiated channel.
	// Leave specialized narrow-band and raw hostapd configurations to their owners.
	if (plan_ap) {
		if (country) {
			// The regulatory hint is asynchronous, including on self-managed PHYs.
			for (let attempt = 0; effective != country && attempt < 30; attempt++) {
				sleep(100);
				effective = wiphy_country(data.phy);
			}
			if (effective != country) {
				netifd.setup_failed('REGULATORY_COUNTRY_PENDING');
				return 1;
			}
		}
		phy = wiphy_info(data.phy);
		let plan = ap_channel_plan(phy, wiphy_band(phy, config.band), config);
		if (plan.error) {
			netifd.setup_failed(plan.error, retain_ap);
			return 1;
		}
		if (dfs_idle_upgrade_allowed(config))
			config.dfs_upgrade = {
				htmode: config.htmode,
				radio: config.radio,
				country3: config.country3,
				acs_exclude_dfs: config.acs_exclude_dfs,
				min_tx_power: config.min_tx_power,
			};
		config.htmode = plan.htmode;
		config.chanlist = plan.channels ?? config.chanlist;
		config.channel_plan = plan;
	}
	config.channel = config.channel == 'auto' ? 0 : +config.channel;
	config.frequency = get_channel_frequency(config.band, config.channel);

	let supplicant_mesh;
	let idx = {};

	for (let k, v in data.interfaces) {
		let mode = v.config.mode;
		idx[mode] ??= 0;
		let mode_idx = idx[mode]++;

		if (!v.config.ifname)
			v.config.ifname = data.ifname_prefix + mode + mode_idx;

		if (v.config.encryption == 'owe' && v.config.owe_transition) {
			mode_idx = idx[mode]++;
			v.config.owe_transition_ifname = data.ifname_prefix + mode + mode_idx;
		}

		switch (mode) {
		case 'ap':
			for (let _, sta in v.stas)
				validate('station', sta.config);
			// fallthrough
		case 'sta':
		case 'adhoc':
		case 'mesh':
			if (mode != "ap")
				data.config.noscan = true;
			validate('iface', v.config);
			iface.prepare(v.config);
			netifd.set_vif(k, v.config.ifname);
			break;
		}

		switch (mode) {
		case 'adhoc':
			if (config.frequency && !v.config.wpa)
				break;
			// fallthrough
		case 'mesh':
			supplicant_mesh ??= (fs.access('/usr/sbin/wpa_supplicant', 'x') && !system("/usr/sbin/wpa_supplicant -vmesh"));
			if (mode == "mesh" && !supplicant_mesh)
				break;
			// fallthrough
		case 'sta':
			data.ap_start_disabled = true;
			data.channel_follow = true;
			v.use_supplicant = true;
			break;
		}
	}

	let ap = fs.access('/usr/sbin/hostapd', 'x') ? hostapd.prepare(data, phy) : { error: 'HOSTAPD_NOT_FOUND' };
	let partial = ap.error == 'AP_NO_VALID_BSS' && !ap_only && !data.running;
	if (has_ap && ap.error && !partial) {
		netifd.setup_failed(ap.error, retain_ap);
		return 1;
	}

	setup_phy(data.phy, config, data.data);
	let supplicant_data = [];
	let wdev_data = {};
	for (let k, v in data.interfaces) {
		let mode = v.config.mode;
		if (v.use_supplicant) {
			let network = supplicant.generate(supplicant_data, data, v);
			if (mode == 'mesh')
				config_add_mesh_params(network, v.config);
			continue;
		}
		if (!(mode in [ 'adhoc', 'mesh', 'monitor' ]))
			continue;

		// fallback to wdev setup
		let config = {
			mode,
			ssid: v.config.ssid,
		};

		if (!v.config.default_macaddr)
			config.macaddr = v.config.macaddr;

		config_add(config, "freq", data.config.frequency);
		config_add(config, "htmode", iw_htmode(data.config));
		if (mode != "monitor") {
			let basic_rate_list = v.config.basic_rate ?? data.config.basic_rate;
			config_add(config, "basic-rates", supplicant.ratelist(basic_rate_list));
			config_add(config, "mcast-rate", supplicant.ratestr(v.config.mcast_rate));
			config_add(config, "beacon-interval", data.config.beacon_int);
			if (mode == "adhoc")
				config_add(config, "bssid", v.config.bssid);
			if (mode == "mesh") {
				config_add(config, "ssid", v.config.mesh_id);
				config_add_mesh_params(config, v.config);
			}
		}

		wdev_data[v.config.ifname] = config;
	}

	system([
		"ucode", "/usr/share/hostap/wdev.uc", data.phy + data.phy_suffix, "set_config",
		sprintf("%J", wdev_data),
		`num_global=${data.config.num_global_macaddr ?? ""}`,
		`macaddr_base=${data.config.macaddr_base ?? ""}`,
	]);

	if (fs.access('/usr/sbin/wpa_supplicant', 'x'))
		supplicant.setup(supplicant_data, data);

	let ap_error = ap.error ?? hostapd.setup(data, ap);
	if (has_ap && ap_error && !partial) {
		netifd.setup_failed(ap_error);
		return 1;
	}

	if (length(supplicant_data) > 0)
		supplicant.start(data);

	// A phy-wide setting also changes the other radios on this wiphy.
	// Apply each radio's limit once its interfaces have been created.
	if (data.phy_suffix) {
		let phy_path = fs.realpath(`/sys/class/ieee80211/${data.phy}`);
		for (let _, vif in data.interfaces) {
			for (let name in [ vif.config.ifname, vif.config.owe_transition_ifname ])
				if (name && phy_path && fs.realpath(`/sys/class/net/${name}/phy80211`) == phy_path)
					set_txpower('dev', name, config.txpower);
		}
	}

	netifd.set_up();

	return 0
}

function teardown() {
	let data = json(ARGV[3]);

	if (ARGV[2] == "#mlo")
		return 0;

	if (!data.data?.phy) {
		log('No PHY for configured radio');
		return 1;
	}

	log(`Tearing down ${data.data.phy}`);

	reset_config(data.data.phy, data.data.radio);

	return 0;
}

let ret = 1;

switch(ARGV[1]) {
case 'dump':
	ret = dump_options();
	break;

case 'setup':
	ret = setup();
	break;

case 'teardown':
	ret = teardown();
	break;
}

exit(ret);
