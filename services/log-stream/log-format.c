/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Log message format string parser and default formatter
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include <interfaces/log.h>
#include <interfaces/stream.h>

#include <cbor.h>

#include "config.h"

#include "log-format.h"


#define ESC_RESET "\x1b[0m"
#define ESC_BOLD "\x1b[1m"
#define ESC_ERASE_LINE "\x1b[K"
#define ESC_FG_RED "\x1b[31m"
#define ESC_FG_GREEN "\x1b[32m"
#define ESC_FG_YELLOW "\x1b[33m"
#define ESC_FG_BLUE "\x1b[34m"
#define ESC_FG_MAGENTA "\x1b[35m"
#define ESC_FG_WHITE "\x1b[37m"

#define LOG_FORMAT_FLOAT_PRECISION 6
#define LOG_FORMAT_FLOAT_MAX_PRECISION 9

static const char *const level_names[] = LOG_LEVEL_NAMES;
static const char *const level_colors[] = {
	ESC_FG_WHITE,
	ESC_FG_GREEN,
	ESC_FG_BLUE,
	ESC_FG_YELLOW,
	ESC_FG_MAGENTA,
	ESC_FG_RED,
	ESC_FG_RED,
};


log_format_ret_t log_format_next(const char **fmt, struct log_format_token *tok) {
	const char *s = *fmt;

	memset(tok, 0, sizeof(struct log_format_token));
	tok->precision = -1;
	tok->text = s;

	if (*s == '\0') {
		return LOG_FORMAT_RET_EOF;
	}

	if (*s != '%') {
		while (*s != '\0' && *s != '%') {
			s++;
		}
		tok->conv = LOG_FORMAT_CONV_TEXT;
		tok->len = s - tok->text;
		*fmt = s;
		return LOG_FORMAT_RET_OK;
	}
	s++;

	if (*s == '%') {
		tok->conv = LOG_FORMAT_CONV_TEXT;
		tok->text = s;
		tok->len = 1;
		*fmt = s + 1;
		return LOG_FORMAT_RET_OK;
	}

	while (*s == '-' || *s == '0') {
		if (*s == '-') {
			tok->left = true;
		} else {
			tok->zero = true;
		}
		s++;
	}
	while (*s >= '0' && *s <= '9') {
		tok->width = tok->width * 10 + (*s - '0');
		s++;
	}
	if (*s == '.') {
		s++;
		tok->precision = 0;
		while (*s >= '0' && *s <= '9') {
			tok->precision = tok->precision * 10 + (*s - '0');
			s++;
		}
	}
	switch (*s) {
		case 'h':
			s++;
			tok->length = LOG_FORMAT_LENGTH_H;
			if (*s == 'h') {
				s++;
				tok->length = LOG_FORMAT_LENGTH_HH;
			}
			break;
		case 'l':
			s++;
			tok->length = LOG_FORMAT_LENGTH_L;
			if (*s == 'l') {
				s++;
				tok->length = LOG_FORMAT_LENGTH_LL;
			}
			break;
		case 'j':
			s++;
			tok->length = LOG_FORMAT_LENGTH_J;
			break;
		case 'z':
			s++;
			tok->length = LOG_FORMAT_LENGTH_Z;
			break;
		case 't':
			s++;
			tok->length = LOG_FORMAT_LENGTH_T;
			break;
		case 'L':
			s++;
			tok->length = LOG_FORMAT_LENGTH_BIG_L;
			break;
		default:
			break;
	}

	switch (*s) {
		case 'd':
		case 'i':
			tok->conv = LOG_FORMAT_CONV_INT;
			break;
		case 'u':
			tok->conv = LOG_FORMAT_CONV_UINT;
			break;
		case 'x':
			tok->conv = LOG_FORMAT_CONV_HEX;
			break;
		case 'p':
			tok->conv = LOG_FORMAT_CONV_PTR;
			break;
		case 's':
			tok->conv = LOG_FORMAT_CONV_STR;
			break;
		case 'f':
			tok->conv = LOG_FORMAT_CONV_FLOAT;
			break;
		default:
			tok->conv = LOG_FORMAT_CONV_UNKNOWN;
			break;
	}
	if (*s != '\0') {
		s++;
	}

	tok->len = s - tok->text;
	*fmt = s;
	return LOG_FORMAT_RET_OK;
}


/** @todo A message takes 10-20 stream writes (header pieces, literals, fields), each taking the stream TX mutex.
 *        Consider a small line buffer or a write-many method of the Stream interface. */
static log_format_ret_t put(Stream *out, const char *s, size_t len) {
	if (len == 0) {
		return LOG_FORMAT_RET_OK;
	}
	if (out->vmt->write(out, s, len) != STREAM_RET_OK) {
		return LOG_FORMAT_RET_FAILED;
	}
	return LOG_FORMAT_RET_OK;
}


static log_format_ret_t put_str(Stream *out, const char *s) {
	return put(out, s, strlen(s));
}


/** @todo Writes a single character per stream write, write the padding in chunks instead. */
static log_format_ret_t pad(Stream *out, char c, size_t n) {
	for (size_t i = 0; i < n; i++) {
		if (put(out, &c, 1) != LOG_FORMAT_RET_OK) {
			return LOG_FORMAT_RET_FAILED;
		}
	}
	return LOG_FORMAT_RET_OK;
}


/* Write a prefix (sign, "0x") and a body padded to the field width of the token. */
static log_format_ret_t put_field(Stream *out, const struct log_format_token *tok, const char *prefix,
                                  size_t prefix_len, const char *body, size_t body_len) {
	size_t len = prefix_len + body_len;
	size_t fill = (tok->width > len) ? tok->width - len : 0;

	if ((!tok->left && !tok->zero && pad(out, ' ', fill) != LOG_FORMAT_RET_OK) ||
	    put(out, prefix, prefix_len) != LOG_FORMAT_RET_OK ||
	    (!tok->left && tok->zero && pad(out, '0', fill) != LOG_FORMAT_RET_OK) ||
	    put(out, body, body_len) != LOG_FORMAT_RET_OK ||
	    (tok->left && pad(out, ' ', fill) != LOG_FORMAT_RET_OK)) {
		return LOG_FORMAT_RET_FAILED;
	}
	return LOG_FORMAT_RET_OK;
}


/* Render @p v right-aligned ending at @p end, return the position of the first digit. */
/** @todo Slow, every digit costs a 64-bit division and modulo (library calls, ~100+ cycles each). Use a 32-bit path
 *        for values which fit and shifts for hexadecimal. */
static char *render_uint(char *end, uint64_t v, uint8_t base) {
	char *p = end;
	do {
		*--p = "0123456789abcdef"[v % base];
		v /= base;
	} while (v > 0);
	return p;
}


static log_format_ret_t put_int(Stream *out, const struct log_format_token *tok, const CborValue *it) {
	uint64_t v = 0;
	if (cbor_value_get_raw_integer(it, &v) != CborNoError) {
		return put(out, "?", 1);
	}

	/* A negative CBOR integer encodes -1 - v. */
	bool neg = cbor_value_is_negative_integer(it);
	if (neg) {
		v++;
	}

	char buf[24];
	char *end = buf + sizeof(buf);
	char *p = render_uint(end, v, (tok->conv == LOG_FORMAT_CONV_HEX || tok->conv == LOG_FORMAT_CONV_PTR) ? 16 : 10);

	if (tok->conv == LOG_FORMAT_CONV_PTR) {
		return put_field(out, tok, "0x", 2, p, end - p);
	}
	return put_field(out, tok, "-", neg ? 1 : 0, p, end - p);
}


#if defined(CONFIG_SERVICE_LOG_STREAM_FLOAT_DOUBLE)
typedef double log_float_t;
typedef uint64_t log_float_uint_t;
#define LOG_FLOAT_OVF 18446744073709551616.0

static log_float_t get_float(const CborValue *it) {
	double v = 0.0;
	if (cbor_value_is_double(it)) {
		cbor_value_get_double(it, &v);
	} else {
		float f = 0.0f;
		cbor_value_get_float(it, &f);
		v = f;
	}
	return v;
}
#elif defined(CONFIG_SERVICE_LOG_STREAM_FLOAT_SINGLE)
typedef float log_float_t;
typedef uint32_t log_float_uint_t;
#define LOG_FLOAT_OVF 4294967296.0f

/* A double is narrowed on its bit pattern to avoid the software double arithmetic. The mantissa is truncated,
 * values out of the normal single precision range become zero or infinity. */
static log_float_t get_float(const CborValue *it) {
	float f = 0.0f;
	if (cbor_value_is_float(it)) {
		cbor_value_get_float(it, &f);
		return f;
	}
	double d = 0.0;
	cbor_value_get_double(it, &d);
	uint64_t b;
	memcpy(&b, &d, sizeof(b));
	uint32_t e = (b >> 52) & 0x7ff;
	uint32_t r = (b >> 63) << 31;
	if (e == 0x7ff) {
		r |= 0x7f800000 | (((b << 12) != 0) ? 0x400000 : 0);
	} else if (e > 1023 + 127) {
		r |= 0x7f800000;
	} else if (e >= 1023 - 126) {
		r |= ((e - 1023 + 127) << 23) | ((b >> 29) & 0x7fffff);
	}
	memcpy(&f, &r, sizeof(f));
	return f;
}
#endif


#if !defined(CONFIG_SERVICE_LOG_STREAM_FLOAT_NONE)
static log_format_ret_t put_float(Stream *out, const struct log_format_token *tok, const CborValue *it) {
	log_float_t v = get_float(it);

	size_t sign_len = signbit(v) ? 1 : 0;
	if (isnan(v)) {
		return put_field(out, tok, "-", 0, "nan", 3);
	}
	if (sign_len > 0) {
		v = -v;
	}
	if (isinf(v)) {
		return put_field(out, tok, "-", sign_len, "inf", 3);
	}

	int16_t precision = (tok->precision < 0) ? LOG_FORMAT_FLOAT_PRECISION : tok->precision;
	if (precision > LOG_FORMAT_FLOAT_MAX_PRECISION) {
		precision = LOG_FORMAT_FLOAT_MAX_PRECISION;
	}
	log_float_uint_t scale = 1;
	for (int16_t i = 0; i < precision; i++) {
		scale *= 10;
	}

	v += (log_float_t)0.5 / (log_float_t)scale;
	if (v >= LOG_FLOAT_OVF) {
		return put_field(out, tok, "-", sign_len, "ovf", 3);
	}
	log_float_uint_t ip = (log_float_uint_t)v;
	log_float_uint_t frac = (log_float_uint_t)((v - (log_float_t)ip) * (log_float_t)scale);
	if (frac >= scale) {
		frac = scale - 1;
	}

	char buf[32];
	char *end = buf + sizeof(buf);
	char *p = end;
	if (precision > 0) {
		for (int16_t i = 0; i < precision; i++) {
			*--p = '0' + frac % 10;
			frac /= 10;
		}
		*--p = '.';
	}
	p = render_uint(p, ip, 10);

	return put_field(out, tok, "-", sign_len, p, end - p);
}
#endif


static log_format_ret_t put_text_string(Stream *out, const struct log_format_token *tok, const CborValue *it) {
	size_t len = 0;
	CborValue s = *it;
	if (cbor_value_calculate_string_length(it, &len) != CborNoError ||
	    cbor_value_begin_string_iteration(&s) != CborNoError) {
		return put(out, "?", 1);
	}
	if (tok->precision >= 0 && len > (size_t)tok->precision) {
		len = tok->precision;
	}
	size_t fill = (tok->width > len) ? tok->width - len : 0;

	if (!tok->left && pad(out, ' ', fill) != LOG_FORMAT_RET_OK) {
		return LOG_FORMAT_RET_FAILED;
	}
	size_t remaining = len;
	while (remaining > 0) {
		const char *chunk = NULL;
		size_t chunk_len = 0;
		if (cbor_value_get_text_string_chunk(&s, &chunk, &chunk_len, &s) != CborNoError || chunk == NULL) {
			break;
		}
		if (chunk_len > remaining) {
			chunk_len = remaining;
		}
		if (put(out, chunk, chunk_len) != LOG_FORMAT_RET_OK) {
			return LOG_FORMAT_RET_FAILED;
		}
		remaining -= chunk_len;
	}
	if (tok->left && pad(out, ' ', fill) != LOG_FORMAT_RET_OK) {
		return LOG_FORMAT_RET_FAILED;
	}
	return LOG_FORMAT_RET_OK;
}


/* Render a single parameter, "?" if its type does not match the conversion. */
static log_format_ret_t put_param(Stream *out, const struct log_format_token *tok, const CborValue *it) {
	switch (tok->conv) {
		case LOG_FORMAT_CONV_INT:
		case LOG_FORMAT_CONV_UINT:
		case LOG_FORMAT_CONV_HEX:
		case LOG_FORMAT_CONV_PTR:
			if (cbor_value_is_integer(it)) {
				return put_int(out, tok, it);
			}
			break;
		case LOG_FORMAT_CONV_STR:
			if (cbor_value_is_text_string(it)) {
				return put_text_string(out, tok, it);
			}
			if (cbor_value_is_null(it)) {
				return put_field(out, tok, "", 0, "(null)", 6);
			}
			break;
#if !defined(CONFIG_SERVICE_LOG_STREAM_FLOAT_NONE)
		case LOG_FORMAT_CONV_FLOAT:
			if (cbor_value_is_double(it) || cbor_value_is_float(it)) {
				return put_float(out, tok, it);
			}
			break;
#endif
		case LOG_FORMAT_CONV_UNKNOWN:
			return put(out, tok->text, tok->len);
		default:
			break;
	}
	return put(out, "?", 1);
}


static void fill_digits(char *s, uint32_t v, size_t n) {
	while (n > 0) {
		n--;
		s[n] = '0' + v % 10;
		v /= 10;
	}
}


/**
 * Converts the UTC time to a calendar date and time without gmtime_r(). The date is computed by the civil_from_days()
 * algorithm (http://howardhinnant.github.io/date_algorithms.html) using 32-bit arithmetic only, valid from 1970 to 2106.
 */
static log_format_ret_t put_time(Stream *out, const struct timespec *time) {
	if (time->tv_sec < 0 || time->tv_sec > UINT32_MAX) {
		return put(out, "?", 1);
	}
	uint32_t t = (uint32_t)time->tv_sec;
	uint32_t sod = t % 86400;

	/* Days since 0000-03-01, years start in March so the leap day is the last day of the year. */
	uint32_t z = t / 86400 + 719468;
	uint32_t doe = z % 146097;
	uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	uint32_t mp = (5 * doy + 2) / 153;
	uint32_t m = (mp < 10) ? mp + 3 : mp - 9;
	uint32_t y = z / 146097 * 400 + yoe + ((m <= 2) ? 1 : 0);

	char s[] = "0000-00-00T00:00:00Z";
	fill_digits(&s[0], y, 4);
	fill_digits(&s[5], m, 2);
	fill_digits(&s[8], doy - (153 * mp + 2) / 5 + 1, 2);
	fill_digits(&s[11], sod / 3600, 2);
	fill_digits(&s[14], sod / 60 % 60, 2);
	fill_digits(&s[17], sod % 60, 2);

	return put(out, s, sizeof(s) - 1);
}


/** @todo The whole message is rendered in the context of the u_log() caller. The caller blocks
 *        on the stream once its TX buffer fills up. To be solved by a sink formatting from its own task. */
log_format_ret_t log_format_render(Stream *out, const struct timespec *time, enum log_level level, const char *module,
                                   const char *fmt, const void *args, size_t args_len) {
	log_format_ret_t ret = LOG_FORMAT_RET_OK;

	bool known_level = (size_t)level < sizeof(level_names) / sizeof(level_names[0]);
	if (put_str(out, "\r" ESC_ERASE_LINE "[") != LOG_FORMAT_RET_OK ||
	    (time != NULL && put_time(out, time) != LOG_FORMAT_RET_OK) ||
	    put_str(out, "] " ESC_BOLD) != LOG_FORMAT_RET_OK ||
	    put_str(out, known_level ? level_colors[level] : "") != LOG_FORMAT_RET_OK ||
	    put_str(out, known_level ? level_names[level] : "?") != LOG_FORMAT_RET_OK ||
	    put_str(out, ": " ESC_RESET) != LOG_FORMAT_RET_OK ||
	    (module[0] != '\0' && put_str(out, ESC_FG_YELLOW) != LOG_FORMAT_RET_OK) ||
	    (module[0] != '\0' && put_str(out, module) != LOG_FORMAT_RET_OK) ||
	    (module[0] != '\0' && put_str(out, ": " ESC_RESET) != LOG_FORMAT_RET_OK)) {
		return LOG_FORMAT_RET_FAILED;
	}

	/* Parameters are a sequence of top-level CBOR items, a parser is started at each of them. */
	const uint8_t *pos = args;
	const uint8_t *end = (args != NULL) ? pos + args_len : pos;

	struct log_format_token tok;
	while (log_format_next(&fmt, &tok) == LOG_FORMAT_RET_OK) {
		log_format_ret_t r = LOG_FORMAT_RET_OK;
		CborParser parser;
		CborValue it;
		if (tok.conv == LOG_FORMAT_CONV_TEXT) {
			r = put(out, tok.text, tok.len);
		} else if (pos >= end) {
			r = put(out, "?", 1);
		} else if (cbor_parser_init(pos, end - pos, 0, &parser, &it) != CborNoError) {
			r = put(out, "?", 1);
			pos = end;
			ret = LOG_FORMAT_RET_BAD_ARG;
		} else {
			r = put_param(out, &tok, &it);
			if (cbor_value_advance(&it) == CborNoError) {
				pos = cbor_value_get_next_byte(&it);
			} else {
				pos = end;
				ret = LOG_FORMAT_RET_BAD_ARG;
			}
		}
		if (r != LOG_FORMAT_RET_OK) {
			return LOG_FORMAT_RET_FAILED;
		}
	}

	if (put_str(out, "\r\n") != LOG_FORMAT_RET_OK) {
		return LOG_FORMAT_RET_FAILED;
	}
	return ret;
}
