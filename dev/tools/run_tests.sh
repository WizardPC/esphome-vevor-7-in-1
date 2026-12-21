#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Off-hardware tests of the Vevor 7-in-1 decoder.
#
#   dev/tools/run_tests.sh
#
# Steps: Python encoder selfcheck (must reproduce the rtl_433 frame byte for byte)
#        -> generate test frames -> compile the C++ tests (decoder, then component) -> run.
#
# Also run by GitHub on every push to main or to a pull request, with a full firmware
# build: .github/workflows/tests.yml
#
# No board access needed, so anyone can verify the decoder and the loop cannot break
# already-validated logic.
set -uo pipefail
DEV="$(cd "$(dirname "$0")/.." && pwd)"   # dev/: tools, tests, docs, logs
ROOT="$(cd "$DEV/.." && pwd)"            # repo root: esphome/ lives here, and nothing else
# A venv keeps its interpreter in bin/ on Linux and macOS, in Scripts/ on Windows (Git Bash).
venv_python() {
  if [ -x "$ROOT/$1/Scripts/python.exe" ]; then
    echo "$ROOT/$1/Scripts/python.exe"
  else
    echo "$ROOT/$1/bin/python"
  fi
}
DEV_PY="$(venv_python .venv-dev)"
HA_PY="$(venv_python .venv)"
export PYTHONUTF8=1   # Windows would otherwise read and print these files in its legacy encoding

if [ ! -x "$DEV_PY" ]; then
  echo "The development compiler (.venv-dev) is missing."
  echo "Install, from the repository root (does not affect the ESPHome toolchain):"
  echo "  python -m venv .venv-dev"
  echo "  then, with the python of that venv: -m pip install ziglang"
  exit 3
fi

mkdir -p "$DEV/build"
echo "=== 1. encoder selfcheck (does it reproduce the rtl_433 frame?) ==="
"$DEV_PY" "$DEV/tests/frames.py" --selfcheck || exit 1

echo "=== 2. generating the test frames ==="
"$DEV_PY" "$DEV/tests/frames.py" --vectors || exit 1

echo "=== 2b. generating the pulse scenarios (asynchronous path) ==="
"$DEV_PY" "$DEV/tests/frames.py" --pulses || exit 1

echo "=== 2c. generating the REAL bursts (dump regression vectors) ==="
"$DEV_PY" "$DEV/tests/frames.py" --captures || exit 1

echo "=== 3. compiling the C++ test ==="
# -Wall -Wextra, no -w: the test builds clean at this level, so a new warning is news rather
# than noise (hiding them would also hide the warning that announces a real defect).
"$DEV_PY" -m ziglang c++ -std=c++17 -Wall -Wextra \
  -I "$ROOT/esphome/components/vevor_7in1" -I "$DEV/tests" \
  "$DEV/tests/test_decoder.cpp" -o "$DEV/build/test_decoder" || exit 2
echo "binary: build/test_decoder"

echo "=== 4. run ==="
"$DEV/build/test_decoder" || exit 4

echo "=== 4b. the component itself, against a simulated station ==="
# The real vevor_7in1.cpp, compiled with the fakes of tests/stubs/ in place of ESPHome.
"$DEV_PY" -m ziglang c++ -std=c++17 -Wall -Wextra \
  -I "$DEV/tests/stubs" -I "$ROOT/esphome/components/vevor_7in1" \
  "$DEV/tests/test_component.cpp" "$ROOT/esphome/components/vevor_7in1/vevor_7in1.cpp" \
  -o "$DEV/build/test_component" || exit 2
"$DEV/build/test_component" || exit 4

echo "=== 5. firmware / example cards / entity listing consistency ==="
# This check used to live outside the suite: an entity rename or a file move could break it
# silently. It is now a step, and its failure fails the suite. It needs PyYAML and jinja2,
# present in the ESPHome environment.
if [ -x "$HA_PY" ]; then
  "$HA_PY" "$DEV/tools/check_ha_card.py" || exit 5
else
  echo "SKIPPED: $HA_PY missing (ESPHome environment) — step not run." >&2
  echo "  Entity consistency was NOT checked." >&2
fi

echo "=== 6. every template in the example cards is ACCEPTED by Home Assistant ==="
# The card's sky icon once used `(elevation | sin)` on a value in DEGREES: HA's `sin` takes radians,
# the power of a negative number is complex, HA refused the template and the icon vanished from the
# card. The offline simulation could not see it — it defined `sin` itself. This step simulates
# nothing: it posts the real templates to HA and fails on any refusal (skipped if HA's address is
# unknown — set $HA_URL or create .ha_url — or if HA is unreachable).
if [ -x "$HA_PY" ]; then
  "$HA_PY" "$DEV/tools/check_ha_templates.py" || exit 6
else
  echo "SKIPPED: $HA_PY missing — card templates NOT verified." >&2
fi
