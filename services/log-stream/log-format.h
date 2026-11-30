/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Log message format string parser and default formatter
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/**
 * The parser splits a printf-like format string into literal text and conversion specifications. It is shared by
 * the code serializing the parameters and the code rendering them, so both agree on the parameter order.
 *
 * Supported conversions are %d, %i, %u, %x, %p, %s and %f with the '-' and '0' flags, a decimal field width and
 * a decimal precision. Length modifiers (hh, h, l, ll, j, z, t, L) are reported to the encoder which needs them to
 * fetch the variadic argument, the formatter ignores them as the CBOR item carries the actual width. Any other
 * conversion is reported as LOG_FORMAT_CONV_UNKNOWN.
 *
 * The default formatter renders a whole message including the timestamp, the level and the module name to
 * a Stream, coloured with ANSI escape sequences. It writes the message in pieces as it renders them, it uses no
 * message buffer.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <interfaces/log.h>
#include <interfaces/stream.h>


typedef enum {
	LOG_FORMAT_RET_OK = 0,
	LOG_FORMAT_RET_FAILED,
	/** End of the format string reached, no token returned. */
	LOG_FORMAT_RET_EOF,
	/** The serialized parameters are malformed, the message was rendered as far as possible. */
	LOG_FORMAT_RET_BAD_ARG,
} log_format_ret_t;

enum log_format_conv {
	/** Literal text, no parameter consumed. */
	LOG_FORMAT_CONV_TEXT = 0,
	/** %d, %i, a signed integer. */
	LOG_FORMAT_CONV_INT,
	/** %u, an unsigned integer. */
	LOG_FORMAT_CONV_UINT,
	/** %x, an unsigned integer in hexadecimal. */
	LOG_FORMAT_CONV_HEX,
	/** %p, a pointer value. */
	LOG_FORMAT_CONV_PTR,
	/** %s, a string. */
	LOG_FORMAT_CONV_STR,
	/** %f, a floating point number. */
	LOG_FORMAT_CONV_FLOAT,
	/** An unsupported conversion, it consumes a single parameter. */
	LOG_FORMAT_CONV_UNKNOWN,
};

enum log_format_length {
	LOG_FORMAT_LENGTH_NONE = 0,
	LOG_FORMAT_LENGTH_HH,
	LOG_FORMAT_LENGTH_H,
	LOG_FORMAT_LENGTH_L,
	LOG_FORMAT_LENGTH_LL,
	LOG_FORMAT_LENGTH_J,
	LOG_FORMAT_LENGTH_Z,
	LOG_FORMAT_LENGTH_T,
	LOG_FORMAT_LENGTH_BIG_L,
};

struct log_format_token {
	enum log_format_conv conv;

	/** The literal text or the whole conversion specification including '%'. */
	const char *text;
	size_t len;

	/** '-' flag, left-justify within the field. */
	bool left;
	/** '0' flag, pad with zeros instead of spaces. */
	bool zero;
	/** Minimum field width, 0 if not specified. */
	uint16_t width;
	/** Precision, -1 if not specified. */
	int16_t precision;
	/** Length modifier of the argument. */
	enum log_format_length length;
};


/**
 * @brief Parse the next token of a format string
 *
 * "%%" is returned as a literal "%".
 *
 * @param fmt Position in the format string, advanced past the returned token
 * @param tok The parsed token
 * @return LOG_FORMAT_RET_EOF at the end of the format string or LOG_FORMAT_RET_OK otherwise.
 */
log_format_ret_t log_format_next(const char **fmt, struct log_format_token *tok);

/**
 * @brief Render a log message to a stream
 *
 * Renders the message as "[time] LEVEL: module: message" followed by CR LF, the module part is omitted if
 * @p module is empty. Missing or mistyped parameters are
 * rendered as "?".
 *
 * @param out Stream to write to
 * @param time Time the message was created, UTC, NULL if not known
 * @param level Message severity
 * @param module Name of the originating module
 * @param fmt printf-like format string
 * @param args Parameters serialized as a sequence of CBOR items, NULL if none
 * @param args_len Length of @p args in bytes
 * @return LOG_FORMAT_RET_FAILED if writing to @p out failed, LOG_FORMAT_RET_BAD_ARG if @p args is malformed or
 *         LOG_FORMAT_RET_OK otherwise.
 */
log_format_ret_t log_format_render(Stream *out, const struct timespec *time, enum log_level level, const char *module,
                                   const char *fmt, const void *args, size_t args_len);
