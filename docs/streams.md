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
| Pass it on and keep it | `f(&mut *source)` | `f(&mut *source)` |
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

### Use interrupts

A polled UART holds one received byte, so the program has to come back within
one byte time. [std/serial.alloy](../std/serial.alloy) puts a queue in each
direction between the port and the program. An interrupt handler moves the bytes.

```alloy
#insert ring_new(SerialItem, 64) as no_items;
#insert ring_new(u8, 64) as no_bytes;
#protected queues: SerialQueues(64, 64) = #run serial_queues(no_items(), no_bytes());

#interrupt(16) UART_IRQHandler :: () {
    critical {
        if (!serial_interrupt(&mut queues, &mut port)) { stop_send_interrupt(); }
    }
}
line_write :: (_line: &mut Line, byte: u8) -> u32 {
    critical {
        result := serial_queues_write(&mut queues, byte);
        if (result == IO_DONE) { start_send_interrupt(); }
        return result;
    }
}
```

`serial_interrupt` works with any `SerialPort`. Each call takes at most one byte
and gives at most one. `serial_queues_read` is the counterpart of
`serial_queues_write`. Map both to a `ByteSource` and a `ByteSink`, as in
[serial_queues.alloy](../examples/serial_queues.alloy), which runs on the host.

| Situation | Result |
|---|---|
| Nothing received | Read would block |
| Send queue full | Write would block, and the byte stays with the caller |
| Byte received with a fault | Dropped, and the program reads `.Failed` in its place |
| Receive queue full | New bytes and the newest one in the queue are dropped, and the program reads `.Failed` in their place |

Several losses in a row give one `.Failed`. Bytes around it keep their order. A
successful write means that the byte is in the queue, not that it was sent. Enable
the interrupts for receive faults as well, because an overrun can block a UART
without another received byte.

A received item takes 3 bytes and a byte to send 2, plus 16 bytes for both
queues. That is 336 bytes for two queues of 64.

### Test devices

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
80 bytes and an encoder 76 on a 32-bit target, and neither allocates. The
checksum uses a table of 64 bytes.

A CRC-32 detects accidental damage. It does not protect against a sender that
makes up frames on purpose.

## Telemetry example

[service.alloy](../examples/telemetry/service.alloy) answers framed requests from
any device that is a `ByteSource` and a `ByteSink`.

| File | Content |
|---|---|
| [telemetry/service.alloy](../examples/telemetry/service.alloy) | Requests, replies and queues |
| [telemetry/script.alloy](../examples/telemetry/script.alloy) | Host device with scripted stalls and errors |
| [telemetry/model.alloy](../examples/telemetry/model.alloy) | Host tests of the service |
| [telemetry/interrupts.alloy](../examples/telemetry/interrupts.alloy) | Host tests with slow steps and a simulated interrupt |
| [frdm-mcxn947/telemetry.alloy](../examples/frdm-mcxn947/telemetry.alloy) | Board firmware that polls the UART |
| [frdm-mcxn947/telemetry_irq.alloy](../examples/frdm-mcxn947/telemetry_irq.alloy) | Board firmware with an [interrupt-driven UART](../examples/frdm-mcxn947/uart_irq.alloy) |

The payload of a request is a kind and a sequence number, one byte each. The
reply repeats the sequence number. Numbers of four bytes are sent most
significant byte first.

| Request | Reply |
|---|---|
| `01 seq` | `81 seq` and a reading of `20000 + 25 * seq`, which stands in for a sensor |
| `02 seq` | `82 seq` and the counters answered, dropped, rejected, timeouts, read errors and write errors |
| Any other kind | `FF seq` |

### One step

`service_step` never waits. Each call does at most this much.

1. Move 8 bytes from the device to a queue for 64 bytes.
2. Decode 8 of them, and put at most one request into a queue for 4.
3. Start the reply to the oldest request if no reply is under way.
4. Send 8 bytes of the reply.

### Overflow and errors

| Situation | Effect | Counter |
|---|---|---|
| Request queue full | The new request is dropped as a whole, older ones stay | dropped |
| Byte queue full | Further bytes stay in the device, which reports an error if it loses any | - |
| Wrong length, checksum or payload | No reply | rejected |
| No byte for 20 ms within a frame | The partial frame is dropped | timeouts |
| Device error while reading | All bytes not decoded yet are dropped | read errors |
| Device error while sending | The rest of the reply is dropped | write errors |

The client repeats a request that stays without an answer, and recognizes the
reply by its sequence number. After a truncated reply it needs a timeout of its
own. The counters stop at their largest value.

### Build and check

```sh
build/alloyc test examples/telemetry/model.alloy
build/alloyc project --target=thumbv8m.main-none-eabi --max-flash=6144 --max-ram=6144 --max-stack=1024 telemetry.build.alloy
python3 tests/streams.py build/alloyc
```

The second command is an opt-in build, as for the [HAL](hal.md). These are its
results in bytes with LLVM 23. The stack bound includes one exception.

| Image | Level | In RAM, RAM | In flash, flash | In flash, RAM | Stack |
|---|---|---|---|---|---|
| Polled | `-O0` | 17856 | 18896 | 16 | 2988 |
| | `-O2` | 3120 | 4160 | 16 | 932 |
| | `-Os` | 3328 | 4352 | 16 | 948 |
| | `-Oz` | 3280 | 4304 | 16 | 804 |
| Interrupts | `-O0` | 21812 | 21824 | 356 | 3276 |
| | `-O2` | 5684 | 5696 | 356 | 1000 |
| | `-Os` | 5892 | 5904 | 356 | 1056 |
| | `-Oz` | 5524 | 5536 | 356 | 916 |

The queues, decoder and encoder of the service live on the stack of `run`, so
they count there and not as RAM. The interrupt images add the 336 bytes of the
driver's queues, a table of 172 vectors, which the polled image for RAM does
not need, and the setup of the fast clock. No image has undefined symbols or uses a heap, a C library or a trait
object.

With the Python package `unicorn` installed, the last command also runs the
linked images in an emulator with a simplified UART, interrupt controller and
clock setup. It rejects 150 MHz without the voltage, wait states and PLL settings
that they need.

The polled images run the core at [12 MHz and the interrupt images at
150 MHz](../examples/frdm-mcxn947/README.md#core-clock). At 115200 baud a byte
takes 1040 cycles at 12 MHz and 13,000 at 150 MHz. The emulator counts instructions
and does not know how many cycles they take. This table shows how many
instructions the RAM images need per byte on the line to lose nothing. It is
measured in steps of 20, over three runs of 30 requests without a pause. The
other columns divide the cycles per byte by that number. They show how many
cycles an instruction may take on average.

| Image | Level | Instructions per byte | Cycles per instruction at 12 MHz | At 150 MHz |
|---|---|---|---|---|
| Polled | `-O2` | 540 | 1.9 | 24 |
| | `-Os` | 620 | 1.7 | 21 |
| | `-Oz` | 640 | 1.6 | 20 |
| Interrupts | `-O2` | 300 | 3.5 | 43 |
| | `-Os` | 420 | 2.5 | 31 |
| | `-Oz` | 440 | 2.4 | 30 |

A polled image must finish each step before the next byte has arrived. With
interrupts a step may take as long as eight bytes on the line, because it takes
eight from the queue, and only the average counts. The images built at `-O0` are
too slow for such requests at 12 MHz.

The emulator does not model the voltage, the time until a clock is stable, the
pins, the baud rate or the noise on the line. The images for RAM were also
[tested on the board](../examples/frdm-mcxn947/README.md#framed-telemetry) at
`-O2`, `-Os` and `-Oz`. All six received 4000 requests without a pause and lost
no bytes, the polled ones at 12 MHz and the others at 150 MHz.
