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

## Frames

[std/frame.alloy](../std/frame.alloy) finds messages in a byte stream. All
numbers are unsigned, and the checksum is sent most significant byte first.

| Offset | Size | Content |
|---|---|---|
| 0 | 2 | Marker `A5 5A` |
| 2 | 1 | Payload length `n`, 0 to 64 |
| 3 | `n` | Payload |
| 3 + `n` | 4 | CRC-32 of the length byte and the payload |

A frame takes 7 bytes more than its payload and at most 71. The checksum is the
`crc32` of [std/crc.alloy](../std/crc.alloy), as in Ethernet and zlib. It does
not cover the marker. The payload may contain the marker, with no escaping.

```
A5 5A 00 D2 02 EF 8D             empty payload
A5 5A 02 01 07 7B BA A9 9E       payload 01 07
```

The checksum of the first frame covers the single byte `00`. It starts with
`FFFFFFFF`, and that byte changes nothing. Then each of eight steps shifts right
once, and combines the result with `EDB88320` if the bit shifted out was one.

```
92477CDF  A49B3D4F  BFF51D87  B2420DE3  B49985D1  B7F441C8  5BFA20E4  2DFD1072
```

Inverting all bits of the last value gives `D202EF8D`.

### Send

```alloy
mut encoder := frame_encoder();
frame_begin(&mut encoder, "hello");          // false if busy or too long
frame_send(&mut encoder, &mut uart, 8);      // repeat until .Done
```

`frame_begin` copies the payload. `frame_send` sends up to the given number of
bytes. After `.Partial`, `.WouldBlock` and `.Failed` the next call continues with
the first byte that was not taken. `frame_cancel` gives up the rest.

### Receive

```alloy
mut decoder := frame_decoder();
if (frame_receive(&mut decoder, &mut uart, 16) == .Ready) {
    handle(frame_payload(&decoder));
}
```

`frame_receive` takes up to the given number of bytes and stops at the end of a
frame, so frames that arrive together are reported one by one. The payload
borrows the decoder and lasts until the next byte. Use `frame_add` for bytes
that come from elsewhere.

| Event | Meaning | Next |
|---|---|---|
| `.Partial` | The limit was reached | Continues with the frame |
| `.WouldBlock` | No byte is available | Continues with the frame |
| `.Ready` | The checksum was right | Looks for a marker |
| `.TooLong` | The length was above 64, and no payload byte was stored | Looks for a marker, starting with the length byte |
| `.BadChecksum` | The frame was damaged | Looks for a marker after the frame |
| `.Failed` | The source lost bytes | Drops the partial frame and looks for a marker |

The decoder skips all bytes outside a frame. It does not search a damaged frame
for another marker. If bytes are missing, the decoder therefore takes the
beginning of the next frame for the rest of this one, and both are lost. To
avoid that, call `frame_reset` if `frame_started` is true and no byte has
arrived for some time. The sender has to repeat a frame without an answer.

### Cost

Each byte takes constant time, including its part of the checksum. A decoder has
80 bytes and an encoder 76 on a 32-bit target, and neither allocates. From `-O1`
to `-O3` LLVM adds a table of 1024 bytes for the checksum. `-Os` and `-Oz`
leave it out.

A CRC-32 detects accidental damage. It does not protect against a sender that
makes up frames on purpose.
