/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include "tmi.h"
#include "log.h"
#include "log_sink.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <linux/gpio.h>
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

#define LOCK_FILE "/var/lock/tmi-poe.lock"
#define OWNER_FILE "/var/lock/tmi-poe.owner"
#define INIT_ERROR_FILE "/var/run/tmi-poe-init-error"
#define PROBE_ATTEMPTS 3U
#define I2C_NODE "/sys/firmware/devicetree/base/soc@0/i2c@78b5000"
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

static int probe_controller(struct tmi_io *io)
{
	const struct transport *bus = io->ctx;
	unsigned int attempt;
	uint8_t mode;
	int ret;

	/* R1Fh exists on both chips and has no clear-on-read side effects. */
	io->stage = "controller-probe";
	io->operation = "read";
	io->failed_reg = 0x1f;
	for (attempt = 1; attempt <= PROBE_ATTEMPTS; attempt++) {
		ret = read_byte(io->ctx, io->failed_reg, &mode, false);
		if (ret == -ECANCELED)
			return ret;
		if (!ret) {
			tmi_log_message(LOG_DEBUG, "probe %u/%u: device=%s address=0x%02x register=0x%02x value=0x%02x",
					attempt, PROBE_ATTEMPTS, bus->device, bus->address, io->failed_reg, mode);
			tmi_log_message(LOG_INFO, "PoE probe succeeded (%u/%u)", attempt, PROBE_ATTEMPTS);
			return 0;
		}
		tmi_log_message(LOG_DEBUG, "probe %u/%u: device=%s address=0x%02x register=0x%02x errno=%d (%s)",
				attempt, PROBE_ATTEMPTS, bus->device, bus->address, io->failed_reg,
				-ret, strerror(-ret));
		if (attempt < PROBE_ATTEMPTS)
			io->delay(io->ctx, 100);
	}
	return ret;
}

static int write_reg(void *ctx, uint8_t reg, uint8_t value)
{
	struct transport *bus = ctx;
	uint8_t data[2] = { reg, value };
	struct i2c_msg msg = { .addr = bus->address, .len = 2, .buf = data };

	/* A failed command may already have reached the chip. Never replay it. */
	return transfer(bus, &msg, 1, false);
}

static const struct tmi_board *get_board(void)
{
	char names[512];
	ssize_t size;
	size_t offset, i;
	int fd = open("/sys/firmware/devicetree/base/compatible", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return NULL;
	size = read(fd, names, sizeof(names));
	close(fd);
	if (size <= 0 || names[size - 1] != '\0')
		return NULL;
	for (offset = 0; offset < (size_t)size; offset += strlen(names + offset) + 1)
		for (i = 0; i < 2; i++)
			if (!strcmp(names + offset, tmi_boards[i].compatible))
				return &tmi_boards[i];
	return NULL;
}

static int open_bus(const struct tmi_board *board, struct tmi_io *io)
{
	struct transport *bus = io->ctx;
	glob_t paths = { 0 };
	char resolved[PATH_MAX], node[PATH_MAX];
	size_t i;
	unsigned long funcs;
	int fd = -ENODEV, candidate, ret, number, used;

	io->stage = "i2c-node";
	if (!realpath(I2C_NODE, node))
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
		if (ioctl(candidate, I2C_SLAVE, board->address) < 0) {
			fd = -errno;
			close(candidate);
			break;
		}
		fd = candidate;
		break;
	}
	globfree(&paths);
	return fd;
}

static int request_reset(void)
{
	glob_t paths = { 0 };
	struct gpiochip_info chip;
	struct gpio_v2_line_info line;
	struct gpio_v2_line_request request = { 0 };
	size_t i;
	int ret = -ENODEV, fd;

	if (glob("/dev/gpiochip*", 0, NULL, &paths)) {
		globfree(&paths);
		return -ENODEV;
	}
	for (i = 0; i < paths.gl_pathc; i++) {
		fd = open(paths.gl_pathv[i], O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(&chip, 0, sizeof(chip));
		memset(&line, 0, sizeof(line));
		line.offset = 45;
		if (ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &chip) < 0 || chip.lines != 53 ||
		    strcmp(chip.label, "1000000.pinctrl") ||
		    ioctl(fd, GPIO_V2_GET_LINEINFO_IOCTL, &line) < 0 ||
		    strcmp(line.name, "poe-reset")) {
			close(fd);
			continue;
		}
		request.offsets[0] = line.offset;
		request.num_lines = 1;
		strcpy(request.consumer, "tmi-poe");
		request.config.flags = GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_ACTIVE_LOW;
		/* Logical 0 releases active-low reset; no global GPIO number. */
		if (ioctl(fd, GPIO_V2_GET_LINE_IOCTL, &request) < 0)
			ret = -errno;
		else
			ret = request.fd;
		close(fd);
		break;
	}
	globfree(&paths);
	return ret;
}

static int reset_value(int fd, bool asserted)
{
	struct gpio_v2_line_values values = { .bits = asserted, .mask = 1 };

	return ioctl(fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &values) < 0 ? -errno : 0;
}

static int load_flag(struct uci_context *ctx, struct uci_section *section,
		     const char *name, bool *value)
{
	const struct uci_option *option = uci_lookup_option(ctx, section, name);
	const char *s;

	if (!option)
		return 0;
	if (option->type != UCI_TYPE_STRING)
		return -EINVAL;
	s = option->v.string;
	if (strcmp(s, "0") && strcmp(s, "1"))
		return -EINVAL;
	*value = *s == '1';
	return 0;
}

static int load_policy(const struct tmi_board *board, struct tmi_policy *policy)
{
	struct uci_context *ctx = uci_alloc_context();
	struct uci_package *package = NULL;
	struct uci_section *section;
	struct uci_option *disabled;
	struct uci_element *element;
	const char *s;
	char port_option[24];
	unsigned int port;
	int ret = -EINVAL;

	if (!ctx)
		return -ENOMEM;
	if (uci_load(ctx, "tmi-poe", &package))
		goto out;
	section = uci_lookup_section(ctx, package, "main");
	if (!section || strcmp(section->type, "poe"))
		goto out;
	*policy = (struct tmi_policy) {
		.mask = tmi_board_mask(board),
		.enabled = true,
		.class4plus = true,
	};
	if (load_flag(ctx, section, "enabled", &policy->enabled) ||
	    load_flag(ctx, section, "class4plus", &policy->class4plus) ||
	    load_flag(ctx, section, "debug", &policy->debug))
		goto out;
	/* Per-LAN options are the LuCI-facing form. Missing options retain the
	 * historical default of enabled, so existing UCI files migrate safely. */
	for (port = 0; port < board->ports; port++) {
		bool enabled = true;

		snprintf(port_option, sizeof(port_option), "port_lan%u", port + 1);
		if (load_flag(ctx, section, port_option, &enabled))
			goto out;
		if (!enabled)
			policy->mask &= ~(1U << (board->port_map[port] - 1));
	}
	disabled = uci_lookup_option(ctx, section, "disabled_ports");
	if (disabled) {
		if (disabled->type != UCI_TYPE_LIST)
			goto out;
		uci_foreach_element(&disabled->v.list, element) {
			s = element->name;
			if (strlen(s) != 4 || memcmp(s, "lan", 3) || s[3] < '1')
				goto out;
			port = s[3] - '1';
			if (port >= board->ports)
				goto out;
			policy->mask &= ~(1U << (board->port_map[port] - 1));
		}
	}
	if (!policy->enabled)
		policy->mask = 0;
	ret = tmi_validate(board, policy);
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

static const char *failure_stage(const struct tmi_io *io)
{
	static const struct { const char *stage, *text; } stages[] = {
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

static bool controller_unresponsive(const struct tmi_io *io, int ret)
{
	return io->failed_reg >= 0 && (ret == -ENXIO || ret == -EREMOTEIO);
}

static const char *failure_reason(const struct tmi_io *io, int ret)
{
	if (io->operation && !strcmp(io->operation, "verify"))
		return "hardware setting differs from the requested value";
	if (controller_unresponsive(io, ret))
		return "controller did not respond on I2C";
	return strerror(-ret);
}

static bool same_failure(const struct tmi_io *a, int ar,
			 const struct tmi_io *b, int br)
{
	return ar == br && !strcmp(a->stage, b->stage) &&
	       a->failed_reg == b->failed_reg &&
	       ((!a->operation && !b->operation) ||
		(a->operation && b->operation && !strcmp(a->operation, b->operation))) &&
	       (!a->operation || strcmp(a->operation, "verify") ||
		(a->expected == b->expected && a->actual == b->actual));
}

static void error_details(const struct tmi_io *io, const struct tmi_board *board, int ret)
{
	const struct transport *bus = io->ctx;

	if (!debug_logging)
		return;
	if (!strncmp(io->stage, "i2c-", 4))
		tmi_log_message(LOG_DEBUG, "stage=%s failed: board=%s address=0x%02x node=%s "
		       "adapters=%s device=%s errno=%d (%s)", io->stage, board->compatible,
		       board->address, I2C_NODE, I2C_ADAPTERS,
		       *bus->device ? bus->device : "unmatched", -ret, strerror(-ret));
	else if (io->failed_reg < 0)
		tmi_log_message(LOG_DEBUG, "stage=%s failed: errno=%d (%s)",
		       io->stage, -ret, strerror(-ret));
	else if (io->operation && !strcmp(io->operation, "verify"))
		tmi_log_message(LOG_DEBUG, "stage=%s failed: operation=verify register=0x%02x "
		       "expected=0x%02x actual=0x%02x errno=%d (%s)", io->stage,
		       io->failed_reg, io->expected, io->actual, -ret, strerror(-ret));
	else
		tmi_log_message(LOG_DEBUG, "stage=%s failed: operation=%s last-register=0x%02x errno=%d (%s)",
		       io->stage, io->operation, io->failed_reg, -ret, strerror(-ret));
}

static void error_log(const struct tmi_io *io, const struct tmi_board *board, int ret)
{
	tmi_log_message(LOG_ERR, "PoE %s failed: %s", failure_stage(io), failure_reason(io, ret));
	error_details(io, board, ret);
}

static void exit_log(const struct tmi_io *io, const struct tmi_board *board,
		     const char *phase, int ret, bool reported,
		     const struct tmi_io *cleanup_io, int cleanup)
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
		tmi_log_message(LOG_ERR, "PoE %s failed: stage=%s; reason=%s; cleanup=%s",
		       phase, failure_stage(io), failure_reason(io, ret), result);
		error_details(io, board, ret);
	} else if (cleanup) {
		tmi_log_message(LOG_ERR, "PoE shutdown incomplete: %s", result);
	}
	if (cleanup && !repeated)
		error_details(cleanup_io, board, cleanup);
	if (cleanup_io && !cleanup && (!ret || reported))
		tmi_log_message(LOG_INFO, "PoE disabled: all outputs confirmed off");
}

static unsigned int nominal_budget_mw(const struct tmi_status *status)
{
	/* Inverse of the factory 53 V threshold encoding, subject to quantization. */
	return (uint64_t)status->budget_raw * 1956U * 53U / 1000U;
}

static const char * const mode_names[] = { "shutdown", "manual", "semi", "auto" };

static void print_debug_status(const struct tmi_board *board, const struct tmi_policy *policy,
			       const struct tmi_status *status, const struct tmi_measurements *adc)
{
	unsigned int port, index, bit, mode, raw, ma;

	printf("chip=%s address=0x%02x ", board->chip, board->address);
	if (policy)
		printf("requested-mask=0x%02x requested-budget-mw=%u requested-class4plus=%u ",
		       policy->mask, board->budget_mw, policy->class4plus);
	else
		printf("requested=invalid ");
	printf("input-mv=%u summary=0x%02x powered=0x%02x good=0x%02x\n",
	       status->input_mv, adc->summary, status->powered, status->good);
	printf("hw-budget-raw=0x%04x hw-budget-nominal-mw=%u hw-detect=0x%02x hw-classify=0x%02x hw-class4plus=0x%02x hw-disconnect=0x%02x\n",
	       status->budget_raw, nominal_budget_mw(status), status->detect, status->classify,
	       status->class4plus, status->disconnect);
	for (port = 0; port < board->ports; port++) {
		struct tmi_pd_status pd = tmi_port_pd_status(board, status, port);

		index = board->port_map[port] - 1;
		bit = 1U << index;
		mode = tmi_port_mode(status, index);
		printf("lan%u pse=%u requested=%s mode=%s powered=%u good=%u state=0x%02x "
		       "voltage-mv=%u class=%s protocol=%s ", port + 1, index + 1,
		       policy ? (policy->mask & bit ? "1" : "0") : "unknown",
		       mode_names[mode], !!(status->powered & bit), !!(status->good & bit),
		       status->port_state[port], adc->voltage_mv[port],
		       pd.class_name ? pd.class_name : "unconfirmed", pd.protocol ? pd.protocol : "none");

		/* With Class4+ enabled the active ADC range still needs confirmation. */
		raw = adc->current_raw[port];
		ma = raw * 1956U / 16000U;
		if (status->class4plus & bit)
			printf("current-raw=0x%04x current-scale=unresolved current-ma-at-1a=%u "
			       "current-ma-at-2a=%u\n", raw, ma, raw * 3912U / 16000U);
		else
			printf("current-ma=%u power-mw=%llu\n", ma,
			       (unsigned long long)adc->voltage_mv[port] * ma / 1000);
	}
}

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
	return code == 'F' ? "initialization-failed" : NULL;
}

static void store_init_error(const struct tmi_io *io, int ret)
{
	const char code = controller_unresponsive(io, ret) ? 'N' : 'F';
	int fd = open(INIT_ERROR_FILE, O_WRONLY | O_CREAT | O_TRUNC |
		      O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);

	if (fd < 0)
		return;
	if (write(fd, &code, 1) != 1)
		unlink(INIT_ERROR_FILE);
	close(fd);
}

static void print_power_json(const struct tmi_power_reading *power)
{
	if (power->valid)
		printf(",\"current_ua\":%u,\"power_mw\":%u", power->current_ua, power->power_mw);
	else
		printf(",\"current_ua\":null,\"power_mw\":null");
}

static void print_status_json(const struct tmi_board *board, const struct tmi_policy *policy,
			      const struct tmi_status *status, const struct tmi_power_sample *power,
			      const char *error, bool init_failed)
{
	unsigned int port, index, bit;
	int carrier;

	printf("{\"controller\":\"%s\",\"enabled\":%s,\"budget_mw\":%u,\"max_budget_mw\":%u,\"input_mv\":",
	       board->chip, policy ? json_bool(policy->enabled) : "null",
	       board->budget_mw, board->budget_mw);
	if (status)
		printf("%u", status->input_mv);
	else
		printf("null,\"status_error\":\"%s\"", error);
	printf(",\"init_failed\":%s", json_bool(init_failed));
	print_power_json(&power->total);
	printf(",\"ports\":[");
	for (port = 0; port < board->ports; port++) {
		index = board->port_map[port] - 1;
		bit = 1U << index;
		carrier = ethernet_carrier(port + 1);
		if (port)
			putchar(',');
		printf("{\"port\":%u,\"connected\":%s,\"output_enabled\":%s,",
		       port + 1, carrier < 0 ? "null" : json_bool(carrier),
		       policy ? json_bool(policy->mask & bit) : "null");
		if (status) {
			struct tmi_pd_status pd = tmi_port_pd_status(board, status, port);

			printf("\"powered\":%s,\"power_good\":%s,\"mode\":\"%s\",\"protocol\":",
			       json_bool(status->powered & bit), json_bool(status->good & bit),
			       mode_names[tmi_port_mode(status, index)]);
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

static int reload_policy(struct tmi_io *io, const struct tmi_board *board,
			 struct tmi_policy *policy, struct tmi_log *log, int lock)
{
	struct tmi_policy next;
	bool class4plus_changed;
	uint8_t off;
	unsigned int i;
	int ret;

	if (load_policy(board, &next)) {
		tmi_log_message(LOG_ERR, "reload rejected: invalid configuration; previous policy retained");
		return 0;
	}

	if (policy->debug != next.debug)
		tmi_log_message(LOG_INFO, "PoE debug logging %s", next.debug ? "enabled" : "disabled");
	debug_logging = next.debug;
	tmi_log_set_debug(debug_logging);
	class4plus_changed = policy->class4plus != next.class4plus;
	if (!class4plus_changed && policy->mask == next.mask && policy->enabled == next.enabled) {
		*policy = next;
		return 0;
	}

	io->stage = "reload-lock";
	ret = lock_wait(lock, LOCK_EX);
	if (ret)
		return ret;
	tmi_log_message(LOG_INFO, policy->enabled && !next.enabled ?
		       "PoE disabling: reason=global-switch-off" : "PoE configuration updating");
	ret = tmi_set_policy(io, board, policy, &next);
	if (ret)
		return ret; /* Hold the lock through cleanup after a partial update. */
	flock(lock, LOCK_UN);

	off = class4plus_changed ? tmi_board_mask(board) : policy->mask & ~next.mask;
	tmi_log_ports_off(board, log, off, !next.enabled ? "global-switch-off" :
			  class4plus_changed ? "configuration-change" : "port-disabled");
	for (i = 0; i < TMI_EVENTS - 1; i++)
		io->pending_events[i] &= ~off;
	tmi_log_policy(board, &next, next.enabled ? "configuration applied" :
		       "disabled; outputs confirmed off");
	*policy = next;
	return 0;
}

int main(int argc, char **argv)
{
	const struct tmi_board *board;
	struct tmi_policy policy;
	struct tmi_status status;
	struct tmi_power_sample power = { 0 };
	struct tmi_log log = { 0 };
	struct transport bus = { .fd = -1 };
	struct tmi_io io = { .ctx = &bus, .read = read_reg, .write = write_reg,
		.delay = delay_ms, .stage = "startup", .failed_reg = -1 };
	struct tmi_io last_error = { 0 }, cleanup_io;
	struct sigaction action = { .sa_handler = signal_handler };
	bool run, policy_valid, initialized = false, error_reported = false;
	bool status_debug, status_json, configured = false, init_failed = false;
	const char *status_error = NULL;
	const char *phase = "initialization";
	int owner = -1, lock = -1, gpio = -1, ret = 0, cleanup = 0, errors = 0, last_ret = 0;

	/* Log maintenance must not probe, reset or change the PoE controller. */
	if (argc == 2 && !strcmp(argv[1], "clear-log")) {
		ret = tmi_log_clear();
		if (ret)
			fprintf(stderr, "Unable to clear PoE log: %s\n", strerror(-ret));
		return ret ? 1 : 0;
	}
	status_debug = argc == 3 && !strcmp(argv[1], "status") && !strcmp(argv[2], "--debug");
	status_json = argc == 3 && !strcmp(argv[1], "status") && !strcmp(argv[2], "--json");
	if ((!status_debug && !status_json && argc != 2) ||
	    (strcmp(argv[1], "run") && strcmp(argv[1], "status"))) {
		fprintf(stderr, "Usage: tmi-poe run | status [--debug|--json] | clear-log\n");
		return 2;
	}
	run = !strcmp(argv[1], "run");
	if (run)
		openlog("tmi-poe", LOG_PID, LOG_DAEMON);
	board = get_board();
	if (!board) {
		if (run)
			tmi_log_message(LOG_ERR, "unsupported board; no hardware access");
		else
			fprintf(stderr, "unsupported board; no hardware access\n");
		return 1;
	}
	policy_valid = !load_policy(board, &policy);
	if (run && !policy_valid) {
		tmi_log_message(LOG_ERR, "configuration invalid; no hardware access");
		return 1;
	}
	debug_logging = policy_valid && policy.debug;
	tmi_log_set_debug(debug_logging);
	bus.address = board->address;
	if (run) {
		owner = lock_file(OWNER_FILE, LOCK_EX | LOCK_NB);
		if (owner < 0) {
			tmi_log_message(LOG_ERR, "another controller owns PoE or owner lock unavailable: %s",
			       strerror(-owner));
			return 1;
		}
		sigemptyset(&action.sa_mask);
		sigaction(SIGTERM, &action, NULL);
		sigaction(SIGINT, &action, NULL);
		sigaction(SIGHUP, &action, NULL);
		tmi_log_message(LOG_INFO, "PoE initialization started: controller=%s", board->chip);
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
	if (!run) {
		struct tmi_measurements adc;
		const struct tmi_policy *requested = policy_valid ? &policy : NULL;

		ret = tmi_read_status(&io, board, &status, status_debug ? &adc : NULL);
		if (!ret && status_debug) {
			flock(lock, LOCK_UN);
			print_debug_status(board, requested, &status, &adc);
		} else if (!ret) {
			tmi_read_power(&io, board, &status, &power);
		}
		goto out;
	}
	tmi_log_message(LOG_DEBUG, "I2C: node=%s address=0x%02x", I2C_NODE, board->address);
	ret = probe_controller(&io);
	if (ret) {
		if (ret != -ECANCELED) {
			tmi_log_message(LOG_ERR, "PoE probe failed (%u/%u): %s",
					PROBE_ATTEMPTS, PROBE_ATTEMPTS, failure_reason(&io, ret));
			error_reported = true;
		}
		goto out;
	}
	io.failed_reg = -1;
	io.operation = NULL;
	if (stopping)
		goto out;
	/* An all-off configuration can quiesce the chip without reloading
	 * its reset straps, which may select automatic detection.
	 */
	if (policy.mask) {
		io.stage = "gpio-request";
		gpio = request_reset();
		if (gpio < 0) {
			ret = gpio;
			goto out;
		}
		io.stage = "hardware-reset";
		ret = reset_value(gpio, true);
		if (ret)
			goto out;
		delay_ms(&bus, 200);
		ret = reset_value(gpio, false);
		if (ret)
			goto out;
		delay_ms(&bus, 100);
		tmi_log_message(LOG_DEBUG, "PoE reset sequence completed");
	}
	initialized = true; /* Cleanup required even if a later initialization step fails. */
	ret = tmi_initialize(&io, board, &policy);
	if (ret)
		goto out;
	configured = true;
	unlink(INIT_ERROR_FILE);
	tmi_log_policy(board, &policy, policy.mask ? "initialized" :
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
		ret = tmi_poll_status(&io, board, &status, debug_logging);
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
				tmi_log_message(LOG_ERR, "PoE monitoring stopped: three consecutive samples failed");
				goto out;
			}
		} else {
			if (errors)
				tmi_log_message(LOG_NOTICE, "status communication recovered after %d failed samples", errors);
			errors = 0;
			/* Deliver consumed events before a policy/supply failure exits. */
			tmi_log_status(board, &log, &status, debug_logging);
			if (policy.mask &&
			    (status.input_mv < TMI_INPUT_MIN_MV || status.input_mv > TMI_INPUT_MAX_MV)) {
				tmi_log_message(LOG_ERR, "supply outside board range: input-mv=%u; disabling PoE", status.input_mv);
				error_reported = true;
				io.stage = "supply-monitor";
				io.failed_reg = -1;
				ret = -ERANGE;
				goto out;
			}
			ret = tmi_check_policy_status(&io, board, &policy, &status);
			if (ret)
				goto out;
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
	if (run && initialized) {
		bus.cleaning = true;
		cleanup_io = io;
		cleanup_io.failed_reg = -1;
		cleanup_io.operation = NULL;
		tmi_log_message(LOG_DEBUG, "PoE shutdown started: reason=%s%s",
		       ret ? phase : "service-stopped", ret ? " failed" : "");
		cleanup = lock_wait(lock, LOCK_EX);
		if (cleanup) {
			cleanup_io.stage = "shutdown-lock";
		} else {
			cleanup = tmi_disable(&cleanup_io, board);
		}
		if (!cleanup) {
			tmi_log_ports_off(board, &log, tmi_board_mask(board),
					  ret ? "controller-failure" : "service-stopped");
		}
	}
	if (run) {
		exit_log(&io, board, phase, ret, error_reported,
			 initialized ? &cleanup_io : NULL, cleanup);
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
	if (gpio >= 0)
		close(gpio);
	if (bus.fd >= 0)
		close(bus.fd);
	if (lock >= 0)
		close(lock);
	if (owner >= 0)
		close(owner);
	return ret ? 1 : 0;
}
