# fq

A JSON query tool in the manner of [jq](https://jqlang.org): give it a filter
and some JSON, and it prints what the filter yields.

```
$ echo '{"users":[{"name":"ann","age":41},{"name":"bo","age":29}]}' |
      ./demos/fq/run.sh -c '.users | sort_by(.age) | map({name, senior: (.age > 40)})'
[{"name":"bo","senior":false},{"name":"ann","senior":true}]
```

It was written to put FC through something other than a game: maps and lists,
strings, errors that carry a message, allocators, and a recursive evaluator
built on closures. [FRICTION.md](FRICTION.md) lists where the language, the
compiler or the standard library got in the way.

## Usage

```
./demos/fq/run.sh [options] <filter> [file...]
```

`--help` lists the options, which are jq's: `-r`, `-c`, `-n`, `-s`, `-S`, `-e`,
`-f`, `--tab`, `--indent`, `--arg` and `--argjson`. With no file it reads
standard input. The input is any number of JSON values, one after another.

It exits with 0, or 2 for a bad command line or output it cannot write, 3 for
a bad filter, and 5 if an input could not be read or the filter failed on one.
With `-e` it exits with 1 if the last result is false or null, and 4 if there
is none.

## Filters

- **Paths:** `.`, `.a`, `."a b"`, `.[0]`, `.[-1]`, `.[2:4]`, `.[]`, `..`, and
  `?` after any of them
- **Combining:** `a | b`, `a, b`, `(a)`
- **Building:** `[a]`, `{a, "b": f, (f): g, $x}`, `"text \(f)"`
- **Operators:** `+ - * / %`, `== != < <= > >=`, `and`, `or`, `//`
- **Control:** `if … then … elif … else … end`, `try f catch g`, `f as $x | g`,
  `reduce f as $x (start; step)`
- **Functions:** `add all any ascii_downcase ascii_upcase ceil contains empty
  endswith error first flatten floor from_entries fromjson group_by has index
  join keys last length limit ltrimstr map max max_by min min_by not range
  recurse reverse round rtrimstr select sort sort_by split sqrt startswith
  to_entries tojson tonumber tostring trim type unique unique_by values
  with_entries`

Left out: assignment (`|=`), `def`, `foreach`, `$x` patterns, regular
expressions, dates and `@format` strings.

A number that a filter only passes along prints as the input spelled it, so
64-bit ids survive. Arithmetic is in `f64`, as in jq.

Input may nest 1000 deep. A filter that builds something far deeper than that
(tens of thousands) overflows the stack.

## How it works

| File | |
|------|---|
| `json.fc` | the `json` type, its reader and writer, and jq's ordering |
| `syntax.fc` | the filter's syntax tree and its parser |
| `eval.fc` | the evaluator and the functions |
| `main.fc` | the command line, input and output |

A filter yields any number of values, so `eval` is a sequence function: it
hands each one over with `yield`. `a | b` is then "for each value of `a`, all
that `b` yields for it", with nothing collected in between:

```fc
| pipe({ left, right }) ->
    for v in eval(m, left, env, input) do yield_all eval(m, right, env, v?)
```

It yields `json!`, and `v?` passes a failure on to the next filter along.
`first` and `limit` are `seq.take`, which stops the filter it reads from.

Whatever one input needs comes from an arena that is reset before the next, so
memory does not grow with the number of inputs. Strings without escapes are
slices of the input text.

## Tests

`./demos/fq/test.sh` runs the cases in `cases.txt` (a filter, an input, and
what it prints) and then the command line. `FQ=path` tests a binary you built
some other way, with `--native` or a sanitizer.
