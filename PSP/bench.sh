#!/bin/bash
# machine-specific settings (PSPDEV, EMU_HOME, ...): untracked local.env in the repo root, see local.env.example
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
# PSP/bench.sh <tag> <driver: PSPGE|Software> [extra steps]: test game title -> New Game -> intro -> first scene,
# fps/heap from lastrun.log stats (every 10 s) + screenshots in /tmp/agsbench-<tag>
cd "$(dirname "$0")/.."
G=${EMU_HOME:-$HOME/.cache/pspurp-emu-ags}/.config/ppsspp/PSP/GAME/${GAME:-AGS}
printf "[graphics]\ndriver=%s\n" "$2" > $G/psp.cfg
STEPS=${STEPS:-"wait:30 shot:title key:w:100 wait:0.5 shot:cursor key:z:150 wait:10 shot:s40 wait:10 shot:s50 key:z:150 wait:10 shot:s60 key:z:150 wait:10 shot:s70 key:z:150 wait:10 shot:s80 key:z:150 wait:10 shot:s90 $3"}
NOBUILD=1 PSP/test.sh /tmp/agsbench-$1 "$STEPS" 4 | grep -E "stats|error|shot|EXIT"
rm -f $G/psp.cfg
