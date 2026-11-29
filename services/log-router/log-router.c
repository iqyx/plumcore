/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Log message router with a circular buffer
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <main.h>

#include <interfaces/log.h>

#include <cbor.h>

#include "log-router.h"


_Static_assert(sizeof(struct log_router_header) + CONFIG_SERVICE_LOG_ROUTER_MESSAGE_SIZE <=
               CONFIG_SERVICE_LOG_ROUTER_BUFFER_SIZE, "a message must fit in the log router buffer");

static const struct log_vmt log_router_log_vmt;


/* Copy into the circular buffer at @p pos, wrapping around its end. Return the position following the data. */
static size_t ring_write(LogRouter *self, size_t pos, const void *data, size_t len) {
	size_t first = sizeof(self->buf) - pos;
	if (first > len) {
		first = len;
	}
	memcpy(&self->buf[pos], data, first);
	memcpy(&self->buf[0], (const uint8_t *)data + first, len - first);

	pos += len;
	if (pos >= sizeof(self->buf)) {
		pos -= sizeof(self->buf);
	}
	return pos;
}


/* Copy from the circular buffer at @p pos, wrapping around its end. Return the position following the data. */
static size_t ring_read(LogRouter *self, size_t pos, void *data, size_t len) {
	size_t first = sizeof(self->buf) - pos;
	if (first > len) {
		first = len;
	}
	memcpy(data, &self->buf[pos], first);
	memcpy((uint8_t *)data + first, &self->buf[0], len - first);

	pos += len;
	if (pos >= sizeof(self->buf)) {
		pos -= sizeof(self->buf);
	}
	return pos;
}


static size_t ring_skip(LogRouter *self, size_t pos, size_t len) {
	pos += len;
	if (pos >= sizeof(self->buf)) {
		pos -= sizeof(self->buf);
	}
	return pos;
}


log_router_ret_t log_router_init(LogRouter *self) {
	if (self == NULL) {
		return LOG_ROUTER_RET_NULL;
	}
	memset(self, 0, sizeof(LogRouter));

	self->log.vmt = &log_router_log_vmt;
	self->log.parent = self;

	return LOG_ROUTER_RET_OK;
}


/* Fetch the next message for the sink. Return false if there is none, the number of skipped messages is returned
 * in @p dropped. Called from the sink task. */
static bool log_router_fetch(LogRouter *self, struct log_router_sink *sink, uint32_t *dropped) {
	bool found = false;
	*dropped = 0;

	taskENTER_CRITICAL();
	/* The sink fell behind, its messages were overwritten. Continue with the oldest one. */
	if ((int32_t)(sink->seq - self->tail_seq) < 0) {
		*dropped = self->tail_seq - sink->seq;
		sink->seq = self->tail_seq;
		sink->pos = self->tail;
	}
	if (sink->seq != self->head_seq) {
		sink->pos = ring_read(self, sink->pos, &sink->header, sizeof(struct log_router_header));
		sink->pos = ring_read(self, sink->pos, sink->args, sink->header.args_len);
		sink->seq++;
		found = true;
	}
	taskEXIT_CRITICAL();

	return found;
}


static void log_router_sink_task(void *p) {
	struct log_router_sink *sink = (struct log_router_sink *)p;
	LogRouter *self = sink->router;

	while (true) {
		ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

		uint32_t dropped = 0;
		while (log_router_fetch(self, sink, &dropped)) {
			struct timespec time = {
				.tv_sec = sink->header.sec,
				.tv_nsec = sink->header.nsec,
			};
			struct timespec *t = (sink->header.flags & LOG_ROUTER_HEADER_TIME) ? &time : NULL;

			if (dropped > 0) {
				uint8_t args[9];
				CborEncoder enc;
				cbor_encoder_init(&enc, args, sizeof(args), 0);
				cbor_encode_uint(&enc, dropped);
				sink->log->vmt->log(sink->log, t, LOG_LEVEL_WARNING, "log-router", "%u messages dropped", args,
				                    cbor_encoder_get_buffer_size(&enc, args));
			}

			sink->log->vmt->log(sink->log, t, (enum log_level)sink->header.level, sink->header.module,
			                    sink->header.fmt, (sink->header.args_len > 0) ? sink->args : NULL,
			                    sink->header.args_len);
		}
	}
}


log_router_ret_t log_router_add_sink(LogRouter *self, Log *log) {
	if (self == NULL || log == NULL) {
		return LOG_ROUTER_RET_NULL;
	}
	struct log_router_sink *sink = calloc(1, sizeof(struct log_router_sink));
	if (sink == NULL) {
		return LOG_ROUTER_RET_NOMEM;
	}
	sink->router = self;
	sink->log = log;

	/* Start with the oldest message in the buffer. */
	taskENTER_CRITICAL();
	sink->pos = self->tail;
	sink->seq = self->tail_seq;
	taskEXIT_CRITICAL();

	if (xTaskCreate(log_router_sink_task, "log-sink", LOG_ROUTER_SINK_TASK_STACK, (void *)sink,
	                LOG_ROUTER_SINK_TASK_PRIORITY, &sink->task) != pdPASS) {
		free(sink);
		return LOG_ROUTER_RET_FAILED;
	}

	/* The sink is fully initialised before it is visible to log(). */
	taskENTER_CRITICAL();
	sink->next = self->sinks;
	self->sinks = sink;
	taskEXIT_CRITICAL();

	xTaskNotifyGive(sink->task);

	return LOG_ROUTER_RET_OK;
}


static log_ret_t log_router_log(Log *log, const struct timespec *time, enum log_level level, const char *module,
                                const char *fmt, const void *args, size_t args_len) {
	if (log == NULL || module == NULL || fmt == NULL) {
		return LOG_RET_NULL;
	}
	LogRouter *self = (LogRouter *)log->parent;

	/* Oversized parameters are truncated, the formatter renders the incomplete ones as missing. */
	if (args == NULL) {
		args_len = 0;
	}
	if (args_len > CONFIG_SERVICE_LOG_ROUTER_MESSAGE_SIZE) {
		args_len = CONFIG_SERVICE_LOG_ROUTER_MESSAGE_SIZE;
	}

	struct log_router_header header = {
		.module = module,
		.fmt = fmt,
		.args_len = args_len,
		.level = level,
	};
	if (time != NULL) {
		header.sec = time->tv_sec;
		header.nsec = time->tv_nsec;
		header.flags |= LOG_ROUTER_HEADER_TIME;
	}
	size_t len = sizeof(struct log_router_header) + args_len;

	taskENTER_CRITICAL();
	/* Overwrite the oldest messages until the new one fits. */
	while (self->used + len > sizeof(self->buf)) {
		struct log_router_header oldest;
		ring_read(self, self->tail, &oldest, sizeof(struct log_router_header));
		size_t oldest_len = sizeof(struct log_router_header) + oldest.args_len;
		self->tail = ring_skip(self, self->tail, oldest_len);
		self->used -= oldest_len;
		self->tail_seq++;
	}
	self->head = ring_write(self, self->head, &header, sizeof(struct log_router_header));
	if (args_len > 0) {
		self->head = ring_write(self, self->head, args, args_len);
	}
	self->used += len;
	self->head_seq++;
	taskEXIT_CRITICAL();

	for (struct log_router_sink *sink = self->sinks; sink != NULL; sink = sink->next) {
		xTaskNotifyGive(sink->task);
	}

	return LOG_RET_OK;
}


static const struct log_vmt log_router_log_vmt = {
	.log = log_router_log,
};
