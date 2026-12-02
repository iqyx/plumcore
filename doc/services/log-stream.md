# Log stream

The `log-stream` service is a [Log](../interfaces/log.md) sink formatting messages and writing them directly to
a Stream (a console UART, a USB serial port). It keeps no buffer, `log()` returns after the whole message is written.
Concurrent messages are serialized, they never interleave in the output.

```c
struct log_stream_conf conf = {
	.stream = &console.stream,
};
log_stream_init(&log_stream, &conf);
log_stream_start(&log_stream);

/* &log_stream.log is the Log interface */
```


## Output format

Each message is rendered on a single line terminated with CR LF:

```text
[2026-11-29T12:34:56Z] INFO: sd: card size 1024 MB
```

The line starts with CR and erase-to-end-of-line, so a message printed over a partially typed command line replaces
it. The level is bold and coloured (TRACE white, DEBUG green, INFO blue, WARNING yellow, ERROR magenta, CRITICAL and
ASSERT red), the module name is yellow. The timestamp is UTC, empty brackets are printed if the time is not known.


## Formatter

The format string parser and the formatter are in `log-format.h`, separate from the sink, so other sinks and the
`u_log()` parameter encoder can share them:

- `log_format_next()` splits a format string into literal text and conversion tokens. The encoder and the formatter
  walk the format string with the same parser, so they always agree on the parameter order.
- `log_format_render()` renders a whole message to a Stream. It writes the output in pieces as it goes and needs no
  message buffer. Numbers and floats are rendered without printf (newlib-nano supports neither 64-bit integers nor
  floats). Floats are printed with at most 9 decimal places, values of 2^64 and above as `ovf`.
  The float formatting is selected by a Kconfig choice: double precision (the default, needs the software double
  arithmetic), single precision using the FPU (values up to 2^32, doubles are truncated to single precision on their
  bit pattern) or none (`%f` is printed as `?`).
