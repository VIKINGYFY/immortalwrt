# SPDX-License-Identifier: GPL-2.0-only

CFLAGS ?= -O2
CFLAGS += -Wall -Wextra -Werror
LDLIBS += -luci
OBJECTS := main.o board.o tmi760x_regs.o tmi760x_driver.o rtl823x_driver.o tmi760x_log.o log_sink.o

.PHONY: compile install clean
compile: poe-controller

poe-controller: $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

$(OBJECTS): poe.h log.h log_sink.h
tmi760x_regs.o tmi760x_driver.o tmi760x_log.o: tmi760x_regs.h
main.o board.o tmi760x_regs.o tmi760x_driver.o rtl823x_driver.o: backend.h

install: compile
	install -d $(DESTDIR)/usr/sbin
	install -m 0755 poe-controller $(DESTDIR)/usr/sbin/poe-controller

clean:
	rm -f poe-controller $(OBJECTS)
