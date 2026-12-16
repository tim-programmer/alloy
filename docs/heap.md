# Heap

A `Box` owns one value in memory from an allocator. Use it for data whose size
or shape is only known at run time, such as trees and linked lists.

```alloy
#import "@std/heap_host.alloy";

Node :: struct { id: u32; next: Option(Box(Node, Host)); }
#insert box_new(Node, Host) as new_node;

#test allocates :: () {
    match (new_node(Node.{1, .None})) {
        .Ok(node) => { #assert(box_get(&node).id == 1); },
        .Err(_) => { #assert(false); },
    }
}
```

The type names the allocator, here `Host`. Code that names no allocator cannot
allocate, so firmware without one has no heap and pays nothing for it. Only the
constructor needs an `#insert`. The other functions find the types from their
arguments.

[tree.alloy](../examples/tree.alloy) is a sorted tree of boxes.

## Box

| Function | Result |
|---|---|
| `box_new(value)` | `.Ok(box)`, or `.Err(value)` without memory |
| `box_get(&b)`, `box_get_mut(&mut b)` | `&T` or `&mut T` |
| `box_take(b)` | The value. The memory is free again |

A box has the size of a pointer. Moving it does not move the value. At the end
of its life it destroys the value and frees the memory. This also holds for an
early return with `?`. While a reference from `box_get` is in use, the box
cannot be changed, moved or destroyed.

To replace the value, assign through `box_get_mut`, or use
[`#exchange`](language.md#replacing-a-value-in-place) to keep the old one.

### Long lists

A node that owns the next one destroys it before it ends itself, so the end of
a list with very many nodes needs a lot of stack. Take such a list apart in a
loop:

```alloy
mut going := true;
while (going) {
    match (#exchange(&mut list, .None)) {
        .Some(b) => { mut node := box_take(b); list = #exchange(&mut node.next, .None); },
        .None => { going = false; },
    }
}
```

## Lists

`List(T, A)` from `@std/list.alloy` holds any number of values next to each other,
in memory from the allocator `A`. A list of `u8` is a string that can grow.

```alloy
#import "@std/heap_host.alloy";
#import "@std/list.alloy";
#insert list_new(u8, Host) as new_text;

greet :: (name: []u8) -> List(u8, Host) {
    mut text := new_text();
    if (!list_append(&mut text, "Hello ") || !list_append(&mut text, name)) { #trap("out of memory"); }
    return text;
}
```

| Function | Result | Time |
|---|---|---|
| `list_new()` | An empty list, without memory yet | Constant |
| `list_len(&l)`, `list_capacity(&l)` | `usize`: values stored, and values that fit without more memory | Constant |
| `list_get(&l, i)`, `list_get_mut(&mut l, i)` | `&T` or `&mut T`, traps from the length on | Constant |
| `list_slice(&l)`, `list_slice_mut(&mut l)` | All values as `[]T` or `[]mut T` | Constant |
| `list_push(&mut l, value)` | `.Ok(new length)`, or `.Err(value)` without memory | Constant on average |
| `list_insert(&mut l, i, value)` | The same. The values from `i` on move back | Values behind |
| `list_append(&mut l, items)` | Copies a slice to the end. False without memory | Items |
| `list_pop(&mut l)` | `.Some(last)`, or `.None` if empty | Constant |
| `list_remove(&mut l, i)` | The value at `i`. The ones behind move forward | Values behind |
| `list_clear(&mut l)` | Destroys all values, the last one first, and keeps the memory | Length |
| `list_reserve(&mut l, n)` | Makes room for `n` more values. False without memory | Length |

A full list doubles its memory. If that fails, it tries the exact size that it
needs, and if that fails too, the list stays as it was. While only the exact size
is available, each push can move all values. Call `list_reserve` first to
allocate only once. Memory is only given back at the end of the list's life.

While a reference or slice from a list is in use, the list cannot be changed, so
it cannot point to memory that the list has left. Name a slice to loop over it:

```alloy
items := list_slice(&text);
for (c in &items) { sum += *c; }
```

`list_append` needs a type that copies, such as a number. Other values move in
with `list_push`.

A list of a [pool](#a-pool-for-firmware) grows inside one slot, so it cannot hold
more than fits in there. [words.alloy](../examples/words.alloy) uses a list of lists.

## Maps

`Map(K, V, A)` from `@std/map.alloy` finds values of type `V` by keys of type `K`.
A key occurs once. For a map without a heap, see
[Table](collections.md#table).

```alloy
#import "@std/heap_host.alloy";
#import "@std/map.alloy";
#insert map_new(u32, u32, Host) as new_counts;

count :: (counts: &mut Map(u32, u32, Host), id: u32) -> bool {
    match (map_find(&*counts, id)) {
        .Some(at) => { *map_value_mut(counts, at) += 1; return true; },
        .None => {},
    }
    match (map_insert(counts, id, 1)) { .Ok(_) => { return true; }, .Err(_) => { return false; }, }
}
```

`map_find` gives the position of an entry, and the position gives its key and
value. The time is the average, as many keys can share a bucket.

| Function | Result | Time |
|---|---|---|
| `map_new()` | An empty map, without memory yet | Constant |
| `map_len(&m)`, `map_capacity(&m)` | `usize`: entries stored, and entries that fit without more memory | Constant |
| `map_find(&m, key)` | `.Some(position)`, or `.None` | Constant |
| `map_has(&m, key)` | Whether the key is there | Constant |
| `map_key(&m, i)`, `map_value(&m, i)`, `map_value_mut(&mut m, i)` | `&K`, `&V` or `&mut V`, traps from the length on | Constant |
| `map_insert(&mut m, key, value)` | `.Ok(.Some(previous value))`, `.Ok(.None)` for a new key, or `.Err(value)` without memory | Constant |
| `map_remove(&mut m, key)` | `.Some(value)`, or `.None` without the key | Constant |
| `map_clear(&mut m)` | Destroys all entries, the last one first, and keeps the memory | Capacity |
| `map_reserve(&mut m, n)` | Makes room for `n` more entries. False without memory | Capacity |

Positions run from zero to the length, so this visits all entries:

```alloy
for (i in 0..map_len(&counts)) { total += *map_value(&counts, i); }
```

The order is the one of insertion, until `map_remove` moves the last entry to the
position of the removed one. It never depends on hashes or addresses, so the same
program always visits the same order. Setting the value of a known key keeps its
position.

`map_insert` destroys the key if there is no memory. Call `map_reserve(&mut m, 1)`
first to keep it. A map grows like a [list](#lists). An entry takes 12 bytes
besides its key and value, and their padding.

### Keys

All integers are keys. For other types, implement the trait `Key` from
`@std/key.alloy`, which `@std/map.alloy` imports. `Look` is what a search takes.
It can be a number, or a reference or slice from the key.

```alloy
#insert List(u8, Host) as Word;
#insert list_slice(u8, Host) as word_bytes;
#impl Key for Word { type Look = []u8; look = word_bytes; hash = bytes_hash; equal = bytes_equal; }
```

A `Map(Word, u32, Host)` owns its words, and `map_find(&m, "text")` needs no memory.
`bytes_hash` and `bytes_equal` are in `@std/bytes.alloy`. See
[word_count.alloy](../examples/word_count.alloy).

- `look` gives the `Look` of a key, `hash` a `u32` for it, and `equal` compares two.
- Equal values need equal hashes. A hash does not have to look random, so a small
  number can be its own hash.
- The results must not change while a map holds the key. Otherwise the entry may not be
  found again, and `table_remove` can stop the program. Memory stays intact.
- Someone who chooses the keys can give many of them the same bucket, and each search
  then takes time proportional to the length.

## The heap of the operating system

`@std/heap_host.alloy` has the allocator `Host`, which uses `malloc`, `realloc`
and `free` of the C library. It is a file of its own, because firmware usually
has no such functions, and importing it makes the linker look for them.

`Host` has no memory for types that need a larger alignment than two words, which
no type in Alloy does.

## A pool for firmware

`@std/heap_pool.alloy` declares allocators with a fixed number of slots, each for
one value of one type.

```alloy
#import "@std/heap_pool.alloy";

Node :: struct { id: u32; next: Option(Box(Node, Nodes)); }
#run { #insert pool("Nodes", "Node", 16); }
#insert box_new(Node, Nodes) as new_node;
```

`pool(name, type, count)` takes the name of the new allocator and the type as
strings. Allocating and releasing take constant time, and the pool cannot
fragment. If all slots are in use, `box_new` gives the value back.

The state is the `#protected` variable `nodes_pool`, named after the allocator in
lower case. Interrupt handlers and the main program can therefore share the pool,
and both can create and destroy boxes. The critical sections are only a few
instructions long, and the destructor of the value runs outside of them. As with
all protected state, `urgent` handlers cannot use the pool, and RV32IM is not
supported.

```alloy
critical { most := pool_peak(&nodes_pool); }
```

`pool_peak` gives the largest number of slots that were in use at the same time,
which shows how many the program needs. `pool_capacity` gives their number.

The pool starts as zeros, so it takes RAM but no flash. A slot takes the size of
the value, rounded up to whole words, and one word more, or eight bytes more if
the type contains 64-bit numbers. The pool itself adds two words.

[message_pool.alloy](../examples/message_pool.alloy) passes messages from an
interrupt handler to the main program, and moves only pointers.

## Write an allocator

An allocator is a type that implements `Allocator` from `@std/heap.alloy`. All
methods take sizes in bytes, and the alignment as a power of two.

| Method | Task |
|---|---|
| `allocate(size, align)` | New memory, or null. The size can be zero |
| `#unsafe resize(memory, old, size, align)` | Changes the size and keeps the content. The result can be elsewhere. Null leaves `memory` as it was |
| `#unsafe release(memory, size, align)` | Takes the memory back, with the size and alignment that it has |

Lists and maps use `resize`, and `Box` does not.

The methods have no receiver, so an allocator keeps its state at module scope,
and each one is a heap of its own. State that interrupt handlers use too belongs
in [`#protected` storage](critical.md).

## Limitations

- Boxes, lists and maps cannot hold references, slices or structs that contain them.
- A plain module variable cannot hold any of them. [`#protected`
  storage](critical.md) can, as an `Option` that starts as `.None`.
- `box_new` takes the value as an argument, so a large one is on the stack
  first unless the optimizer builds it in place.
