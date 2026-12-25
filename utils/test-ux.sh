#!/bin/sh
# Keyboard and interface UX checks, linked with the built nchat objects except
# main.cpp.o and uicontroller.cpp.o (input is scripted). Offline only.
set -eu
cd "$(dirname "$0")/.."
source_dir=$(pwd -P)
build_dir=${1:-build}
cmake --build "$build_dir" --target nchat
cd "$build_dir"
compiler=$(sed -n 's/^CMAKE_CXX_COMPILER:FILEPATH=//p' CMakeCache.txt)
test -n "$compiler"
defines=$(sed -n 's/^CXX_DEFINES = //p' CMakeFiles/nchat.dir/flags.make)
includes=$(sed -n 's/^CXX_INCLUDES = //p' CMakeFiles/nchat.dir/flags.make)
sh -c '"$1" -std=gnu++14 -fno-access-control -DNCURSES_WIDECHAR '"$defines $includes"' \
  -I"$2/src" -c "$2/utils/test-ux.cpp" -o test-ux.o' sh "$compiler" "$source_dir"
link=$(sed \
  -e 's@CMakeFiles/nchat.dir/src/main.cpp.o@test-ux.o@' \
  -e 's@CMakeFiles/nchat.dir/src/uicontroller.cpp.o@@' \
  -e 's@-o bin/nchat@-o test-ux@' \
  CMakeFiles/nchat.dir/link.txt)
sh -c "$link"
./test-ux
rm -f test-ux test-ux.o
