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

## The heap of the operating system

`@std/heap_host.alloy` has the allocator `Host`, which uses `malloc`, `realloc`
and `free` of the C library. It is a file of its own, because firmware usually
has no such functions, and importing it makes the linker look for them.

`Host` has no memory for types that need a larger alignment than two words, which
no type in Alloy does.

## Write an allocator

An allocator is a type that implements `Allocator` from `@std/heap.alloy`. All
methods take sizes in bytes, and the alignment as a power of two.

| Method | Task |
|---|---|
| `allocate(size, align)` | New memory, or null. The size can be zero |
| `#unsafe resize(memory, old, size, align)` | Changes the size and keeps the content. The result can be elsewhere. Null leaves `memory` as it was |
| `#unsafe release(memory, size, align)` | Takes the memory back, with the size and alignment that it has |

`Box` does not resize. The method is there for containers that grow.

The methods have no receiver, so an allocator keeps its state at module scope,
and each one is a heap of its own. State that interrupt handlers use too belongs
in [`#protected` storage](critical.md).

## Limitations

- A box cannot hold references, slices or structs that contain them.
- A plain module variable cannot hold a box, but
  [`#protected` storage](critical.md) can.
- `box_new` takes the value as an argument, so a large one is on the stack
  first unless the optimizer builds it in place.
- There is no allocator for firmware in `std/` yet.
