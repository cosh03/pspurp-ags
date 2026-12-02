#!/bin/bash
# machine-specific settings (PSPDEV, EMU_HOME, ...): untracked local.env in the repo root, see local.env.example
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
# build + stage + emulator run + logs: PSP/test.sh <outdir> "<steps>" [log tail lines]
cd "$(dirname "$0")/.."
G=${EMU_HOME:-$HOME/.cache/pspurp-emu-ags}/.config/ppsspp/PSP/GAME/${GAME:-AGS}
if [ -z "$NOBUILD" ]; then PSP/build.sh 2>&1 | tail -3; [ -f ${BUILD_DIR:-build-psp}/EBOOT.PBP ] || exit 1; fi
cp ${BUILD_DIR:-build-psp}/EBOOT.PBP $G/EBOOT.PBP
rm -f $G/agsdebug.log
PSP/play.sh "$1" "$2"
echo "--- lastrun"; cat $G/lastrun.log
echo "--- agsdebug"; tail -${3:-25} $G/agsdebug.log 2>/dev/null
grep -E "E\[|Unknown syscall|nvalid|crash|Exception" "$1/ppsspp.log" | grep -v UIAtlas | tail -8
