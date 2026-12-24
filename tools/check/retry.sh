#!/bin/sh
# Runs a command that downloads (CMake's configure, say) up to three times, half a minute apart: a
# server that refuses or doesn't answer for a moment then doesn't fail a whole job.
#   sh tools/check/retry.sh <command> [arguments...]
[ $# -gt 0 ] || { echo "usage: retry.sh <command> [arguments...]" >&2; exit 2; }
try=1
while :; do
    "$@" && exit 0
    code=$?
    [ "$try" -lt 3 ] || exit "$code"
    try=$((try + 1))
    echo "retry.sh: $1 ended with $code; try $try of 3 in 30 s" >&2
    sleep 30
done
