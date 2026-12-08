// FC language client — dependency-free.
//
// VSCode's extension host is Node/Electron, so we drive `fcc --lsp` directly
// with the built-in `child_process` + a tiny JSON-RPC transport. No npm install,
// no vscode-languageclient; `make install-vscode` packages these files as a .vsix.

const vscode = require("vscode");
const cp = require("child_process");
const fs = require("fs");
const os = require("os");
const path = require("path");

let proc = null;
let diagColl = null;
let nextId = 1;
const pending = new Map();          // id -> {resolve, reject}
let buf = Buffer.alloc(0);
const versions = new Map();         // uri -> document version
let ready = false;                  // initialize answered; documents may be synced
let stopping = false;               // deactivate() is shutting the server down
const restarts = [];                // times of recent automatic restarts

/* ---- transport ---- */

function send(msg) {
  if (!proc || proc.killed) return false;
  const body = Buffer.from(JSON.stringify(msg), "utf8");
  proc.stdin.write(`Content-Length: ${body.length}\r\n\r\n`);
  proc.stdin.write(body);
  return true;
}

// A request to the server. Rejects at once when no server is running, and when
// the server exits before answering (see onExit), so a provider never waits on
// a dead process.
function request(method, params) {
  const id = nextId++;
  return new Promise((resolve, reject) => {
    pending.set(id, { resolve, reject });
    if (!send({ jsonrpc: "2.0", id, method, params })) {
      pending.delete(id);
      reject(new Error("FC language server is not running"));
    }
  });
}

// The result of a request, or `fallback` when the server is unavailable.
async function query(method, params, fallback) {
  try { return await request(method, params); } catch (_) { return fallback; }
}

function notify(method, params) {
  send({ jsonrpc: "2.0", method, params });
}

function onMessage(msg) {
  if (msg.id !== undefined && (msg.result !== undefined || msg.error !== undefined)) {
    const p = pending.get(msg.id);
    if (p) {
      pending.delete(msg.id);
      msg.error ? p.reject(msg.error) : p.resolve(msg.result);
    }
  } else if (msg.method === "textDocument/publishDiagnostics") {
    applyDiagnostics(msg.params);
  }
  // The server issues no client-bound requests, so nothing else to handle.
}

function handleData(chunk) {
  buf = Buffer.concat([buf, chunk]);
  for (;;) {
    const headerEnd = buf.indexOf("\r\n\r\n");
    if (headerEnd < 0) return;
    const header = buf.slice(0, headerEnd).toString("ascii");
    const m = /Content-Length:\s*(\d+)/i.exec(header);
    const start = headerEnd + 4;
    if (!m) { buf = buf.slice(start); continue; }
    const len = parseInt(m[1], 10);
    if (buf.length < start + len) return;          // wait for the rest
    const bodyStr = buf.slice(start, start + len).toString("utf8");
    buf = buf.slice(start + len);
    try { onMessage(JSON.parse(bodyStr)); } catch (_) { /* ignore */ }
  }
}

/* ---- LSP <-> VSCode conversions ---- */

function toRange(r) {
  return new vscode.Range(r.start.line, r.start.character, r.end.line, r.end.character);
}

function applyDiagnostics(params) {
  if (!diagColl) return;
  const uri = vscode.Uri.parse(params.uri);
  const items = (params.diagnostics || []).map((d) => {
    const diag = new vscode.Diagnostic(
      toRange(d.range),
      d.message,
      (d.severity || 1) - 1                      // LSP Error=1 -> VSCode Error=0
    );
    if (d.source) diag.source = d.source;
    return diag;
  });
  diagColl.set(uri, items);
}

/* ---- document sync (full text) ---- */

function didOpen(doc) {
  if (doc.languageId !== "fc" || !ready) return;
  const uri = doc.uri.toString();
  versions.set(uri, doc.version);
  notify("textDocument/didOpen", {
    textDocument: { uri, languageId: "fc", version: doc.version, text: doc.getText() },
  });
}

function didChange(doc) {
  if (doc.languageId !== "fc" || !ready) return;
  const uri = doc.uri.toString();
  const version = (versions.get(uri) || 0) + 1;
  versions.set(uri, version);
  notify("textDocument/didChange", {
    textDocument: { uri, version },
    contentChanges: [{ text: doc.getText() }],
  });
}

function didClose(doc) {
  if (doc.languageId !== "fc" || !ready) return;
  const uri = doc.uri.toString();
  versions.delete(uri);
  notify("textDocument/didClose", { textDocument: { uri } });
}

function docPos(document, position) {
  return {
    textDocument: { uri: document.uri.toString() },
    position: { line: position.line, character: position.character },
  };
}

// How inferred-type annotations are shown: "inline" (after the name, `let x: T`,
// default), "codelens" (above the line), or "off". The server always offers both
// CodeLens and inlay hints; this picks which the editor actually renders.
function typeDisplayMode() {
  return vscode.workspace.getConfiguration("fc").get("typeDisplay") || "inline";
}

/* ---- activation ---- */

/* ---- server lifecycle ---- */

// Start `fcc --lsp`, initialize it, and send it every open FC document. Returns
// false (after telling the user) when the server cannot be started. When it
// exits unexpectedly it is restarted, up to three times in three minutes.
async function startServer() {
  const cfg = vscode.workspace.getConfiguration("fc");
  const command = cfg.get("serverPath") || "fcc";
  const stdlibPath = cfg.get("stdlibPath") || "";
  const env = Object.assign({}, process.env);
  if (stdlibPath) env.FCC_STDLIB_DIR = stdlibPath;

  ready = false;
  buf = Buffer.alloc(0);
  let child;
  try {
    child = cp.spawn(command, ["--lsp"], { env });
  } catch (err) {
    vscode.window.showErrorMessage(`FC: cannot launch '${command} --lsp': ${err.message}`);
    return false;
  }
  proc = child;
  // A missing binary is reported asynchronously, as an 'error' event, and the
  // process then never answers initialize: race the two.
  const failed = new Promise((resolve) => {
    child.on("error", (err) => resolve(err));
    child.on("exit", (code) => resolve(new Error(`exited with code ${code}`)));
  });
  child.on("exit", () => onExit(child));
  child.stdout.on("data", handleData);
  // Server diagnostics never reach the client over stderr, but surface crashes.
  child.stderr.on("data", (d) => console.error("fcc --lsp:", d.toString()));

  const init = request("initialize", { processId: process.pid, rootUri: null, capabilities: {} })
    .then(() => null, (err) => err);
  const err = await Promise.race([init, failed]);
  if (err) {
    vscode.window.showErrorMessage(
      `FC: language server '${command}' failed to start (${err.message}). Set 'fc.serverPath'.`
    );
    if (proc === child) proc = null;
    return false;
  }
  notify("initialized", {});
  ready = true;
  versions.clear();
  vscode.workspace.textDocuments.forEach(didOpen);
  return true;
}

// The server process ended: fail its outstanding requests and, unless the
// extension is shutting down, start a new one.
function onExit(child) {
  if (proc !== child) return;
  proc = null;
  ready = false;
  for (const p of pending.values()) p.reject(new Error("FC language server exited"));
  pending.clear();
  if (stopping) return;
  const now = Date.now();
  while (restarts.length && now - restarts[0] > 180000) restarts.shift();
  if (restarts.length >= 3) {
    vscode.window.showErrorMessage(
      "FC: the language server keeps exiting; not restarting it. Reload the window to try again."
    );
    return;
  }
  restarts.push(now);
  startServer();
}

/* ---- interactive session (fcc --interactive) ---- */

let session = null;                 // the terminal running the session
let sessionCwd = undefined;         // its working directory
let sessionReady = null;            // resolves once it can be sent input

// The session's terminal, started if there is none. Its first input waits a
// moment: the session reads what arrives early at its first prompt, but the
// terminal echoes whatever it is sent before the session has started.
function interactiveSession(document) {
  if (session && session.exitStatus === undefined) return session;
  const cfg = vscode.workspace.getConfiguration("fc");
  const stdlibPath = cfg.get("stdlibPath") || "";
  const folder = document && vscode.workspace.getWorkspaceFolder(document.uri);
  sessionCwd = folder ? folder.uri.fsPath
    : document && document.uri.scheme === "file" ? path.dirname(document.uri.fsPath)
    : undefined;
  session = vscode.window.createTerminal({
    name: "FC Interactive",
    shellPath: cfg.get("serverPath") || "fcc",
    shellArgs: ["--interactive"],
    cwd: sessionCwd,
    env: stdlibPath ? { FCC_STDLIB_DIR: stdlibPath } : undefined,
  });
  sessionReady = Promise.resolve(session.processId)
    .then(() => new Promise((resolve) => setTimeout(resolve, 500)));
  return session;
}

// A line that begins a top-level item: one at the left margin that does not
// go on with the item above it (a match arm, `else`, a closing bracket).
function startsItem(document, line) {
  const text = document.lineAt(line).text;
  return /^\S/.test(text) && !/^([|)\]}]|(else|then|with|do|in)\b)/.test(text);
}

function isComment(document, line) {
  return /^\s*(\/\/|$)/.test(document.lineAt(line).text);
}

// The top-level item at `line`, from the line that begins it to the line
// before the next, and with the item below them for a comment at the left
// margin. { first, last }, or null on a blank line.
function itemAt(document, line) {
  if (document.lineAt(line).isEmptyOrWhitespace) return null;
  let first = line;
  while (first > 0 && !startsItem(document, first)) first--;
  let last = line;
  for (;;) {
    while (last + 1 < document.lineCount && !startsItem(document, last + 1)) last++;
    let onlyComments = true;
    for (let l = first; l <= last && onlyComments; l++) onlyComments = isComment(document, l);
    if (!onlyComments || last + 1 >= document.lineCount) break;
    last++;
  }
  while (last > first && document.lineAt(last).isEmptyOrWhitespace) last--;
  return { first, last };
}

// What Shift+Enter sends: { text, line } (the 0-based line it starts on)
// and, with no selection, `next`, the line to move to afterwards.
//   - A selection, whole lines from its first: a selection that begins in a
//     line's indentation takes the indentation too, and one inside a line is
//     put in its column, so the session reads it as written there. A
//     selection that ends at the start of a line ends with the line before.
//   - With no selection, the top-level item at the cursor.
function textToSend(editor) {
  const document = editor.document;
  const sel = editor.selection;
  if (sel.isEmpty) {
    const item = itemAt(document, sel.active.line);
    let next = item ? item.last + 1 : sel.active.line + 1;
    while (next < document.lineCount && document.lineAt(next).isEmptyOrWhitespace) next++;
    if (next >= document.lineCount) next = document.lineCount - 1;
    if (!item) return { next };
    const range = new vscode.Range(item.first, 0, item.last, document.lineAt(item.last).text.length);
    return { text: document.getText(range), line: item.first, next };
  }
  let start = sel.start, end = sel.end;
  if (end.character === 0 && end.line > start.line)
    end = new vscode.Position(end.line - 1, document.lineAt(end.line - 1).text.length);
  if (/^\s*$/.test(document.lineAt(start.line).text.slice(0, start.character)))
    start = new vscode.Position(start.line, 0);
  let text = document.getText(new vscode.Range(start, end));
  if (start.line === end.line) text = " ".repeat(start.character) + text;
  return { text, line: start.line };
}

// The file as the session is told of it: relative to its working directory
// when inside it, so diagnostics stay short and still open on a click.
function sessionFileName(document) {
  if (document.uri.scheme !== "file") return document.fileName;
  const file = document.uri.fsPath;
  const rel = sessionCwd ? path.relative(sessionCwd, file) : "";
  return rel && !rel.startsWith("..") && !path.isAbsolute(rel) ? rel : file;
}

// An input for the session: a paste (so it is one input, blank lines and
// all), headed by `#line`, so its diagnostics name the file and its lines.
function sessionInput(text, line, document) {
  const file = sessionFileName(document).replace(/[\\"]/g, "\\$&");
  return `\x1b[200~#line ${line + 1} "${file}"\n${text.replace(/\r\n/g, "\n")}\n\x1b[201~`;
}

async function sendToInteractive() {
  const editor = vscode.window.activeTextEditor;
  if (!editor) return;
  const document = editor.document;
  const part = textToSend(editor);
  if (part.text !== undefined) {
    const terminal = interactiveSession(document);
    terminal.show(true);
    await sessionReady;
    terminal.sendText(sessionInput(part.text, part.line, document), false);
  }
  if (part.next !== undefined) {
    const at = new vscode.Position(part.next, 0);
    editor.selection = new vscode.Selection(at, at);
    editor.revealRange(new vscode.Range(at, at));
  }
}

/* ---- debugging (fcc --native -g, run under gdb) ---- */

// A debug configuration of type "fc" debugs the program of the FC file in the
// editor: the program the language server analyzes the file in, which it
// names in reply to `fc/program` (the nearest lsp.rsp that lists the file,
// else the file, the .fc files beside it and the standard library). The
// session itself is the C/C++ extension's (type "cppdbg"), which runs gdb on
// the executable. Its preLaunchTask is this extension's task "fc: build
// <program>", which builds the program with `fcc --native -g`, so VS Code
// builds it again before each launch and each restart. gdb loads the
// pretty-printers the executable carries, which show FC's values as FC
// writes them.

const CPPTOOLS = "ms-vscode.cpptools";
const builds = new Map();           // program name -> { file, fccArgs, exe, folder }
let workspaceState = null;          // the extension's workspace memento: arguments last given
let debugOutput = null;             // the "FC Debug" output channel

function debugLog() {
  if (!debugOutput) debugOutput = vscode.window.createOutputChannel("FC Debug");
  return debugOutput;
}

// Split a command line into arguments as a POSIX shell splits words:
// whitespace separates them, '...' is literal, "..." keeps a backslash before
// " \ $ or `, and outside quotes a backslash escapes the next character.
function splitArgs(line) {
  const out = [];
  let cur = "", have = false, i = 0;
  while (i < line.length) {
    const c = line[i++];
    if (/\s/.test(c)) { if (have) out.push(cur); cur = ""; have = false; continue; }
    have = true;
    if (c === "'") {
      const j = line.indexOf("'", i);
      cur += line.slice(i, j < 0 ? line.length : j);
      i = j < 0 ? line.length : j + 1;
    } else if (c === '"') {
      while (i < line.length && line[i] !== '"') {
        if (line[i] === "\\" && i + 1 < line.length && '"\\$`'.includes(line[i + 1])) i++;
        cur += line[i++];
      }
      i++;
    } else if (c === "\\" && i < line.length) {
      cur += line[i++];
    } else {
      cur += c;
    }
  }
  if (have) out.push(cur);
  return out;
}

// The program of the FC file in the editor, as `fc/program` names it, with
// the file: { file, args, dir, name }. Undefined, after saying why, when
// there is none to debug.
async function editorProgram() {
  if (process.platform !== "linux" || process.arch !== "x64") {
    vscode.window.showErrorMessage("FC: debugging builds with fcc --native, which is Linux x86-64 only.");
    return undefined;
  }
  const editor = vscode.window.activeTextEditor;
  if (!editor || editor.document.languageId !== "fc") {
    vscode.window.showErrorMessage("FC: open a file of the program to debug, then start debugging.");
    return undefined;
  }
  try {
    const prog = await request("fc/program", { textDocument: { uri: editor.document.uri.toString() } });
    return Object.assign({ file: editor.document.uri.fsPath }, prog);
  } catch (err) {
    vscode.window.showErrorMessage(`FC: no program to debug: ${err.message || err}`);
    return undefined;
  }
}

// Build a program: ask the server again which program its file belongs to (an
// lsp.rsp may have changed since), then run `fcc --native -g` on it, passing
// fcc's output to `write`. Resolves to fcc's exit status; `onChild` gets the
// process, so it can be stopped.
async function buildProgram(b, write, onChild) {
  let prog;
  try {
    prog = await request("fc/program", { textDocument: { uri: vscode.Uri.file(b.file).toString() } });
  } catch (err) {
    write(`FC: no program to build: ${err.message || err}\n`);
    return 1;
  }
  const command = vscode.workspace.getConfiguration("fc").get("serverPath") || "fcc";
  const args = ["--native", "-g", ...b.fccArgs, ...prog.args, "-o", b.exe];
  write(`> ${command} ${args.join(" ")}\n`);
  return new Promise((resolve) => {
    let child;
    try {
      child = cp.spawn(command, args, { cwd: prog.dir });
    } catch (err) {
      write(err.message + "\n");
      resolve(1);
      return;
    }
    if (onChild) onChild(child);
    child.stdout.on("data", (d) => write(d.toString()));
    child.stderr.on("data", (d) => write(d.toString()));
    child.on("error", (err) => { write(err.message + "\n"); resolve(1); });
    child.on("close", (code) => resolve(code === null ? 1 : code));
  });
}

// The task "fc: build <name>": a build in a terminal of the task panel, which
// ends with fcc's exit status.
function buildTask(name, b) {
  const task = new vscode.Task({ type: "fc", program: name }, b.folder, `build ${name}`, "fc",
    new vscode.CustomExecution(async () => {
      const wrote = new vscode.EventEmitter();
      const closed = new vscode.EventEmitter();
      let child = null;
      return {
        onDidWrite: wrote.event,
        onDidClose: closed.event,
        open() {
          buildProgram(b, (t) => wrote.fire(t.replace(/\r?\n/g, "\r\n")), (c) => { child = c; })
            .then((code) => closed.fire(code));
        },
        close() { if (child) child.kill(); },
      };
    }), []);
  task.presentationOptions = { reveal: vscode.TaskRevealKind.Silent, clear: true, showReuseMessage: false };
  return task;
}

// The build tasks of the programs debugged in this window.
const taskProvider = {
  provideTasks() {
    return [...builds].map(([name, b]) => buildTask(name, b));
  },
  resolveTask(task) {
    const b = builds.get(task.definition.program);
    return b ? buildTask(task.definition.program, b) : undefined;
  },
};

// Where a configuration's executable goes: its "output", else a file named
// for the program in a directory of this user's under the system's temporary
// directory.
function debugExecutable(config, name) {
  if (config.output) return config.output;
  const uid = typeof process.getuid === "function" ? process.getuid() : "user";
  const dir = path.join(os.tmpdir(), `fc-debug-${uid}`);
  fs.mkdirSync(dir, { recursive: true });
  return path.join(dir, name);
}

// Debug the program of the FC file in the editor for an "fc" configuration
// (its variables substituted): start a cppdbg session whose preLaunchTask
// builds it. Never starts a session of type "fc" itself.
async function launchDebug(folder, config) {
  if (!vscode.extensions.getExtension(CPPTOOLS)) {
    vscode.window.showErrorMessage(
      `FC: debugging runs gdb through the C/C++ extension (${CPPTOOLS}); install it to debug.`
    );
    return undefined;
  }
  const prog = await editorProgram();
  if (!prog) return undefined;
  const b = { file: prog.file, fccArgs: config.fccArgs || [], exe: debugExecutable(config, prog.name),
              folder };
  const setup = [
    { description: "Show FC values as FC writes them", text: "-enable-pretty-printing",
      ignoreFailures: true },
    { description: "Load the pretty-printers the program carries",
      text: `add-auto-load-safe-path ${b.exe}`, ignoreFailures: true },
  ];
  // The program's entry point is fc_main: gdb's `main` is also the C entry
  // that calls it, which has no FC source.
  if (config.stopAtEntry) setup.push({ text: "-break-insert -f fc_main", ignoreFailures: true });
  const env = Object.entries(config.env || {}).map(([name, value]) => ({ name, value: String(value) }));
  const session = {
    type: "cppdbg",
    request: "launch",
    // Not the "fc" configuration's name: a restart re-resolves a session
    // whose name a launch.json configuration has.
    name: `${prog.name} (gdb)`,
    program: b.exe,
    args: typeof config.args === "string" ? splitArgs(config.args) : (config.args || []),
    cwd: config.cwd || prog.dir,
    environment: env,
    stopAtEntry: false,
    MIMode: "gdb",
    miDebuggerPath: config.gdb || "gdb",
    setupCommands: setup,
  };
  if (folder) {
    builds.set(prog.name, b);
    session.preLaunchTask = `fc: build ${prog.name}`;
  } else {
    // A task needs a workspace folder: with none open, build here. A restart
    // then reruns this build.
    const log = debugLog();
    const code = await buildProgram(b, (t) => log.append(t));
    if (code !== 0) {
      log.show(true);
      vscode.window.showErrorMessage(`FC: ${prog.name} did not build; see the FC Debug output.`);
      return undefined;
    }
  }
  await vscode.debug.startDebugging(folder || undefined, session);
  return undefined;
}

const debugProvider = {
  // F5 with no launch.json: debug the program of the FC file in the editor.
  resolveDebugConfiguration(folder, config) {
    if (!config.type && !config.request && !config.name) {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== "fc") return config;
      return { type: "fc", request: "launch", name: "Debug FC program" };
    }
    return config;
  },
  resolveDebugConfigurationWithSubstitutedVariables(folder, config) {
    return launchDebug(folder, config);
  },
};

// Ask for the program's arguments, offering the ones last given (for `key`).
// Resolves to the line, or undefined when the question is dismissed.
async function askArgs(key) {
  const last = workspaceState ? workspaceState.get(key, "") : "";
  const line = await vscode.window.showInputBox({
    title: "Arguments for main",
    prompt: "Split into words as a shell splits them",
    value: last,
    ignoreFocusOut: true,
  });
  if (line !== undefined && workspaceState) await workspaceState.update(key, line);
  return line;
}

// The command fc.debug (with `withArgs`, fc.debugWithArgs): debug the program
// of the FC file in the editor, as F5 does with no launch.json, after asking
// for its arguments.
async function debugCommand(withArgs) {
  const editor = vscode.window.activeTextEditor;
  const folder = editor ? vscode.workspace.getWorkspaceFolder(editor.document.uri) : undefined;
  const config = { type: "fc", request: "launch", name: "Debug FC program" };
  if (withArgs) {
    const prog = await editorProgram();
    if (!prog) return false;
    const line = await askArgs(`fc.args:${prog.dir}/${prog.name}`);
    if (line === undefined) return false;
    config.args = line;
  }
  return vscode.debug.startDebugging(folder, config);
}

// For launch.json: "args": "${command:fc.pickArgs}" asks for the arguments at
// each launch.
function pickArgs() {
  return askArgs("fc.args");
}

/* ---- match arms ---- */

// The column of the `match` whose `with` ends a line, or -1: the last `match`
// on a line that ends in `with`, strings and a comment aside.
function matchColumn(text) {
  const code = text.replace(/"(?:[^"\\]|\\.)*"/g, (s) => " ".repeat(s.length))
                   .replace(/\/\/.*$/, "");
  if (!/\bwith\s*$/.test(code)) return -1;
  let col = -1;
  for (const m of code.matchAll(/\bmatch\b/g)) col = m.index;
  return col;
}

// Enter at the end of `match ... with` puts the new line under the `match`,
// where the arms go. language-configuration.json's onEnterRules keep the
// line's indentation, which is enough for a `match` that begins the line;
// this takes the new line on to a `match` inside it (`let r = match x with`),
// which a rule cannot.
function alignMatchArms(e) {
  const editor = vscode.window.activeTextEditor;
  if (!editor || editor.document !== e.document || e.document.languageId !== "fc") return;
  if (e.reason || e.contentChanges.length !== 1) return;
  const change = e.contentChanges[0];
  if (!/^\r?\n *$/.test(change.text)) return;
  const line = change.range.start.line;
  const col = matchColumn(e.document.lineAt(line).text);
  if (col < 0 || line + 1 >= e.document.lineCount) return;
  const indent = /^ */.exec(e.document.lineAt(line + 1).text)[0].length;
  if (indent === col) return;
  editor.edit((b) => b.replace(new vscode.Range(line + 1, 0, line + 1, indent), " ".repeat(col)),
              { undoStopBefore: false, undoStopAfter: false })
    .then((ok) => {
      const at = editor.selection.active;
      if (ok && editor.selection.isEmpty && at.line === line + 1 && at.character <= col)
        editor.selection = new vscode.Selection(new vscode.Position(line + 1, col),
                                                new vscode.Position(line + 1, col));
    });
}

/* ---- activation ---- */

async function activate(context) {
  diagColl = vscode.languages.createDiagnosticCollection("fc");
  context.subscriptions.push(diagColl);

  // The session needs no language server, and debugging reports it missing
  // when it is, so they are set up first.
  workspaceState = context.workspaceState || null;
  context.subscriptions.push(
    vscode.commands.registerCommand("fc.sendToInteractive", sendToInteractive),
    vscode.commands.registerCommand("fc.startInteractive", () => {
      const editor = vscode.window.activeTextEditor;
      interactiveSession(editor && editor.document).show();
    }),
    vscode.window.onDidCloseTerminal((t) => { if (t === session) session = null; }),
    vscode.workspace.onDidChangeTextDocument(alignMatchArms),
    vscode.debug.registerDebugConfigurationProvider("fc", debugProvider),
    vscode.tasks.registerTaskProvider("fc", taskProvider),
    vscode.commands.registerCommand("fc.debug", () => debugCommand(false)),
    vscode.commands.registerCommand("fc.debugWithArgs", () => debugCommand(true)),
    vscode.commands.registerCommand("fc.pickArgs", pickArgs)
  );

  // startServer sends the already-open FC documents; then watch for changes.
  if (!(await startServer())) return;

  context.subscriptions.push(
    vscode.workspace.onDidOpenTextDocument(didOpen),
    vscode.workspace.onDidChangeTextDocument((e) => didChange(e.document)),
    vscode.workspace.onDidCloseTextDocument(didClose)
  );

  const selector = { scheme: "file", language: "fc" };

  // Fired on `fc.typeDisplay` change so VSCode re-queries the providers below.
  const codeLensEmitter = new vscode.EventEmitter();
  const inlayEmitter = new vscode.EventEmitter();
  context.subscriptions.push(codeLensEmitter, inlayEmitter);

  context.subscriptions.push(
    vscode.languages.registerHoverProvider(selector, {
      async provideHover(document, position) {
        const r = await query("textDocument/hover", docPos(document, position), null);
        if (!r || !r.contents) return null;
        const md = new vscode.MarkdownString(
          typeof r.contents === "string" ? r.contents : r.contents.value
        );
        return new vscode.Hover(md, r.range ? toRange(r.range) : undefined);
      },
    }),

    vscode.languages.registerDefinitionProvider(selector, {
      async provideDefinition(document, position) {
        const r = await query("textDocument/definition", docPos(document, position), null);
        if (!r) return null;
        const locs = Array.isArray(r) ? r : [r];
        return locs.map((l) => new vscode.Location(vscode.Uri.parse(l.uri), toRange(l.range)));
      },
    }),

    vscode.languages.registerCompletionItemProvider(
      selector,
      {
        async provideCompletionItems(document, position, _token, context) {
          // Forward the trigger context so the server can keep a trigger-char
          // auto-pop quiet when it isn't a real member access (a lone `:`),
          // while still answering an explicit Ctrl+Space.
          const params = docPos(document, position);
          if (context) {
            params.context = {
              triggerKind: context.triggerKind,
              triggerCharacter: context.triggerCharacter,
            };
          }
          const r = await query("textDocument/completion", params, []);
          const items = Array.isArray(r) ? r : (r && r.items) || [];
          return items.map((it) => {
            const ci = new vscode.CompletionItem(
              it.label,
              it.kind ? it.kind - 1 : undefined   // LSP kind -> VSCode kind
            );
            if (it.detail) ci.detail = it.detail;
            return ci;
          });
        },
      },
      // Trigger characters. This manual provider gates auto-completion itself —
      // the server's completionProvider.triggerCharacters capability is NOT
      // consulted (we don't route completion through vscode-languageclient), so
      // these must be kept in sync with it.
      ".",
      ":"
    ),

    vscode.languages.registerCodeLensProvider(selector, {
      onDidChangeCodeLenses: codeLensEmitter.event,
      async provideCodeLenses(document) {
        if (typeDisplayMode() !== "codelens") return [];
        const r = await query("textDocument/codeLens", {
          textDocument: { uri: document.uri.toString() },
        }, []);
        return (r || []).map(
          (l) => new vscode.CodeLens(toRange(l.range), l.command || { title: "", command: "" })
        );
      },
    }),

    vscode.languages.registerInlayHintsProvider(selector, {
      onDidChangeInlayHints: inlayEmitter.event,
      async provideInlayHints(document, range) {
        if (typeDisplayMode() !== "inline") return [];
        const r = await query("textDocument/inlayHint", {
          textDocument: { uri: document.uri.toString() },
          range: {
            start: { line: range.start.line, character: range.start.character },
            end: { line: range.end.line, character: range.end.character },
          },
        }, []);
        return (r || []).map(
          (h) =>
            new vscode.InlayHint(
              new vscode.Position(h.position.line, h.position.character),
              h.label,
              vscode.InlayHintKind.Type
            )
        );
      },
    })
  );

  // Flipping fc.typeDisplay changes which provider yields results; re-query both.
  context.subscriptions.push(
    vscode.workspace.onDidChangeConfiguration((e) => {
      if (e.affectsConfiguration("fc.typeDisplay")) {
        codeLensEmitter.fire();
        inlayEmitter.fire();
      }
    })
  );
}

function deactivate() {
  stopping = true;
  if (proc && !proc.killed) {
    try { notify("shutdown", null); notify("exit", null); } catch (_) {}
    proc.kill();
  }
}

module.exports = { activate, deactivate };
