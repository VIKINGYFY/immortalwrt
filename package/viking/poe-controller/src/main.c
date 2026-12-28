/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include "backend.h"
#include "log_sink.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <uci.h>
#include <unistd.h>

#define LOCK_FILE "/var/lock/poe-controller.lock"
#define OWNER_FILE "/var/lock/poe-controller.owner"
#define INIT_ERROR_FILE "/var/run/poe-controller-init-error"
#define I2C_ADAPTERS "/sys/bus/i2c/devices"

static volatile sig_atomic_t stopping, reloading;
static bool debug_logging;

struct transport {
	int fd;
	unsigned int address;
	bool cleaning;
	char device[32];
};

static void delay_ms(void *ctx, unsigned int ms)
{
	struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
	struct transport *bus = ctx;

	while (nanosleep(&t, &t) && errno == EINTR)
		if (stopping && !bus->cleaning)
			break;
}

static int transfer(struct transport *bus, struct i2c_msg *msgs, int count,
		    bool retry)
{
	struct i2c_rdwr_ioctl_data request = { .msgs = msgs, .nmsgs = count };
	unsigned int attempt;
	int ret, error;

	for (attempt = 0; attempt < (retry ? 3U : 1U); attempt++) {
		if (stopping && !bus->cleaning)
			return -ECANCELED;
		ret = ioctl(bus->fd, I2C_RDWR, &request);
		if (ret == count)
			return 0;
		error = ret < 0 ? errno : EIO;
		if (error != EINTR && error != EAGAIN && error != EIO &&
		    error != EREMOTEIO && error != ETIMEDOUT)
			return -error;
		if (retry && attempt < 2)
			delay_ms(bus, 20);
	}
	return -error;
}

static int read_byte(struct transport *bus, uint8_t reg, uint8_t *value, bool retry)
{
	uint8_t result = 0;
	struct i2c_msg msgs[2] = {
		{ .addr = bus->address, .len = 1, .buf = &reg },
		{ .addr = bus->address, .flags = I2C_M_RD, .len = 1, .buf = &result },
	};
	int ret = transfer(bus, msgs, 2, retry);

	if (!ret)
		*value = result;
	return ret;
}

static int read_reg(void *ctx, uint8_t reg, uint8_t *value)
{
	/* Clear-on-read event aliases must not be retried. */
	bool clear_on_read = reg >= 0x03 && reg <= 0x13 && (reg & 1);

	return read_byte(ctx, reg, value, !clear_on_read);
}

static int read_once(void *ctx, uint8_t reg, uint8_t *value)
{
	return read_byte(ctx, reg, value, false);
}

static int write_reg(void *ctx, uint8_t reg, uint8_t value)
{
	struct transport *bus = ctx;
	uint8_t data[2] = { reg, value };
	struct i2c_msg msg = { .addr = bus->address, .len = 2, .buf = data };

	/* A failed command may already have reached the chip. Never replay it. */
	return transfer(bus, &msg, 1, false);
}

static int open_bus(const struct poe_board *board, struct poe_io *io)
{
	struct transport *bus = io->ctx;
	glob_t paths = { 0 };
	char resolved[PATH_MAX], node[PATH_MAX];
	size_t i;
	unsigned long funcs;
	unsigned int controller;
	int fd = -ENODEV, candidate, ret, number, used;

	io->stage = "i2c-node";
	if (!realpath(board->i2c_node, node))
		return -errno;
	io->stage = "i2c-enumerate";
	ret = glob(I2C_ADAPTERS "/i2c-*/of_node", 0, NULL, &paths);
	if (ret) {
		globfree(&paths);
		return ret == GLOB_NOSPACE ? -ENOMEM : ret == GLOB_NOMATCH ? -ENODEV : -EIO;
	}
	io->stage = "i2c-match";
	for (i = 0; i < paths.gl_pathc; i++) {
		if (!realpath(paths.gl_pathv[i], resolved) || strcmp(resolved, node))
			continue;
		used = 0;
		if (sscanf(paths.gl_pathv[i], I2C_ADAPTERS "/i2c-%d/of_node%n",
			   &number, &used) != 1 || !used || paths.gl_pathv[i][used] || number < 0)
			continue;
		snprintf(bus->device, sizeof(bus->device), "/dev/i2c-%d", number);
		io->stage = "i2c-open";
		candidate = open(bus->device, O_RDWR | O_CLOEXEC);
		if (candidate < 0) {
			fd = -errno;
			break;
		}
		io->stage = "i2c-capabilities";
		if (ioctl(candidate, I2C_FUNCS, &funcs) < 0) {
			fd = -errno;
			close(candidate);
			break;
		}
		if (!(funcs & I2C_FUNC_I2C)) {
			fd = -EOPNOTSUPP;
			close(candidate);
			break;
		}
		/* Respect a future kernel driver's ownership; never I2C_SLAVE_FORCE. */
		io->stage = "i2c-address";
		for (controller = 0; controller < board->controller_count; controller++) {
			io->address = board->addresses[controller];
			if (ioctl(candidate, I2C_SLAVE, io->address) < 0) {
				fd = -errno;
				break;
			}
		}
		if (controller != board->controller_count) {
			close(candidate);
			break;
		}
		fd = candidate;
		break;
	}
	globfree(&paths);
	return fd;
}

static int load_policy(const struct poe_board *board, struct poe_policy *policy)
{
	struct uci_context *ctx = uci_alloc_context();
	struct uci_package *package = NULL;
	struct uci_section *section;
	struct uci_element *element;
	int ret = -EINVAL;

	if (!ctx)
		return -ENOMEM;
	if (uci_load(ctx, "poe-controller", &package))
		goto out;
	section = uci_lookup_section(ctx, package, "main");
	if (!section || strcmp(section->type, "poe"))
		goto out;
	*policy = (struct poe_policy) {
		.mask = poe_board_mask(board),
		.enabled = true,
		.class4plus = true,
	};
	uci_foreach_element(&section->options, element) {
		const struct uci_option *option = uci_to_option(element);
		const char *key = element->name;
		unsigned int port;
		bool enabled;

		if (option->type != UCI_TYPE_STRING ||
		    (strcmp(option->v.string, "0") && strcmp(option->v.string, "1")))
			goto out;
		enabled = option->v.string[0] == '1';
		if (!strcmp(key, "enabled"))
			policy->enabled = enabled;
		else if (!strcmp(key, "debug"))
			policy->debug = enabled;
		else if (!strcmp(key, "class4plus"))
			policy->class4plus = enabled;
		else {
			if (strncmp(key, "port_lan", 8) || key[8] < '0' || key[8] > '9' || key[9])
				goto out;
			port = key[8] - '0' - board->first_port;
			if (port >= board->ports)
				goto out;
			if (!enabled)
				policy->mask &= ~(1U << (board->port_map[port] - 1));
		}
	}
	if (!policy->enabled)
		policy->mask = 0;
	ret = 0;
out:
	uci_free_context(ctx);
	return ret;
}

static int lock_wait(int fd, int operation)
{
	while (flock(fd, operation))
		if (errno != EINTR)
			return -errno;
	return 0;
}

static int lock_file(const char *path, int operation)
{
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	int error;

	if (fd < 0)
		return -errno;
	error = lock_wait(fd, operation);
	if (!error)
		return fd;
	close(fd);
	return error;
}

static void signal_handler(int signal)
{
	if (signal == SIGHUP)
		reloading = 1;
	else
		stopping = 1;
}

static const char *failure_stage(const struct poe_io *io)
{
	static const struct { const char *stage, *text; } stages[] = {
		{ "firmware-load", "controller firmware load" },
		{ "firmware-upload", "controller firmware upload" },
		{ "controller-configuration", "controller configuration" },
		{ "i2c-node", "controller device-tree lookup" },
		{ "i2c-enumerate", "I2C adapter discovery" },
		{ "i2c-match", "I2C controller matching" },
		{ "i2c-open", "I2C device open" },
		{ "i2c-capabilities", "I2C capability check" },
		{ "i2c-address", "I2C controller access" },
		{ "controller-probe", "controller probe" },
		{ "gpio-request", "reset GPIO request" },
		{ "hardware-reset", "controller reset" },
		{ "factory-setup", "controller configuration" },
		{ "budget", "power budget configuration" },
		{ "protection", "protection configuration" },
		{ "clear-interrupts", "event initialization" },
		{ "supply-check", "input voltage check" },
		{ "shutdown-modes", "output shutdown" },
		{ "shutdown-confirm", "output shutdown confirmation" },
		{ "detection-prepare", "PD detection preparation" },
		{ "automatic-mode", "automatic detection activation" },
		{ "configuration-monitor", "configuration verification" },
		{ "events", "event collection (an uncertain transfer may lose an event)" },
		{ "status", "status read" },
		{ "lock", "controller lock" },
		{ "reload-lock", "configuration lock" },
		{ "status-lock", "status lock" },
		{ "shutdown-lock", "shutdown lock" },
	};
	size_t i;

	if (io->operation && !strcmp(io->operation, "verify") && io->failed_reg >= 0) {
		if (io->failed_reg == 0x1f || io->failed_reg == 0x20)
			return "port mode verification";
		if (io->failed_reg == 0x21)
			return "DC disconnect protection verification";
		if (io->failed_reg == 0x22 || io->failed_reg == 0x23)
			return "automatic detection/classification verification";
		if (io->failed_reg == 0x2d)
			return "Class4+ setting verification";
		if (io->failed_reg == 0x77 || io->failed_reg == 0x78)
			return "power budget verification";
	}
	for (i = 0; i < sizeof(stages) / sizeof(stages[0]); i++)
		if (!strcmp(io->stage, stages[i].stage))
			return stages[i].text;
	return "operation";
}

static bool controller_unresponsive(const struct poe_io *io, int ret)
{
	return io->failed_reg >= 0 && (ret == -ENXIO || ret == -EREMOTEIO);
}

static const char *failure_reason(const struct poe_io *io, int ret)
{
	if (io->operation && !strcmp(io->operation, "verify"))
		return "hardware setting differs from the requested value";
	if (controller_unresponsive(io, ret))
		return "controller did not respond on I2C";
	return strerror(-ret);
}

static bool same_failure(const struct poe_io *a, int ar,
			 const struct poe_io *b, int br)
{
	return ar == br && !strcmp(a->stage, b->stage) &&
	       a->failed_reg == b->failed_reg &&
	       ((!a->operation && !b->operation) ||
		(a->operation && b->operation && !strcmp(a->operation, b->operation))) &&
	       (!a->operation || strcmp(a->operation, "verify") ||
		(a->expected == b->expected && a->actual == b->actual));
}

static void error_details(const struct poe_io *io, const struct poe_board *board, int ret)
{
	const struct transport *bus = io->ctx;

	if (!debug_logging)
		return;
	if (!strncmp(io->stage, "i2c-", 4))
		poe_log_message(LOG_DEBUG, "stage=%s failed: board=%s address=0x%02x node=%s "
		       "adapters=%s device=%s errno=%d (%s)", io->stage, board->compatible,
		       io->address, board->i2c_node, I2C_ADAPTERS,
		       *bus->device ? bus->device : "unmatched", -ret, strerror(-ret));
	else if (io->failed_reg < 0)
		poe_log_message(LOG_DEBUG, "stage=%s failed: errno=%d (%s)",
		       io->stage, -ret, strerror(-ret));
	else if (io->operation && !strcmp(io->operation, "verify"))
		poe_log_message(LOG_DEBUG, "stage=%s failed: operation=verify register=0x%02x "
		       "expected=0x%02x actual=0x%02x errno=%d (%s)", io->stage,
		       io->failed_reg, io->expected, io->actual, -ret, strerror(-ret));
	else
		poe_log_message(LOG_DEBUG, "stage=%s failed: operation=%s last-register=0x%02x errno=%d (%s)",
		       io->stage, io->operation, io->failed_reg, -ret, strerror(-ret));
}

static void error_log(const struct poe_io *io, const struct poe_board *board, int ret)
{
	poe_log_message(LOG_ERR, "PoE %s failed: %s", failure_stage(io), failure_reason(io, ret));
	error_details(io, board, ret);
}

static void exit_log(const struct poe_io *io, const struct poe_board *board,
		     const char *phase, int ret, bool reported,
		     const struct poe_io *cleanup_io, int cleanup)
{
	char result[256];
	bool repeated = ret && cleanup && same_failure(io, ret, cleanup_io, cleanup);

	if (!cleanup_io)
		snprintf(result, sizeof(result), "not attempted");
	else if (!cleanup)
		snprintf(result, sizeof(result), "all outputs confirmed off");
	else if (repeated)
		snprintf(result, sizeof(result), "same failure; output state unconfirmed");
	else
		snprintf(result, sizeof(result), "%s failed: %s; output state unconfirmed",
			 failure_stage(cleanup_io), failure_reason(cleanup_io, cleanup));
	if (ret && !reported) {
		/* Preserve the first failure and combine cleanup without logging the
		 * same bus failure twice. The cleanup attempt itself is not skipped.
		 */
		poe_log_message(LOG_ERR, "PoE %s failed: stage=%s; reason=%s; cleanup=%s",
		       phase, failure_stage(io), failure_reason(io, ret), result);
		error_details(io, board, ret);
	} else if (cleanup) {
		poe_log_message(LOG_ERR, "PoE shutdown incomplete: %s", result);
	}
	if (cleanup && !repeated)
		error_details(cleanup_io, board, cleanup);
	if (cleanup_io && !cleanup && (!ret || reported))
		poe_log_message(LOG_INFO, "PoE disabled: all outputs confirmed off");
}

static const char *const mode_names[] = { "shutdown", "manual", "semi", "auto" };

static int ethernet_carrier(unsigned int port)
{
	char path[64], value;
	int fd;

	snprintf(path, sizeof(path), "/sys/class/net/lan%u/carrier", port);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (read(fd, &value, 1) != 1) {
		close(fd);
		return -1;
	}
	close(fd);
	return value == '1';
}

static const char *json_bool(bool value)
{
	return value ? "true" : "false";
}

/* The controller lock also protects the boot-local initialization result. */
static const char *read_init_error(void)
{
	char code;
	int fd = open(INIT_ERROR_FILE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	ssize_t size;

	if (fd < 0)
		return NULL;
	size = read(fd, &code, 1);
	close(fd);
	if (size != 1)
		return NULL;
	if (code == 'N')
		return "chip-no-response";
	if (code == 'M')
		return "firmware-missing";
	return code == 'F' ? "initialization-failed" : NULL;
}

static void store_init_error(const struct poe_io *io, int ret)
{
	const char code = !strcmp(io->stage, "firmware-load") && ret == -ENOENT ?
			  'M' : controller_unresponsive(io, ret) ? 'N' : 'F';
	int fd = open(INIT_ERROR_FILE, O_WRONLY | O_CREAT | O_TRUNC |
		      O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);

	if (fd < 0)
		return;
	if (write(fd, &code, 1) != 1)
		unlink(INIT_ERROR_FILE);
	close(fd);
}

static void print_power_json(const struct poe_power_reading *power)
{
	if (power->valid)
		printf(",\"current_ua\":%u,\"power_mw\":%u", power->current_ua, power->power_mw);
	else
		printf(",\"current_ua\":null,\"power_mw\":null");
}

static void print_status_json(const struct poe_board *board, const struct poe_policy *policy,
			      const struct poe_status *status, const struct poe_power_sample *power,
			      const char *error, bool init_failed)
{
	unsigned int port, index, bit;
	int carrier;

	printf("{\"controller\":\"%s\",\"enabled\":%s,\"budget_mw\":%u,\"max_budget_mw\":%u,\"input_mv\":",
	       board->chip, policy ? json_bool(policy->enabled) : "null",
	       board->budget_mw, board->budget_mw);
	if (status && status->input_mv)
		printf("%u", status->input_mv);
	else if (!status)
		printf("null,\"status_error\":\"%s\"", error);
	else
		printf("null");
	printf(",\"init_failed\":%s", json_bool(init_failed));
	print_power_json(&power->total);
	printf(",\"ports\":[");
	for (port = 0; port < board->ports; port++) {
		index = board->port_map[port] - 1;
		bit = 1U << index;
		carrier = ethernet_carrier(port + board->first_port);
		if (port)
			putchar(',');
		printf("{\"port\":%u,\"connected\":%s,\"output_enabled\":%s,",
		       port + board->first_port, carrier < 0 ? "null" : json_bool(carrier),
		       policy ? json_bool(policy->mask & bit) : "null");
		if (status) {
			struct poe_pd_status pd = board->backend->pd_status(board, status, port);

			printf("\"powered\":%s,\"power_good\":%s,\"mode\":\"%s\",\"protocol\":",
			       json_bool(status->powered & bit), json_bool(status->good & bit),
			       mode_names[poe_port_mode(status, index)]);
			if (pd.protocol)
				printf("\"%s\"", pd.protocol);
			else
				printf("null");
			printf(",\"pd_class\":");
			if (pd.class_name)
				printf("\"%s\"", pd.class_name);
			else
				printf("null");
		} else {
			printf("\"powered\":null,\"power_good\":null,\"mode\":null,"
			       "\"protocol\":null,\"pd_class\":null");
		}
		print_power_json(&power->ports[port]);
		putchar('}');
	}
	printf("]}\n");
}

static int reload_policy(struct poe_io *io, const struct poe_board *board,
			 struct poe_policy *policy, struct poe_log *log, int lock)
{
	const struct poe_backend *backend = board->backend;
	struct poe_policy next;
	bool class4plus_changed;
	uint8_t off;
	int ret;

	if (load_policy(board, &next)) {
		poe_log_message(LOG_ERR, "reload rejected: invalid configuration; previous policy retained");
		return 0;
	}

	if (policy->debug != next.debug)
		poe_log_message(LOG_INFO, "PoE debug logging %s", next.debug ? "enabled" : "disabled");
	debug_logging = next.debug;
	poe_log_set_debug(debug_logging);
	class4plus_changed = policy->class4plus != next.class4plus;
	if (!class4plus_changed && policy->mask == next.mask && policy->enabled == next.enabled) {
		*policy = next;
		return 0;
	}

	io->stage = "reload-lock";
	ret = lock_wait(lock, LOCK_EX);
	if (ret)
		return ret;
	poe_log_message(LOG_INFO, policy->enabled && !next.enabled ?
		       "PoE disabling: reason=global-switch-off" : "PoE configuration updating");
	io->stage = "controller-configuration";
	ret = backend->set_policy(io, board, policy, &next);
	if (ret)
		return ret; /* Hold the lock through cleanup after a partial update. */
	flock(lock, LOCK_UN);

	off = class4plus_changed ? poe_board_mask(board) : policy->mask & ~next.mask;
	if (backend->ports_off)
		backend->ports_off(io, board, log, off, !next.enabled ? "global-switch-off" :
				   class4plus_changed ? "configuration-change" : "port-disabled");
	backend->log_policy(board, &next, next.enabled ? "configuration applied" :
			    "disabled; outputs confirmed off");
	*policy = next;
	return 0;
}

enum port_led { LED_UNKNOWN, LED_LINK, LED_POWER, LED_FAILED };

static int led_write(unsigned int port, const char *color, const char *attr,
		     const char *value)
{
	char path[96];
	size_t len = strlen(value);
	ssize_t n;
	int fd, ret;

	snprintf(path, sizeof(path), "/sys/class/leds/lan%u:%s:lan-%u/%s",
		 port, color, port, attr);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = write(fd, value, len);
	ret = n < 0 ? -errno : (size_t)n == len ? 0 : -EIO;
	close(fd);
	return ret;
}

static int select_port_led(const struct poe_board *board, unsigned int port, bool powered)
{
	const char *active = powered ? board->power_led : board->link_led;
	const char *inactive = powered ? board->link_led : board->power_led;
	char device[16];
	const struct {
		const char *color, *attr, *value;
	} settings[] = {
		/* Zero brightness also detaches the old trigger. */
		{ inactive, "brightness", "0" },
		{ active, "trigger", "netdev" },
		{ active, "device_name", device },
		{ active, "link", "1" },
		{ active, "rx", "1" },
		{ active, "tx", "1" },
	};

	snprintf(device, sizeof(device), "lan%u", port);
	for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
		int ret = led_write(port, settings[i].color, settings[i].attr, settings[i].value);

		if (ret)
			return ret;
	}
	return 0;
}

static void update_port_leds(const struct poe_board *board, enum port_led *leds, uint8_t powered)
{
	if (!board->power_led[0])
		return;

	for (unsigned int i = 0; i < board->ports; i++) {
		unsigned int port = board->first_port + i;
		uint8_t bit = 1U << (board->port_map[i] - 1);
		enum port_led next = powered & bit ? LED_POWER : LED_LINK;
		int ret;

		if (leds[i] == next)
			continue;

		ret = select_port_led(board, port, next == LED_POWER);
		if (ret && leds[i] != LED_FAILED)
			poe_log_message(LOG_WARNING, "LAN%u LED update failed: %s", port, strerror(-ret));
		if (!ret && leds[i] == LED_FAILED)
			poe_log_message(LOG_NOTICE, "LAN%u LED control restored", port);
		leds[i] = ret ? LED_FAILED : next;
	}
}

int main(int argc, char **argv)
{
	struct poe_board profile = { 0 };
	const struct poe_board *board = &profile;
	const struct poe_backend *backend;
	struct poe_policy policy;
	struct poe_status status;
	struct poe_power_sample power = { 0 };
	struct poe_log log = { 0 };
	struct transport bus = { .fd = -1 };
	struct poe_io io = { .ctx = &bus, .fd = -1, .reset_fd = -1, .read = read_reg,
		.read_once = read_once, .write = write_reg,
		.delay = delay_ms, .stage = "startup", .failed_reg = -1 };
	struct poe_io last_error = { 0 }, cleanup_io;
	struct sigaction action = { .sa_handler = signal_handler };
	bool run, policy_valid, error_reported = false;
	bool status_debug, status_json, configured = false, init_failed = false;
	const char *status_error = NULL;
	const char *phase = "initialization";
	enum port_led leds[POE_MAX_PORTS] = { LED_UNKNOWN };
	int owner = -1, lock = -1, ret = 0, cleanup = 0, errors = 0, last_ret = 0;

	/* Log maintenance must not probe, reset or change the PoE controller. */
	if (argc == 2 && !strcmp(argv[1], "clear-log")) {
		ret = poe_log_clear();
		if (ret)
			fprintf(stderr, "Unable to clear PoE log: %s\n", strerror(-ret));
		return ret ? 1 : 0;
	}
	status_debug = argc == 3 && !strcmp(argv[1], "status") && !strcmp(argv[2], "--debug");
	status_json = argc == 3 && !strcmp(argv[1], "status") && !strcmp(argv[2], "--json");
	if ((!status_debug && !status_json && argc != 2) ||
	    (strcmp(argv[1], "run") && strcmp(argv[1], "status"))) {
		fprintf(stderr, "Usage: poe-controller run | status [--debug|--json] | clear-log\n");
		return 2;
	}
	run = !strcmp(argv[1], "run");
	if (run)
		openlog("poe-controller", LOG_PID, LOG_DAEMON);
	ret = poe_load_board(&profile);
	if (ret) {
		if (run)
			poe_log_message(LOG_ERR, "PoE board profile unavailable: %s", strerror(-ret));
		else
			fprintf(stderr, "PoE board profile unavailable: %s\n", strerror(-ret));
		return 1;
	}
	backend = board->backend;
	policy_valid = !load_policy(board, &policy);
	if (run && !policy_valid) {
		poe_log_message(LOG_ERR, "configuration invalid; no hardware access");
		return 1;
	}
	debug_logging = policy_valid && policy.debug;
	poe_log_set_debug(debug_logging);
	bus.address = board->addresses[0];
	io.address = board->addresses[0];
	io.device = bus.device;
	if (run) {
		owner = lock_file(OWNER_FILE, LOCK_EX | LOCK_NB);
		if (owner < 0) {
			poe_log_message(LOG_ERR, "another controller owns PoE or owner lock unavailable: %s",
			       strerror(-owner));
			return 1;
		}
		sigemptyset(&action.sa_mask);
		sigaction(SIGTERM, &action, NULL);
		sigaction(SIGINT, &action, NULL);
		sigaction(SIGHUP, &action, NULL);
		poe_log_message(LOG_INFO, "PoE initialization started: controller=%s", board->chip);
	}
	lock = lock_file(LOCK_FILE, run ? LOCK_EX : LOCK_SH);
	if (lock < 0) {
		ret = lock;
		io.stage = "lock";
		goto out;
	}
	if (!run && !status_debug) {
		status_error = read_init_error();
		if (status_error) {
			init_failed = true;
			goto out;
		}
	}
	bus.fd = open_bus(board, &io);
	if (bus.fd < 0) {
		ret = bus.fd;
		goto out;
	}
	io.fd = bus.fd;
	if (!run) {
		const struct poe_policy *requested = policy_valid ? &policy : NULL;

		if (status_debug && backend->debug_status) {
			ret = backend->debug_status(&io, board, requested);
		} else {
			ret = backend->sample(&io, board, &status, &power, false, debug_logging);
			if (!ret && status_debug)
				print_status_json(board, requested, &status, &power, NULL, false);
		}
		goto out;
	}
	ret = backend->prepare(&io, board, &policy);
	if (ret)
		goto out;
	io.shutdown_required = true;
	io.stage = "controller-configuration";
	ret = backend->configure(&io, board, &policy);
	if (ret)
		goto out;
	configured = true;
	unlink(INIT_ERROR_FILE);
	backend->log_policy(board, &policy, policy.mask ? "initialized" :
		       "initialized; outputs confirmed off");
	flock(lock, LOCK_UN);
	while (!stopping) {
		phase = "monitoring";
		io.failed_reg = -1;
		io.operation = NULL;
		error_reported = false;
		if (reloading) {
			reloading = 0;
			phase = "configuration update";
			ret = reload_policy(&io, board, &policy, &log, lock);
			if (ret)
				goto out;
		}
		phase = "monitoring";
		ret = lock_wait(lock, LOCK_EX);
		if (ret) {
			io.stage = "status-lock";
			io.failed_reg = -1;
			goto out;
		}
		ret = backend->sample(&io, board, &status, &power, true, debug_logging);
		flock(lock, LOCK_UN);
		if (stopping && ret == -ECANCELED)
			break;
		if (ret) {
			if (!errors || !same_failure(&last_error, last_ret, &io, ret))
				error_log(&io, board, ret);
			last_error = io;
			last_ret = ret;
			error_reported = true;
			if (++errors >= 3) {
				poe_log_message(LOG_ERR, "PoE monitoring stopped: three consecutive samples failed");
				goto out;
			}
		} else {
			if (errors)
				poe_log_message(LOG_NOTICE, "status communication recovered after %d failed samples", errors);
			errors = 0;

			backend->log_status(board, &log, &status, debug_logging);
			ret = backend->check(&io, board, &policy, &status, &power);
			if (ret)
				goto out;
			update_port_leds(board, leds, status.powered & status.good);
		}
		if (!reloading && !stopping)
			poll(NULL, 0, 2000);
	}
	ret = 0;
out:
	/* A stop interrupt during initialization/reload is not a controller fault. */
	if (stopping && (ret == -ECANCELED || ret == -EINTR))
		ret = 0;
	if (run && lock >= 0 && !configured && ret)
		store_init_error(&io, ret);
	if (run && io.shutdown_required) {
		bus.cleaning = true;
		cleanup_io = io;
		cleanup_io.failed_reg = -1;
		cleanup_io.operation = NULL;
		poe_log_message(LOG_DEBUG, "PoE shutdown started: reason=%s%s",
		       ret ? phase : "service-stopped", ret ? " failed" : "");
		cleanup = lock_wait(lock, LOCK_EX);
		if (cleanup) {
			cleanup_io.stage = "shutdown-lock";
		} else {
			cleanup_io.stage = "shutdown-modes";
			cleanup = backend->stop(&cleanup_io, board);
		}
		update_port_leds(board, leds, 0);
		if (!cleanup && backend->ports_off) {
			backend->ports_off(&io, board, &log, poe_board_mask(board),
					  ret ? "controller-failure" : "service-stopped");
		}
	}
	if (run) {
		exit_log(&io, board, phase, ret, error_reported,
			 io.shutdown_required ? &cleanup_io : NULL, cleanup);
	} else if (!status_debug) {
		if (lock >= 0)
			flock(lock, LOCK_UN);
		if (!status_error && ret)
			status_error = controller_unresponsive(&io, ret) ? "chip-no-response" : "read-failed";
		print_status_json(board, policy_valid ? &policy : NULL,
				  status_error ? NULL : &status, &power, status_error, init_failed);
		ret = 0;
	} else if (ret) {
		fprintf(stderr, "PoE status query failed: stage=%s; reason=%s\n",
			failure_stage(&io), failure_reason(&io, ret));
	}
	if (!ret)
		ret = cleanup;
	if (io.reset_fd >= 0)
		close(io.reset_fd);
	if (bus.fd >= 0)
		close(bus.fd);
	if (lock >= 0)
		close(lock);
	if (owner >= 0)
		close(owner);
	return ret ? 1 : 0;
}
