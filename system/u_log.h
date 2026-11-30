/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * System logging front end
 *
 * Copyright (c) 2015-2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * u_log() takes the current time from the configured Clock, serializes its variadic arguments according to
 * the format string and passes the message to a Log interface. Nothing is formatted here, see
 * doc/interfaces/log.md. system_log is the default Log interface, set by the port. Messages logged before it is set
 * are dropped.
 *
 * The format string must be a string literal (the Log interface keeps the pointer). The module name is still
 * prepended to the format string by U_LOG_MODULE_PREFIX(), the module argument of the Log interface is left empty.
 */

#pragma once

#include <stdint.h>

#include <interfaces/log.h>
#include <interfaces/clock.h>


/* Legacy message types, mapped directly to the log levels. */
#define LOG_TYPE_DEBUG LOG_LEVEL_DEBUG
#define LOG_TYPE_INFO LOG_LEVEL_INFO
#define LOG_TYPE_WARN LOG_LEVEL_WARNING
#define LOG_TYPE_ERROR LOG_LEVEL_ERROR
#define LOG_TYPE_CRIT LOG_LEVEL_CRITICAL
#define LOG_TYPE_ASSERT LOG_LEVEL_ASSERT

#define U_LOG_MODULE "\x1b[33m" "%s: " "\x1b[0m"
#define U_LOG_MODULE_PREFIX(x) U_LOG_MODULE x, MODULE_NAME

extern Log *system_log;


/**
 * @brief Log a message
 *
 * @param log Log interface to send the message to, the message is dropped if NULL
 * @param level Message severity
 * @param fmt printf-like format string literal, see log-format.h for the supported conversions
 * @return The result of the Log interface call, LOG_RET_NULL if @p log is NULL.
 */
log_ret_t u_log(Log *log, enum log_level level, const char *fmt, ...);

/**
 * @brief Set the clock used to timestamp messages
 *
 * @param clock Wall clock running in UTC, NULL to log without timestamps
 */
void u_log_set_clock(Clock *clock);
