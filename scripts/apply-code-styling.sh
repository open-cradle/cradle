#!/bin/bash
# Apply our .clang-format styling to all C++ source files.
# Note that this should be run from the root directory.
# The styling does not include third-party code in src/third-party.
find . -path ./src/third-party -prune -o -name '*.[chi]pp' -print | xargs -n1 clang-format -i -style=file
