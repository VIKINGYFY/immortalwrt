/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Register layout checked against RTLPlayground's RTL8238B driver.
 */
#include "backend.h"
#include "log_sink.h"

#include <errno.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <syslog.h>
#include <time.h>

#define RTL823X_CHANNELS_PER_CHIP 4
#define RTL823X_CLASS 0x0c
#define RTL823X_MODE 0x10
#define RTL823X_ENABLE 0x14
#define RTL823X_RESET 0x1a
#define RTL823X_ADC 0x30
#define RTL823X_FW_CONTROL 0xec
#define RTL823X_FW_DATA 0xf4
#define RTL823X_FW_READY 0x04
#define RTL823X_FW_RUNNING 0x20

static void wait_ms(unsigned int ms)
{
	struct timespec delay = { .tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000L };

	nanosleep(&delay, NULL);
}

static int transfer(int fd, struct i2c_msg *msg, unsigned int nmsg)
{
	struct i2c_rdwr_ioctl_data req = { .msgs = msg, .nmsgs = nmsg };
	int rc = ioctl(fd, I2C_RDWR, &req);

	return rc == (int)nmsg ? 0 : rc < 0 ? -errno : -EIO;
}

static int read_reg(int fd, unsigned int addr, uint8_t reg, uint8_t data[4])
{
	struct i2c_msg msg[] = {
		{ .addr = addr, .len = 1, .buf = &reg },
		{ .addr = addr, .len = 4, .buf = data, .flags = I2C_M_RD },
	};

	return transfer(fd, msg, 2);
}

static int write_data(int fd, unsigned int addr, uint8_t *data, uint16_t size)
{
	struct i2c_msg msg = { .addr = addr, .len = size, .buf = data };

	return transfer(fd, &msg, 1);
}

static int write_reg(int fd, unsigned int addr, uint8_t reg, const uint8_t data[4])
{
	uint8_t buf[] = { reg, data[0], data[1], data[2], data[3] };

	return write_data(fd, addr, buf, sizeof(buf));
}

static int update_reg(int fd, unsigned int addr, uint8_t reg,
		      unsigned int byte, uint8_t mask, uint8_t value)
{
	uint8_t data[4], before;
	int ret = read_reg(fd, addr, reg, data);

	if (ret)
		return ret;
	before = data[byte];
	data[byte] = (before & ~mask) | value;
	if (data[byte] == before)
		return 0;
	ret = write_reg(fd, addr, reg, data);
	if (ret)
		return ret;
	ret = read_reg(fd, addr, reg, data);
	if (ret)
		return ret;
	return (data[byte] & mask) == value ? 0 : -EIO;
}

static int rtl823x_prepare(struct poe_io *io, const struct poe_board *board,
			  const struct poe_policy *policy)
{
	static const uint8_t arm[4] = { 3, 0, 0, 0 };
	uint8_t image[POE_I2C_MAX_MESSAGE], data[4], reset[] = { RTL823X_RESET, 0x20 };
	unsigned int chips = board->controller_count;
	unsigned int chip, attempt;
	bool running = true;
	uint32_t magic;
	FILE *file;
	size_t size;
	int fd = io->fd, ret;

	(void)policy;
	io->stage = "controller-probe";
	io->failed_reg = RTL823X_FW_CONTROL;
	io->operation = "read";
	for (chip = 0; chip < chips; chip++) {
		io->address = board->addresses[chip];
		ret = read_reg(fd, io->address, RTL823X_FW_CONTROL, data);
		if (ret)
			return ret;
		running &= !!(data[0] & RTL823X_FW_RUNNING);
	}
	io->failed_reg = -1;
	io->operation = NULL;
	if (running)
		return 0;

	io->stage = "firmware-load";
	if (!board->firmware[0])
		return -ENOENT;
	file = fopen(board->firmware, "re");
	if (!file)
		return -errno;
	size = fread(image + 1, 1, sizeof(image) - 1, file);
	ret = fgetc(file) != EOF ? -EBADMSG : ferror(file) ? -EIO : 0;
	fclose(file);
	if (ret)
		return ret;
	if (size != board->firmware_size || size < 4)
		return -EBADMSG;
	magic = ((uint32_t)image[1] << 24) | ((uint32_t)image[2] << 16) |
		((uint32_t)image[3] << 8) | image[4];
	if (magic != board->firmware_magic)
		return -EBADMSG;

	image[0] = RTL823X_FW_DATA;
	io->stage = "firmware-upload";
	/* A partial upload can leave one of the two controllers running. */
	io->shutdown_required = true;
	for (chip = 0; chip < chips; chip++) {
		/* Each device verifies and runs its volatile program independently. */
		unsigned int addr = board->addresses[chip];

		ret = write_reg(fd, addr, RTL823X_FW_CONTROL, arm);
		if (!ret)
			ret = read_reg(fd, addr, RTL823X_FW_CONTROL, data);
		if (ret)
			return ret;
		if (!(data[0] & RTL823X_FW_READY)) {
			ret = write_data(fd, addr, reset, sizeof(reset));
			if (ret)
				return ret;
			wait_ms(100);
			ret = write_reg(fd, addr, RTL823X_FW_CONTROL, arm);
			if (!ret)
				ret = read_reg(fd, addr, RTL823X_FW_CONTROL, data);
			if (ret)
				return ret;
			if (!(data[0] & RTL823X_FW_READY))
				return -EIO;
		}
		ret = write_data(fd, addr, image, size + 1);
		if (ret)
			return ret;
		for (attempt = 0; attempt < 25; attempt++) {
			wait_ms(30);
			ret = read_reg(fd, addr, RTL823X_FW_CONTROL, data);
			if (!ret && (data[0] & RTL823X_FW_RUNNING))
				break;
		}
		if (attempt == 25)
			return ret ? ret : -ETIMEDOUT;
	}
	return 0;
}

static int rtl823x_apply(int fd, const struct poe_board *board, uint8_t mask)
{
	unsigned int chips = board->controller_count;
	unsigned int chip, port, addr;
	uint8_t enabled, modes;
	int ret = 0, rc;

	for (chip = 0; chip < chips; chip++) {
		addr = board->addresses[chip];
		enabled = (mask >> (chip * RTL823X_CHANNELS_PER_CHIP)) & 0x0f;
		modes = 0;
		for (port = 0; port < RTL823X_CHANNELS_PER_CHIP; port++)
			if (enabled & (1U << port))
				modes |= 3U << (port * 2);
		rc = update_reg(fd, addr, RTL823X_MODE, 2, 0xff, modes);
		if (!rc)
			rc = update_reg(fd, addr, RTL823X_ENABLE, 0, 0x0f, enabled);
		/* Always attempt both devices when shutting down. */
		if (rc && !ret)
			ret = rc;
		if (rc && mask)
			return rc;
	}
	return ret;
}

static int rtl823x_sample(int fd, const struct poe_board *board, struct poe_status *status,
			  struct poe_power_sample *power)
{
	struct poe_power_reading by_channel[POE_MAX_PORTS] = { 0 };
	unsigned int chips = board->controller_count;
	unsigned int chip, channel, addr, port;
	uint8_t data[4], classes[4];
	int ret;

	*status = (struct poe_status){ 0 };
	*power = (struct poe_power_sample){ .total.valid = true };
	for (chip = 0; chip < chips; chip++) {
		addr = board->addresses[chip];
		ret = read_reg(fd, addr, RTL823X_FW_CONTROL, data);
		if (ret)
			goto fail;
		if (!(data[0] & RTL823X_FW_RUNNING)) {
			ret = -EAGAIN;
			goto fail;
		}
		ret = read_reg(fd, addr, RTL823X_MODE, data);
		if (ret)
			goto fail;
		status->modes[chip] = data[2];
		status->powered |= (data[0] >> 4) << (chip * RTL823X_CHANNELS_PER_CHIP);

		ret = read_reg(fd, addr, RTL823X_CLASS, classes);
		if (ret)
			goto fail;
		for (channel = 0; channel < RTL823X_CHANNELS_PER_CHIP; channel++) {
			unsigned int mv;
			struct poe_power_reading *reading;

			port = chip * RTL823X_CHANNELS_PER_CHIP + channel;
			reading = &by_channel[port];
			reading->valid = true;
			if (!(status->powered & (1U << port)))
				continue;
			ret = read_reg(fd, addr, RTL823X_ADC + channel * 4, data);
			if (ret)
				goto fail;
			status->port_state[port] = classes[channel] >> 4;
			reading->current_ua = ((data[1] << 8) | data[0]) * 125000U / 4096U;
			mv = data[3] * 500;
			reading->power_mw = (uint64_t)reading->current_ua * mv / 1000000;
			if (reading->current_ua && mv)
				status->good |= 1U << port;
			if (mv > status->input_mv)
				status->input_mv = mv;
			power->total.current_ua += reading->current_ua;
			power->total.power_mw += reading->power_mw;
		}
	}
	for (port = 0; port < board->ports; port++)
		power->ports[port] = by_channel[board->port_map[port] - 1];
	return 0;

fail:
	*power = (struct poe_power_sample){ 0 };
	return ret;
}

static struct poe_pd_status rtl823x_pd_status(const struct poe_status *status, unsigned int port)
{
	static const char *const classes[] = { "0", "1", "2", "3", "4" };
	unsigned int code = status->port_state[port];

	if (!(status->good & (1U << port)))
		return (struct poe_pd_status){ 0 };
	if (code == 0x0c)
		code = 0;
	else if (!code || code >= sizeof(classes) / sizeof(classes[0]))
		return (struct poe_pd_status){ .protocol = "802.3af/at" };
	return (struct poe_pd_status){ code == 4 ? "802.3at" : "802.3af", classes[code] };
}

static int rtl823x_configure(struct poe_io *io, const struct poe_board *board,
			     const struct poe_policy *policy)
{
	return rtl823x_apply(io->fd, board, policy->mask);
}

static int rtl823x_set_policy(struct poe_io *io, const struct poe_board *board,
			      const struct poe_policy *old, const struct poe_policy *next)
{
	return old->mask == next->mask ? 0 : rtl823x_apply(io->fd, board, next->mask);
}

static int rtl823x_read_status(struct poe_io *io, const struct poe_board *board,
			       struct poe_status *status, struct poe_power_sample *power,
			       bool monitor, bool debug)
{
	(void)monitor;
	(void)debug;
	io->stage = "status";
	return rtl823x_sample(io->fd, board, status, power);
}

static int rtl823x_check(struct poe_io *io, const struct poe_board *board,
			 const struct poe_policy *policy, const struct poe_status *status,
			 const struct poe_power_sample *power)
{
	unsigned int port;

	io->stage = "configuration-monitor";
	if (power->total.power_mw > board->budget_mw)
		return -ERANGE;
	for (port = 0; port < board->channels; port++)
		if (poe_port_mode(status, port) != ((policy->mask & (1U << port)) ? 3U : 0U))
			return -EIO;
	return 0;
}

static void rtl823x_log_status(const struct poe_board *board, struct poe_log *log,
			       const struct poe_status *status, bool debug)
{
	unsigned int port;
	uint8_t changed = log->previous.good ^ status->good;

	(void)debug;
	for (port = 0; port < board->ports; port++) {
		unsigned int bit = 1U << (board->port_map[port] - 1);

		if (changed & bit)
			poe_log_message(LOG_INFO, "LAN%u PoE %s", port + board->first_port,
					status->good & bit ? "power good" : "off");
	}
	log->previous = *status;
}

static void rtl823x_log_policy(const struct poe_board *board, const struct poe_policy *policy,
			       const char *action)
{
	poe_log_message(LOG_INFO, "%s %s: enabled ports=0x%02x",
			board->chip, action, policy->mask);
}

static struct poe_pd_status rtl823x_port_pd_status(const struct poe_board *board,
						  const struct poe_status *status,
						  unsigned int port)
{
	return rtl823x_pd_status(status, board->port_map[port] - 1);
}

static int rtl823x_stop(struct poe_io *io, const struct poe_board *board)
{
	return rtl823x_apply(io->fd, board, 0);
}

const struct poe_backend rtl823x_backend = {
	.prepare = rtl823x_prepare,
	.configure = rtl823x_configure,
	.set_policy = rtl823x_set_policy,
	.sample = rtl823x_read_status,
	.check = rtl823x_check,
	.log_status = rtl823x_log_status,
	.log_policy = rtl823x_log_policy,
	.pd_status = rtl823x_port_pd_status,
	.stop = rtl823x_stop,
};
