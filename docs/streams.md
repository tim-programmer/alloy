# Byte streams and frames

## Nonblocking bytes

[std/io.alloy](../std/io.alloy) defines two traits. `ByteSource` delivers bytes
and `ByteSink` takes them. Every call returns at once with one of three results.

| Result | Read | Write | Meaning |
|---|---|---|---|
| Success | `.Byte(value)` | `.Done` | Exactly one byte was transferred |
| Would block | `.WouldBlock` | `.WouldBlock` | Nothing was transferred, try again later |
| Device error | `.Failed` | `.Failed` | Nothing was transferred, earlier bytes may be lost |

```alloy
match (source_read(&mut port)) {
    .Byte(byte) => { use_byte(byte); },
    .WouldBlock => {},
    .Failed => { errors += 1; },
}
```

A failed or blocked write leaves the byte with the caller.

[streams.alloy](../examples/streams.alloy) runs the same operation in both ways
that Alloy offers.

| | Generic bound | Trait object |
|---|---|---|
| Parameter | `source: &mut S` with `S: ByteSource` | `source: &mut dyn ByteSource` |
| Read | `source_read(&mut *source)` | `read_result(source.poll_read())` |
| Write | `sink_write(&mut *sink, byte)` | `write_result(sink.poll_write(byte))` |
| Machine code | One copy per type, direct calls | One copy, calls through a table |
| [Stack bounds](projects.md#unknown-bounds) | Known | Unknown without `--assume-stack` |

### Implement a device

Methods of a trait object can only return plain numbers, so `poll_read` and
`poll_write` return codes. Return a byte with `widen(u32, byte)`, or one of
`IO_DONE`, `IO_WOULD_BLOCK` and `IO_ERROR`. Any other code counts as a failure.

Adapters exist for a [ring](collections.md#ring) of bytes and for every
[`SerialPort`](hal.md). Give the types and functions names, then list them.

```alloy
#insert Ring(u8, 64) as ByteQueue;
#insert ring_new(u8, 64) as byte_queue;
#insert ring_poll_read(64) as queue_poll_read;
#insert ring_poll_write(64) as queue_poll_write;
#impl ByteSource for ByteQueue { poll_read = queue_poll_read; }
#impl ByteSink for ByteQueue { poll_write = queue_poll_write; }
```

For a serial port use `serial_poll_read(BoardUart)` and
`serial_poll_write(BoardUart)`. A receive fault becomes one `.Failed` before the
bytes that follow it. A ring never fails. It would block when it is empty or
full.

[script.alloy](../examples/telemetry/script.alloy) is a device for host tests
with scripted input, stalls and failures.
