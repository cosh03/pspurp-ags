#!/bin/bash
# machine-specific settings (PSPDEV, EMU_HOME, ...): untracked local.env in the repo root, see local.env.example
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
# Relink the engine unstripped (build-psp/ags-syms.elf) and name the import stubs that check-imports flags.
cd "$(dirname "$0")/../${BUILD_DIR:-build-psp}/Engine"
export PSPDEV=${PSPDEV:-/usr/local/pspdev}; export PATH=$PSPDEV/bin:$PATH
L=$(sed 's#-o \.\./ags#-o ../ags-syms.elf#' CMakeFiles/ags.dir/link.txt)
eval "$L" 2>&1 | grep -v Winline | grep -E "error|undefined" | head
cp ../ags-syms.elf /tmp/ags-fix.elf && psp-fixup-imports /tmp/ags-fix.elf 2>/dev/null
python3 ../../PSP/check-imports.py /tmp/ags-fix.elf psp-objdump | grep -o "0x[0-9a-f]*" | sed 's/0x//' | while read a; do psp-nm /tmp/ags-fix.elf | grep -i "^$a " | head -1; done
