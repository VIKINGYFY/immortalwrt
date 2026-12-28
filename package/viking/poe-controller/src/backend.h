/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef POE_BACKEND_H
#define POE_BACKEND_H

#include "log.h"

struct poe_backend {
	int (*prepare)(struct poe_io *io, const struct poe_board *board,
		       const struct poe_policy *policy);
	int (*configure)(struct poe_io *io, const struct poe_board *board,
			 const struct poe_policy *policy);
	int (*set_policy)(struct poe_io *io, const struct poe_board *board,
			  const struct poe_policy *old, const struct poe_policy *next);
	int (*sample)(struct poe_io *io, const struct poe_board *board, struct poe_status *status,
		      struct poe_power_sample *power, bool monitor, bool debug);
	int (*debug_status)(struct poe_io *io, const struct poe_board *board,
			    const struct poe_policy *policy);
	int (*check)(struct poe_io *io, const struct poe_board *board, const struct poe_policy *policy,
		     const struct poe_status *status, const struct poe_power_sample *power);
	void (*log_status)(const struct poe_board *board, struct poe_log *log,
			   const struct poe_status *status, bool debug);
	void (*log_policy)(const struct poe_board *board, const struct poe_policy *policy,
			   const char *action);
	void (*ports_off)(struct poe_io *io, const struct poe_board *board, struct poe_log *log,
			  uint8_t mask, const char *reason);
	struct poe_pd_status (*pd_status)(const struct poe_board *board,
					 const struct poe_status *status, unsigned int port);
	int (*stop)(struct poe_io *io, const struct poe_board *board);
};

extern const struct poe_backend tmi760x_backend;
extern const struct poe_backend rtl823x_backend;
int poe_load_board(struct poe_board *board);

#endif
