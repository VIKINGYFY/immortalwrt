# Wi-Fi factory settings

`wifi-scripts` creates the full wireless configuration when it first discovers a
radio. OpenWRT-CI supplies its optional `WRT_SSID` and `WRT_WORD` inputs through
the existing `/etc/config/router-tool` section:

```uci
config settings 'main'

config wireless 'defaults'
	option ssid ''
	option key ''
```

When both values are non-empty, `ssid` produces names such as
`Home-2.4G` and `Home-5.2G`, with the same key on each generic factory AP. An
SSID prefix must contain 1 to 32 bytes without control characters, and a key
must contain 8 to 63 printable ASCII characters. With either input missing or
invalid, the generic AP uses the hostname, vendor, and band for its name and
`12345678` for its key. Names are shortened at a UTF-8 boundary within the
32-byte SSID limit.

The factory generator uses the provisioned country, then the board default,
then `US`. It selects automatic channels for generic 2.4, 5, and 6 GHz APs, with
SAE and required protected management frames on 6 GHz. The ucode backend
plans the usable width and candidate channels from the live PHY during setup.
Existing radios retain their settings on repeated discovery and configuration-
preserving upgrades.

Router Tool displays the running channel plan and handles explicit edits in
the Wireless form. The form and apply validator use only the space-separated `channels` value.

## Saving and applying network presets

Router Tool remembers the committed values when a LuCI session saves its
network form. Checked and unchecked LuCI Apply compare the session's pending
edits with the current values. This includes Apply from the pending changes
dialog. A conflict leaves the draft available to review or revert. Disjoint
edits from other sessions are preserved.

Relay AP mode requests its management address from the upstream router. Use
the assigned address to reconnect. Checked Apply restores the previous
configuration if LuCI cannot confirm the change before the timer expires.

## Configuration migration

Router Tool's early `uci-defaults` script clears the initial ULA `auto` value
before the base system generates a prefix. Explicit ULA prefixes and IPv6
prefix delegation remain available.

`/etc/uci-defaults/90-router-tool-migrate` normalizes historical settings and
snapshots. It imports `channel_list` and `chanlist` when `channels` is absent,
normalizes lists and country codes, seeds platform defaults and records checked
uplinks in version 2 snapshots. It removes the unchanged, owned `wan6`/`local` prefix filter,
including its saved routed value when AP mode is active. Custom filters remain
intact.

Regular runtime paths do not repair old snapshot formats. They still record new
sections, restore AP settings, preserve manual edits, and resume interrupted
configuration transactions. These operations are part of normal mode switching.

## Boards with multiple uplinks

Use separate device arguments in board.d, for example
`ucidef_set_interfaces_lan_wan "lan0 lan1" "wan0" "wan1" "wan2"`.
The interface pairs are `wan0` and `wan0_6`, `wan1` and `wan1_6`, etc.
Multi-WAN route metrics start at 10 and increase by 10. To choose independent
protocols, declare each link with `ucidef_set_interface_wan`, for example
`ucidef_set_interface_wan "eth1" "dhcp" "wan0" 10` and
`ucidef_set_interface_wan "eth2" "pppoe" "wan1" 20`.
A single WAN keeps the `wan` and `wan6` interface names.
A single argument containing several WAN ports still creates a bridge.

The board description lists all physical WAN ports under `network.wan.ports`
for the overview and names the logical networks in `network.wan.interfaces`.
Each member carries `role=wan`. The port list contains each device once.
Both families default to the WAN firewall zone. Existing zone assignments
and DHCP pools bound to the interface are preserved. The first declared
WAN selects the router preset and is the only automatic IPv6 relay master.
A DHCP uplink still participates in LAN conflict detection when another
uplink uses PPPoE. The first valid address on each eligible uplink triggers
a check against all active subnets. Manual LAN changes stop these checks.
Route metrics set preference. Health checks and load balancing need a
separate policy.

## Using a LAN port as a second WAN

In LuCI, remove the port from the LAN bridge and assign it to a new interface
in the WAN zone. Set a different route metric for each uplink. To use a
separate DHCPv6 client, name it after its parent with the suffix `_6` (for
example, `wan1` and `wan1_6`) and put both in the WAN zone. Bind the client to
the same port or to `@wan1`. Router Tool keeps this pair together when switching
between DHCP and PPPoE. With a separate client, use manual PPP IPv6 negotiation
to avoid a second dynamic client with the same name.

Repurposed Ethernet ports participate in subnet checks. They keep their own
DHCP and firewall settings and never select the router preset. VLANs, tunnels
and unrelated IPv6 devices keep their own bindings.

Disconnect redundant upstream cables before enabling AP mode. The AP bridge
includes the LAN and Ethernet uplinks and could otherwise form a loop.
Ports removed from the bridge for other networks stay separate.
