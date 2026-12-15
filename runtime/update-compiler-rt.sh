#!/bin/sh
# Copies the builtins in builtins.txt from an unpacked llvm-project release,
# such as llvm-project-23.1.7.src from the LLVM releases on GitHub.
set -eu
source=${1:?usage: update-compiler-rt.sh llvm-project-VERSION.src}
here=$(cd "$(dirname "$0")" && pwd)
builtins=$source/compiler-rt/lib/builtins
target=$here/compiler-rt
rm -rf "$target"
mkdir -p "$target/arm"
cp "$source/compiler-rt/LICENSE.TXT" "$source/compiler-rt/CREDITS.TXT" "$target"
cp "$builtins"/*.h "$builtins"/*.inc "$target"
grep -v '^#' "$here/builtins.txt" | while read -r _ file; do
  cp "$builtins/$file" "$target/$file"
done
basename "$source" .src | sed 's/^llvm-project-//' > "$target/VERSION"
