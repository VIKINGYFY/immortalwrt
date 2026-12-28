/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include "log_sink.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define LOG_PATH "/var/log/poe-controller.log"
#define LOG_ROTATED_PATH "/var/log/poe-controller.log.1"
#define LOG_LOCK_PATH "/var/run/poe-controller-log.lock"
#define LOG_MAX_BYTES (128U * 1024U)

static bool debug_enabled;

static const char *priority_name(int priority)
{
	switch (priority) {
	case LOG_ERR: return "error";
	case LOG_WARNING: return "warning";
	case LOG_NOTICE: return "notice";
	case LOG_DEBUG: return "debug";
	default: return "info";
	}
}

/* Serialize clearing with writes and rotation, without taking the PSE lock. */
static int lock_log(void)
{
	int fd = open(LOG_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	int error;

	if (fd < 0)
		return -errno;
	while (flock(fd, LOCK_EX)) {
		if (errno == EINTR)
			continue;
		error = errno;
		close(fd);
		return -error;
	}
	return fd;
}

static int open_log(int flags, struct stat *st)
{
	int fd = open(LOG_PATH, flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
	int ret;

	if (fd < 0)
		return -errno;
	if (fstat(fd, st))
		ret = -errno;
	else if (S_ISREG(st->st_mode))
		return fd;
	else
		ret = -EINVAL;
	close(fd);
	return ret;
}

int poe_log_clear(void)
{
	struct stat st;
	int lock = lock_log(), fd, ret = 0;

	if (lock < 0)
		return lock;
	fd = open_log(O_WRONLY, &st);
	if (fd >= 0) {
		if (ftruncate(fd, 0))
			ret = -errno;
		close(fd);
	} else if (fd != -ENOENT) {
		ret = fd;
	}
	if (!ret && unlink(LOG_ROTATED_PATH) && errno != ENOENT)
		ret = -errno;
	close(lock);
	return ret;
}

void poe_log_set_debug(bool debug)
{
	debug_enabled = debug;
}

static int append_log(void)
{
	struct stat st;
	int flags = O_WRONLY | O_CREAT | O_APPEND;
	int fd = open_log(flags, &st);

	if (fd < 0 || st.st_size < LOG_MAX_BYTES)
		return fd;
	close(fd);
	if (rename(LOG_PATH, LOG_ROTATED_PATH))
		return -errno;
	return open_log(flags, &st);
}

static bool write_log(int priority, const char *message)
{
	char timestamp[32];
	struct timespec now;
	struct tm tm;
	int fd, lock, ret = -1;

	if (clock_gettime(CLOCK_REALTIME, &now) || !localtime_r(&now.tv_sec, &tm))
		return false;
	lock = lock_log();
	if (lock < 0)
		return false;
	fd = append_log();
	if (fd >= 0) {
		strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm);
		ret = dprintf(fd, "%s.%03ld [%s] %s\n", timestamp, now.tv_nsec / 1000000L,
			      priority_name(priority), message);
		close(fd);
	}
	close(lock);
	return ret >= 0;
}

void poe_log_message(int priority, const char *format, ...)
{
	char message[512];
	va_list ap;
	int ret;

	if (priority == LOG_DEBUG && !debug_enabled)
		return;
	va_start(ap, format);
	ret = vsnprintf(message, sizeof(message), format, ap);
	va_end(ap);
	if (ret >= 0 && !write_log(priority, message))
		syslog(priority, "%s", message);
}
