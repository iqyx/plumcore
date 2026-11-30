/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Log sink writing formatted messages to a stream
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * LogStream implements the Log interface. Each message is formatted by the default formatter (log-format.h) and
 * written directly to the configured Stream. Messages are not buffered, log() returns after the whole message is
 * written. Concurrent messages are serialized, they are never interleaved in the output.
 */

#pragma once

#include <stdint.h>

#include <main.h>

#include <interfaces/log.h>
#include <interfaces/stream.h>


typedef enum {
	LOG_STREAM_RET_OK = 0,
	LOG_STREAM_RET_FAILED,
	LOG_STREAM_RET_NULL,
} log_stream_ret_t;


struct log_stream_conf {
	/** Stream to write the formatted messages to. */
	Stream *stream;
};


typedef struct log_stream LogStream;

struct log_stream {
	struct log_stream_conf conf;

	SemaphoreHandle_t lock;

	/* Log interface instance */
	Log log;
};


log_stream_ret_t log_stream_init(LogStream *self, const struct log_stream_conf *conf);
log_stream_ret_t log_stream_start(LogStream *self);
