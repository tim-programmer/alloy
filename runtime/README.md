# Runtime helpers

[compiler-rt](compiler-rt) holds the builtins of LLVM's compiler-rt, version
[23.1.7](compiler-rt/VERSION), that code for a microcontroller can need:
division and 64-bit arithmetic without instructions for them, and floating
point without an FPU. They are the portable C versions, plus the Arm EABI
wrappers in [arm](compiler-rt/arm). Helpers for 128-bit integers, half
precision and complex numbers are left out, since Alloy has no such types.

`alloyc` compiles them for the target of an image and links the ones that it
calls, see [runtime helpers](../docs/projects.md#runtime-helpers). They have
the same license as Alloy, see [LICENSE.TXT](compiler-rt/LICENSE.TXT).

To move to another version of LLVM, download `llvm-project-VERSION.src.tar.xz`
from the [LLVM releases](https://github.com/llvm/llvm-project/releases),
unpack it, and run

```sh
runtime/update-compiler-rt.sh path/to/llvm-project-VERSION.src
```

It copies the files named in [builtins.txt](builtins.txt) and the headers.
Compare the list with `compiler-rt/lib/builtins/CMakeLists.txt` of the new
version first.
