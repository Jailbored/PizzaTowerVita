#!/bin/bash
# Builds a private hardfp vitaGL without the startup splash screen into ~/vitagl-nosplash.
# The SDK's stock vitaGL shows a splash that creates a second GXM context, which
# Vita3K rejects (SCE_GXM_ERROR_ALREADY_INITIALIZED). build.sh links this copy when it exists.
set -e
export VITASDK=${VITASDK:-~/vitasdk}
export PATH=$VITASDK/bin:$PATH
SRC=${VITAGL_SRC:-~/vitasrc/vitaGL}
# vitaGL from git needs a vitashark of the same age; build it into the same folder.
SHARK=${VITASHARK_SRC:-~/vitasrc/vitaShaRK}
# the versions in the released VPK; folders that are already there are used as they are
get() {
	[ -d "$1" ] && return
	git clone "https://github.com/Rinnegatamante/$2" "$1" && git -C "$1" checkout -q "$3"
}
get "$SRC" vitaGL 7635e3ceb3c52e34ca2e51d2281628d6c756a35b
get "$SHARK" vitaShaRK df24065e65098b2d1ac533760109ad4367573f28
rm -rf ~/vitashark-nosplash-src && cp -r "$SHARK" ~/vitashark-nosplash-src
(cd ~/vitashark-nosplash-src && make -j"${JOBS:-$(nproc)}" > build.log 2>&1) || (tail -20 ~/vitashark-nosplash-src/build.log; exit 1)
rm -rf ~/vitagl-nosplash && cp -r "$SRC" ~/vitagl-nosplash && cd ~/vitagl-nosplash
cp ~/vitashark-nosplash-src/source/vitashark.h source/     # not the older one in the SDK
make clean >/dev/null 2>&1 || true
make -j"${JOBS:-$(nproc)}" NO_SPLASHSCREEN=1 > build.log 2>&1 || (tail -20 build.log; exit 1)
cp ~/vitashark-nosplash-src/libvitashark.a .
ls -la libvitaGL.a libvitashark.a
