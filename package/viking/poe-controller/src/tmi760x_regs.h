/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TMI760X_POE_H
#define TMI760X_POE_H

#include "poe.h"

#define TMI760X_INPUT_MIN_MV 44000
#define TMI760X_INPUT_MAX_MV 57000

struct tmi760x_measurements {
	uint8_t summary;
	unsigned int current_raw[POE_MAX_PORTS];
	unsigned int voltage_mv[POE_MAX_PORTS];
};

static inline bool tmi760x_port_auto_detect(const struct poe_status *status, unsigned int channel)
{
	return poe_port_mode(status, channel) == 3 &&
	       (status->detect & status->classify & (1U << channel));
}

struct poe_pd_status tmi760x_port_pd_status(const struct poe_board *board,
				       const struct poe_status *status, unsigned int port);
int tmi760x_validate(const struct poe_board *board, const struct poe_policy *policy);
int tmi760x_initialize(struct poe_io *io, const struct poe_board *board,
		   const struct poe_policy *policy);
int tmi760x_set_policy(struct poe_io *io, const struct poe_board *board,
		   const struct poe_policy *old, const struct poe_policy *policy);
int tmi760x_disable(struct poe_io *io, const struct poe_board *board);
int tmi760x_check_policy_status(struct poe_io *io, const struct poe_board *board,
			    const struct poe_policy *policy, const struct poe_status *status);
int tmi760x_read_status(struct poe_io *io, const struct poe_board *board,
		    struct poe_status *status, struct tmi760x_measurements *measurements);
void tmi760x_read_power(struct poe_io *io, const struct poe_board *board,
		    const struct poe_status *status, struct poe_power_sample *sample);
int tmi760x_poll_status(struct poe_io *io, const struct poe_board *board,
		    struct poe_status *status, bool debug);

#endif
