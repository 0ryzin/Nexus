#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Generates deko3d's headers and compiles deko3d for this host against include/switch.h.
# usage: build_host.sh <deko3d source tree> <libnx tree> <dir with dekodef and dekomme> <output dir> [compiler flags]
set -e
here=$(cd "$(dirname "$0")" && pwd)
dk=$1; nx=$2; tools=$3; out=$4; shift 4
mkdir -p "$out/gen" "$out/obj"
m="$dk/source/maxwell"
"$tools/dekodef" -h "$out/gen/engine_3d.h" -m "$out/gen/engine_3d.mme" "$m/engine_3d.def"
for e in compute copy inline gpfifo 2d; do "$tools/dekodef" -h "$out/gen/engine_$e.h" "$m/engine_$e.def"; done
"$tools/dekomme" -o "$out/gen/mme_macros.h" "$out/gen/engine_3d.mme" "$m"/*.mme
objs=
for f in "$dk"/source/*.cpp "$m"/*.cpp; do
    n=$(basename "$f" .cpp)
    [ "$n" = dk_swapchain ] && continue # needs a native window; presentation is tested by test_vi
    extra=
    [ "$n" = dk_variable ] && extra="-include $here/include/host_barrier.h"
    ${CXX:-g++} -std=gnu++17 -fno-exceptions -fno-rtti -g -O1 -w -fPIC "$@" -DDEBUG=1 -D__SWITCH__ -D__DK_INTERNAL__ $extra \
        -I"$here/include" -I"$nx/nx/include" -I"$dk/include" -I"$dk/source" -I"$dk/source/maxwell" -I"$out/gen" -c "$f" -o "$out/obj/$n.o"
    objs="$objs $out/obj/$n.o"
done
rm -f "$out/libdeko3d_host.a"
ar rcs "$out/libdeko3d_host.a" $objs
