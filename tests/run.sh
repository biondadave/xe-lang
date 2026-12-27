#!/usr/bin/env bash
# Usage: run.sh XEC FILE.xe
#
# tests/bad/*.xe must be rejected: the first line is "// LINE: message", giving
# the line of the error and part of its text. Everything else must print exactly
# what is in FILE.out, whether compiled with -O0, compiled with -O2 or run by
# the JIT, and must exit with status 0. If present, FILE.in is standard input
# and FILE.args holds command line arguments. FILE.c is compiled with cc and linked
# in, and then there is no JIT run.
set -u
xec=$1 file=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail() { echo "FAIL $file: $*" >&2; exit 1; }

if [[ $file == */bad/* ]]; then
  want=$(sed -n '1s,^// ,,p' "$file")
  "$xec" -c "$file" -o "$tmp/out.o" 2> "$tmp/err" && fail "was accepted"
  head -1 "$tmp/err" | grep -qF ":${want%%:*}:" || fail "wrong line: $(cat "$tmp/err")"
  head -1 "$tmp/err" | grep -qF -- "${want#*: }" || fail "wrong message: $(cat "$tmp/err")"
  exit 0
fi

input=/dev/null
[[ -f ${file%.xe}.in ]] && input=${file%.xe}.in
args=()
[[ -f ${file%.xe}.args ]] && read -ra args < "${file%.xe}.args"
check() {
  local what=$1; shift
  timeout 20 "$@" < "$input" > "$tmp/got" 2> "$tmp/err"
  local status=$?
  [[ $status == 0 ]] || fail "$what: exit status $status: $(head -5 "$tmp/err")"
  diff "${file%.xe}.out" "$tmp/got" >&2 || fail "$what: wrong output"
}
extra=()
if [[ -f ${file%.xe}.c ]]; then
  cc -O1 -c "${file%.xe}.c" -o "$tmp/extra.o" || fail "the C part does not compile"
  extra=("$tmp/extra.o")
fi
for level in -O0 "-O0 -g" -O2 "-O2 -g"; do
  "$xec" $level "$file" "${extra[@]}" -o "$tmp/prog" || fail "$level: does not compile"
  check "$level" "$tmp/prog" "${args[@]}"
done
[[ ${#extra[@]} == 0 ]] || exit 0
check --run "$xec" --run "$file" "${args[@]}"
