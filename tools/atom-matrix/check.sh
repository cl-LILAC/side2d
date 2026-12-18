#!/bin/sh
set -eu
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
"${CXX:-c++}" -std=c++11 -Wall -Wextra -Werror -pedantic tests/matrix.cpp -o "$out/test"
"$out/test"
python3 -m unittest discover -s tests -v
