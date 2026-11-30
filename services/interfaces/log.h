/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Generic log sink interface
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * A Log interface is implemented by a log sink, a service accepting log messages and doing something useful with
 * them: formatting and writing them to a stream (log-stream), buffering and routing them to other sinks
 * (log-router), storing them, sending them over a network. Sinks may be chained, a sink may forward messages
 * to other Log interfaces.
 *
 * A message is not formatted by the producer. It consists of a timestamp, a severity level, a module name,
 * a printf-like format string and its parameters serialized as CBOR. Formatting is deferred to the sink which
 * actually needs the text, a sink which only stores or forwards messages never formats them. Producers usually do
 * not call the interface directly, they use u_log() which serializes its variadic arguments according to the format
 * string.
 *
 * The module name and the format string must be stored statically for the whole firmware lifetime (string
 * literals). Sinks may keep the pointers instead of copying the strings. The timestamp and the serialized parameters
 * are valid only during the call, a sink keeping the message must copy them.
 *
 * The timestamp is taken by the producer when the message is created and is always UTC (time since the Unix epoch).
 * Sinks never replace it with the time of reception, buffered messages keep their original time.
 *
 * log() may block for the time needed to accept the message (eg. writing it to a stream), it never waits for
 * a resource indefinitely. If the message cannot be accepted, it is dropped. Delivery is best effort. Implementations
 * are responsible for locking, the interface may be used from multiple tasks concurrently. It must not be called
 * from an interrupt context. An implementation must not log through the interface it implements (directly or by
 * calling u_log() in the log() path) to avoid recursion.
 *
 * See doc/interfaces/log.md for the parameter serialization format.
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <time.h>


typedef enum {
	/** The message was accepted. */
	LOG_RET_OK = 0,
	/** A generic failure not covered by a more specific code. */
	LOG_RET_FAILED,
	/** A NULL pointer was given as the instance, the module name or the format string. */
	LOG_RET_NULL,
	/** The serialized parameters are malformed (detected only by sinks which parse them). */
	LOG_RET_BAD_ARG,
	/** There is no space to accept the message, it was dropped. */
	LOG_RET_NOMEM,
} log_ret_t;

/** Message severity in ascending order. */
enum log_level {
	LOG_LEVEL_TRACE = 0,
	LOG_LEVEL_DEBUG,
	LOG_LEVEL_INFO,
	LOG_LEVEL_WARNING,
	LOG_LEVEL_ERROR,
	LOG_LEVEL_CRITICAL,
	LOG_LEVEL_ASSERT,
};

/** Level names indexed by enum log_level, materialize as `static const char *const names[] = LOG_LEVEL_NAMES;` */
#define LOG_LEVEL_NAMES { "TRACE", "DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL", "ASSERT" }


typedef struct log Log;

struct log_vmt {
	/**
	 * @brief Log a message
	 *
	 * @param self Log interface instance
	 * @param time Time the message was created, UTC. NULL if the time is not known.
	 * @param level Message severity
	 * @param module Name of the module the message originates from, static storage
	 * @param fmt printf-like format string, static storage
	 * @param args Parameters of @p fmt serialized as a sequence of CBOR items (see doc/interfaces/log.md), valid
	 *             only during the call. NULL if @p fmt has no parameters.
	 * @param args_len Length of @p args in bytes, 0 if @p args is NULL
	 * @return LOG_RET_NULL if @p self, @p module or @p fmt is NULL, LOG_RET_BAD_ARG if the sink detected malformed
	 *         @p args, LOG_RET_NOMEM if the message was dropped for lack of space, LOG_RET_FAILED if it was not
	 *         accepted for another reason or LOG_RET_OK otherwise.
	 */
	log_ret_t (*log)(Log *self, const struct timespec *time, enum log_level level, const char *module,
	                 const char *fmt, const void *args, size_t args_len);
};

struct log {
	const struct log_vmt *vmt;
	void *parent;
};
