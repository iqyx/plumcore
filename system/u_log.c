/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * System logging front end
 *
 * Copyright (c) 2015-2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

#include <interfaces/log.h>
#include <interfaces/clock.h>

#include <cbor.h>
#include <log-format.h>

#include "u_log.h"


#define U_LOG_ARGS_SIZE 128

Log *system_log = NULL;
static Clock *u_log_clock = NULL;


void u_log_set_clock(Clock *clock) {
	u_log_clock = clock;
}


static int64_t u_log_arg_int(const struct log_format_token *tok, va_list *ap) {
	switch (tok->length) {
		case LOG_FORMAT_LENGTH_HH:
			return (signed char)va_arg(*ap, int);
		case LOG_FORMAT_LENGTH_H:
			return (short)va_arg(*ap, int);
		case LOG_FORMAT_LENGTH_L:
			return va_arg(*ap, long);
		case LOG_FORMAT_LENGTH_LL:
			return va_arg(*ap, long long);
		case LOG_FORMAT_LENGTH_J:
			return va_arg(*ap, intmax_t);
		case LOG_FORMAT_LENGTH_Z:
			return (int64_t)va_arg(*ap, size_t);
		case LOG_FORMAT_LENGTH_T:
			return va_arg(*ap, ptrdiff_t);
		default:
			return va_arg(*ap, int);
	}
}


static uint64_t u_log_arg_uint(const struct log_format_token *tok, va_list *ap) {
	switch (tok->length) {
		case LOG_FORMAT_LENGTH_HH:
			return (unsigned char)va_arg(*ap, unsigned int);
		case LOG_FORMAT_LENGTH_H:
			return (unsigned short)va_arg(*ap, unsigned int);
		case LOG_FORMAT_LENGTH_L:
			return va_arg(*ap, unsigned long);
		case LOG_FORMAT_LENGTH_LL:
			return va_arg(*ap, unsigned long long);
		case LOG_FORMAT_LENGTH_J:
			return va_arg(*ap, uintmax_t);
		case LOG_FORMAT_LENGTH_Z:
			return va_arg(*ap, size_t);
		case LOG_FORMAT_LENGTH_T:
			return (uint64_t)va_arg(*ap, ptrdiff_t);
		default:
			return va_arg(*ap, unsigned int);
	}
}


/* Size of a CBOR item header for a length or a value of @p n. */
static size_t u_log_cbor_header_size(size_t n) {
	if (n < 24) {
		return 1;
	}
	if (n < 256) {
		return 2;
	}
	if (n < 65536) {
		return 3;
	}
	return 5;
}


/* Fetch the argument of a single conversion and encode it. A string is truncated to the space left. */
static CborError u_log_encode_arg(CborEncoder *enc, size_t avail, const struct log_format_token *tok, va_list *ap) {
	switch (tok->conv) {
		case LOG_FORMAT_CONV_INT:
			return cbor_encode_int(enc, u_log_arg_int(tok, ap));
		case LOG_FORMAT_CONV_UINT:
		case LOG_FORMAT_CONV_HEX:
			return cbor_encode_uint(enc, u_log_arg_uint(tok, ap));
		case LOG_FORMAT_CONV_PTR:
			return cbor_encode_uint(enc, (uintptr_t)va_arg(*ap, void *));
		case LOG_FORMAT_CONV_FLOAT: {
			double v = (tok->length == LOG_FORMAT_LENGTH_BIG_L) ? (double)va_arg(*ap, long double) : va_arg(*ap, double);
			/* Use the shorter single precision encoding if it represents the value exactly. */
			/** @todo The check is done in software (the FPU is single precision only), ~50-100 cycles per %f. */
			if ((double)(float)v == v) {
				return cbor_encode_float(enc, (float)v);
			}
			return cbor_encode_double(enc, v);
		}
		case LOG_FORMAT_CONV_STR: {
			const char *s = va_arg(*ap, const char *);
			if (s == NULL) {
				return cbor_encode_null(enc);
			}
			if (avail < 1) {
				return CborErrorOutOfMemory;
			}
			size_t len = strlen(s);
			size_t max = avail - u_log_cbor_header_size(avail);
			if (len > max) {
				len = max;
			}
			return cbor_encode_text_string(enc, s, len);
		}
		default:
			(void)va_arg(*ap, int);
			return cbor_encode_undefined(enc);
	}
}


log_ret_t u_log(Log *log, enum log_level level, const char *fmt, ...) {
	if (log == NULL || fmt == NULL) {
		return LOG_RET_NULL;
	}

	struct timespec now;
	struct timespec *time = NULL;
	if (u_log_clock != NULL && u_log_clock->vmt->get != NULL &&
	    u_log_clock->vmt->get(u_log_clock, &now) == CLOCK_RET_OK) {
		time = &now;
	}

	uint8_t args[U_LOG_ARGS_SIZE];
	CborEncoder enc;
	cbor_encoder_init(&enc, args, sizeof(args), 0);

	va_list ap;
	va_start(ap, fmt);
	const char *f = fmt;
	struct log_format_token tok;
	while (log_format_next(&f, &tok) == LOG_FORMAT_RET_OK) {
		if (tok.conv == LOG_FORMAT_CONV_TEXT) {
			continue;
		}
		/* Drop the item and the rest of the arguments if it does not fit, they are rendered as missing. */
		CborEncoder saved = enc;
		size_t avail = sizeof(args) - cbor_encoder_get_buffer_size(&enc, args);
		if (u_log_encode_arg(&enc, avail, &tok, &ap) != CborNoError) {
			enc = saved;
			break;
		}
	}
	va_end(ap);

	size_t len = cbor_encoder_get_buffer_size(&enc, args);
	return log->vmt->log(log, time, level, "", fmt, (len > 0) ? args : NULL, len);
}
