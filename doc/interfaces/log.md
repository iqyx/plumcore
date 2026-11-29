# Log

A Log is a log sink, a service accepting log messages. It is implemented by services formatting the messages and
writing them to a stream, buffering and routing them to other sinks, storing or sending them. It is used by the
logging front end (`u_log()`) and by sinks forwarding messages to other sinks. The interface is declared in
`services/interfaces/log.h`, the method, return codes and the contract are documented there.


## Deferred formatting

A producer does not format the message. It passes a timestamp, a severity level, a module name, a printf-like
format string and the format parameters serialized as CBOR:

```c
log->vmt->log(log, &now, LOG_LEVEL_INFO, "sd", "card size %u MB, %s", args, args_len);
```

The timestamp is taken by the producer when the message is created and is always UTC as a `struct timespec`
(time since the Unix epoch). Sinks keep it when buffering or forwarding, a message replayed from a buffer later
carries its original time. NULL means the time is not known (no clock is available yet).

Only a sink which needs the text (a console, a display) formats it. A sink storing or forwarding messages keeps the
module and format string pointers (they are static, string literals) and copies the serialized parameters, which
are usually much shorter than the formatted text. The parameters stay machine readable, a remote tool may decode
and filter them without parsing the text.

Producers normally use `u_log()`, which takes the timestamp, scans the format string, serializes its variadic
arguments and calls the configured sink:

```c
u_log(LOG_LEVEL_INFO, "sd", "card size %u MB, %s", size_mb, name);
```


## Parameter serialization

The parameters are a CBOR sequence (RFC 8742), top-level CBOR items concatenated without an enclosing array, one
item per argument consumed by the format string, in the order of consumption. The encoder serializes the arguments
while walking the format string once, without knowing their count in advance. A message without parameters is passed
as `args = NULL`, `args_len = 0`.

| Conversion | CBOR item |
|------------|-----------|
| `%d`, `%i` | integer (major type 0 or 1) |
| `%u`, `%x` | unsigned integer (major type 0) |
| `%p` | unsigned integer, the pointer value |
| `%f` | floating point (single or double precision) |
| `%s` | text string, `null` for a NULL pointer |
| `%%` | none |

The `-` and `0` flags, a decimal field width and a decimal precision are supported. Length modifiers (`hh`, `h`,
`l`, `ll`, `j`, `z`, `t`, `L`) are accepted and ignored, the CBOR item carries the actual value width. The encoder
serializes the value with the type given by the conversion, a mismatch between the format string and the arguments
is a bug in the producer as with printf. Any other conversion consumes a single item, the encoder serializes it as
`undefined` and a formatter renders the conversion specification literally.

A sink formatting the message never reads beyond `args_len`. A missing item or an item of an unexpected type is
rendered as `?`, unused items are ignored. A malformed sequence may be reported with `LOG_RET_BAD_ARG`, the message
is still formatted as far as possible.


## Levels

| Level | Use |
|-------|-----|
| `LOG_LEVEL_TRACE` | detailed tracing, normally disabled |
| `LOG_LEVEL_DEBUG` | debugging information |
| `LOG_LEVEL_INFO` | normal operation events |
| `LOG_LEVEL_WARNING` | unexpected conditions the service recovered from |
| `LOG_LEVEL_ERROR` | an operation failed |
| `LOG_LEVEL_CRITICAL` | the service or the system cannot continue |
| `LOG_LEVEL_ASSERT` | a failed assertion |

Levels are ordered, a sink filtering by level passes messages at or above a threshold. `LOG_LEVEL_NAMES` is an
initializer of a name table indexed by the level.
