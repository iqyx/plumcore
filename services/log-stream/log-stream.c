/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Log sink writing formatted messages to a stream
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <stdint.h>
#include <string.h>

#include <main.h>

#include <interfaces/log.h>
#include <interfaces/stream.h>

#include "log-format.h"
#include "log-stream.h"


#define LOG_STREAM_LOCK_TIMEOUT_MS 100

static const struct log_vmt log_stream_log_vmt;


log_stream_ret_t log_stream_init(LogStream *self, const struct log_stream_conf *conf) {
	if (u_assert(self != NULL) ||
	    u_assert(conf != NULL)) {
		return LOG_STREAM_RET_NULL;
	}
	memset(self, 0, sizeof(LogStream));
	memcpy(&self->conf, conf, sizeof(struct log_stream_conf));

	self->log.vmt = &log_stream_log_vmt;
	self->log.parent = self;

	return LOG_STREAM_RET_OK;
}


log_stream_ret_t log_stream_start(LogStream *self) {
	if (u_assert(self != NULL) ||
	    u_assert(self->conf.stream != NULL)) {
		return LOG_STREAM_RET_NULL;
	}

	self->lock = xSemaphoreCreateMutex();
	if (self->lock == NULL) {
		return LOG_STREAM_RET_FAILED;
	}

	return LOG_STREAM_RET_OK;
}


static log_ret_t log_stream_log(Log *log, const struct timespec *time, enum log_level level, const char *module,
                                const char *fmt, const void *args, size_t args_len) {
	if (log == NULL || module == NULL || fmt == NULL) {
		return LOG_RET_NULL;
	}
	LogStream *self = (LogStream *)log->parent;

	/* Not started yet. */
	if (self->lock == NULL) {
		return LOG_RET_FAILED;
	}

	if (xSemaphoreTake(self->lock, pdMS_TO_TICKS(LOG_STREAM_LOCK_TIMEOUT_MS)) != pdTRUE) {
		return LOG_RET_FAILED;
	}
	log_format_ret_t ret = log_format_render(self->conf.stream, time, level, module, fmt, args, args_len);
	xSemaphoreGive(self->lock);

	switch (ret) {
		case LOG_FORMAT_RET_OK:
			return LOG_RET_OK;
		case LOG_FORMAT_RET_BAD_ARG:
			return LOG_RET_BAD_ARG;
		default:
			return LOG_RET_FAILED;
	}
}


static const struct log_vmt log_stream_log_vmt = {
	.log = log_stream_log,
};
