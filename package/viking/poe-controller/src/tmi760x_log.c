/* SPDX-License-Identifier: GPL-2.0-only */
#include "log.h"
#include "tmi760x_regs.h"
#include "log_sink.h"

#include <stdio.h>
#include <string.h>
#include <syslog.h>

/* Event definitions: TMI7604R V1.3 / TMI7608R V0.3, pp.16-23. */
enum {
	EV_PGOOD = 0, EV_DETECTION = 2,
	EV_OVERCURRENT = 4, EV_DISCONNECT = 5, EV_STARTUP = 6,
	EV_CURRENT_LIMIT = 7, EV_SUPPLY = 8,
};

static void fault_reason(uint8_t faults, char *text, size_t size)
{
	snprintf(text, size, "%s%s%s", (faults & 1) ? "overcurrent" : "",
		 (faults & 2) ? ((faults & 1) ? ",startup-timeout" : "startup-timeout") : "",
		 (faults & 4) ? ((faults & 3) ? ",current-limit" : "current-limit") : "");
}

void tmi760x_log_policy(const struct poe_board *board, const struct poe_policy *policy,
		    const char *action)
{
	char ports[64] = "";
	unsigned int p;
	size_t used = 0;

	for (p = 0; p < board->ports; p++)
		if (policy->mask & (1U << (board->port_map[p] - 1)))
			used += snprintf(ports + used, sizeof(ports) - used,
					 "%sLAN%u", used ? "," : "", p + 1);
	poe_log_message(LOG_INFO, "PoE %s: switch=%s, ports=%s, Class4+=%s",
		       action, policy->enabled ? "enabled" : "disabled", used ? ports : "none",
		       policy->class4plus ? "enabled" : "disabled");
}

void tmi760x_log_ports_off(const struct poe_board *board, struct poe_log *log,
		       uint8_t mask, const char *reason)
{
	unsigned int p, bit;

	/* Called only after the corresponding outputs were confirmed off. */
	for (p = 0; p < board->ports; p++) {
		bit = 1U << (board->port_map[p] - 1);
		if (!(mask & bit))
			continue;
		if ((log->previous.powered | log->previous.good) & bit)
			poe_log_message(LOG_INFO, "LAN%u power off: reason=%s", p + 1, reason);
		memset(&log->ports[p], 0, sizeof(log->ports[p]));
	}
	log->previous.powered &= ~mask;
	log->previous.good &= ~mask;
	log->detection_events &= ~mask;
}

void tmi760x_log_status(const struct poe_board *board, struct poe_log *log,
		    const struct poe_status *now, bool debug)
{
	const struct poe_status *old = &log->previous;
	unsigned int p, channel, bit, mode, i;
	bool debug_start = debug && !log->debug;

	if (debug && (debug_start || !log->initialized || memcmp(old->modes, now->modes, sizeof(now->modes)) ||
	    old->detect != now->detect || old->classify != now->classify ||
	    old->disconnect != now->disconnect || old->class4plus != now->class4plus ||
	    old->budget_raw != now->budget_raw))
		poe_log_message(LOG_DEBUG, "hardware: modes=0x%02x/0x%02x detect=0x%02x classify=0x%02x class4plus=0x%02x budget=0x%04x disconnect=0x%02x",
		       now->modes[0], now->modes[1], now->detect, now->classify,
		       now->class4plus, now->budget_raw, now->disconnect);
	if (debug) {
		/* Empty and non-PD ports repeatedly complete detection. */
		if (debug_start)
			log->detection_events = 0;
		for (p = 0; p < board->ports; p++) {
			channel = board->port_map[p] - 1;
			bit = 1U << channel;
			if (old->port_state[p] != now->port_state[p] ||
			    poe_port_mode(old, channel) != poe_port_mode(now, channel) ||
			    (((old->powered ^ now->powered) | (old->good ^ now->good) |
			      (old->detect ^ now->detect) | (old->classify ^ now->classify)) & bit))
				log->detection_events &= ~bit;
		}
		for (i = 0; i < TMI760X_EVENTS; i++)
			if (now->events[i] && (i != EV_DETECTION ||
			    (now->events[i] & ~log->detection_events)))
				poe_log_message(LOG_DEBUG, "event: register=0x%02x value=0x%02x", 0x03 + 2 * i, now->events[i]);
		log->detection_events |= now->events[EV_DETECTION];
	}
	if (now->events[EV_SUPPLY] & ~log->supply_events) {
		if ((now->events[EV_SUPPLY] & ~log->supply_events) & 0x80)
			poe_log_message(LOG_WARNING, "PoE controller reports a thermal shutdown event");
		if ((now->events[EV_SUPPLY] & ~log->supply_events) & 0x7f)
			poe_log_message(LOG_WARNING, "PoE controller reports a supply event: cause=unconfirmed");
		log->supply_events |= now->events[EV_SUPPLY];
	}
	if (log->supply_events && !now->events[EV_SUPPLY] && now->powered &&
	    now->powered == now->good && now->input_mv >= TMI760X_INPUT_MIN_MV &&
	    now->input_mv <= TMI760X_INPUT_MAX_MV) {
		poe_log_message(LOG_NOTICE, "PoE supply event cleared: input voltage in range, active outputs report power-good");
		log->supply_events = 0;
	}
	for (p = 0; p < board->ports; p++) {
		struct tmi760x_port_log *port = &log->ports[p];
		struct poe_pd_status pd = tmi760x_port_pd_status(board, now, p);
		const char *class_name = pd.class_name ? pd.class_name : "unconfirmed";
		bool was_on, was_good, on, good, disconnected, lost, automatic;
		uint8_t faults;
		char reason[64];

		channel = board->port_map[p] - 1;
		bit = 1U << channel;
		mode = poe_port_mode(now, channel);
		was_on = port->initialized && (old->powered & bit);
		was_good = port->initialized && (old->good & bit);
		on = now->powered & bit;
		good = now->good & bit;
		disconnected = now->events[EV_DISCONNECT] & bit;
		lost = was_on && (!on || disconnected);
		automatic = tmi760x_port_auto_detect(now, channel);
		faults = (!!(now->events[EV_OVERCURRENT] & bit)) |
			 (!!(now->events[EV_STARTUP] & bit) << 1) |
			 (!!(now->events[EV_CURRENT_LIMIT] & bit) << 2);
		if (faults)
			fault_reason(faults, reason, sizeof(reason));
		if (lost) {
			poe_log_message(faults ? LOG_WARNING : LOG_NOTICE, "LAN%u %s: reason=%s", p + 1,
				       on ? "power interruption observed; output is already on" :
				       good ? "output off; waiting for power-good to clear" : "power off",
			       faults ? reason : disconnected ? "DC-disconnect event" : "unconfirmed");
		} else if (!on && good && !was_good) {
			poe_log_message(LOG_NOTICE, "LAN%u output off; waiting for power-good to clear", p + 1);
		}
		if (!lost && was_on && on && good == was_good &&
		    (now->events[EV_PGOOD] & bit))
			poe_log_message(LOG_NOTICE, "LAN%u power-good change occurred between samples: current=%s",
			       p + 1, good ? "good" : "not-good");
		if ((faults & ~port->faults) && !lost)
			poe_log_message(LOG_WARNING, "LAN%u power fault reported: reason=%s, output=%s",
			       p + 1, reason, on ? "on" : "off");
		port->faults |= faults;
		if (!port->initialized || lost || poe_port_mode(old, channel) != mode ||
		    (!mode && !on && !good && ((old->powered | old->good) & bit)) ||
		    (((old->detect ^ now->detect) | (old->classify ^ now->classify)) & bit)) {
			if (!mode) {
				if (on || good)
					poe_log_message(LOG_WARNING, "LAN%u shutdown mode selected but output is not confirmed off", p + 1);
				else
					poe_log_message(LOG_INFO, "LAN%u PoE disabled", p + 1);
			} else if (!automatic) {
				poe_log_message(LOG_WARNING, "LAN%u automatic PoE detection is not active", p + 1);
			}
		}
		if (debug && automatic && !on && !good &&
		    (!port->initialized || was_on || was_good || !tmi760x_port_auto_detect(old, channel)))
			poe_log_message(LOG_DEBUG, "LAN%u awaiting PD detection", p + 1);
		/* A historical fault latch can coexist with a powered snapshot. Do
		 * not clear it in the same sample or repeat the fault every poll.
		 * Recovery need not coincide with a powered/PGOOD transition.
		 */
		if (port->faults && !faults && on && good) {
			poe_log_message(LOG_NOTICE, "LAN%u power recovered", p + 1);
			port->faults = 0;
		}
		if (on && (!was_on || lost || was_good != good)) {
			if (good) {
				poe_log_message(LOG_INFO, "LAN%u power on: negotiation=%s, class=%s, power-good=yes",
					       p + 1, automatic ? "completed" : "unconfirmed", class_name);
			} else {
				poe_log_message(was_good ? LOG_WARNING : LOG_INFO,
				       "LAN%u power %s: power-good=%s", p + 1,
					       was_good ? "unstable" : "starting", was_good ? "lost" : "pending");
			}
		} else if (pd.class_name && pd.class_name != tmi760x_port_pd_status(board, old, p).class_name) {
			poe_log_message(LOG_INFO, "LAN%u classification updated: class=%s", p + 1, class_name);
		}
		if (debug && (debug_start || !port->initialized || old->port_state[p] != now->port_state[p] ||
		    ((old->powered ^ now->powered) & bit) || ((old->good ^ now->good) & bit)))
			poe_log_message(LOG_DEBUG, "LAN%u: pse=%u state=0x%02x powered=%u good=%u",
				       p + 1, channel + 1, now->port_state[p], on, good);
		port->initialized = true;
	}
	log->previous = *now;
	log->initialized = true;
	log->debug = debug;
}
