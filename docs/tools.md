# Formatter, linter and API documentation

`alloyc fmt`, `alloyc lint` and `alloyc doc` take files and directories.
Directories are searched for `.alloy` files. Hidden directories, directories
named `build` and symbolic links are skipped there, but can be named directly.

| Exit code | Meaning |
|---|---|
| 0 | Success. Lint warnings do not change this |
| 1 | Invalid source, `fmt --check` found a difference, or a lint has error severity |
| 2 | Wrong options, or a file could not be read or written |

## Formatting

```sh
build/alloyc fmt std examples
build/alloyc fmt --check std examples
build/alloyc fmt - < examples/demo.alloy
```

The formatter sets the indentation to four spaces and the usual spacing
between tokens. It removes trailing blanks and repeated blank lines. Line
breaks stay where they are, so one-line bodies and wrapped expressions keep
their shape, and long lines are not wrapped. Comments stay in place. Blanks
before a comment at the end of a line are kept, so such comments can be
aligned. There are no style options.

`fmt` writes only files that change and prints their names. `--check` writes
nothing and lists the files that would change. With `-` it formats standard
input to standard output. A file with syntax errors is reported and left
alone, while other files are still formatted. The result is compared with the
input token by token before it is used.

Alloy source inside string literals of generators is not formatted.

## Lints

```sh
build/alloyc lint examples
build/alloyc lint --warnings-as-errors --allow=redundant-mut examples
```

| Rule | Reports |
|---|---|
| `unused-local` | A local variable or constant that nothing mentions |
| `redundant-mut` | `mut` on a local or parameter that is never assigned, mutably borrowed or mutably sliced |
| `unreachable-code` | The first statement after one that always returns or never ends, unless an [`#if`](language.md#code-for-some-builds-only) holds that one |

All rules warn by default. `--allow=RULE`, `--warn=RULE` and `--error=RULE`
set the severity of one rule, and the last option for a rule wins.
`--warnings-as-errors` turns every remaining warning into an error. Rule names
are stable and appear in brackets after each message.

Start a name with `_`, or use `_` alone, if a value is unused on purpose.
Values that own something with a `Drop` implementation are never reported,
since they may exist for their cleanup. Unused parameters and pattern
names are not reported either.

The linter checks each file as a program of its own with its imports, so the
file must pass `alloyc check`. Use `--target` for target-dependent code. Only
the named files are examined, not their imports. Generated code, `#meta` and
`#run` blocks, and build scripts are left out. A generic function is examined
only if the file instantiates it, because its locals have no types otherwise.
Code after an endless loop is not reported, as the checker requires a `return`
there.

## Documentation comments

`///` documents the declaration, field, variant or trait method that follows.
`//!` before the first declaration documents the file. Both must be on lines of
their own. Other comments, including `////`, stay private.

```
//! Access to the board timer.

/// Reads the counter.
///
/// # Safety
/// The clock of the timer must be on. See `timer_start`.
#unsafe timer_read :: () -> u32 { ... }
```

Blank lines separate paragraphs, and lines starting with `- ` form a list.
`# ` starts a heading, and lines between two ` ``` ` lines are shown as code.
A declaration name in backquotes becomes a link. Everything else is plain
text, so markup has no effect.

```sh
build/alloyc doc std
build/alloyc doc --output=build/api std examples/hal
```

The result is one HTML page per file and `index.html`, in `build/docs` by
default. Pages need no server, scripts or other files. They show types,
traits, implementations, functions, build-time functions, constants and global
storage, with signatures, generic bounds and links between them. Names are
resolved as in the code. Names outside the given files are not linked.

Unsafe and foreign functions say so, and a missing `# Safety` section is
pointed out. Fields of `#opaque` structs are left out. Declarations made by
`#run` blocks and `#insert` are marked as generated and name the line that made
them. Generated source can contain `///` comments as well. Tests and C imports
are not listed.

The same sources give the same pages. The output directory must be new, empty
or written by `alloyc doc` before. Pages of deleted files are removed, and
other files in it are left alone. Documentation expands generators, so run it
only on sources you trust.

## Editors and CI

The [language server](editor.md) formats documents and shows lints as
warnings. Other editors can pipe the buffer through `alloyc fmt -`, and replace
it only if the exit code is 0.

```sh
alloyc fmt --check src && alloyc lint --warnings-as-errors src && alloyc doc src
```

To run the checks before a commit, put this line into `.git/hooks/pre-commit`
after `#!/bin/sh`.
