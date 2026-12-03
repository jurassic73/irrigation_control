#!/bin/sh
# Build and run the desktop unit tests for src/rules.h. Needs any C++17 compiler.
set -e
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/irrigation_test_rules"
${CXX:-c++} -std=c++17 -Wall -Wextra -I src tests/host/test_rules.cpp -o "$out"
"$out"
