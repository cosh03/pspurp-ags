#!/bin/bash
# machine-specific settings (PSPDEV, EMU_HOME, ...): untracked local.env in the repo root, see local.env.example
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
# Build the PSP EBOOT (on the build host): PSP/build.sh [cmake --build args]
#   BUILD_DIR (default build-psp), JOBS (default 10), VERSION (default: git hash)
set -e
cd "$(dirname "$0")/.."
export PSPDEV=${PSPDEV:-/usr/local/pspdev}
export PATH=$PSPDEV/bin:$PATH
B=${BUILD_DIR:-build-psp}
V=${VERSION:-$(git rev-parse --short HEAD 2>/dev/null || echo dev)}
# EXTRA_FLAGS: more compile flags for a separate BUILD_DIR (e.g. -DPCTL_RELOAD_SELFTEST for PPSSPP tests)
# int32_t = int (newlib on the PSP makes it long; AGS overloads int/int32_t like other platforms)
OPT="-O2 -G0 -Wno-inline -DNDEBUG -fno-strict-aliasing -U__INT32_TYPE__ -D__INT32_TYPE__=int -U__UINT32_TYPE__ -D__UINT32_TYPE__=unsigned ${EXTRA_FLAGS}"
[ -f $B/CMakeCache.txt ] || cmake -S . -B $B -DCMAKE_TOOLCHAIN_FILE=$PSPDEV/psp/share/pspdev.cmake \
  -DCMAKE_BUILD_TYPE=Release -DAGS_NO_VIDEO_PLAYER=OFF -DAGS_BUILTIN_PLUGINS=ON \
  -DSDLSOUND_DECODER_SHN=OFF -DSDLSOUND_DECODER_COREAUDIO=OFF \
  -DCMAKE_C_FLAGS_RELEASE="$OPT" -DCMAKE_CXX_FLAGS_RELEASE="$OPT" >/dev/null
# version string for lastrun.log (only psp_system.cpp includes it)
VH=Engine/platform/psp/psp_version.h
echo "#define AGS_PSP_VERSION \"$V\"" > $VH.new
cmp -s $VH.new $VH && rm $VH.new || mv $VH.new $VH
rm -f $B/EBOOT.PBP
nice -n 10 cmake --build $B --target ags -j${JOBS:-10} "$@" 2>&1 | grep -E "error:|undefined reference|\*\*\*" | head -${ERRLINES:-40}
test -f $B/EBOOT.PBP || { echo "BUILD FAILED"; exit 1; }
rm -rf $B/.chk && mkdir $B/.chk && (cd $B/.chk && unpack-pbp ../EBOOT.PBP >/dev/null)
python3 PSP/check-imports.py $B/.chk/DATA.PSP psp-objdump | tail -3
# crash logger kernel module, shipped next to the EBOOT (see psp_install_crash_handler)
make -s -C PSP/exception/prx >/dev/null && cp PSP/exception/prx/exception.prx $B/exception.prx
ls -l $B/EBOOT.PBP; psp-size $B/ags | tail -1
