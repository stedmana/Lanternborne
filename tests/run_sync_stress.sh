#!/usr/bin/env bash
# Builds tests/test_sync_stress.c (plain and with ThreadSanitizer) and runs it for every combination of the semaphore and
# condition-variable switches. Linux host (WSL); no other part of the runtime is needed.
set -euo pipefail
cd "$(dirname "$0")/.."
out=${OUT:-/tmp/sync-stress}; mkdir -p "$out"
CC=${CC:-cc}
src=(tests/test_sync_stress.c src/runtime_sema.c src/runtime_mutex.c)
$CC -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -Isrc "${src[@]}" -o "$out/plain"
$CC -std=gnu11 -O1 -g -Wall -Wextra -pthread -fsanitize=thread -Isrc "${src[@]}" -o "$out/tsan"
fail=0
# ThreadSanitizer of older toolchains fails on kernels with high mmap randomisation ("unexpected memory mapping"):
# run it without address-space randomisation.
for bin in plain tsan; do
  run=("$out/$bin"); [ $bin = tsan ] && run=(setarch "$(uname -m)" -R "$out/$bin")
  for wake in 0 1; do for per in 0 1; do for spin in 0 50; do for skip in 0 1; do
    tag="$bin wake=$wake per=$per spin=$spin skip=$skip"
    if BB_SEMA_WAKE_AFTER_UNLOCK=$wake BB_SEMA_LOCK_PER_SEMA=$per BB_SEMA_SPIN_US=$spin BB_COND_SKIP_IDLE=$skip \
       TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" "${run[@]}" > "$out/log.txt" 2>&1; then
      echo "ok   $tag  $(grep -E 'ping-pong|cond queue \(errorcheck' "$out/log.txt" | tr -s ' ' | tr '\n' ' ')"
    else
      echo "FAIL $tag"; tail -30 "$out/log.txt"; fail=1
    fi
  done; done; done; done
done
exit $fail
