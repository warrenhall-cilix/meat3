#!/usr/bin/env bash
# Degrade-teardown race repro on lavapipe: the B-stall scenario (test-mirror-lavapipe.sh 5.5) once, then in a loop under
# WDB_B_FAIL=degrade (5.14, WDB_DEGRADE_LOOPS runs, default 40) and under WDB_B_FAIL=lost (5.15, a quarter as many), on a
# CPU-limited container (--cpus=2: lavapipe's compute workers then lag the application's destroys, which is what exposed
# B executing work whose objects had already been freed). Every run must finish without a crash.
#   scripts/test-degrade-lavapipe.sh [--rebuild-image] [extra test-mirror-lavapipe.sh arguments]
# Env: WDB_DEGRADE_CPUS (2), WDB_DEGRADE_LOOPS (40), WDB_LAVAPIPE_BUILD (build-lavapipe-degrade), and everything
# test-mirror-lavapipe.sh reads. Logs land in <build>/lavapipe-logs/mirror-stall-{degrade,lost}/<run>/.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
export WDB_LAVAPIPE_DOCKER_ARGS="--cpus=${WDB_DEGRADE_CPUS:-2} ${WDB_LAVAPIPE_DOCKER_ARGS:-}"
export WDB_LAVAPIPE_BUILD=${WDB_LAVAPIPE_BUILD:-build-lavapipe-degrade}
export WDB_LAVAPIPE_TIMEOUT=${WDB_LAVAPIPE_TIMEOUT:-2400}
exec "$root/scripts/test-mirror-lavapipe.sh" --steps 5 --only 5.5,5.14,5.15 "$@"
