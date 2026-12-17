#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
make clean
make
ls -la KeyboardTouchpadLock.exe
sha256sum KeyboardTouchpadLock.exe
date '+%Y-%m-%d %H:%M:%S %Z'
