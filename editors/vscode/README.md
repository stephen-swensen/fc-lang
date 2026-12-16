# FC Language — VSCode extension

Editor support for the [FC](../../README.md) language, backed by the compiler's
built-in language server (`fcc --lsp`), interactive session
(`fcc --interactive`) and native backend (`fcc --native -g`, for debugging).

## Features

- **Syntax highlighting** (TextMate grammar — works even without the server;
  block comments nest, matching the compiler).
- **Indentation on Enter** — after a line that opens a block (ending in `=`,
  `->`, `do`, `then`, `else`) the next line is indented; after
  `match ... with` it lines up with the `match`, where the arms go, also when
  the `match` is inside the line (`let r = match x with`).
- **Live diagnostics** — error squiggles as you type, from the real compiler.
- **Hover** — inferred type of the identifier under the cursor, plus its doc
  comment: the run of `//` lines directly above a definition, and the `//`
  trailing a struct/union field.
- **Inferred-type annotations** — each `let`'s inferred type, shown either
  *inline* after the name (`let x: i32`, default) or as a CodeLens on the line
  *above*, selectable with the `fc.typeDisplay` setting. A function binding shows
  just its inferred return type (`: -> i32` inline, `:-> i32` as a lens), since
  the parameter types are already written at the definition site. (Hovering a
  name shows the full type.)
- **Go to definition** — module-level functions, structs, unions, modules;
  block-locals (parameters, `let`s, `for` variables, match bindings); and
  struct fields (jumps to the field's declaration).
- **Imports** — the names in an `import` statement are live: hover or jump from
  the imported name, its `as` alias, or the module in the `from` clause.
- **Completion** — keywords, in-scope/top-level names, and `.`/`::` members.
  Inside an `import`, the names offered are the ones its `from` clause actually
  exposes, and the `from` clause itself completes modules, namespaces, and
  dotted routes. (Write the `from` clause first: it is what the names on the
  left are looked up in.)

- **Interactive session** — **Shift+Enter** sends the selection to an FC
  interactive session (`fcc --interactive`) in a terminal named *FC
  Interactive*, starting one if there is none. With no selection it sends the
  top-level item the cursor is in (a function with its body, a struct, a
  module, a comment with the item below it) and moves to the next item, so
  repeated presses step through a file. The session reports errors at the
  file's own lines, so they open in the editor on a click, and a name the file
  declares further down is reported as not defined in the session yet. Lines
  selected from inside a function are read as written. The session's
  inputs run strictly in order, so a selection that uses something declared
  further down needs that sent first. The commands are *FC: Send to
  Interactive Session* (also on the editor's context menu) and *FC: Start
  Interactive Session*. The session needs Linux x86-64.

- **Scripts** — an `.fcx` file (an FC script, the input `fcc --interactive
  script.fcx` enters) gets the same highlighting, diagnostics, hover,
  completion and type annotations, checked as a session enters it: after the
  `.fc` files beside it (or the program of the nearest `lsp.rsp`) and the
  standard library, with each item seeing only the items above it, so a
  name declared again shadows the earlier one. Every item's errors are shown,
  not only the first. A `#!/usr/bin/env -S fcc --interactive` first line is a
  comment, so a script can be made executable.

- **Debugging** — **F5** builds the program of the FC file in the editor with
  `fcc --native -g` and debugs it with gdb: breakpoints in `.fc` files,
  stepping, and FC variables shown as FC writes them. See
  [Debugging](#debugging) below.

By default the server merges the installed standard library and the open file's
sibling `.fc` files into every analysis, so `import ... from std::...` resolves.
Diagnostics are shown for every file in that analysis, open or not, except the
standard library's own files.

### Project files (`lsp.rsp`)

For projects spanning multiple directories, drop an `lsp.rsp` file at the project
root. The server discovers it by walking up from the file you're editing and
treats it as authoritative — a file it lists is analyzed with exactly the
inputs it lists (instead of guessing via the sibling/stdlib heuristic), so
cross-directory imports resolve correctly. A file under it that it does not
list is analyzed as if there were no `lsp.rsp`, and gets a note saying so.
It is an ordinary compiler response file: each line
holds command-line arguments (input paths, globs, `--flag`s), paths are relative
to the `lsp.rsp` itself, `#`/`//` begin comments, and `@other.rsp` pulls in
another file. The very same file works on the CLI as `fcc @lsp.rsp`. Example:

```
# lsp.rsp — the project's compilation unit
src/*.fc
lib/*.fc
stdlib/io.fc        # opt into just the stdlib modules you use
--flag debug
```

## Debugging

**F5** in an FC file builds the file's program with `fcc --native -g` and runs
it under gdb through Microsoft's C/C++ extension (`ms-vscode.cpptools`), which
must be installed, as must gdb. The program is the one the language server
analyzes the file in, so any file of it will do: the nearest `lsp.rsp` that
lists the file (see [Project files](#project-files-lsprsp)), else the file, the
`.fc` files beside it and the standard library. The same is in the editor's
Run menu (the ▷ at the top right) as *Debug Program*, and in the Command
Palette as *FC: Debug Program*.

The build is a task, *fc: build \<program\>*, which VS Code runs before the
program starts and again on each restart (the circular arrow on the debug
toolbar), so a restart picks up your edits. Its terminal comes to the front
only when the build fails, with fcc's errors, and VS Code then asks whether to
debug the last build anyway.

Set a breakpoint first (click left of a line number), or the program may
finish before there is anything to see. While it is stopped, the debug toolbar
at the top of the window steps it. Stepping follows FC lines (through tail
calls too), the call stack names FC functions, and the Variables pane shows
each function's parameters and the locals in scope, by their FC names, with
values as FC writes them: `"text"`, `some(5)`, `err(7)`, `shape.circle(1.5)`,
`color.green`, and slices that expand into their elements. Watch expressions
are C's, over FC's representation: a slice is `{ ptr, len }` (so `xs.ptr[2]`),
a union `{ tag, payload }` (so `s.payload.rect.x`); the FC language spec's
§Native backend lists them all. Debugging needs Linux x86-64, as `--native`
does.

### Arguments for `main`

*Debug Program with Arguments...* (in the same Run menu, and the Command
Palette) asks for them, offering the ones you gave the program last time, and
writes no file. A line is split into words as a shell splits them:
`-v "two words"` is two arguments.

### `launch.json`

To keep arguments or other settings, add a configuration to the workspace's
`.vscode/launch.json` (*Run and Debug* → *create a launch.json file*, or *Add
Configuration…* → *FC: Debug a program*). F5 then runs the configuration
selected in the Run and Debug view; with no `launch.json`, it debugs as above.

```json
{
  "type": "fc",
  "request": "launch",
  "name": "Debug app",
  "args": ["--level", "2"],
  "fccArgs": ["--flag", "debug"]
}
```

`args` are the program's arguments: a list, or a line split as above, and
`"${command:fc.pickArgs}"` asks for them at each launch (the snippet *FC: Debug
a program, asking for its arguments*). `fccArgs` are more options for the
build (options an `lsp.rsp` holds, such as `--flag` and `-l`, apply already).
`cwd` (by default the directory of the `lsp.rsp`, else of the file), `env`,
`stopAtEntry` (stop at the start of `main`), `output` (where the executable
goes; a temporary directory by default) and `gdb` are as their names say.

With no folder open there is no task: the build runs as debugging starts, its
errors go to the *FC Debug* output panel, and a restart reruns the last build.

## Install

From the repository root:

```sh
sudo make install    # put `fcc` on PATH and the stdlib in the data dir (needs root)
make install-vscode  # package + install the extension via the editor CLI (NO sudo)
```

Then reload the VSCode window (Command Palette → "Developer: Reload Window").

The extension is **dependency-free** — it drives `fcc --lsp` with VSCode's
built-in Node runtime, so there is no `npm install` step. `install-vscode`
packages a `.vsix` by hand (no `vsce`) and installs it with
`code --install-extension`, because modern VSCode ignores extensions that are
merely copied into `~/.vscode/extensions`. Run it as your normal user (not
root). Override the editor CLI with `FC_CODE_CLI=codium` (or `cursor`, …); if no
CLI is found it falls back to unpacking into `~/.vscode/extensions` (then fully
restart the editor). Linux is the supported target.

If the server can't be started (a wrong `fc.serverPath`, say), the extension
shows an error instead of waiting on it. If the server exits while you work,
the extension restarts it and re-sends the open documents, up to three times in
three minutes; after that it shows an error and stops, and reloading the window
starts it again.

## Settings

- `fc.serverPath` (default `"fcc"`) — path to the `fcc` binary, for the
  language server, the interactive session and the debugger's builds. Set this to an absolute build
  path (e.g. `.../build/linux/fcc`) if `fcc` is not on `PATH`.
- `fc.stdlibPath` (default empty) — directory holding the stdlib `.fc` files;
  sets `FCC_STDLIB_DIR` for the server, the session and debug builds. Leave empty to use the installed
  location (or, failing that, a `stdlib` directory under the server's working
  directory).
- `fc.typeDisplay` (default `"inline"`) — how each `let`'s inferred type is
  shown: `"inline"` (after the name, as an inlay hint), `"codelens"` (on the line
  above), or `"off"`. The server always provides both; this selects which the
  editor renders, and changes apply immediately.

In `"inline"` mode the hints honor the built-in `"editor.inlayHints.enabled"`
setting; `"codelens"` mode uses VSCode's standard CodeLens rendering, which also
honors `"editor.codeLens"` (scoped to `[fc]` by default).
