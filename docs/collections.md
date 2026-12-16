# Fixed-capacity collections

For collections that grow, see [lists](heap.md#lists) and [maps](heap.md#maps).

`std/` contains a vector, a first-in, first-out ring and a hash table that store a bounded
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

## Table

`Table(K, V, N)` from `@std/table.alloy` finds up to `N` values of type `V` by keys of
type `K`. All integers are keys, and [other types](heap.md#keys) can be.

```alloy
#import "@std/table.alloy";
#insert table_new(u16, u8, 8) as new_ports;

#test finds_ports :: () {
    mut ports := new_ports();
    table_insert(&mut ports, 502, 1);
    #assert(table_has(&ports, 502) && !table_has(&ports, 80));
}
```

| Function | Result | Time |
|---|---|---|
| `table_new()` | An empty table | Capacity |
| `table_len(&t)`, `table_capacity(&t)` | `usize` | Constant |
| `table_find(&t, key)` | `.Some(position)`, or `.None` | Constant on average |
| `table_has(&t, key)` | Whether the key is there | Constant on average |
| `table_key(&t, i)`, `table_value(&t, i)`, `table_value_mut(&mut t, i)` | `&K`, `&V` or `&mut V`, traps from the length on | Constant |
| `table_insert(&mut t, key, value)` | `.Ok(.Some(previous value))`, `.Ok(.None)` for a new key, or `.Err(value)` if full | Constant on average |
| `table_remove(&mut t, key)` | `.Some(value)`, or `.None` without the key | Constant on average |
| `table_clear(&mut t)` | Destroys all entries, the last one first | Capacity |

Positions run from zero to the length in the order of insertion, until
`table_remove` moves the last entry to the position of the removed one. A full
table still replaces the values of its keys, and it destroys the key that it
rejects. The capacity need not be a power of two, and a search has no division. If many keys share a
bucket, it takes time proportional to their number.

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
adds one `usize` and the ring two. A table stores its keys and values
together in such slots, and adds 4 bytes per slot and one `usize`. `size_of(Vector(u32, 8))` gives the total.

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

- The capacity is at most 65,536, or 65,535 for a table, and is part of the type.
- Only one exclusive element reference can exist at a time, even for different
  positions. Two elements can be read together.
- `for (x in &v)` does not work on a collection, as its slots are not plain
  elements.
- Elements cannot be references, slices or structs that contain them.
- Small collections are returned by value. Constructors and moves copy the whole
  storage unless the optimizer builds it in place.
- `#run` can only create empty collections. The other operations need a running
  program.
