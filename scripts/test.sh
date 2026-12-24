#!/bin/sh
# Runs the tests inside the dev image: scripts/test.sh [plain|asan] [pytest args]
set -eu
cd "$(dirname "$0")/.."
VARIANT=plain
case ${1:-} in plain|asan) VARIANT=$1; shift ;; esac
exec docker run --rm --init -v "$PWD:/work" -e HAPROXY=/work/build/$VARIANT/haproxy \
	-e PYTHONDONTWRITEBYTECODE=1 -e ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:exitcode=99 \
	-e UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0 \
	haproxy-recode-dev python3 -m pytest -p no:cacheprovider -q "${@:-tests}"
