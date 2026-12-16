# Alloy language server

Run `alloyc lsp` over standard input and output. Pass a target such as
`--target=thumbv8m.main-none-eabi` for target-dependent layout and checks,
and `--cpu` and `--float-abi` as for a build, since C headers can depend on
them. Pass the `-I` and `-D` options of the build as well if its headers need
them, or if generators read [C macros](generators.md#c-macros).
The server uses full document synchronization and UTF-16 positions.
Open trusted projects only. Analysis expands generators and reads their
inputs. Opening a build.alloy script collects its plan without executing
the actions.

Use an optimized compiler, since every edit analyzes the file with its
imports and generators. The `debug` preset is several times slower on files that read a large device description.
A second build directory keeps the server in use while you work on the
compiler:

```sh
cmake --preset editor
cmake --build --preset editor
```

## Neovim

From this checkout start Neovim with

```sh
nvim --cmd "let g:alloyc='$PWD/build/alloyc'" --cmd 'luafile editors/neovim.lua' examples/math.alloy
```

Alternatively source [the setup file](../editors/neovim.lua) from your
configuration. Set `vim.g.alloy_target` before loading it to cross-check
embedded sources, and `vim.g.alloy_cpu` and `vim.g.alloy_float_abi` for the
exact core. `vim.g.alloy_header_options` is a list of `-I` and `-D` options.
Use K for hover, gd for definition and Ctrl-X Ctrl-O in
insert mode for completion, and grr and grn to find references and rename.
Use `:lua vim.lsp.buf.document_symbol()` for
a list of declarations and `:lua vim.lsp.buf.format()` to format the file.

[The syntax file](../editors/nvim/syntax/alloy.vim) adds highlighting.

## VS Code

[The extension](../editors/vscode) highlights Alloy files and runs the
language server. Building it needs npm.

```sh
cd editors/vscode
npm install
npm run package
code --install-extension alloy.vsix
```

Set `alloy.compiler` to the compiler unless `alloyc` is on `PATH`, for example
`${workspaceFolder}/build-release/alloyc`, and `alloy.target` to check embedded
sources, with `alloy.cpu` and `alloy.floatAbi` for the exact core.
`alloy.headerOptions` is a list of `-I` and `-D` options. Changing a
setting restarts the server, as does the command *Alloy:
Restart Language Server*. In a folder that is not trusted the server does not
start, and only highlighting works.

`npm test` checks the extension with `build/alloyc` in a separate VS Code
profile without a window.

## Scope

Clients can request hover and definitions for resolved names, struct
fields, variants and trait methods, completion, document symbols, and
formatting of whole documents. After a dot, completion lists the members
of what comes before it, also while the statement is unfinished.
Elsewhere it lists declarations and common keywords. Generic functions
without an instance are not type checked, so there a member is only
known if the types leading to it are written down. Values inside `#run`
and `#meta` have no members to list.

The server also answers requests for references, signature help and
semantic highlighting. References to fields and module declarations come
from all Alloy files below the open folder, except in hidden and `build`
directories.

Rename works on the same files. It analyzes the result before it
answers, and refuses if that has a new error, if a name would change its
meaning, or if it cannot tell what a name stands for, for example in
code with a syntax error or if branches of an
[`#if`](language.md#code-for-some-builds-only) each declare the name. It also refuses for C functions, `main`,
generated declarations and those outside the open folder. Names in
assembly, linker scripts and debugger scripts are not changed, so check
those after renaming a function that they use.

Files without errors also show [lints](tools.md#lints) as warnings, each
with its rule name as the code. The server checks the edited file on
open and change, using unsaved buffers for existing Alloy imports.
Changes to a dependency are reflected on the next request or edit to its
importer. An error in a dependency or in generated code is marked at the
import or `#insert` that it came through, with the originating location
in the message. In a file with syntax errors names are still resolved,
without type checks. The definition of a generated declaration is the
code that generated it. C imports have no location to go to. Files must
use local Unix file URIs.

The server keeps an analysis until the document, an import or a
generator input changes, and skips edits that are already outdated when
it gets to them.
