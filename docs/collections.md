# Fixed-capacity collections

`std/` contains a vector that stores a bounded number of values without a heap.
It owns its elements, so they follow the normal move and `Drop` rules, and its
storage is part of the value itself. Put it in a local, a struct or a task.

```alloy
#import "../std/vector.alloy";
#insert vector_new(u32, 8) as new_samples;

#test keeps_samples :: () {
    mut samples := new_samples();
    vector_push(&mut samples, 40);
    #assert(vector_len(&samples) == 1);
}
```

Only the constructor needs an `#insert`, because nothing in a call to it names
the element type. Write the type as `Vector(u32, 8)` in fields and signatures.

## Vector

| Function | Result | Time |
|---|---|---|
| `vector_new()` | An empty vector | Capacity |
| `vector_len(&v)`, `vector_capacity(&v)` | `usize` | Constant |
| `vector_push(&mut v, value)` | `.Ok(new length)`, or `.Err(value)` if full | Constant |
| `vector_pop(&mut v)` | `.Some(last)`, or `.None` if empty | Constant |
| `vector_clear(&mut v)` | Destroys all values, the last one first | Length |

A push into a full vector changes nothing and returns ownership of the value.
Ignoring the result destroys the rejected value at that statement. Moving a
vector moves its elements. At the end of its life it destroys the remaining
ones, the last one first.

## Storage

Each slot is an `Option(T)`, so an unused slot holds no value of `T` and none
has to be invented. The tag costs one byte per slot, rounded up to the alignment
of `T`. A slot for a `u8` takes 2 bytes and one for a `u32` takes 8. The vector
adds a `usize`. `size_of(Vector(u32, 8))` gives the total.

A capacity of zero is valid. Such a collection is always both empty and full,
so it hands every value back.

## Limitations

- The capacity is at most 65,536 and is part of the type.
- Elements cannot be references, slices or structs that contain them.
- The fields are private to the module, and module-level storage needs literal
  initializers, so a collection cannot be a global or `#protected` state.
- Small collections are returned by value. Constructors and moves copy the whole
  storage unless the optimizer builds it in place.
- The operations need a running program and are not available in `#run`.
