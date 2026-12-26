#!/bin/sh
cd "$(dirname "$0")" || exit 1
sh runtime/start.sh > log.txt 2>&1
sync
