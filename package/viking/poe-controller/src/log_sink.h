/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TMI760X_POE_LOG_SINK_H
#define TMI760X_POE_LOG_SINK_H

#include <stdbool.h>

int poe_log_clear(void);
void poe_log_set_debug(bool debug);

void poe_log_message(int priority, const char *format, ...)
	__attribute__((format(printf, 2, 3)));

#endif
