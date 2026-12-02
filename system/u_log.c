/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * System logging front end
 *
 * Copyright (c) 2015-2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

/*
 * u_log() is called from nearly every task and service, it runs in the caller context and on the caller stack. Its
 * stack frame is added to the stack requirement of every task which logs anything. The implementation is therefore
 * optimized for stack usage first and speed second, which explains a few unusual decisions:
 *
 * - Nothing is formatted here. The arguments are serialized as a sequence of CBOR items and passed together with
 *   the format string pointer to the Log interface. Formatting is deferred to the sink which actually needs the text,
 *   usually in its own task (see doc/interfaces/log.md).
 *
 * - CBOR is written directly, tinycbor is not used. The payload is a flat sequence of scalars, encoding a CBOR item
 *   header is trivial. tinycbor keeps an encoder state (copied for every argument to allow a rollback) and goes
 *   through several generic call levels per item. Dropping it cut the u_log() frame from 280 B to ~150 B and the
 *   estimated serialization time to roughly a third.
 *
 * - The format string is scanned here instead of using log_format_next() from log-stream. Only the conversion
 *   specifications are needed to fetch the arguments, literal text is skipped with strchr(). The scanner MUST accept
 *   exactly the same syntax as log_format_next() (flags '-' and '0', width, precision, a single length modifier),
 *   otherwise the formatter assigns the serialized items to wrong conversions.
 *
 * - Arguments are fetched in two widths only, int and long long. On the supported 32-bit targets long, size_t and
 *   ptrdiff_t are int sized, intmax_t is long long and long double is double. The static assert below catches
 *   a target where this does not hold. hh and h arguments are truncated as printf() does.
 *
 * - %f arguments are always promoted to double. The FPU is single precision only and a double -> float -> double
 *   round trip done in software is expensive. The exact single precision check is done on the double bit pattern
 *   instead: the value fits if the exponent is in the normal float range and the 29 least significant mantissa bits
 *   are zero. Such values are encoded as float32 to save space, others as float64. With CONFIG_U_LOG_FLOAT disabled
 *   the argument is consumed and encoded as undefined, it is rendered as missing.
 *
 * - The argument buffer is on the stack, its size (CONFIG_U_LOG_ARGS_SIZE) directly adds to every task. An analysis
 *   of all call sites showed that arguments of fixed size need 46 B at p99, the 64 B default covers nearly all of
 *   them. Only messages with long runtime strings (topics, AT responses, script errors) are affected. A message is
 *   never dropped for lack of space: strings are truncated to the space left, an item which does not fit is dropped
 *   together with all following arguments and the formatter renders them as missing.
 *
 * - The format string must be a string literal, sinks keep the pointer instead of copying it.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

#include "config.h"

#include <interfaces/log.h>
#include <interfaces/clock.h>

#include "u_log.h"


/* Only ll, j and L arguments are wider than int, the rest are fetched as int. */
_Static_assert(sizeof(long) == sizeof(int) && sizeof(size_t) == sizeof(int) && sizeof(ptrdiff_t) == sizeof(int) &&
               sizeof(intmax_t) == sizeof(long long) && sizeof(long double) == sizeof(double),
               "u_log() expects a 32-bit target");

#define CBOR_UINT 0x00
#define CBOR_NINT 0x20
#define CBOR_TEXT 0x60
#define CBOR_FLOAT32 0xfa
#define CBOR_FLOAT64 0xfb
#define CBOR_NULL 0xf6
#define CBOR_UNDEFINED 0xf7

Log *system_log = NULL;
static Clock *u_log_clock = NULL;


void u_log_set_clock(Clock *clock) {
	u_log_clock = clock;
}


/* Write the initial byte @p ib followed by the @p n least significant bytes of @p v, most significant first.
 * Return the position following the item or NULL if it does not fit. */
static uint8_t *u_log_put(uint8_t *p, uint8_t *end, uint8_t ib, uint64_t v, size_t n) {
	if ((size_t)(end - p) < n + 1) {
		return NULL;
	}
	*p++ = ib;
	while (n > 0) {
		n--;
		*p++ = v >> (8 * n);
	}
	return p;
}


/* Number of bytes following the initial byte to encode @p v as a CBOR item argument. */
static size_t u_log_arg_bytes(uint64_t v) {
	if (v < 24) {
		return 0;
	}
	if (v <= 0xff) {
		return 1;
	}
	if (v <= 0xffff) {
		return 2;
	}
	if (v <= 0xffffffff) {
		return 4;
	}
	return 8;
}


/* Write a CBOR item header of the major type @p mt with the argument @p v. */
static uint8_t *u_log_head(uint8_t *p, uint8_t *end, uint8_t mt, uint64_t v) {
	size_t n = u_log_arg_bytes(v);
	return u_log_put(p, end, mt | ((n == 0) ? v : 24u + __builtin_ctz(n)), v, n);
}


#if defined(CONFIG_U_LOG_FLOAT)
/* Encode a double, use the shorter single precision if it represents the value exactly. */
static uint8_t *u_log_double(uint8_t *p, uint8_t *end, double d) {
	uint64_t b;
	memcpy(&b, &d, sizeof(b));
	uint32_t sign = (b >> 63) << 31;
	int32_t e = (int32_t)((b >> 52) & 0x7ff) - 1023;

	/* Zero or a normal single precision number with the 29 least significant mantissa bits clear. */
	if ((b << 1) == 0) {
		return u_log_put(p, end, CBOR_FLOAT32, sign, 4);
	}
	if ((b & 0x1fffffff) == 0 && e >= -126 && e <= 127) {
		return u_log_put(p, end, CBOR_FLOAT32, sign | ((uint32_t)(e + 127) << 23) | ((b >> 29) & 0x7fffff), 4);
	}
	return u_log_put(p, end, CBOR_FLOAT64, b, 8);
}
#endif


/* Encode a string truncated to the space left, NULL as the null simple value. */
static uint8_t *u_log_str(uint8_t *p, uint8_t *end, const char *s) {
	if (s == NULL) {
		return u_log_put(p, end, CBOR_NULL, 0, 0);
	}
	size_t avail = end - p;
	size_t len = strnlen(s, avail);
	while (len > 0 && 1 + u_log_arg_bytes(len) + len > avail) {
		len--;
	}
	p = u_log_head(p, end, CBOR_TEXT, len);
	if (p == NULL) {
		return NULL;
	}
	memcpy(p, s, len);
	return p + len;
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

	/* The format string is scanned the same way as log_format_next() in log-stream does. Each conversion
	 * is encoded as a single CBOR item directly into the buffer. */
	uint8_t args[CONFIG_U_LOG_ARGS_SIZE];
	uint8_t *p = args;
	uint8_t *end = args + sizeof(args);

	va_list ap;
	va_start(ap, fmt);
	const char *f = fmt;
	while ((f = strchr(f, '%')) != NULL) {
		f++;
		if (*f == '%') {
			f++;
			continue;
		}

		/* Flags, width and precision do not affect the argument. */
		while (*f == '-' || *f == '0') {
			f++;
		}
		while (*f >= '0' && *f <= '9') {
			f++;
		}
		if (*f == '.') {
			f++;
			while (*f >= '0' && *f <= '9') {
				f++;
			}
		}

		/* Length modifier: -2 hh, -1 h, 0 int sized, 1 long long sized. */
		int8_t size = 0;
		switch (*f) {
			case 'h':
				f++;
				size = -1;
				if (*f == 'h') {
					f++;
					size = -2;
				}
				break;
			case 'l':
				f++;
				if (*f == 'l') {
					f++;
					size = 1;
				}
				break;
			case 'j':
			case 'L':
				f++;
				size = 1;
				break;
			case 'z':
			case 't':
				f++;
				break;
			default:
				break;
		}

		uint8_t *q = p;
		switch (*f) {
			case 'd':
			case 'i': {
				int64_t v = (size == 1) ? va_arg(ap, long long) : va_arg(ap, int);
				if (size == -2) {
					v = (signed char)v;
				} else if (size == -1) {
					v = (short)v;
				}
				/* A negative integer n is encoded as -1 - n. */
				uint64_t m = v >> 63;
				p = u_log_head(p, end, m & CBOR_NINT, m ^ v);
				break;
			}
			case 'u':
			case 'x': {
				uint64_t v = (size == 1) ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned int);
				if (size == -2) {
					v = (unsigned char)v;
				} else if (size == -1) {
					v = (unsigned short)v;
				}
				p = u_log_head(p, end, CBOR_UINT, v);
				break;
			}
			case 'p':
				p = u_log_head(p, end, CBOR_UINT, (uintptr_t)va_arg(ap, void *));
				break;
			case 'f':
#if defined(CONFIG_U_LOG_FLOAT)
				p = u_log_double(p, end, va_arg(ap, double));
#else
				(void)va_arg(ap, double);
				p = u_log_put(p, end, CBOR_UNDEFINED, 0, 0);
#endif
				break;
			case 's':
				p = u_log_str(p, end, va_arg(ap, const char *));
				break;
			case '\0':
				/* A lone '%' at the end consumes nothing. */
				p = q;
				break;
			default:
				/* An unsupported conversion consumes a single int sized argument. */
				(void)va_arg(ap, int);
				p = u_log_put(p, end, CBOR_UNDEFINED, 0, 0);
				break;
		}
		/* Drop the item and the rest of the arguments if it does not fit, they are rendered as missing. */
		if (p == NULL) {
			p = q;
			break;
		}
		if (*f != '\0') {
			f++;
		}
	}
	va_end(ap);

	size_t len = p - args;
	return log->vmt->log(log, time, level, "", fmt, (len > 0) ? args : NULL, len);
}
