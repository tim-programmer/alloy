# Testing the compiler

```sh
cmake --preset default
cmake --build --preset default
ctest --preset default
```

This runs the language and tool tests, and the seed programs in `fuzz/seeds`.
The seeds in `valid` have tests of their own, apart from one for a device.
Several record each `Drop` in a trace, to check cleanup after moves, early
returns, replaced values and cancelled tasks. Every seed in `invalid` names its
expected error in the first line, and `syntax` holds code that only has to parse. For all of them the tests
also format twice and repeat diagnostics or compare cached and clean objects.

`tests/board.py` checks [tests on a board](projects.md#tests-on-a-board) with a
stand-in for the debug server that keeps memory and registers but runs no
code. With a FRDM-MCXN947 connected, this also runs real tests on it, those of
`tests/float.alloy` with both float ABIs, nested interrupts with `--basepri` in
`tests/basepri.alloy`, and those of the
[FreeRTOS example](../examples/freertos/README.md) if its kernel is there:

```sh
python3 tests/board.py build/alloyc --hardware
```

The `sanitize` preset runs the same tests with a compiler that stops at memory
errors and undefined behaviour.

## Fuzzing

The fuzz targets need Clang and have a build directory of their own. They are
built with AddressSanitizer and UndefinedBehaviorSanitizer and are not part of
a normal build.

```sh
cmake --preset fuzz
cmake --build --preset fuzz
ctest --preset fuzz
```

The test fuzzes every stage for 15 seconds, which suits CI. Use the runner
for longer sessions. `--corpus` keeps interesting inputs for the next run.

```sh
python3 fuzz/run.py build-fuzz --seconds=900 --jobs=2 --corpus=build-fuzz/corpus
python3 fuzz/run.py build-fuzz --seconds=600 --stage=lowering --jobs=8
```

| Target | Runs | Checks besides sanitizers |
|---|---|---|
| `fuzz-lexing` | Lexer | Token order and bounds, and that comments change nothing |
| `fuzz-parsing` | Parser and formatter | Equal messages when repeated. Formatting keeps the syntax tree and is idempotent |
| `fuzz-generating` | `#run` blocks and `#meta` functions | Equal output and messages when repeated |
| `fuzz-documents` | XML input through `std/svd.alloy` | The same |
| `fuzz-checking` | Expansion, all semantic checks and the linter | Equal messages when repeated, and equal verdicts for the formatted program |
| `fuzz-lowering` | The above and LLVM lowering for the host, Cortex-M33 and RV32 | Accepted programs give modules that pass the LLVM verifier, and equal code when repeated |

Equal code for equal input is what the [build cache](projects.md#build-cache)
relies on. Rejected programs must report an error. Most mutations work on
whole tokens, so that many programs get past the parser.

Fuzzed programs are never compiled to machine code or executed. `#run`
expressions and generators are interpreted by the compiler as usual, with a
budget of 50,000 generator steps. The targets leave out the source files that
start tools or import files, and the runner refuses to start a target that
contains such functions. `read_file` and `read_xml` see only the fuzzed
document. Each input has a limit of 20 seconds, and each process 2 GiB of
memory.

## Findings

The runner stores a failing input in `build-fuzz/findings` and prints commands
to reproduce and minimize it. To replay any input, pass it to its target.

```sh
build-fuzz/fuzz-lowering build-fuzz/findings/lowering-crash-...
build-fuzz/fuzz-lowering -minimize_crash=1 -runs=20000 -exact_artifact_path=small.alloy build-fuzz/findings/lowering-crash-...
```

Fix the problem, then add the minimized input to `fuzz/regressions` with a name
that says what went wrong. Inputs for `fuzz-documents` go to
`fuzz/regressions/xml`. The normal tests and all later fuzzing sessions include
them.

A run depends on timing, so the same `--seed` need not find the same inputs.
Failing inputs themselves reproduce exactly.

## What this shows

These are tests, not proofs. They show that the properties above held for the
inputs tried. In particular, they do not show that

- the ownership and borrow rules are sound, or that every accepted program is
  free of memory errors. Wrongly accepted programs go unnoticed if their module
  is valid. Only the hand-written tests check the meaning of programs
- machine code is correct, since Clang and the linker are not fuzzed
- imports, packages, C headers, project builds or the language server resist
  arbitrary input. The fuzz targets do not cover them
- all optimization levels agree
