#!/bin/bash
# Tests fq: every case in cases.txt, then the command line. FQ=path tests a
# binary that is already built.
set -e
cd "$(dirname "$0")/../.."
TMP="$(mktemp -d)"
trap 'rm -r "$TMP"' EXIT
if [ -z "$FQ" ]; then
    make -s
    "$(make -s print-bin)" @demos/fq/lsp.rsp -o "$TMP/fq.c"
    cc -std=c11 -O2 -Wall -Werror -o "$TMP/fq" "$TMP/fq.c" -lm
    FQ="$TMP/fq"
fi

pass=0
fail=0
check() {   # name, expected, actual
    if [ "$2" == "$3" ]; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        printf 'FAIL  %s\n  expected: %s\n  got:      %s\n' "$1" "$2" "$3"
    fi
}

run_case() {
    [ -z "$filter" ] && return
    check "$filter" "$expected" "$(printf '%s' "$input" | "$FQ" -c "$filter" 2>&1 | sed 's/^fq: //')"
    filter= input= expected=
}

filter= input= expected=
while IFS= read -r line; do
    if [ -z "$line" ]; then run_case
    elif [ -z "$filter" ]; then [[ "$line" == "# "* ]] || filter="$line"
    elif [ -z "$input" ]; then input="$line"
    elif [ -z "$expected" ]; then expected="$line"
    else expected="$expected"$'\n'"$line"
    fi
done < demos/fq/cases.txt
run_case

# The command line: arguments, then what it prints and its exit status.
cli() {     # expected, stdin, arguments...
    local expected="$1" input="$2"
    shift 2
    local got status=0
    got="$(printf "$input" | "$FQ" "$@" 2>&1)" || status=$?
    check "fq $*" "$expected" "$got [$status]"
}

printf '{"n":1}\n{"n":2}' > "$TMP/a.json"
printf '# a comment\n.n +   # and another\n\t1\n' > "$TMP/filter"

cli $'{\n  "a": [\n    1\n  ],\n  "b": {},\n  "c": []\n} [0]' '{"a":[1],"b":{},"c":[]}' .
cli $'[\n\t1\n] [0]' '[1]' --tab .
cli $'[\n   1\n] [0]' '[1]' --indent 3 .
cli $'a\nb [0]' '["a","b"]' -r '.[]'
cli '{"a":{"c":1,"d":2},"b":3} [0]' '{"b":3,"a":{"d":2,"c":1}}' -cS .
cli $'1\n2 [0]' '' .n "$TMP/a.json"
cli '[{"n":1},{"n":2}] [0]' '' -cs . "$TMP/a.json"
cli $'2\n3 [0]' '' -f "$TMP/filter" "$TMP/a.json"
cli '[] [0]' '' -cs .
cli ' [0]' ' \n ' .
cli '["v",[1]] [0]' '' -nc --arg a v --argjson b '[1]' '[$a, $b]'
cli '-1 [0]' '' -n -- -1
cli 'null [1]' '{}' -e .a
cli ' [4]' '{}' -e empty
cli '1 [0]' '1' -e .
cli $'1\nfq: error: Cannot index number with "a"\n3 [5]' '{"a":1} 2 {"a":3}' .a
cli $'1\nfq: <stdin>:2:4: expected \',\' or \']\' [5]' '1\n[2 3]' .
cli $'fq: <stdin>:1:3: the input ends too soon [5]' '[1' .
cli $'fq: <stdin>:1:1: a number cannot start with 0 [5]' '012' .
cli $'fq: <stdin>:1:2: a control character must be escaped [5]' '"\t"' .
cli "fq: $TMP/none: no such file [5]" '' . "$TMP/none"
cli "fq: $TMP: cannot be read [5]" '' . "$TMP"
cli $'fq: bad filter: expected \']\'\n  [1, 2\n       ^ [3]' '' -n '[1, 2'
cli $'fq: bad filter: no function is named nope\n  1 | nope\n      ^ [3]' '' -n '1 | nope'
cli $'fq: bad filter: map does not take 0 argument(s)\n  map\n  ^ [3]' '' -n 'map'
cli $'fq: bad filter: $x is not defined\n  $x\n  ^ [3]' '' -n '$x'
cli $'fq: bad filter: comparisons do not chain; use \'and\'\n  1 < 2 < 3\n        ^ [3]' '' -n '1 < 2 < 3'
cli $'fq: unknown option -z\ntry fq --help [2]' '' -z .
cli $'fq: no filter given\ntry fq --help [2]' ''
deep="$(printf '[%.0s' $(seq 1001))"
cli "fq: <stdin>:1:1001: nested too deeply [5]" "$deep" .

echo "$pass passed, $fail failed"
[ "$fail" == 0 ]
