#!/bin/bash
# Builds the Vita VPK inside WSL:  bash runtime/vita/build.sh
# Output: runtime/vita/build/PizzaTower.vpk
set -e
export VITASDK="${VITASDK:-$HOME/vitasdk}"
export PATH="$VITASDK/bin:$PATH"
HERE="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$HERE/build"
cd "$HERE/build"
echo '#define PT_LINK_PAD 16' > linkpad.h     # every time, so that the same source gives the same program
cmake .. -DCMAKE_BUILD_TYPE=Release > /dev/null
rm -f PizzaTower.vpk
for try in 1 2 3; do
	out="$(make -j"${JOBS:-$(nproc)}" 2>&1)" || true
	echo "$out" | grep -E "error|Error|warning|PizzaTower.vpk|\[100%\]" || true
	[ -f PizzaTower.vpk ] && break
	# vita-elf-create needs room after the code segment: pad the code just past the page
	echo "$out" | grep -q "SCE data at end of segment" || break
	set -- $(arm-vita-eabi-readelf -lW pizzatower | grep -m1 "LOAD.*R E")
	end=$(( $3 + $5 ))
	gap=$(( (4096 - end % 4096) % 4096 ))
	pad=$(( $(sed 's/[^0-9]//g' linkpad.h) + gap + 64 ))
	echo "code segment ends $gap bytes before the data page: link padding now $pad bytes"
	echo "#define PT_LINK_PAD $pad" > linkpad.h
done
test -f PizzaTower.vpk && ls -la PizzaTower.vpk
