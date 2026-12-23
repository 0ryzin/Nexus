#!/bin/bash
# The same small game started from NEXUS's library in every form a user can have it in: NSP, NSZ (one stream,
# and in blocks), XCI, XCZ, NUP, a program's NCA, NSO (a game's ExeFS folder, and alone) and NRO, with an
# update beside the packages (independent_engine.py; X11, as there).
#   independent_formats.sh <NEXUS binary> <empty folder> <nexus_engine.so> <build folder of engine/nexus>/guest
cd "$(dirname "$0")"; bad=0
for f in game_content/{base.nsp,base.nsz,base_blocks.nsz,base.xci,base.xcz,base.nup,program.nca,exefs/main.nso,main_zstd.nso} game_test.nro; do
  rm -rf "$2"
  NEXUS_ONLY_START=1 timeout 120 python3 independent_engine.py "$1" "$2" "$3" "$4/$f" > "$2.txt" 2>&1; r=$?
  if [ $r = 0 ] && grep -q "^PASS closed" "$2.txt"; then echo "PASS $f"; else echo "FAIL $f"; tail -n 30 "$2.txt"; bad=1; fi
done
exit $bad
