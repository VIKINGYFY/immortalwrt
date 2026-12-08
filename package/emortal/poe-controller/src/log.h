/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TMI760X_POE_LOG_H
#define TMI760X_POE_LOG_H

#include "poe.h"

struct tmi760x_port_log {
	bool initialized;
	uint8_t faults;
};

struct poe_log {
	struct poe_status previous;
	struct tmi760x_port_log ports[POE_MAX_PORTS];
	uint8_t supply_events;
	uint8_t detection_events;
	bool initialized;
	bool debug;
};

void tmi760x_log_status(const struct poe_board *board, struct poe_log *log,
		    const struct poe_status *now, bool debug);
void tmi760x_log_ports_off(const struct poe_board *board, struct poe_log *log,
		       uint8_t mask, const char *reason);
void tmi760x_log_policy(const struct poe_board *board, const struct poe_policy *policy,
		    const char *action);

#endif
