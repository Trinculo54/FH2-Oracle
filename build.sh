#!/bin/sh
# Builds oracle.exe with llvm-mingw's clang (on PATH).
#   ./build.sh <folder with sqlite3.c and sqlite3.h>     (the SQLite amalgamation from sqlite.org)
# The image base keeps oracle.exe clear of the game's exe, which it maps at 0x140000000.
set -e
cd "$(dirname "$0")"
clang -O1 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -I"$1" -c -o sqlite3.o "$1/sqlite3.c"
clang -O1 -Wall -Wno-unused-function -I"$1" -o oracle.exe oracle.c sqlite3.o -Wl,--image-base=0x10000000 -Wl,--disable-dynamicbase
rm sqlite3.o
