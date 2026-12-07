#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
# One entry point for full verification: TAK-X suite, multi-format CLI suite,
# TAK 2.3.3 decorrelation/loud-stereo/roundtrip suites, and (when Reference Takc.exe
# is available via TAKC_EXE or Reference/Applications/Takc.exe) the reference
# cross-check matrix and encoder/decoder matrices.
#
# Run from any directory:
#
#     sh tests/run_all.sh
#
# Exits non-zero if anything fails; failing logs are kept and their path shown.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd) || exit 1
cd "$ROOT" || exit 1

if [ -n "${TAKC_BIN:-}" ]; then
    TAKC="$TAKC_BIN"
elif [ -f "$ROOT/build/bin/takc.exe" ]; then
    TAKC="$ROOT/build/bin/takc.exe"
elif [ -f "$ROOT/build/bin/Release/takc.exe" ]; then
    TAKC="$ROOT/build/bin/Release/takc.exe"
elif [ -f "$ROOT/build/bin/takc" ]; then
    TAKC="$ROOT/build/bin/takc"
else
    echo "missing built takc binary under build/bin/ (build first with cmake)"
    exit 1
fi

REFERENCE="${TAKC_EXE:-}"
if [ -z "$REFERENCE" ] && [ -f "$ROOT/Reference/Applications/Takc.exe" ]; then
    REFERENCE="$ROOT/Reference/Applications/Takc.exe"
fi
if [ -n "$REFERENCE" ]; then
    case "$(uname -s 2>/dev/null || echo unknown)" in
        MINGW*|MSYS*|CYGWIN*) ;;
        *)
            case "$REFERENCE" in
                *.exe|*.EXE)
                    command -v wine >/dev/null 2>&1 || REFERENCE=""
                    ;;
            esac
            ;;
    esac
fi

PY="${PYTHON:-python3}"
"$PY" -c "import sys" >/dev/null 2>&1 || PY=python

WORK=$(mktemp -d "${TMPDIR:-/tmp}/taktests.XXXXXX") || exit 1
cleanup() {
    rc=$?
    if [ "$rc" -eq 0 ]; then
        rm -rf "$WORK"
    else
        echo "logs kept in $WORK"
    fi
    exit $rc
}
trap cleanup EXIT

failed=0
run_suite() { # name command...
    name=$1
    shift
    if "$@" >"$WORK/$name.log" 2>&1; then
        summary=$(grep '^SUMMARY \[' "$WORK/$name.log" | tail -1 || true)
        if [ -n "$summary" ]; then
            echo "PASS  $name  ($summary)"
        else
            echo "PASS  $name"
        fi
    else
        echo "FAIL  $name"
        tail -20 "$WORK/$name.log" | sed 's/^/      /'
        failed=$((failed + 1))
    fi
}

export TAKC_BIN="$TAKC"
if [ -n "$REFERENCE" ] && [ -f "$REFERENCE" ]; then
    export TAKC_EXE="$REFERENCE"
fi

UNIT_BIN="$(dirname "$TAKC")/takx_unit_tests"
case "$TAKC" in
    *.exe) UNIT_BIN="$(dirname "$TAKC")/takx_unit_tests.exe" ;;
esac
if [ -f "$UNIT_BIN" ]; then
    echo "== cpp_unit_tests (C++20 unit tests)"
    run_suite cpp_unit_tests "$UNIT_BIN"
fi

echo "== test_conformance (TAK-X normative conformance vectors)"
run_suite test_conformance "$PY" "$ROOT/tests/test_conformance.py"

echo "== test_takx (TAK-X full suite)"
run_suite test_takx "$PY" "$ROOT/tests/test_takx.py"

echo "== test_multiformat (multi-format lossless & lossy CLI suite)"
run_suite test_multiformat "$PY" "$ROOT/tests/test_multiformat.py"

if [ -n "$REFERENCE" ] && [ -f "$REFERENCE" ]; then
    echo "== takdecomp_matrix (reference cross-check)"
    run_suite matrix sh "$ROOT/tests/takdecomp_matrix.sh"
fi

# Run matrix suites inside isolated temp dir so no test_matrix/ files pollute the repo.
mkdir -p "$WORK/run" && cd "$WORK/run" || exit 1
case "$TAKC" in
    *.exe) BIN_EXT=.exe ;;
    *) BIN_EXT= ;;
esac
cp "$TAKC" "./ours_takc$BIN_EXT" || exit 1
chmod +x "./ours_takc$BIN_EXT" 2>/dev/null || true
export TAKC_BIN="./ours_takc$BIN_EXT"

if [ -n "$REFERENCE" ] && [ -f "$REFERENCE" ]; then
    cp "$REFERENCE" ./reference_takc.exe || exit 1
    export TAKC_EXE=./reference_takc.exe
else
    unset TAKC_EXE
fi

echo "== generated test WAVs (ffmpeg)"
run_suite wavs "$PY" "$ROOT/tests/generate_test_wavs.py"

for suite in test_decorrelation_fixtures test_loud_stereo test_roundtrip; do
    echo "== $suite"
    run_suite "$suite" "$PY" "$ROOT/tests/$suite.py"
done

if [ -n "${TAKC_EXE:-}" ] && [ -f "${TAKC_EXE:-}" ]; then
    for suite in test_decoder_matrix test_encoder_matrix; do
        echo "== $suite"
        run_suite "$suite" "$PY" "$ROOT/tests/$suite.py"
    done
fi

echo
echo "failed: $failed"
[ "$failed" -eq 0 ]
