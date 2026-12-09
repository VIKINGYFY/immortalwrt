#!/usr/bin/env ucode
'use strict';
import { glob, basename, dirname, readlink, readfile, realpath, writefile, error, open } from "fs";

let napi_weight = 1.0;
let cpu_thread_weight = 0.75;
let rx_weight = 0.75;
let eth_bias = 2.0;
let debug = 0, do_nothing = 0;
let disable;
let cpus;
let all_cpus;
let local_flows = 0;

while (length(ARGV) > 0) {
	let arg = shift(ARGV);
	switch (arg) {
	case "-d":
		debug++;
		break;
	case "-n":
		do_nothing++;
		break;
	case '0':
		disable = true;
		break;
	case '2':
		all_cpus = true;
		break;
	case '-l':
		local_flows = +shift(ARGV);
		break;
	}
}

function task_name(pid)
{
	let stat = open(`/proc/${pid}/status`, "r");
	if (!stat)
		return;
	let line = stat.read("line");
	stat.close();
	return trim(split(line, "\t", 2)[1]);
}

function set_task_cpu(pid, cpu) {
	if (pid == null)
		return;
	if (disable)
		cpu = join(",", map(cpus, (cpu) => cpu.id));
	let name = task_name(pid);
	if (!name)
		return;
	if (debug || do_nothing)
		warn(`taskset -p -c ${cpu} ${name}\n`);
	if (!do_nothing)
		system(`taskset -p -c ${cpu} ${pid}`);
}

function cpu_mask(cpu)
{
	let ids = type(cpu) == "array" ? cpu :
	          cpu < 0 ? map(cpus, (c) => c.id) : [ int(cpu) ];
	let words = [];
	for (let id in ids) {
		let word = int(id / 32);
		words[word] = (words[word] ?? 0) | (1 << (id % 32));
	}
	if (!length(words))
		return "0";
	return join(",", reverse(map(words, (word) => sprintf("%08x", word ?? 0))));
}

function set_netdev_cpu(dev, cpu, rx_queue) {
	rx_queue ??= "rx-*";
	let queues = glob(`/sys/class/net/${dev}/queues/${rx_queue}/rps_cpus`);
	let val = cpu_mask(cpu);
	if (disable || cpu == null)
		val = 0;
	for (let queue in queues) {
		if (debug || do_nothing)
			warn(`echo ${val} > ${queue}\n`);
		if (!do_nothing)
			writefile(queue, `${val}`);
	}
	queues = glob(`/sys/class/net/${dev}/queues/${rx_queue}/rps_flow_cnt`);
	let flows = disable ? 0 : local_flows;
	for (let queue in queues) {
		if (debug || do_nothing)
			warn(`echo ${flows} > ${queue}\n`);
		if (!do_nothing)
			writefile(queue, `${flows}`);
	}
}

function task_device_match(name, device)
{
	let napi_match = match(name, /napi\/([^-]*)-\d+/);
	if (napi_match &&
	    (index(device.phy, napi_match[1]) >= 0 ||
	     index(device.netdev, napi_match[1]) >= 0))
		return true;

	if (device.driver == "mtk_soc_eth" && match(name, /napi\/mtk_eth-/))
		return true;

	return false;
}

cpus = map(glob("/sys/bus/cpu/devices/cpu[0-9]*"), (path) => {
	return {
		id: int(match(path, /.*cpu(\d+)/)[1]),
		core: int(trim(readfile(`${path}/topology/core_id`))),
		online: trim(readfile(`${path}/online`)) != "0",
		load: 0.0,
	};
});

cpus = slice(sort(filter(cpus, (cpu) => cpu.online), (a, b) => a.id - b.id), 0, 64);
if (length(cpus) < 2)
	exit(0);

function cpu_add_weight(cpu_id, weight)
{
	let cpu = filter(cpus, (c) => c.id == cpu_id)[0];
	if (!cpu)
		return;
	cpu.load += weight;
	for (let sibling in cpus) {
		if (sibling == cpu || sibling.core != cpu.core)
			continue;
		sibling.load += weight * cpu_thread_weight;
	}
}

function get_next_cpu(weight, prev_cpu)
{
	if (disable)
		return cpus[0].id;

	let sort_cpus = sort(slice(cpus), (a, b) => a.load - b.load);
	let idx = 0;

	if (prev_cpu != null && sort_cpus[idx].id == prev_cpu)
		idx++;

	let cpu = sort_cpus[idx].id;
	cpu_add_weight(cpu, weight);
	return cpu;
}

let phys_devs = {};
let netdev_phys = {};
let netdevs = map(glob("/sys/class/net/*"), (dev) => basename(dev));

for (let dev in netdevs) {
	let pdev_path = realpath(`/sys/class/net/${dev}/device`);
	if (!pdev_path)
		continue;

	if (length(glob(`/sys/class/net/${dev}/lower_*`)) > 0)
		continue;

	let pdev = phys_devs[pdev_path];
	if (!pdev) {
		pdev = phys_devs[pdev_path] = {
			path: pdev_path,
			driver: basename(readlink(`${pdev_path}/driver`)),
			netdev: [],
			phy: [],
			tasks: [],
			rx_tasks: [],
			rx_queues: map(glob(`/sys/class/net/${dev}/queues/rx-*/rps_cpus`),
			               (v) => basename(dirname(v))),
		};
	}

	let phyidx = trim(readfile(`/sys/class/net/${dev}/phy80211/index`));
	if (phyidx != null) {
		let phy = `phy${phyidx}`;
		if (index(pdev.phy, phy) < 0)
			push(pdev.phy, phy);

		// mac80211 gives the netdev one receive queue even when the
		// driver spreads its receive rings over the CPUs by RSS
		let wiphy = trim(readfile(`/sys/class/net/${dev}/phy80211/name`));
		let hwflags = readfile(`/sys/kernel/debug/ieee80211/${wiphy}/hwflags`);
		if (hwflags && index(hwflags, "USES_RSS") >= 0)
			pdev.rss = true;
	}

	push(pdev.netdev, dev);
	netdev_phys[dev] = pdev;
}

for (let path in glob("/proc/*/exe")) {
	readlink(path);
	if (error() != "No such file or directory")
		continue;

	let pid = basename(dirname(path));
	let name = task_name(pid);
	for (let devname in phys_devs) {
		let dev = phys_devs[devname];
		if (!task_device_match(name, dev))
			continue;

		push(dev.tasks, pid);

		let napi_match = match(name, /napi\/([^-]*)-(\d+)/);
		if (napi_match && napi_match[2] > 0)
			push(dev.rx_tasks, pid);
		break;
	}
}

function assign_dev_queues_cpu(dev) {
	let num = length(dev.rx_queues);
	if (num < length(dev.rx_tasks))
		num = length(dev.rx_tasks);

	for (let i = 0; i < num; i++) {
		let cpu;

		let task = dev.rx_tasks[i];
		if (num >= length(cpus))
			cpu = cpus[i % length(cpus)].id;
		else if (task)
			cpu = get_next_cpu(napi_weight);
		else
			cpu = -1;
		set_task_cpu(task, cpu);

		let rxq = dev.rx_queues[i];
		if (!rxq)
			continue;

		if (all_cpus)
			cpu = -1;
		else if (num >= length(cpus))
			cpu = cpus[(i + 1) % length(cpus)].id;
		else
			cpu = get_next_cpu(napi_weight, cpu);
		for (let netdev in dev.netdev)
			set_netdev_cpu(netdev, cpu, rxq);
	}
}

function be32(data, off)
{
	return (ord(data, off) << 24) | (ord(data, off + 1) << 16) |
	       (ord(data, off + 2) << 8) | ord(data, off + 3);
}

// Interrupt numbers by GIC hwirq, and the phandles of the GIC nodes
// taking three cell interrupt specifiers
let dt = "/sys/firmware/devicetree/base";
let gic_irqs = {}, gic_phandles = [];
let interrupt_cpus;

for (let line in split(readfile("/proc/interrupts") ?? "", "\n")) {
	// irq: <count per CPU> <chip> <hwirq> ...
	let f = split(trim(line), /\s+/);
	if (match(f[0], /^CPU\d+$/)) {
		interrupt_cpus = length(f);
		continue;
	}
	if (interrupt_cpus && match(f[interrupt_cpus + 1], /^GIC/))
		gic_irqs[f[interrupt_cpus + 2]] = rtrim(f[0], ":");
}

for (let path in glob(`${dt}/*/phandle`, `${dt}/*/*/phandle`)) {
	let node = dirname(path);
	let cells = readfile(`${node}/#interrupt-cells`);
	if (readfile(`${node}/interrupt-controller`) == null ||
	    index(readfile(`${node}/compatible`) ?? "", "gic") < 0 ||
	    !cells || be32(cells, 0) != 3)
		continue;
	push(gic_phandles, be32(readfile(path), 0));
}

// Interrupts of a PCI device, or of a device tree node wired to a GIC
function dev_irqs(path)
{
	let irqs = map(glob(`${path}/msi_irqs/*`), (v) => basename(v));
	if (length(irqs) > 0)
		return irqs;

	let node = realpath(`${path}/of_node`);
	let spec = node ? readfile(`${node}/interrupts`) : null;
	// PPE keeps its receive and completion interrupts on the DMA child.
	if (node && !spec) {
		node = `${node}/ethernet-dma`;
		spec = readfile(`${node}/interrupts`);
	}
	if (!spec || length(spec) % 12)
		return [];

	let parent;
	for (let dir = node; index(dir, dt) == 0 && parent == null;
	     dir = dirname(dir)) {
		let ph = readfile(`${dir}/interrupt-parent`);
		if (ph)
			parent = be32(ph, 0);
	}
	if (index(gic_phandles, parent) < 0)
		return [];

	for (let off = 0; off < length(spec); off += 12) {
		// SPIs start at hwirq 32, PPIs at 16
		let type = be32(spec, off);
		if (type > 1)
			continue;
		let irq = gic_irqs[`${be32(spec, off + 4) + (type ? 16 : 32)}`];
		if (irq)
			push(irqs, irq);
	}
	return irqs;
}

// CPUs the receive interrupts of a device are pinned to; transmit
// completions do not say where received packets are handled
function dev_irq_cpus(path)
{
	let pinned = {}, data_pinned = {};
	let has_data_irqs = false;
	for (let irq in dev_irqs(path)) {
		let name = readfile(`/sys/kernel/irq/${irq}/actions`) ?? "";
		if (match(name, /tx/i) && !match(name, /rx/i))
			continue;

		// Prefer data path vectors over control or error interrupts.
		let data_irq = match(name, /rxdesc|reo2host-destination-ring|DP_EXT_IRQ/i);
		has_data_irqs ||= !!data_irq;
		let cpu = trim(readfile(`/proc/irq/${irq}/effective_affinity_list`));
		if (match(cpu, /^\d+$/)) {
			pinned[cpu] = true;
			if (data_irq)
				data_pinned[cpu] = true;
		}
	}
	if (has_data_irqs)
		pinned = data_pinned;
	return map(filter(cpus, (cpu) => pinned[`${cpu.id}`]), (cpu) => cpu.id);
}

function assign_dev_cpu(dev) {
	if (length(dev.rx_queues) > 1 &&
		length(dev.rx_tasks) > 1)
		return assign_dev_queues_cpu(dev);

	let irq_cpus = dev_irq_cpus(dev.path);

	// Hardware RSS with a softirq NAPI per queue or ring already spreads
	// the load over every CPU when the interrupts are spread too, and
	// steering it to one CPU would funnel it back
	let hw_spread = !length(dev.tasks) &&
		(dev.rss || length(dev.rx_queues) >= length(cpus)) &&
		length(irq_cpus) == length(cpus);

	// A softirq NAPI runs where its interrupts are taken; spread the
	// stack work over the other CPUs instead of piling it on top
	let rps_cpus;
	if (!all_cpus && !length(dev.tasks) && length(irq_cpus) > 0 &&
	    length(irq_cpus) < length(cpus)) {
		rps_cpus = map(filter(cpus, (cpu) => index(irq_cpus, cpu.id) < 0),
			       (cpu) => cpu.id);
		for (let cpu in irq_cpus)
			cpu_add_weight(cpu, napi_weight / length(irq_cpus));
		for (let cpu in rps_cpus)
			cpu_add_weight(cpu, rx_weight / length(rps_cpus));
	}

	if (length(dev.tasks) > 0) {
		dev.napi_cpus = [];
		for (let task in dev.tasks) {
			let cpu = get_next_cpu(napi_weight);
			set_task_cpu(task, cpu);
			if (index(dev.napi_cpus, cpu) < 0)
				push(dev.napi_cpus, cpu);
		}

		// Several independent NAPI threads can share a single netdev.
		// Avoid funneling their receive work back onto one of those CPUs.
		if (!all_cpus && length(dev.tasks) > 1) {
			rps_cpus = map(filter(cpus, (cpu) =>
				index(dev.napi_cpus, cpu.id) < 0), (cpu) => cpu.id);
			if (!length(rps_cpus))
				rps_cpus = map(cpus, (cpu) => cpu.id);
			for (let cpu in rps_cpus)
				cpu_add_weight(cpu, rx_weight / length(rps_cpus));
		}
	}

	if (length(dev.netdev) > 0) {
		let cpu;
		if (all_cpus)
			cpu = -1;
		else if (rps_cpus != null)
			cpu = rps_cpus;
		else if (hw_spread && dev.rss)
			// Wireless RSS assigns whole flows to a ring. Let the
			// network stack spread over all CPUs even if the driver
			// receives every flow of one station on a single ring.
			cpu = -1;
		else if (!hw_spread)
			cpu = get_next_cpu(rx_weight, dev.napi_cpus?.[0]);
		for (let netdev in dev.netdev)
			set_netdev_cpu(netdev, cpu);
	}
}

// Assign ethernet devices first
for (let devname in phys_devs) {
	let dev = phys_devs[devname];
	if (!length(dev.phy))
		assign_dev_cpu(dev);
}

// Add bias to avoid assigning other tasks to CPUs with ethernet NAPI
for (let devname in phys_devs) {
	let dev = phys_devs[devname];
	for (let cpu in dev.napi_cpus ?? [])
		cpu_add_weight(cpu, eth_bias);
}

// Assign WLAN devices
for (let devname in phys_devs) {
	let dev = phys_devs[devname];
	if (length(dev.phy) > 0)
		assign_dev_cpu(dev);
}

if (debug > 1)
	warn(sprintf("devices: %.J\ncpus: %.J\n", phys_devs, cpus));
