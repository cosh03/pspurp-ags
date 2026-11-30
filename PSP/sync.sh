#!/bin/bash
# laptop -> moonfall source sync (git lives on moonfall)
rsync -a --exclude .git --exclude '/build*/' --exclude '/_deps/' "$(dirname "$0")/../" moonfall@10.77.0.2:psp-easyrpg/ags-psp/
