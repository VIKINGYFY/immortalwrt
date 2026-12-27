# NSS data-plane control

The service chooses WLAN ring ownership before ath11k probes. Change
`nss-wifi.general.offload` or `nss-wifi.general.firmware` and reboot to apply them.
Keep the service enabled even when selecting the host path with `offload=0`.
The one-time platform migration removes the old pending file and obsolete
tuning option. It fills a missing firmware selection on preserved installs.
The service starts the selected firmware and confirms both connection
tables before selecting NSS rings. A startup error is reported without
changing the requested path. A later service start can retry before the
radios probe. Use `offload=0` and reboot to select host rings explicitly.

The early-probe guard checks each PHY's bound driver and blocks only
ath11k/ath11k_pci. A separately autoloaded ath10k AIoT PHY, such as the
AX3600's QCA9887, does not prevent the regular ath11k radios from loading.

The core-0 platform device exposes these sysfs attributes independently of
debugfs (normally `/sys/bus/platform/devices/39000000.nss`):

| Attribute | Access | Contents |
| --- | --- | --- |
| `boot` | read/write | Core running flag; write a boolean to boot or stop it. Manual stop returns `-EBUSY` while WLAN targets are configured. |
| `wifi_start` | write | Write `1` to request WiFiLi. Fully described instances start immediately. Later instances start when their last radio registers. |
| `state` | read | Current physical target count, registered/described/started instances, readiness, VDEV/peer counts and per-instance errors. |
| `flow_stats` | read | IPv4, IPv6, total installed bidirectional rules, confirmed firmware capacity. All four fields are zero while offline. |

`ready=1` requires a running core and every expected on-chip/eligible PCI
instance on the selected buses. Disabled device-tree WLAN nodes and absent
bus modules are excluded. VDEVs are created later by netifd and are not a
boot prerequisite. `ready=1` does not establish AP availability or client
forwarding. `vdev_errors` counts registered instances whose latest VDEV
creation failed; each instance reports the corresponding `vdev_error`.
A later successful creation or a new ring registration clears that error.

After a WLAN reset, the final radio ring registration waits for the NSS
restart worker outside the WiFiLi mutex and before mac80211 restores VDEVs
under RTNL. VDEV creation never waits for that worker. A WLAN-only restart
does not reset shared EDMA while another instance keeps using it.
Port arming runs in separate work, so its RTNL acquisition cannot delay
completion of WLAN recovery.

After a WLAN reset, the recovery hook deauthenticates clients on every BSS
of the recovered PHY so that they establish fresh keys. It leaves the
current authenticator configuration intact: reloading hostapd's original
inline configuration can undo dynamic SSID or security changes.

A core fault stops the processor before its buffers can be released. Pending
buffer interrupts cannot mark a halted core as newly booted. All WLAN
instances must release the old rings before the core is loaded again;
mac80211 PHY restarts follow that handover so they do not hold RTNL while
another instance still needs to stop. A PCIe WLAN instance still in mission
mode skips waiting for an RDDM dump; actual RDDM faults retain dump collection.

IPQ6018 also asserts its separate GCC processor reset on halt and releases it
only after the boot address and fetch window have been programmed. The shared
clamp resets alone do not reliably restart this processor. IPQ8074 retains
its existing reset bits.

Core boot allows five seconds for the initial firmware response and two
seconds for each control message. A timeout stops the processor before
the command buffer can be reused. Startup waits for the shared EDMA reset
and retries once. Runtime failures enter coordinated recovery, limited
to three restarts in ten minutes. A fourth fault leaves the core stopped.

For the selected IPQ6018/IPQ8074 AHB remoteproc, the service changes an
`inline` crash dump to `enabled` before probing WLAN. The kernel retains
the dump in `/sys/class/devcoredump/` without waiting up to five minutes
for userspace to release it before restarting the firmware. This uses a
copy of the dump while it is retained; non-WLAN targets are unaffected.
Repeated service actions preserve a healthy running instance. The service
uses procd serialization and does not poll for radios or write boot state
to flash. A missing bus leaves `ready=0` while other instances can forward.

The package is selected independently of ath11k on IPQ60xx and IPQ807x.
RE-CS-07 and NO WIFI images can run the NSS core without loading ath11k,
waiting for WLAN rings, or issuing WiFiLi initialization messages. The
service derives the read-only `wlan` module parameter from the build marker,
installed modules and enabled hardware: bit 0 selects AHB, bit 1 PCI, and
zero selects non-WLAN offload only. Apply a change by rebooting.

With no WLAN targets the service loads `wlan=0`. The driver selects its
connection, descriptor and payload budgets from physical RAM. Standalone
connections still need all three resources.
This also applies when a multi-profile build enables NSS WLAN integration
but the installed image contains no ath11k modules. Disabling APs alone
does not change the selected WLAN buses; reboot after changing the image.

## Connection tables

NSS12.5 and NSS11.4 select the following budgets once before core startup.
Physical RAM comes from `get_num_physpages()`, the total used by the kernel's
boot `Memory: ... / ... available` message. Reserved memory does not turn a
1 GiB board into the smaller profile, and no boot-log parsing is required.

| Resource | Below 1 GiB | At least 1 GiB |
| --- | ---: | ---: |
| Connections per IPv4 / IPv6 family | 1024 | 4096 |
| Combined connection capacity | 2048 | 8192 |
| Packet descriptor memory | 8 MiB | 32 MiB |
| Dual-radio WLAN payload floor / ceiling | 12288 / 18432 | 24576 / 32768 |
| Non-WLAN payload floor / ceiling | 4096 / 8192 | 8192 / 16384 |
| WLAN / non-WLAN refill threshold | 2048 / 1024 | 4352 / 4096 |
| WLAN payload share / radio buffer budget | 4096 / 4096 | 8192 / 8192 |
| Transmit descriptors per radio and descriptor kind | 4096 | 8192 |

NSS boots before ath11k registers its receive descriptors. The initial
loan table reserves 4096 RXDMA entries per enabled radio, counting two
per integrated target and one per PCI target. The WLAN ceiling leaves
at least 10240 buffers beyond those rings and the idle floor leaves
at least 4096. On a three-radio system below 1 GiB this gives an idle
floor of 16384 and a ceiling of 22528.

The small profile targets low everyday load and moderate bursts. Its WLAN
pool retains room for two radios and full native connection tables at the
ceiling, then releases up to 24 MiB after idle demand permits the lower watermark.
The large profile targets moderate everyday load and high-load bursts. Its
WLAN floor covers three radios and everyday connection demand; its ceiling
leaves refill reserve at the full 8192-connection capacity. An idle reduction
releases up to 32 MiB after demand permits the lower watermark. Descriptor
and transmit budgets remain fixed so the idle reduction cannot shrink them.
Unused connection capacity in one family is not available to the other. Small
boards retain the firmware's native tables; larger boards negotiate
host-backed tables before enabling flow steering. Capacity stays fixed
until the module restarts and requires no configuration.

The descriptor pool (`pbuf_bytes`, zero selects the automatic default) is
allocated separately from payload slabs and connection tables. The three
budgets are selected together, with matching WLAN buffer and descriptor
counts; buffer sizes, DMA ownership and descriptor strides are unchanged.
These descriptor pages remain lent until the core stops; changing payload
watermarks does not release them.

After WLAN recovery, a mesh path update that reports a missing firmware
entry recreates that entry before retrying the update. Other firmware errors
are returned without retrying.

Encrypted 802.11s recovery also renews the Mesh session on the recovered PHY.
The recovery helper rejoins the supplicant's current network ID, retaining
its live settings while recreating SAE keys and Mesh forwarding paths. It
does not reload a saved wireless configuration. A short Mesh reconnection is
expected after firmware recovery, as with renewed AP client sessions.

The connection tables and packet payload pool are separate resources.
The payload pool starts at the profile's ceiling. Fresh firmware statistics
track buffers held by WLAN and active
connections. When demand leaves enough refill reserve for 60 seconds, the
driver lowers retention to the profile's floor. Returned
buffers are freed through the existing SKB path. The driver raises the
watermark when use approaches the reserve or allocation failures are reported.
Larger WLAN configurations may keep the maximum because they need more buffers.

The host stops replenishing before lowering a watermark and permits growth
after the firmware acknowledges it. A failed adjustment disables adaptation
and restores an acknowledged maximum. If that cannot be confirmed, the
existing coordinated core recovery resets the firmware before releasing
its buffers. Passive `rx` diagnostics show the target, idle floor, ceiling,
use, growth/shrink counts and adjustment errors. Connection capacity remains
2048 or 8192 throughout; payload watermarks do not resize connection tables.
Watermark changes run in process context and wait for firmware replies there;
packet reception does not wait synchronously for an adjustment. Growth still
requires refill headroom and can be delayed by control work or allocation
pressure, so a smaller floor is not a guarantee of zero burst loss or latency.

The firmware supplies the required connection-entry and match-entry table
sizes. The driver allocates DMA memory and updates admission limits only
after both families acknowledge the configuration. The firmware profile
and available memory constrain which requests can succeed. No PPE SRAM
tables are enlarged.

The status overview reads the running driver's confirmed combined capacity,
so its NSS count shows the selected limit after initialization succeeds.

While WLAN targets are configured, a manual `boot=0` request returns
`-EBUSY`: stopping NSS alone would leave automatic WLAN recovery without
its offload core. Use a full WLAN/NSS module teardown or reboot to change
the offload setting or firmware line. Coordinated fault recovery and driver
removal keep their existing paths.

A failed or timed-out table handover stops the core before its DMA memory
is freed.

Read `flow_stats` for the installed IPv4, IPv6 and total counts followed by
the configured combined capacity. While online the limit is 2048 or 8192,
with 1024 or 4096 per family. A rule awaiting confirmed withdrawal still
consumes a slot. Passive `flows` diagnostics also
show per-family limits, resource retries and firmware buffer availability.
Statistics scan budgets grow with the configured table size so active
connections are refreshed before the kernel flow timeout. Concurrent
per-flow statistics work reads the RCU cache while one caller polls NSS.
At capacity, new connections continue in software and may retry hardware
offload after entries are released. Firmware buffer-allocation refusals
use bounded backoff independently of table admission.

Non-WLAN functions include supported IPv4/IPv6 TCP/UDP routing and IPv4 NAT
through USB Ethernet/raw-IP redirect devices, plus the routed-multicast
back end and its VLAN/PPPoE handling. Ordinary wired unicast remains on PPE.
This driver provides no general crypto, IPsec or arbitrary tunnel offload
API. Firmware capabilities alone do not make an unimplemented protocol
available. Unsupported flows remain in software.

An authorization transport or firmware error stops the NSS processor before
returning the error. Shared DMA is retained until WLAN reset has stopped the
radios. A reboot is required to re-enable offload after this failure.

Normal builds omit action-on-read debugfs probes and experimental ath11k
ring ownership parameters. `CONFIG_NSS_WIFI_DEBUG=y` explicitly enables
them; passive counters and error diagnostics remain available by default.
`log_poll_us` accepts 100 through 1000000 microseconds; its default remains
200 until fault-log retention and CPU measurements justify a change.
