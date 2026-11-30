import { access } from 'fs';
import * as rtnl from 'rtnl';
import * as uloop from 'uloop';

let pending;

function schedule() {
	if (pending)
		return;

	pending = uloop.timer(500, () => {
		pending = null;
		if (system([ '/sbin/fw4', '-q', 'reload-offload' ]) != 0)
			warn('Unable to refresh wireless flowtable devices\n');
	});
}

uloop.init();

// Bridge attachment emits RTM_NEWLINK even when the AP already exists.
let listener = rtnl.listener(event => {
	let name = event.msg?.ifname;
	if (name && access(`/sys/class/net/${name}/phy80211`))
		schedule();
}, [ rtnl.const.RTM_NEWLINK ], [ rtnl.const.RTNLGRP_LINK ]);

if (!listener)
	die(`Unable to watch wireless links: ${rtnl.error()}\n`);

listener.set_overrun_handler(schedule);
schedule();
uloop.run();
