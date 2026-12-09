#!/usr/bin/env bash
set -euo pipefail

quint_tests=false
test_slice="1/1"
slice_supplied=false
while [ "$#" -gt 0 ]; do
  case "$1" in
    -h|--help)
      echo "Usage: scripts/check.sh [--quint [--slice INDEX/COUNT]]"
      echo "Configure and build the C core. With --quint, also run behavior and native fault checks."
      echo "--slice requires Meson >=1.8; CI audits that all slices cover the exact full inventory."
      echo "Set DML_QUINT_SCRIPT to run a Quint JavaScript entry point with Node (empty resets it)."
      exit 0
      ;;
    --quint) quint_tests=true; shift ;;
    --slice)
      if [ "$#" -lt 2 ]; then echo "error: --slice requires INDEX/COUNT" >&2; exit 1; fi
      test_slice="$2"; slice_supplied=true; shift 2
      ;;
    *) echo "error: unexpected arguments; use scripts/check.sh --help" >&2; exit 1 ;;
  esac
done
if [ "$quint_tests" != true ] && [ "$slice_supplied" = true ]; then
  echo "error: --slice requires --quint" >&2
  exit 1
fi

root_dir="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
build_dir="$root_dir/build/core-check"
# Bash 3.2 treats empty arrays as unset under nounset.
setup_args=(--wrap-mode=forcefallback -Dbuildtype=debug)
if [ "$quint_tests" = true ]; then
  build_dir="$root_dir/build/core-check-quint"
  setup_args+=(-Dquint_tests=true)
  if [ "${DML_QUINT_SCRIPT+x}" = x ]; then
    setup_args+=("-Dquint_script=$DML_QUINT_SCRIPT")
  fi
fi
if [ -f "$build_dir/meson-private/coredata.dat" ]; then
  setup_args+=(--reconfigure)
fi

meson setup "${setup_args[@]}" "$build_dir" "$root_dir"
meson compile -C "$build_dir"
if [ "$quint_tests" = true ]; then
  python -B "$root_dir/tests/check_ci_inventory.py" --build-dir "$build_dir" --slice "$test_slice"
  # Never let an old complete log substitute for this invocation's results.
  rm -f "$build_dir/meson-logs/testlog.json"
  if [ "$test_slice" = "1/1" ]; then
    meson test -C "$build_dir" --print-errorlogs
  else
    meson test -C "$build_dir" --print-errorlogs --slice "$test_slice"
  fi
  python -B "$root_dir/tests/check_ci_inventory.py" --build-dir "$build_dir" --slice "$test_slice" --verify-log
else
  echo "==> C core build passed; behavioral checks did not run (use --quint)."
fi
