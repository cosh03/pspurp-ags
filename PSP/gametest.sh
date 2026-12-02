#!/bin/bash
# machine-specific settings (PSPDEV, EMU_HOME, ...): untracked local.env in the repo root, see local.env.example
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
# PSP/gametest.sh <game dir> <name>: stage a game next to a copy of the EBOOT (standalone mode) in the emulator
# memory stick, run ~50 s (Cross / R / Start presses), print lastrun.log + key engine log lines; shots in /tmp/agsgame-<name>
cd "$(dirname "$0")/.."
SRC=$1; N=$2
G=${EMU_HOME:-$HOME/.cache/pspurp-emu-ags}/.config/ppsspp/PSP/GAME/AGS-$N
mkdir -p $G
find "$SRC" -maxdepth 1 -type f ! -iname "*.dll" ! -iname "winsetup.exe" -exec ln -f {} $G/ \; 2>/dev/null || cp -a "$SRC"/. $G/
cp ${BUILD_DIR:-build-psp}/EBOOT.PBP $G/EBOOT.PBP; touch $G/debuglog; rm -f $G/agsdebug.log $G/lastrun.log
GAME=AGS-$N PSP/play.sh /tmp/agsgame-$N "${STEPS:-wait:12 shot:a key:z:120 wait:6 shot:b key:space:120 wait:6 key:w:100 key:z:120 wait:6 shot:c key:z:120 wait:8 shot:d key:z:120 wait:8 shot:e}" | grep -E "EXIT"
echo "--- $N"; grep -vE "^(lastrun|player|version|build|return|start)=" $G/lastrun.log
grep -E "Engine version|Game title|native resolution|data version|Requested script|ERROR|WARN|rror|plugin|Plugin" $G/agsdebug.log | grep -v "fps=" | head -12
