/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include "backend.h"
#include "tmi760x_regs.h"
#include "log_sink.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/gpio.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <syslog.h>
#include <unistd.h>

#define PROBE_ATTEMPTS 3U

static int probe_controller(struct poe_io *io)
{
	unsigned int attempt;
	uint8_t mode;
	int ret;

	/* R1Fh exists on both chips and has no clear-on-read side effects. */
	io->stage = "controller-probe";
	io->operation = "read";
	io->failed_reg = 0x1f;
	for (attempt = 1; attempt <= PROBE_ATTEMPTS; attempt++) {
		ret = io->read_once(io->ctx, io->failed_reg, &mode);
		if (ret == -ECANCELED)
			return ret;
		if (!ret) {
			poe_log_message(LOG_DEBUG, "probe %u/%u: device=%s address=0x%02x register=0x%02x value=0x%02x",
					attempt, PROBE_ATTEMPTS, io->device, io->address, io->failed_reg, mode);
			poe_log_message(LOG_INFO, "PoE probe succeeded (%u/%u)", attempt, PROBE_ATTEMPTS);
			return 0;
		}
		poe_log_message(LOG_DEBUG, "probe %u/%u: device=%s address=0x%02x register=0x%02x errno=%d (%s)",
				attempt, PROBE_ATTEMPTS, io->device, io->address, io->failed_reg,
				-ret, strerror(-ret));
		if (attempt < PROBE_ATTEMPTS)
			io->delay(io->ctx, 100);
	}
	return ret;
}

static int request_reset(const struct poe_board *board)
{
	glob_t paths = { 0 };
	struct gpiochip_info chip;
	struct gpio_v2_line_info line;
	struct gpio_v2_line_request request = { 0 };
	size_t i;
	unsigned int offset;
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
		if (ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &chip) < 0 ||
		    strcmp(chip.label, board->reset_chip)) {
			close(fd);
			continue;
		}
		for (offset = 0; offset < chip.lines; offset++) {
			line = (struct gpio_v2_line_info){ .offset = offset };
			if (!ioctl(fd, GPIO_V2_GET_LINEINFO_IOCTL, &line) &&
			    !strcmp(line.name, board->reset_line))
				break;
		}
		if (offset == chip.lines) {
			close(fd);
			continue;
		}
		request.offsets[0] = offset;
		request.num_lines = 1;
		strcpy(request.consumer, "poe-controller");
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

static unsigned int nominal_budget_mw(const struct poe_status *status)
{
	/* Inverse of the factory 53 V threshold encoding, subject to quantization. */
	return (uint64_t)status->budget_raw * 1956U * 53U / 1000U;
}

static const char * const mode_names[] = { "shutdown", "manual", "semi", "auto" };

static void print_debug_status(const struct poe_board *board, const struct poe_policy *policy,
			       const struct poe_status *status, const struct tmi760x_measurements *adc)
{
	unsigned int port, index, bit, mode, raw, ma;

	printf("chip=%s address=0x%02x ", board->chip, board->addresses[0]);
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
		struct poe_pd_status pd = tmi760x_port_pd_status(board, status, port);

		index = board->port_map[port] - 1;
		bit = 1U << index;
		mode = poe_port_mode(status, index);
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

static int tmi760x_prepare(struct poe_io *io, const struct poe_board *board,
			  const struct poe_policy *policy)
{
	int ret = probe_controller(io);

	if (ret)
		return ret;
	io->failed_reg = -1;
	io->operation = NULL;
	/* Quiesce an all-off configuration without reloading the reset straps. */
	if (!policy->mask || !board->reset_line[0])
		return 0;

	io->stage = "gpio-request";
	io->reset_fd = request_reset(board);
	if (io->reset_fd < 0)
		return io->reset_fd;
	io->stage = "hardware-reset";
	ret = reset_value(io->reset_fd, true);
	if (ret)
		return ret;
	io->delay(io->ctx, 200);
	ret = reset_value(io->reset_fd, false);
	if (ret)
		return ret;
	io->delay(io->ctx, 100);
	poe_log_message(LOG_DEBUG, "PoE reset sequence completed");
	return 0;
}

static int tmi760x_sample(struct poe_io *io, const struct poe_board *board, struct poe_status *status,
		      struct poe_power_sample *power, bool monitor, bool debug)
{
	int ret;

	if (monitor)
		return tmi760x_poll_status(io, board, status, debug);
	ret = tmi760x_read_status(io, board, status, NULL);
	if (!ret)
		tmi760x_read_power(io, board, status, power);
	return ret;
}

static int tmi760x_debug_status(struct poe_io *io, const struct poe_board *board,
			    const struct poe_policy *policy)
{
	struct tmi760x_measurements adc;
	struct poe_status status;
	int ret = tmi760x_read_status(io, board, &status, &adc);

	if (!ret)
		print_debug_status(board, policy, &status, &adc);
	return ret;
}

static int tmi760x_check(struct poe_io *io, const struct poe_board *board, const struct poe_policy *policy,
		     const struct poe_status *status, const struct poe_power_sample *power)
{
	(void)power;
	if (policy->mask && (status->input_mv < TMI760X_INPUT_MIN_MV ||
			     status->input_mv > TMI760X_INPUT_MAX_MV)) {
		io->stage = "supply-monitor";
		io->failed_reg = -1;
		poe_log_message(LOG_ERR, "supply outside board range: input-mv=%u", status->input_mv);
		return -ERANGE;
	}
	return tmi760x_check_policy_status(io, board, policy, status);
}

static void tmi760x_ports_off(struct poe_io *io, const struct poe_board *board, struct poe_log *log,
			  uint8_t mask, const char *reason)
{
	unsigned int i;

	tmi760x_log_ports_off(board, log, mask, reason);
	for (i = 0; i < TMI760X_EVENTS - 1; i++)
		io->pending_events[i] &= ~mask;
}

const struct poe_backend tmi760x_backend = {
	.prepare = tmi760x_prepare,
	.configure = tmi760x_initialize,
	.set_policy = tmi760x_set_policy,
	.sample = tmi760x_sample,
	.debug_status = tmi760x_debug_status,
	.check = tmi760x_check,
	.log_status = tmi760x_log_status,
	.log_policy = tmi760x_log_policy,
	.ports_off = tmi760x_ports_off,
	.pd_status = tmi760x_port_pd_status,
	.stop = tmi760x_disable,
};
