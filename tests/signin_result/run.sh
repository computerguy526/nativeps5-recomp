#!/bin/bash
# Host test of NPS5_SIGNIN_RESULT_BYTES (libSceSigninDialog). usage: tests/signin_result/run.sh
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); O=$(mktemp -d); trap 'rm -rf "$O"' EXIT
clang -std=c11 -O1 -Wall -I"$R/pkg/runtime/core" -I"$R/pkg/runtime/modules/libSceSigninDialog" \
  "$R/tests/signin_result/main.c" "$R/pkg/runtime/modules/libSceSigninDialog/ps4_signin_dialog.c" -o "$O/t" -lpthread
"$O/t"
