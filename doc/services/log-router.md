# Log router

The `log-router` service is a [Log](../interfaces/log.md) implementation buffering messages in a statically
allocated circular buffer and forwarding them to any number of downstream Log interfaces (sinks). The system
instantiates a single router (`log_router` in `system/system.c`) in the init task before `port_init()` and points
`system_log` to it, so no message is lost before the port sets up its outputs.

```c
/* port.c, once the console is available */
log_stream_init(&log_stream, &conf);
log_stream_start(&log_stream);
log_router_add_sink(&log_router, &log_stream.log);
```


## Buffering

`log()` stores the message verbatim: the level, the time, the module and format string pointers (both are static,
see the Log interface contract) and the serialized parameters. Parameters longer than
`CONFIG_SERVICE_LOG_ROUTER_MESSAGE_SIZE` (default 128 B) are truncated. Nothing is formatted. `log()` only copies the
message within a short critical section and wakes the sinks, it never blocks on a sink.

The buffer size is `CONFIG_SERVICE_LOG_ROUTER_BUFFER_SIZE` (default 4 kB). Each message takes a 24 B header plus its
parameters. When the buffer is full, the oldest messages are overwritten.


## Sinks

`log_router_add_sink()` attaches a sink. The sink state (`struct log_router_sink`) is allocated on the heap by the
router, there is no limit on the number of sinks. Each sink gets its own low priority task, as any sink may block (eg. on
a slow stream). The task waits for a notification, copies the next message out of the buffer and forwards it to the
sink, until it catches up with the newest message.

A new sink starts with the oldest message still in the buffer, so a console attached late in `port_init()` prints
the whole boot log. A burst of messages is accepted at once and every sink writes it at its own pace. A sink falling
behind by more than the buffer holds skips the overwritten messages and receives a `N messages dropped` warning
instead. A slow sink never slows down the producers or the other sinks.
