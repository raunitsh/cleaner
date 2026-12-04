#!/bin/sh
# usage: ./build.sh [release|debug|asan|tsan] [test]
set -e
cd "$(dirname "$0")"
mode=${1:-release}
out=build/$mode
mkdir -p "$out"
# -nostdinc++ makes any C++ standard header a compile error;
# -nostdlib++ keeps libstdc++ out of the link.
flags="-std=c++20 -Wall -Wextra -Wno-missing-field-initializers -Wshadow -fno-exceptions -fno-rtti -fno-threadsafe-statics -nostdinc++ -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -pthread"
link="-nostdlib++ -static-libgcc -lm"
case $mode in
  release) flags="$flags -O2 -D_FORTIFY_SOURCE=2 -fstack-protector-strong"; link="$link -s" ;; # no debug info or symbols
  debug)   flags="$flags -O0 -g3" ;;
  asan)    flags="$flags -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer" ;;
  tsan)    flags="$flags -O1 -g -fsanitize=thread" ;;
  *) echo "unknown mode: $mode" >&2; exit 2 ;;
esac
objs=
pids=
for f in src/*.cpp; do
  o=$out/$(basename "$f" .cpp).o
  objs="$objs $o"
  ${CXX:-g++} $flags -c "$f" -o "$o" & pids="$pids $!"
done
for p in $pids; do wait "$p"; done
${CXX:-g++} $flags $objs $link -o "$out/cleaner"
if [ "$2" = test ]; then
  ${CXX:-g++} $flags -Isrc tests/test.cpp $(echo "$objs" | sed "s|$out/main.o||") $link -o "$out/test"
fi
echo "built $out/cleaner"
