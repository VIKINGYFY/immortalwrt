/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef POE_CONTROLLER_H
#define POE_CONTROLLER_H

#include <stdbool.h>
#include <stdint.h>

#define POE_MAX_PORTS 8
#define POE_MAX_CONTROLLERS 2
#define TMI760X_EVENTS 9
#define POE_I2C_MAX_MESSAGE 8192

struct poe_backend;

struct poe_board {
	char compatible[80];
	const char *chip;
	char i2c_node[256];
	unsigned int addresses[POE_MAX_CONTROLLERS];
	unsigned int controller_count;
	unsigned int channels;
	unsigned int ports;
	unsigned int budget_mw;
	uint8_t port_map[POE_MAX_PORTS]; /* LAN number -> one-based PSE channel */
	unsigned int first_port;
	const struct poe_backend *backend;
	char link_led[16];
	char power_led[16];
	char reset_chip[32];
	char reset_line[32];
	char firmware[256];
	unsigned int firmware_size;
	uint32_t firmware_magic;
};

struct poe_io {
	void *ctx;
	int fd, reset_fd;
	unsigned int address;
	const char *device;
	int (*read)(void *ctx, uint8_t reg, uint8_t *value);
	int (*read_once)(void *ctx, uint8_t reg, uint8_t *value);
	int (*write)(void *ctx, uint8_t reg, uint8_t value);
	void (*delay)(void *ctx, unsigned int ms);
	const char *stage;
	int failed_reg; /* -1 when the failing stage has not accessed a register. */
	const char *operation;
	uint8_t expected;
	uint8_t actual;
	bool shutdown_required;
	/* Preserve consumed events until a complete sample can be delivered. */
	uint8_t pending_events[TMI760X_EVENTS];
};

struct poe_policy {
	uint8_t mask;
	bool enabled;
	bool class4plus;
	bool debug;
};

struct poe_status {
	uint8_t modes[2];
	uint8_t detect;
	uint8_t classify;
	uint8_t disconnect;
	uint8_t class4plus;
	unsigned int budget_raw;
	uint8_t powered;
	uint8_t good;
	uint8_t events[TMI760X_EVENTS];
	uint8_t port_state[POE_MAX_PORTS];
	unsigned int input_mv;
};

struct poe_power_reading {
	bool valid;
	unsigned int current_ua;
	unsigned int power_mw;
};

struct poe_power_sample {
	struct poe_power_reading total;
	struct poe_power_reading ports[POE_MAX_PORTS];
};

struct poe_pd_status {
	const char *protocol;
	const char *class_name;
};

static inline unsigned int poe_port_mode(const struct poe_status *status, unsigned int channel)
{
	return (status->modes[channel / 4] >> (2 * (channel % 4))) & 3;
}

static inline uint8_t poe_board_mask(const struct poe_board *board)
{
	uint8_t mask = 0;
	unsigned int port;

	for (port = 0; port < board->ports; port++)
		mask |= 1U << (board->port_map[port] - 1);
	return mask;
}

#endif
