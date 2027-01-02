# CLAUDE.md

Guidance for Claude Code in this repository. Everything a human maintainer
needs lives in the files below; this file adds only what is specific to an AI
assistant.

## Where things are

- `docs/ARCHITECTURE.md`: the pipeline, what each source file does, the
  invariants the compiler relies on, and the language server design.
- `CONTRIBUTING.md`: build and test targets, the test layout and markers, the
  checklist for adding a feature or an AST/type kind, code conventions, and
  the engineering principles behind design decisions.
- `spec/fc-spec.html`: the language specification. `spec/examples.fc` is a
  runnable tour of the language; read it first.
- `spec/TODO.md`: open work, including the language server's known limits.
- `FEATURES.md`: the inventory of the language, stdlib, tooling and
  platforms, one line per feature.

## Rules for the assistant

- Git actions on the user's repository and branches are the user's: creating,
  switching or deleting a branch, committing, tagging, merging, pushing,
  pushing or popping the stash, and anything that discards or hides work
  (`reset --hard`, `checkout --` or `restore` over local changes, `clean`,
  `rebase`, `commit --amend`, force pushes). Each needs the user's explicit
  request for that specific action, given in the current turn. Permission
  never carries over: not from an earlier turn, not from one action to the
  next (a yes to commit is not a yes to push), and not from a description of
  the workflow ("we'll iterate with pushes" means iterating together, with
  the user approving each step). Before each such action, stop, report where
  things stand, and ask. Never invoke `/commit` on your own. Commit messages
  carry no Claude attribution (no `Co-Authored-By` line).
- Reading needs no permission, and neither does any other git command that
  leaves the user's files, index, branches, tags, stash and remote as they
  were: status, log, diff, show, blame, fetch, `stash list` and `stash show`,
  listing tags and branches, dry runs such as `clean -n`. Neither does
  working in an isolated copy of your own, such as a detached
  `git worktree add` in a scratch directory (removed when done) for a clean
  checkout or to build an older compiler, as long as it creates no branch
  and leaves the user's checkout alone. The user may also commit or change
  branches outside the session, so don't assume the repository state stays
  put. `.claude/settings.json` backs these rules with permission prompts.
- Run `make check` (the quick tier: the suite under gcc and through the
  native backend, the LSP and session tests, `spec/examples.fc`) before
  presenting a final summary of compiler changes. Run `make check-full` (adds
  clang and 16-bit slice lengths; CI runs it on every push) when the change
  shapes the emitted C or touches slice code. Also run `make test-asan` after
  changing memory handling, `make test-vscode` after changing
  `editors/vscode/extension.js`, and `make test-wine` after changing
  Windows-specific code (a stdlib `#if os == "windows"` branch, the C emitted
  for Windows). Changes only to `demos/` or `spec/` (other
  than `spec/examples.fc`) don't need the suite. `FILTER=regex` narrows any
  suite target to the tests whose category/name matches.
- Long jobs are judged by signs of life, not by a guess at how long they take.
  Run a suite, a corpus or a fuzz batch in the background under
  `tools/watched.py` (it stops a command that hangs and names the process),
  with no `timeout` around the whole. In a loop of your own, give each item its
  own short limit (`timeout 10 fcc ...`) and print progress as it goes. Write
  output to a file and read that, never through `| tail`, which shows nothing
  until the end and loses everything when the job is stopped. Run one heavy job
  at a time: every suite already uses all the cores, so two at once only make
  both slower.
- Notable feature work updates `FEATURES.md` in the same change: a language
  feature, a stdlib module or function family, a compiler option or tool,
  a supported platform or test target, or a change that makes an existing
  line wrong. Bug fixes and internal changes don't need it.
- `spec/fc-spec.html` and `src/` are the only authorities on the language.
  There is no grammar file; don't create one, and don't treat `spec/hist/` as
  current. If the spec doesn't settle a question, ask the user and then write
  the answer into the spec.
- Before proposing a language design decision, lay out how C, Rust, Zig and
  similar languages handle it, and check the spec for an existing rule.
- A compiler bug found while doing something else: confirm it with a
  reproduction, report it prominently, and ask before fixing it.

## FC syntax that is easy to get wrong

- No type annotations on `let`; the type comes from the right-hand side.
  Function parameters always have types.
- A `let` is read-only all through its own bytes: `p.x = 1` and `t[0] = 1`
  need `let mut`. Writes through a pointer or slice the variable holds follow
  that reference's type, so `xs[0] = 1` after `let xs = i32[] { ... }` is
  fine. There is no `let const`: read-only data is written at the value,
  `let xs = const i32[] { 1, 2 }`, which is static data (in `.rodata`) in a
  function too, so its elements are constants. Module lookup tables are
  written so, and a table of strings is `const (const str)[] { "a" }`.
  `const` covers the one reference it is written on, never what lies behind
  a field or element. Parameters, `for` variables and pattern
  bindings are `let`s too. A closure shares a `let mut` with its creator (by
  reference).
- Functions have no return type annotation. `->` introduces the body:
  `let f = (x: i32) -> x * 2`. `let f = (x: i32) -> i32 = ...` and
  `-> void` are both wrong.
- Match arms line up with `match` (the house style; indented arms also
  parse):
  ```fc
  match x with
  | some(v) -> use(v)
  | none -> fallback()
  ```
- Union variants are declared with a leading `|`, constructed qualified
  (`shape.circle(5)`), and matched bare (`| circle(r) -> ...`). Each variant
  has zero or one payload.
- `.` on a pointer dereferences one level (`p.field`). `->` is never field
  access.
- `for` needs `do`: `for i in 0..n do ...`, `for x in xs do ...`. There is
  no `while`; use `loop` with `break`.
- No compound assignment (`+=`), no `null` (use options), comments are `//`
  and `/* */` only, and indentation is spaces only.
- All names are lowercase `snake_case`, types and modules included (a
  convention the compiler does not enforce, followed everywhere).
