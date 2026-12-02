#!/bin/bash
# source sync from a working copy to the build host (git lives there): BUILD_HOST (user@host) and
# REMOTE_WORKSPACE (folder under the remote home, default pspurp) come from the untracked local.env
[ -f "$(dirname "$0")/../local.env" ] && . "$(dirname "$0")/../local.env"
[ -n "$BUILD_HOST" ] || { echo "set BUILD_HOST in local.env (see local.env.example)" >&2; exit 1; }
rsync -a --exclude .git --exclude '/build*/' --exclude '/_deps/' --exclude local.env "$(dirname "$0")/../" "$BUILD_HOST:${REMOTE_WORKSPACE:-pspurp}/ags-psp/"
