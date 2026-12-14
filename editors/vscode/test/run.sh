#!/bin/sh
# Runs the extension test in a separate VS Code profile without a window.
# Set CODE to the VS Code binary if it is elsewhere. The launcher script on
# PATH returns before the test ends.
here=$(cd "$(dirname "$0")/.." && pwd)
profile=$(mktemp -d)
trap 'rm -rf "$profile"' EXIT
"${CODE:-/usr/share/code/code}" --ozone-platform=headless --disable-gpu \
    --user-data-dir="$profile" --extensions-dir="$profile/extensions" \
    --disable-workspace-trust --extensionDevelopmentPath="$here" \
    --extensionTestsPath="$here/test/index.js" >"$profile/log" 2>&1
status=$?
grep -E "extension test|AssertionError|Error:.*alloy" "$profile/log"
grep -q "extension test passed" "$profile/log" && exit $status
echo "extension test failed" >&2
exit 1
