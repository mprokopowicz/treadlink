#!/usr/bin/env bash
# Build and run every host_test/test_*.c. Needs only a C compiler (set CC to
# choose one). Exits non-zero if a test fails to build or fails.
set -euo pipefail
cd "$(dirname "$0")/.."

CC=${CC:-cc}
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT

# (-Wno-comment: GCC rejects a // comment ending in a backslash, clang does not,
# and it is harmless)
flags=(-std=gnu11 -g -Wall -Wextra -Werror -Wno-comment
    -Ihost_test/stubs
    -Icomponents/config_store/include
    -Icomponents/data_bridge/include
    -Icomponents/ble_ftms_client/include
    -Icomponents/web_server/include)

# Use the sanitizers if this compiler has them
if echo 'int main(void) { return 0; }' |
    "$CC" -fsanitize=address,undefined -x c - -o "$build/probe" 2>/dev/null; then
    flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all)
fi

total=0
failed=0
for test in host_test/test_*.c; do
    name=$(basename "$test" .c)
    # The firmware sources each test is linked with
    case $name in
        test_data_bridge) sources=(components/data_bridge/data_bridge.c) ;;
        test_ftms_parser) sources=(components/ble_ftms_client/ftms_parser.c) ;;
        test_web_util)    sources=(components/web_server/web_util.c) ;;
        *)                sources=() ;;
    esac

    total=$((total + 1))
    # (the ${...+...} form keeps an empty array legal in bash 3.2)
    if "$CC" "${flags[@]}" "$test" ${sources[@]+"${sources[@]}"} -lm -o "$build/$name" &&
        "$build/$name"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        failed=$((failed + 1))
    fi
done

echo "$((total - failed))/$total test programs passed"
[ "$failed" -eq 0 ]
