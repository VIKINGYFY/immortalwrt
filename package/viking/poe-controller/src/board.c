/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include "backend.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uci.h>
#include <unistd.h>

#define DT_BASE "/sys/firmware/devicetree/base"
#define PROFILE_DIR "/usr/share/poe-controller/boards/"

static int parse_uint(const char *value, unsigned int min, unsigned int max,
		      unsigned int *result)
{
	unsigned long n;
	char *end;

	if (!value || *value < '0' || *value > '9')
		return -EINVAL;
	errno = 0;
	n = strtoul(value, &end, 0);
	if (errno || *end || n < min || n > max)
		return -EINVAL;
	*result = n;
	return 0;
}

static int copy_option(struct uci_context *ctx, struct uci_section *section,
		       const char *name, char *dest, size_t size)
{
	struct uci_option *option = uci_lookup_option(ctx, section, name);

	if (!option)
		return 0;
	if (option->type != UCI_TYPE_STRING || strlen(option->v.string) >= size)
		return -EINVAL;
	strcpy(dest, option->v.string);
	return 0;
}

static int parse_addresses(struct uci_context *ctx, struct uci_section *section,
			   struct poe_board *board)
{
	struct uci_option *list = uci_lookup_option(ctx, section, "address");
	struct uci_element *item;
	unsigned int address, count = 0;
	unsigned int expected = board->backend == &rtl823x_backend ? board->channels / 4 : 1;

	if (!list || list->type != UCI_TYPE_LIST)
		return -EINVAL;
	uci_foreach_element(&list->v.list, item) {
		if (count >= expected || parse_uint(item->name, 0x08, 0x77, &address) ||
		    (count && address == board->addresses[0]))
			return -EINVAL;
		board->addresses[count++] = address;
	}
	board->controller_count = count;
	return count == expected ? 0 : -EINVAL;
}

static int parse_profile(struct uci_context *ctx, struct uci_section *section,
			 struct poe_board *board)
{
	static const struct {
		const char *id;
		const char *chip;
		const struct poe_backend *backend;
		unsigned int channels;
	} controllers[] = {
		{ "rtl823x", "RTL823x", &rtl823x_backend, 0 },
		{ "tmi7604r", "TMI7604R", &tmi760x_backend, 4 },
		{ "tmi7608r", "TMI7608R", &tmi760x_backend, 8 },
	};
	const char *controller = uci_lookup_option_string(ctx, section, "controller");
	struct uci_option *map;
	struct uci_element *port;
	unsigned int i, channel, seen = 0, magic;

	for (i = 0; controller && i < sizeof(controllers) / sizeof(controllers[0]); i++) {
		if (!strcmp(controller, controllers[i].id)) {
			board->chip = controllers[i].chip;
			board->backend = controllers[i].backend;
			break;
		}
	}
	if (!board->backend ||
	    copy_option(ctx, section, "i2c_node", board->i2c_node, sizeof(board->i2c_node)) ||
	    strncmp(board->i2c_node, DT_BASE "/", sizeof(DT_BASE)) ||
	    copy_option(ctx, section, "reset_chip", board->reset_chip, sizeof(board->reset_chip)) ||
	    copy_option(ctx, section, "reset_line", board->reset_line, sizeof(board->reset_line)) ||
	    (!!board->reset_line[0] != !!board->reset_chip[0]) ||
	    copy_option(ctx, section, "firmware", board->firmware, sizeof(board->firmware)) ||
	    copy_option(ctx, section, "link_led", board->link_led, sizeof(board->link_led)) ||
	    copy_option(ctx, section, "power_led", board->power_led, sizeof(board->power_led)) ||
	    (!!board->link_led[0] != !!board->power_led[0]) ||
	    (board->power_led[0] && !strcmp(board->link_led, board->power_led)) ||
	    strspn(board->link_led, "abcdefghijklmnopqrstuvwxyz") != strlen(board->link_led) ||
	    strspn(board->power_led, "abcdefghijklmnopqrstuvwxyz") != strlen(board->power_led))
		return -EINVAL;

	if (parse_uint(uci_lookup_option_string(ctx, section, "channels"), 4, POE_MAX_PORTS,
		       &board->channels) ||
	    (board->channels != 4 && board->channels != 8) ||
	    (controllers[i].channels && controllers[i].channels != board->channels) ||
	    parse_addresses(ctx, section, board) ||
	    parse_uint(uci_lookup_option_string(ctx, section, "first_port"), 0, 9, &board->first_port) ||
	    parse_uint(uci_lookup_option_string(ctx, section, "budget_mw"), 1, UINT32_MAX / 1000U,
		       &board->budget_mw))
		return -EINVAL;

	if (board->firmware[0]) {
		if (strncmp(board->firmware, "/lib/firmware/", sizeof("/lib/firmware/") - 1) ||
		    parse_uint(uci_lookup_option_string(ctx, section, "firmware_size"), 4,
			       POE_I2C_MAX_MESSAGE - 1, &board->firmware_size) ||
		    parse_uint(uci_lookup_option_string(ctx, section, "firmware_magic"), 0, UINT32_MAX, &magic))
			return -EINVAL;
		board->firmware_magic = magic;
	}

	map = uci_lookup_option(ctx, section, "port_map");
	if (!map || map->type != UCI_TYPE_LIST)
		return -EINVAL;
	uci_foreach_element(&map->v.list, port) {
		if (board->ports >= board->channels ||
		    parse_uint(port->name, 1, board->channels, &channel) ||
		    (seen & (1U << (channel - 1))))
			return -EINVAL;
		board->port_map[board->ports++] = channel;
		seen |= 1U << (channel - 1);
	}
	return board->ports && board->first_port + board->ports <= 10 ? 0 : -EINVAL;
}

static int load_profile(FILE *file, struct poe_board *board)
{
	struct uci_context *ctx = uci_alloc_context();
	struct uci_package *package = NULL;
	struct uci_section *section;
	int ret = -EINVAL;

	if (!ctx)
		return -ENOMEM;
	if (!uci_import(ctx, file, "poe-board", &package, true)) {
		section = uci_lookup_section(ctx, package, "main");
		if (section && !strcmp(section->type, "board"))
			ret = parse_profile(ctx, section, board);
	}
	uci_free_context(ctx);
	return ret;
}

int poe_load_board(struct poe_board *board)
{
	char compatibles[512], path[sizeof(PROFILE_DIR) + sizeof(board->compatible)];
	const char *name;
	ssize_t size;
	size_t offset, len;
	int fd, ret;
	FILE *file;

	fd = open(DT_BASE "/compatible", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	size = read(fd, compatibles, sizeof(compatibles));
	ret = errno;
	close(fd);
	if (size < 0)
		return -ret;
	if (!size || compatibles[size - 1])
		return -EINVAL;

	for (offset = 0; offset < (size_t)size; offset += len + 1) {
		name = compatibles + offset;
		len = strlen(name);
		if (!len || len >= sizeof(board->compatible) ||
		    strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789,._-") != len ||
		    !strcmp(name, ".") || !strcmp(name, ".."))
			continue;
		snprintf(path, sizeof(path), "%s%s", PROFILE_DIR, name);
		file = fopen(path, "re");
		if (!file) {
			if (errno != ENOENT)
				return -errno;
			continue;
		}
		ret = load_profile(file, board);
		fclose(file);
		if (!ret)
			memcpy(board->compatible, name, len + 1);
		return ret;
	}
	return -ENOENT;
}
