#!/usr/bin/env bash
# run_cli_tests.sh -- golden-transcript tests for orderbook_cli ('make check-cli').
#
#   bash tests/cli/run_cli_tests.sh <orderbook_cli> <case-dir> [case-name...]
#   UPDATE=1 bash tests/cli/run_cli_tests.sh ...   rewrite the expected files
#                                                 that exist from the output
#
# The same checks as run_cli_test.cmake (the CTest runner); the case format
# is described in tests/cli/README.md. Exit status 0 if every case passes.
set -u

if [ $# -lt 2 ]; then
    echo "usage: $0 <orderbook_cli> <case-dir> [case-name...]" >&2
    exit 2
fi
cli=$1
dir=$2
shift 2

tmp=$(mktemp -d "${TMPDIR:-/tmp}/cli_golden.XXXXXX") || exit 2
trap 'rm -rf "$tmp"' EXIT
export NO_COLOR=1

# CR removal (CRLF output on Windows, CRLF checkouts) and, for stdout, the
# two banner lines, which name the engine.
strip_cr() { tr -d '\r' < "$1" > "$2"; }
strip_banner() {
    if head -n 1 "$1" | grep -q '^Interactive Order Book -- ' && sed -n 2p "$1" | grep -q '^(run with '; then
        tail -n +3 "$1" > "$2"
    else
        cp "$1" "$2"
    fi
}

failed=0
passed=0
problems=""
note() { problems="$problems    $1"$'\n'; }

# run_one <label> [engine flag]: runs the CLI on the case's stdin and leaves
# the normalised stdout/stderr in $tmp/<label>.out/.err and the status in rc_<label>.
run_one() {
    local label=$1
    shift
    "$cli" "$@" ${args[@]+"${args[@]}"} < "$in" > "$tmp/cli-stdout" 2> "$tmp/cli-stderr"
    eval "rc_$label=$?"
    strip_cr "$tmp/cli-stdout" "$tmp/cli-stdout-nocr"
    strip_banner "$tmp/cli-stdout-nocr" "$tmp/$label.out"
    strip_cr "$tmp/cli-stderr" "$tmp/$label.err"
}

# check_one <label> <expected-file or empty>
check_one() {
    local label=$1 expected=$2 rc
    eval "rc=\$rc_$label"
    if [ "${UPDATE:-}" = 1 ] && [ -f "$case_path.stderr" ]; then
        cp "$tmp/$label.err" "$case_path.stderr"
        strip_cr "$case_path.stderr" "$tmp/want.err"
    fi
    if [ "$rc" != "$want_rc" ]; then note "$label: exit code $rc, expected $want_rc"; fi
    if ! cmp -s "$tmp/$label.err" "$tmp/want.err"; then
        note "$label: stderr differs:"
        problems="$problems$(diff -u "$tmp/want.err" "$tmp/$label.err" | head -n 20)"$'\n'
    fi
    if [ -n "$expected" ]; then
        # A file shared by both engines is only rewritten from --fast, so
        # an engine mismatch still shows up as a --classic failure.
        if [ "${UPDATE:-}" = 1 ] && { [ "$label" != classic ] || [ "$expected" != "$case_path.expected" ]; }; then
            cp "$tmp/$label.out" "$expected"
        fi
        strip_cr "$expected" "$tmp/want.out"
        if ! cmp -s "$tmp/$label.out" "$tmp/want.out"; then
            note "$label: stdout differs from $(basename "$expected"):"
            problems="$problems$(diff -u "$tmp/want.out" "$tmp/$label.out" | head -n 40)"$'\n'
        fi
    fi
}

if [ $# -gt 0 ]; then
    cases=("$@")
else
    cases=()
    for f in "$dir"/*.in; do
        [ -e "$f" ] || continue
        base=$(basename "$f")
        cases+=("${base%.in}")
    done
fi

for name in "${cases[@]}"; do
    case_path="$dir/$name"
    in="$case_path.in"
    problems=""
    if [ ! -f "$in" ]; then
        echo "FAIL $name: no $name.in"
        failed=$((failed + 1))
        continue
    fi

    args=()
    if [ -f "$case_path.args" ]; then
        while IFS= read -r a || [ -n "$a" ]; do
            a=${a%$'\r'}
            [ -n "$a" ] && args+=("$a")
        done < "$case_path.args"
    fi
    want_rc=0
    if [ -f "$case_path.exit" ]; then want_rc=$(tr -d '\r\n\t ' < "$case_path.exit"); fi
    if [ -f "$case_path.stderr" ]; then strip_cr "$case_path.stderr" "$tmp/want.err"; else : > "$tmp/want.err"; fi

    ran=0
    for engine in fast classic; do
        expected=""
        if [ -f "$case_path.$engine.expected" ]; then
            expected="$case_path.$engine.expected"
        elif [ -f "$case_path.expected" ]; then
            expected="$case_path.expected"
        fi
        if [ -n "$expected" ] || [ -f "$case_path.cross" ]; then
            run_one "$engine" "--$engine"
            check_one "$engine" "$expected"
            ran=1
        fi
    done
    if [ -f "$case_path.raw.expected" ]; then
        run_one raw
        check_one raw "$case_path.raw.expected"
        ran=1
    fi
    if [ -f "$case_path.cross" ]; then
        if [ "$rc_fast" != "$rc_classic" ]; then note "--fast exit code $rc_fast, --classic $rc_classic"; fi
        if ! cmp -s "$tmp/fast.out" "$tmp/classic.out"; then
            note "--fast and --classic stdout differ:"
            problems="$problems$(diff -u "$tmp/fast.out" "$tmp/classic.out" | head -n 40)"$'\n'
        fi
    fi
    if [ "$ran" = 0 ]; then note "no expected output (.expected, .fast.expected, .classic.expected, .raw.expected or .cross)"; fi

    if [ -n "$problems" ]; then
        echo "FAIL $name"
        printf '%s' "$problems"
        failed=$((failed + 1))
    else
        echo "ok   $name"
        passed=$((passed + 1))
    fi
done

echo "cli golden tests: $passed passed, $failed failed"
[ "$failed" = 0 ]
