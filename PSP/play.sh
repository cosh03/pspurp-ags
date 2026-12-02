#!/bin/bash
# machine-specific settings (PSPDEV, EMU_HOME, ...): untracked local.env in the repo root, see local.env.example
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
# Emulator test (build host): PSP/play.sh <outdir> "<steps>"   PPSSPP on Xvfb :106, silent.
#   GAME=<folder under ms0:/PSP/GAME> (default AGS); EBOOT is PSP/GAME/$GAME/EBOOT.PBP
#   Steps: wait:S key:<k>:<ms> kd:<k> ku:<k> shot:<name> mem
#   PPSSPP keys: z=Cross x=Circle a=Square s=Triangle space=Start v=Select q/w=L/R arrows=d-pad i/j/k/l=stick
OUT=$1; STEPS=$2; mkdir -p $OUT; D=${XVFB_DISPLAY:-:106}
export HOME=${EMU_HOME:-$HOME/.cache/pspurp-emu-ags} SDL_AUDIODRIVER=dummy
EB=$HOME/.config/ppsspp/PSP/GAME/${GAME:-AGS}/EBOOT.PBP
pkill -f "Xvfb $D " 2>/dev/null; sleep 0.3
Xvfb $D -screen 0 1024x768x24 >/dev/null 2>&1 & XP=$!; sleep 1
DISPLAY=$D PPSSPPSDL --windowed --log=$OUT/ppsspp.log $EB >/dev/null 2>&1 & PP=$!
sleep 3; WID=$(DISPLAY=$D xdotool search --pid $PP 2>/dev/null | tail -1)
T0=$(date +%s)
for s in $STEPS; do
  IFS=: read -r cmd a b <<<"$s"
  case $cmd in
    wait) sleep $a;;
    kd) DISPLAY=$D xdotool keydown --window $WID $a;;
    ku) DISPLAY=$D xdotool keyup --window $WID $a;;
    key) DISPLAY=$D xdotool keydown --window $WID $a; sleep $(awk "BEGIN{print ${b:-120}/1000}"); DISPLAY=$D xdotool keyup --window $WID $a; sleep 0.4;;
    shot) DISPLAY=$D import -window root -crop 1024x768+0+0 $OUT/$a.png 2>/dev/null; echo "shot $a at +$(($(date +%s)-T0))s";;
    mem) ps -o rss=,pcpu= -p $PP;;
  esac
  kill -0 $PP 2>/dev/null || { echo "EMULATOR EXITED at $s (+$(($(date +%s)-T0))s)"; break; }
done
kill $PP 2>/dev/null; sleep 1; kill -9 $PP 2>/dev/null; kill $XP 2>/dev/null
exit 0
