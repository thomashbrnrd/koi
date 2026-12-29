#!/bin/sh
# Checks the code: Biome for the page, clang-format for the app's C++ (its warnings come with build.sh), ruff for the Python. --fix corrects what it can.
set -e
cd "$(dirname "$0")"
ruff() { uvx ruff@0.17.8 "$@" --exclude third_party . ../engine ../tools; }
if [ "$1" = --fix ]; then
  npx --yes @biomejs/biome@2.6.12 check --write web
  uvx clang-format@23.1.8 -i *.cpp *.mm *.h
  ruff check --fix
  ruff format
else
  npx --yes @biomejs/biome@2.6.12 check web
  uvx clang-format@23.1.8 --dry-run --Werror *.cpp *.mm *.h
  ruff check
  ruff format --check
fi
