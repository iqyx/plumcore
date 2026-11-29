/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Log message router with a circular buffer
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * LogRouter implements the Log interface. Messages are stored verbatim (level, time, module, format string pointers
 * and the serialized parameters) in a statically allocated circular buffer, the oldest messages are overwritten when
 * it is full. log() only copies the message, it never blocks on a sink.
 *
 * Downstream Log interfaces (sinks) are attached with log_router_add_sink(). Each sink is served by its own task
 * forwarding the buffered messages at the pace the sink accepts them, starting with the oldest message still in the
 * buffer. A slow sink falling behind by more than the buffer holds skips the overwritten messages (it is told how
 * many with a warning message), it never slows down the producers or the other sinks.
 */

#pragma once

#include <stdint.h>
#include <stddef.h>

#include <main.h>

#include <interfaces/log.h>


#define LOG_ROUTER_SINK_TASK_STACK (configMINIMAL_STACK_SIZE + 256)
#define LOG_ROUTER_SINK_TASK_PRIORITY (tskIDLE_PRIORITY + 1)

typedef enum {
	LOG_ROUTER_RET_OK = 0,
	LOG_ROUTER_RET_FAILED,
	LOG_ROUTER_RET_NULL,
	LOG_ROUTER_RET_NOMEM,
} log_router_ret_t;


/* Header of a message stored in the circular buffer, followed by the serialized parameters. */
struct log_router_header {
	int64_t sec;
	uint32_t nsec;
	const char *module;
	const char *fmt;
	uint16_t args_len;
	uint8_t level;
	uint8_t flags;
};

#define LOG_ROUTER_HEADER_TIME 0x01


typedef struct log_router LogRouter;

struct log_router_sink {
	LogRouter *router;
	Log *log;
	struct log_router_sink *next;
	TaskHandle_t task;

	/* Position and sequence number of the next message to forward. */
	size_t pos;
	uint32_t seq;

	/* Copy of the message being forwarded, it may be overwritten in the circular buffer meanwhile. */
	struct log_router_header header;
	uint8_t args[CONFIG_SERVICE_LOG_ROUTER_MESSAGE_SIZE];
};

struct log_router {
	/* Log interface instance */
	Log log;

	/* Singly linked list of the attached sinks. */
	struct log_router_sink *sinks;

	/* Positions of the oldest message and of the free space, bytes used. */
	size_t tail;
	size_t head;
	size_t used;

	/* Sequence numbers of the oldest message and of the next message to be written. */
	uint32_t tail_seq;
	uint32_t head_seq;

	uint8_t buf[CONFIG_SERVICE_LOG_ROUTER_BUFFER_SIZE];
};


log_router_ret_t log_router_init(LogRouter *self);

/**
 * @brief Attach a sink
 *
 * Allocates the sink state and starts a task forwarding the buffered messages to @p log, beginning with the oldest
 * message in the buffer.
 *
 * @param self LogRouter instance
 * @param log Log interface to forward the messages to
 * @return LOG_ROUTER_RET_NULL if any argument is NULL, LOG_ROUTER_RET_NOMEM if the sink state cannot be allocated,
 *         LOG_ROUTER_RET_FAILED if the task cannot be created or LOG_ROUTER_RET_OK otherwise.
 */
log_router_ret_t log_router_add_sink(LogRouter *self, Log *log);
