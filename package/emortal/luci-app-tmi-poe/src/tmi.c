/* SPDX-License-Identifier: GPL-2.0-only */
#include "tmi.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>

/* Mode/reset/event semantics: TMI7604R V1.3 and TMI7608R V0.3, pp.14-23.
 * Board wiring, ADC packing and undocumented setup values: RP01/RP02 pse_ctl.
 * These are board-specific settings, not a generic TMI register specification.
 */
const struct tmi_board tmi_boards[2] = {
	{ "xiaomi,be3600-pro-wired-p5", "TMI7604R", 0x50, 4, 4, 60000,
	  { 2, 1, 4, 3 } },
	{ "xiaomi,be3600-pro-wired-p8", "TMI7608R", 0x70, 8, 7, 105000,
	  { 2, 1, 4, 3, 6, 5, 8 } },
};

static int read_reg(struct tmi_io *io, uint8_t reg, uint8_t *value)
{
	io->failed_reg = reg;
	io->operation = "read";
	return io->read(io->ctx, reg, value);
}

static int write_reg(struct tmi_io *io, uint8_t reg, uint8_t value)
{
	io->failed_reg = reg;
	io->operation = "write";
	return io->write(io->ctx, reg, value);
}

static int verify_value(struct tmi_io *io, uint8_t reg, uint8_t expected, uint8_t value)
{
	if (value == expected)
		return 0;
	io->failed_reg = reg;
	io->operation = "verify";
	io->expected = expected;
	io->actual = value;
	return -EIO;
}

static int verify_reg(struct tmi_io *io, uint8_t reg, uint8_t expected)
{
	uint8_t value;
	int ret = read_reg(io, reg, &value);

	return ret ? ret : verify_value(io, reg, expected, value);
}

static int write_verify(struct tmi_io *io, uint8_t reg, uint8_t value)
{
	int ret = write_reg(io, reg, value);

	return ret ? ret : verify_reg(io, reg, value);
}

static int read_word(struct tmi_io *io, uint8_t reg, unsigned int *value)
{
	uint8_t lo, hi, check;
	int ret;
	unsigned int attempt;

	/* Retry if the high byte changes during the factory two-byte ADC read.
	 * This detects rollover; the PDFs do not specify an atomic sample latch.
	 */
	for (attempt = 0; attempt < 3; attempt++) {
		ret = read_reg(io, reg + 1, &hi);
		if (ret)
			return ret;
		ret = read_reg(io, reg, &lo);
		if (ret)
			return ret;
		ret = read_reg(io, reg + 1, &check);
		if (ret)
			return ret;
		if (hi == check) {
			*value = lo | ((unsigned int)hi << 8);
			return 0;
		}
	}
	return -EAGAIN;
}

static unsigned int voltage_mv(unsigned int raw)
{
	/* 124.5 mV/LSB (datasheet); factory word packing has five fraction bits. */
	return raw * 1245U / 320U;
}

uint8_t tmi_board_mask(const struct tmi_board *board)
{
	uint8_t mask = 0;
	unsigned int port;

	for (port = 0; port < board->ports; port++)
		mask |= 1U << (board->port_map[port] - 1);
	return mask;
}

struct tmi_pd_status tmi_port_pd_status(const struct tmi_board *board,
				       const struct tmi_status *status, unsigned int port)
{
	/* RP01/RP02 pse_ctl uses R14h + channel bits 7:4 for the power
	 * allowance (1-6, with 6 grouped with 3 and 5 above 4). This agrees
	 * with the MAX5980 class table and the TMI description of Class4+.
	 * The detection nibble 4 matches the powered RP01 status (0x44).
	 */
	static const struct tmi_pd_status classes[] = {
		{ "802.3af", "1" }, { "802.3af", "2" }, { "802.3af", "3" },
		{ "802.3at", "4" }, { "Class 4+", "4+" }, { "802.3af", "0" },
	};
	unsigned int channel = board->port_map[port] - 1;
	unsigned int bit = 1U << channel;
	uint8_t state = status->port_state[port];
	unsigned int code = state >> 4;

	if (!(status->powered & status->good & bit))
		return (struct tmi_pd_status){ 0 };
	if (!tmi_port_auto_detect(status, channel))
		return (struct tmi_pd_status){ .protocol = "unconfirmed" };
	if ((state & 0x0f) != 4 || !code || code > sizeof(classes) / sizeof(classes[0]) ||
	    (code == 5 && !(status->class4plus & bit)))
		return (struct tmi_pd_status){ .protocol = "802.3af/at" };
	return classes[code - 1];
}

int tmi_validate(const struct tmi_board *board, const struct tmi_policy *policy)
{
	if (policy->mask & ~tmi_board_mask(board))
		return -EINVAL;
	return 0;
}

static uint8_t port_modes(uint8_t automatic, uint8_t semi, unsigned int group)
{
	uint8_t result = 0;
	unsigned int i, bit;

	for (i = 0; i < 4; i++) {
		bit = 1U << (group * 4 + i);
		/* 00=shutdown, 10=semiautomatic, 11=automatic; never manual. */
		if (automatic & bit)
			result |= 3U << (2 * i);
		else if (semi & bit)
			result |= 2U << (2 * i);
	}
	return result;
}

static int set_modes(struct tmi_io *io, const struct tmi_board *board,
		     uint8_t automatic, uint8_t semi)
{
	unsigned int group;
	int ret;

	/* The four-channel part documents only R1Fh. */
	for (group = 0; group < board->channels / 4; group++) {
		ret = write_verify(io, 0x1f + group, port_modes(automatic, semi, group));
		if (ret)
			return ret;
	}
	return 0;
}

static unsigned int budget_value(unsigned int budget_mw)
{
	/* Factory compatibility: trunc((budget_mw / 53 integer division) / 1.956).
	 * A nominal-53-V current threshold, not a calibrated wattmeter limit.
	 */
	return (budget_mw / 53U) * 1000U / 1956U;
}

static int set_budget(struct tmi_io *io, unsigned int budget_mw)
{
	unsigned int value = budget_value(budget_mw);
	int ret = write_verify(io, 0x77, value & 0xff);

	return ret ? ret : write_verify(io, 0x78, value >> 8);
}

static int read_settings(struct tmi_io *io, const struct tmi_board *board,
			 struct tmi_status *status, bool verify)
{
	unsigned int group;
	uint8_t lo, hi;
	int ret;

	for (group = 0; group < board->channels / 4; group++) {
		ret = read_reg(io, 0x1f + group, &status->modes[group]);
		if (ret)
			return ret;
	}
	ret = read_reg(io, 0x22, &status->detect);
	if (ret)
		return ret;
	ret = read_reg(io, 0x23, &status->classify);
	if (ret)
		return ret;
	ret = read_reg(io, 0x2d, &status->class4plus);
	if (ret || !verify)
		return ret;
	ret = read_reg(io, 0x21, &status->disconnect);
	if (ret)
		return ret;
	/* The budget registers are static under the controller lock. */
	ret = read_reg(io, 0x77, &lo);
	if (ret)
		return ret;
	ret = read_reg(io, 0x78, &hi);
	if (ret)
		return ret;
	status->budget_raw = lo | ((unsigned int)hi << 8);
	return 0;
}

static int verify_policy(struct tmi_io *io, const struct tmi_board *board,
			 const struct tmi_policy *policy)
{
	struct tmi_status status;
	int ret;

	io->stage = "configuration-monitor";
	ret = read_settings(io, board, &status, true);
	return ret ? ret : tmi_check_policy_status(io, board, policy, &status);
}

static int check_supply(struct tmi_io *io)
{
	unsigned int attempt, raw, mv;
	int ret;

	io->stage = "supply-check";
	for (attempt = 0; attempt < 20; attempt++) {
		ret = read_word(io, 0x89, &raw);
		if (ret)
			return ret;
		mv = voltage_mv(raw);
		if (mv >= TMI_INPUT_MIN_MV && mv <= TMI_INPUT_MAX_MV)
			return 0;
		io->delay(io->ctx, 100);
	}
	/* No 12/24 V mode or factory 45 V display clamp on these boards. */
	return -ERANGE;
}

static int confirm_off(struct tmi_io *io, uint8_t mask)
{
	unsigned int attempt;
	uint8_t powered, good;
	int ret;

	io->stage = "shutdown-confirm";
	for (attempt = 0; attempt < 20; attempt++) {
		ret = read_reg(io, 0x1c, &powered);
		if (ret)
			return ret;
		ret = read_reg(io, 0x1d, &good);
		if (ret)
			return ret;
		if (!((powered | good) & mask))
			return 0;
		io->delay(io->ctx, 100);
	}
	return -ETIMEDOUT;
}

int tmi_disable(struct tmi_io *io, const struct tmi_board *board)
{
	int ret, first = 0;
	unsigned int group;
	uint8_t expected = 0, actual = 0;
	int first_reg = -1;
	const char *operation = NULL;

	io->stage = "shutdown-modes";
	/* Try every mode group despite bus errors, preserving the first error. */
	for (group = 0; group < board->channels / 4; group++) {
		ret = write_verify(io, 0x1f + group, 0);
		if (ret && !first) {
			first = ret;
			first_reg = io->failed_reg;
			operation = io->operation;
			expected = io->expected;
			actual = io->actual;
		}
	}
	if (first) {
		io->failed_reg = first_reg;
		io->operation = operation;
		io->expected = expected;
		io->actual = actual;
		return first;
	}
	return confirm_off(io, (1U << board->channels) - 1);
}

static int enable_detection(struct tmi_io *io, const struct tmi_board *board,
			    uint8_t retained, uint8_t mask)
{
	int ret;

	/* Stage new ports in semi mode: detection cannot power them on. */
	io->stage = "detection-prepare";
	ret = set_modes(io, board, retained, mask & ~retained);
	if (ret)
		return ret;
	ret = write_verify(io, 0x23, mask);
	if (ret)
		return ret;
	ret = write_verify(io, 0x22, mask);
	if (ret || retained == mask)
		return ret;
	/* Automatic mode powers only valid PDs. Do not issue PWR_ON (R28h). */
	io->stage = "automatic-mode";
	return set_modes(io, board, mask, 0);
}

int tmi_initialize(struct tmi_io *io, const struct tmi_board *board,
		   const struct tmi_policy *policy)
{
	static const uint8_t setup[][2] = {
		{ 0x01, 0xe7 }, { 0x54, 0xe7 }, { 0x32, 0xff }, { 0x76, 0x23 },
	};
	unsigned int i;
	int ret = tmi_validate(board, policy);

	io->stage = "validate";
	io->failed_reg = -1;
	if (ret)
		return ret;
	/* Reset pin straps can select auto mode. Quiesce before programming. */
	ret = tmi_disable(io, board);
	if (ret)
		return ret;
	io->stage = "clear-interrupts";
	ret = write_reg(io, 0x2b, 0x80); /* INT_CLR, not RESET_IC (bit 4). */
	if (ret)
		return ret;
	io->stage = "factory-setup";
	for (i = 0; i < sizeof(setup) / sizeof(setup[0]); i++) {
		uint8_t value = setup[i][1];

		/* R32h only retains implemented channels: P5=0x0f, P8=0xff. */
		if (setup[i][0] == 0x32)
			value &= (1U << board->channels) - 1;
		ret = write_verify(io, setup[i][0], value);
		if (ret)
			return ret;
	}
	/* Factory channel-pair settings: P5 retains only R2Eh/R2Fh;
	 * P8 also implements R30h/R31h. Do not access absent P5 pairs.
	 */
	for (i = 0; i < board->channels / 2; i++) {
		ret = write_verify(io, 0x2e + i, 0x33);
		if (ret)
			return ret;
	}
	io->stage = "budget";
	ret = set_budget(io, board->budget_mw);
	if (ret)
		return ret;
	ret = write_verify(io, 0x88, 0x3a);
	if (ret)
		return ret;
	io->stage = "protection";
	/* Retain automatic detection; Class4+ extends classification, not PWR_ON. */
	ret = write_verify(io, 0x2d, policy->class4plus ? tmi_board_mask(board) : 0);
	if (ret)
		return ret;
	ret = write_verify(io, 0x21, tmi_board_mask(board)); /* DC disconnect */
	if (ret)
		return ret;
	if (policy->mask) {
		ret = check_supply(io);
		if (ret)
			return ret;
	}
	ret = enable_detection(io, board, 0, policy->mask);
	if (ret)
		return ret;
	return verify_policy(io, board, policy);
}

int tmi_set_policy(struct tmi_io *io, const struct tmi_board *board,
		   const struct tmi_policy *old, const struct tmi_policy *policy)
{
	bool class4plus_changed = old->class4plus != policy->class4plus;
	uint8_t retained = old->mask & policy->mask;
	int ret = tmi_validate(board, policy);

	io->stage = "validate";
	io->failed_reg = -1;
	if (ret)
		return ret;
	if (!class4plus_changed && old->mask == policy->mask)
		return policy->mask ? 0 : confirm_off(io, (1U << board->channels) - 1);
	if (class4plus_changed) {
		ret = tmi_disable(io, board);
		if (ret)
			return ret;
		io->stage = "protection";
		ret = write_verify(io, 0x2d, policy->class4plus ? tmi_board_mask(board) : 0);
		if (ret)
			return ret;
		retained = 0;
	}
	if (policy->mask & ~retained) {
		ret = check_supply(io);
		if (ret)
			return ret;
	}
	ret = enable_detection(io, board, retained, policy->mask);
	if (ret)
		return ret;
	if (!policy->mask || (old->mask & ~policy->mask)) {
		ret = confirm_off(io, !policy->mask ? (1U << board->channels) - 1 :
				  old->mask & ~policy->mask);
		if (ret)
			return ret;
	}
	return verify_policy(io, board, policy);
}

int tmi_check_policy_status(struct tmi_io *io, const struct tmi_board *board,
			    const struct tmi_policy *policy, const struct tmi_status *status)
{
	unsigned int group, value = budget_value(board->budget_mw);
	int ret;

	/* Detect reset/lost configuration from the already collected snapshot.
	 * Do not silently continue under strap defaults or re-enable outputs.
	 */
	io->stage = "configuration-monitor";
	for (group = 0; group < board->channels / 4; group++) {
		ret = verify_value(io, 0x1f + group, port_modes(policy->mask, 0, group),
				   status->modes[group]);
		if (ret)
			return ret;
	}
	ret = verify_value(io, 0x21, tmi_board_mask(board), status->disconnect);
	if (ret)
		return ret;
	ret = verify_value(io, 0x22, policy->mask, status->detect);
	if (ret)
		return ret;
	ret = verify_value(io, 0x23, policy->mask, status->classify);
	if (ret)
		return ret;
	ret = verify_value(io, 0x2d, policy->class4plus ? tmi_board_mask(board) : 0,
			   status->class4plus);
	if (ret)
		return ret;
	ret = verify_value(io, 0x77, value & 0xff, status->budget_raw & 0xff);
	if (ret)
		return ret;
	return verify_value(io, 0x78, value >> 8, status->budget_raw >> 8);
}

static int read_status(struct tmi_io *io, const struct tmi_board *board,
		       struct tmi_status *status, bool settings, bool all_ports)
{
	unsigned int raw, port, channel;
	int ret;

	io->stage = "status";
	ret = read_settings(io, board, status, settings);
	if (ret)
		return ret;
	ret = read_reg(io, 0x1c, &status->powered);
	if (ret)
		return ret;
	ret = read_reg(io, 0x1d, &status->good);
	if (ret)
		return ret;
	ret = read_word(io, 0x89, &raw);
	if (ret)
		return ret;
	status->input_mv = voltage_mv(raw);
	for (port = 0; port < board->ports; port++) {
		channel = board->port_map[port] - 1;
		if (!all_ports && !(status->powered & status->good & (1U << channel)))
			continue;
		ret = read_reg(io, 0x14 + channel, &status->port_state[port]);
		if (ret)
			return ret;
	}
	return 0;
}

static int read_port_adc(struct tmi_io *io, unsigned int channel,
			 unsigned int *current_raw, unsigned int *port_mv)
{
	unsigned int raw;
	int ret;

	ret = read_word(io, 0x33 + 4 * channel, current_raw);
	if (ret)
		return ret;
	ret = read_word(io, 0x35 + 4 * channel, &raw);
	if (!ret)
		*port_mv = voltage_mv(raw);
	return ret;
}

static int read_measurements(struct tmi_io *io, const struct tmi_board *board,
			     struct tmi_measurements *measurements)
{
	struct tmi_measurements sample = { 0 };
	unsigned int port, channel;
	int ret = read_reg(io, 0x00, &sample.summary);

	if (ret)
		return ret;
	for (port = 0; port < board->ports; port++) {
		channel = board->port_map[port] - 1;
		ret = read_port_adc(io, channel, &sample.current_raw[port], &sample.voltage_mv[port]);
		if (ret)
			return ret;
	}
	*measurements = sample;
	return 0;
}

int tmi_read_status(struct tmi_io *io, const struct tmi_board *board,
		    struct tmi_status *status, struct tmi_measurements *measurements)
{
	struct tmi_status sample = { 0 };
	int ret = read_status(io, board, &sample, measurements != NULL, measurements != NULL);

	if (!ret && measurements)
		ret = read_measurements(io, board, measurements);
	if (!ret)
		*status = sample;
	return ret;
}

static unsigned int power_mw(unsigned int mv, unsigned int ua)
{
	return (uint64_t)mv * ua / 1000000U;
}

static struct tmi_power_reading read_port_power(struct tmi_io *io, const struct tmi_board *board,
					       const struct tmi_status *status, unsigned int port)
{
	unsigned int channel = board->port_map[port] - 1;
	unsigned int bit = 1U << channel;
	struct tmi_power_reading reading = { 0 };
	struct tmi_pd_status pd;
	unsigned int current_raw, port_mv, step_ua = 1956;

	if (!((status->powered | status->good) & bit))
		return (struct tmi_power_reading){ .valid = true };
	if (!(status->powered & status->good & bit) || tmi_port_mode(status, channel) == 0)
		return reading;

	if (status->class4plus & bit) {
		/* Enable permits extended classification; the PD class selects the range. */
		pd = tmi_port_pd_status(board, status, port);
		if (!pd.class_name)
			return reading;
		if (!strcmp(pd.class_name, "4+"))
			step_ua = 3912;
	}
	if (read_port_adc(io, channel, &current_raw, &port_mv))
		return reading;

	/* The factory ADC word carries four fractional bits for current. */
	reading.valid = true;
	reading.current_ua = current_raw * step_ua / 16;
	reading.power_mw = power_mw(port_mv, reading.current_ua);
	return reading;
}

void tmi_read_power(struct tmi_io *io, const struct tmi_board *board,
		    const struct tmi_status *status, struct tmi_power_sample *sample)
{
	unsigned int port;

	*sample = (struct tmi_power_sample){ .total.valid = true };
	for (port = 0; port < board->ports; port++) {
		sample->ports[port] = read_port_power(io, board, status, port);
		sample->total.valid &= sample->ports[port].valid;
		sample->total.current_ua += sample->ports[port].current_ua;
	}
	/* Match the factory total: V54 multiplied by the sum of port currents. */
	sample->total.power_mw = power_mw(status->input_mv, sample->total.current_ua);
}

int tmi_poll_status(struct tmi_io *io, const struct tmi_board *board,
		    struct tmi_status *status, bool debug)
{
	struct tmi_status sample = { 0 };
	unsigned int i;
	uint8_t event;
	int ret;

	/* Only the owning daemon consumes the clear-on-read aliases. Never
	 * retry these reads in the transport: a failed transfer may have cleared
	 * the latch already. Keep every successful read across later failures.
	 */
	io->stage = "events";
	for (i = 0; i < TMI_EVENTS; i++) {
		ret = read_reg(io, 0x03 + 2 * i, &event);
		if (ret)
			return ret;
		io->pending_events[i] |= event;
	}
	ret = read_status(io, board, &sample, true, debug);
	if (ret)
		return ret;
	memcpy(sample.events, io->pending_events, sizeof(sample.events));
	memset(io->pending_events, 0, sizeof(io->pending_events));
	*status = sample;
	return 0;
}
