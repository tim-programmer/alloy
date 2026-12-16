# Fixed-capacity collections

For a list that grows, see [Lists](heap.md#lists).

`std/` contains a vector and a first-in, first-out ring that store a bounded
number of values without a heap. They own their elements, which follow the
normal move and `Drop` rules, and their storage is part of the value itself. Put
one in a local, a struct or a task.

```alloy
#import "@std/vector.alloy";
#insert vector_new(u32, 8) as new_samples;

#test keeps_samples :: () {
    mut samples := new_samples();
    vector_push(&mut samples, 40);
    #assert(vector_len(&samples) == 1);
}
```

Only the constructor needs an `#insert`, because nothing in a call to it names
the element type. Write the type as `Vector(u32, 8)` in fields and signatures.

[sample_queue.alloy](../examples/sample_queue.alloy) uses both collections for
samples that own a limited resource.

## Vector

| Function | Result | Time |
|---|---|---|
| `vector_new()` | An empty vector | Capacity |
| `vector_len(&v)`, `vector_capacity(&v)` | `usize` | Constant |
| `vector_get(&v, i)`, `vector_get_mut(&mut v, i)` | `&T` or `&mut T`, traps from the length on | Constant |
| `vector_push(&mut v, value)` | `.Ok(new length)`, or `.Err(value)` if full | Constant |
| `vector_pop(&mut v)` | `.Some(last)`, or `.None` if empty | Constant |
| `vector_clear(&mut v)` | Destroys all values, the last one first | Length |

A push into a full vector changes nothing and returns ownership of the value.
Ignoring the result destroys the rejected value at that statement. Moving a
vector moves its elements. At the end of its life it destroys the remaining
ones, the last one first.

## Ring

| Function | Result | Time |
|---|---|---|
| `ring_new()` | An empty ring | Capacity |
| `ring_len(&r)`, `ring_capacity(&r)` | `usize` | Constant |
| `ring_front(&r)`, `ring_front_mut(&mut r)` | `&T` or `&mut T` to the oldest value, traps if empty | Constant |
| `ring_get(&r, i)`, `ring_get_mut(&mut r, i)` | The same for the value `i` places behind the front | Constant |
| `ring_enqueue(&mut r, value)` | `.Ok(new length)`, or `.Err(value)` if full | Constant |
| `ring_dequeue(&mut r)` | `.Some(oldest)`, or `.None` if empty | Constant |
| `ring_clear(&mut r)` | Destroys all values, the oldest one first | Length |

Values leave in the order they arrived. A full ring rejects the new value and
keeps the old ones. To drop the oldest instead, dequeue before enqueuing again.
Any capacity works, with no need for a power of two. Finding a slot takes one
comparison and no division, and the index arithmetic cannot overflow.

At the end of its life a ring destroys its slots in reverse order of their
index, which is not the order of arrival after a wraparound. Call `ring_clear`
first if the order matters.

## Borrowed elements

A returned reference borrows the whole collection. While it is in use, the
compiler rejects every change to the collection, and after `_mut` every other
use as well. The reference cannot outlive the collection.

```alloy
peak := vector_get(&samples, 0);
vector_push(&mut samples, 41); // error, if peak is used again below
```

Access out of bounds stops the program like an array index out of bounds, so
compare with the length first. `Option(&T)` would be an alternative, but a union
cannot contain a borrow. Visit all elements with an index range, as in
`for (i in 0..vector_len(&v)) { total += *vector_get(&v, i); }`.

## Destruction

Every value is destroyed exactly once, by its new owner after a removal or a
rejected insertion and otherwise by the collection. This also holds for an
early return with `?`, for moves of the collection and for a cancelled task.
Assigning through `vector_get_mut` destroys the replaced value. A trap stops
the program without destroying anything.

## Storage

Each slot is an `Option(T)`, so an unused slot holds no value of `T` and none
has to be invented. The tag costs one byte per slot, rounded up to the alignment
of `T`. A slot for a `u8` takes 2 bytes and one for a `u32` takes 8. The vector
adds one `usize` and the ring two. `size_of(Vector(u32, 8))` gives the total.

A capacity of zero is valid. Such a collection is always both empty and full,
so it hands every value back.

### Static storage

Use `#run` to keep a collection in [protected state](critical.md#share-a-queue),
for example to share a queue with an interrupt handler.

```alloy
#insert ring_new(u8, 64) as empty_line;
#protected line: Ring(u8, 64) = #run empty_line();
```

An empty collection consists of zeros. It takes no flash and no code to set up,
only its size in RAM, which is 136 bytes here.

## Limitations

- The capacity is at most 65,536 and is part of the type.
- Only one exclusive element reference can exist at a time, even for different
  positions. Two elements can be read together.
- `for (x in &v)` does not work on a collection, as its slots are not plain
  elements.
- Elements cannot be references, slices or structs that contain them.
- Small collections are returned by value. Constructors and moves copy the whole
  storage unless the optimizer builds it in place.
- `#run` can only create empty collections. The other operations need a running
  program.
