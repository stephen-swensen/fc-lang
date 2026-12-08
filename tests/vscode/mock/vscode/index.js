// The part of the VS Code API that editors/vscode/extension.js uses, mocked
// for tests/vscode/smoke.js.
const errors = [];
const providers = {};
let config = {};
const docs = [];
const commands = {};
const terminals = [];
const changeListeners = [];
const debugProviders = {};
const sessions = [];
const outputs = [];
const taskProviders = {};
const inputs = [];                  // answers for showInputBox, in order; undefined dismisses
const asked = [];                   // the options of each showInputBox
let extensions = {};
let editor = null, folder = undefined;
class Position { constructor(l,c){ this.line=l; this.character=c; } }
class Range {
  constructor(a,b,c,d){
    this.a=[a,b,c,d];
    if (typeof a === "number") { this.start=new Position(a,b); this.end=new Position(c,d); }
    else { this.start=a; this.end=b; }
  }
}
class Selection extends Range {
  constructor(anchor, active){
    super(anchor, active);
    this.anchor=anchor; this.active=active;
    this.isEmpty = anchor.line===active.line && anchor.character===active.character;
  }
}
// A terminal records what it is sent.
function createTerminal(options){
  const t = { options, sent: [], shown: 0, exitStatus: undefined, processId: Promise.resolve(1),
              show(){ this.shown++; }, sendText(text){ this.sent.push(text); } };
  terminals.push(t);
  return t;
}
// An output channel records what it is given.
function createOutputChannel(name){
  const o = { name, text: "", shown: 0, appendLine(t){ this.text += t + "\n"; },
              append(t){ this.text += t; }, show(){ this.shown++; } };
  outputs.push(o);
  return o;
}
class MarkdownString { constructor(v){ this.value=v; } }
class Hover { constructor(md, r){ this.md=md; this.r=r; } }
class EventEmitter {
  constructor(){ this.listeners=[]; this.event=(f)=>{ this.listeners.push(f); return { dispose(){} }; }; }
  fire(v){ for (const f of this.listeners) f(v); }
  dispose(){}
}
class Task {
  constructor(definition, scope, name, source, execution, problemMatchers){
    Object.assign(this, { definition, scope, name, source, execution, problemMatchers });
  }
}
class CustomExecution { constructor(callback){ this.callback=callback; } }
module.exports = {
  _errors: errors, _providers: providers, _setConfig: (c)=>{ config=c; }, _docs: docs,
  _commands: commands, _terminals: terminals, _changeListeners: changeListeners,
  _setEditor: (e)=>{ editor=e; }, _setFolder: (f)=>{ folder=f; },
  _debugProviders: debugProviders, _sessions: sessions, _outputs: outputs,
  _setExtensions: (x)=>{ extensions=x; },
  _taskProviders: taskProviders, _inputs: inputs, _asked: asked,
  Task, CustomExecution, TaskRevealKind: { Always: 1, Silent: 2, Never: 3 },
  Range, Position, Selection, MarkdownString, Hover, EventEmitter,
  Location: class {}, CompletionItem: class { constructor(l){ this.label=l; } },
  CodeLens: class {}, InlayHint: class {}, InlayHintKind: { Type: 1 },
  Diagnostic: class { constructor(r,m){ this.m=m; } },
  Uri: { parse: (s)=>({ s, toString(){ return s; } }),
         file: (p)=>({ fsPath: p, toString(){ return "file://" + p; } }) },
  window: {
    showErrorMessage: (m)=>{ errors.push(m); },
    get activeTextEditor(){ return editor; },
    createTerminal, onDidCloseTerminal: ()=>({}), createOutputChannel,
    showInputBox: (o)=>{ asked.push(o); return Promise.resolve(inputs.shift()); },
  },
  debug: {
    registerDebugConfigurationProvider: (type, p)=>{ debugProviders[type]=p; return {}; },
    startDebugging: (f, config)=>{ sessions.push({ folder: f, config }); return Promise.resolve(true); },
  },
  extensions: { getExtension: (id)=>extensions[id] },
  tasks: { registerTaskProvider: (type, p)=>{ taskProviders[type]=p; return {}; } },
  commands: { registerCommand: (id, f)=>{ commands[id]=f; return {}; } },
  workspace: {
    getConfiguration: ()=>({ get: (k)=>config[k] }),
    getWorkspaceFolder: ()=>folder,
    textDocuments: docs,
    onDidOpenTextDocument: ()=>({}),
    onDidChangeTextDocument: (f)=>{ changeListeners.push(f); return {}; },
    onDidCloseTextDocument: ()=>({}), onDidChangeConfiguration: ()=>({}),
  },
  languages: {
    createDiagnosticCollection: ()=>({ set(){}, dispose(){} }),
    registerHoverProvider: (s,p)=>{ providers.hover=p; return {}; },
    registerDefinitionProvider: (s,p)=>{ providers.def=p; return {}; },
    registerCompletionItemProvider: (s,p)=>{ providers.comp=p; return {}; },
    registerCodeLensProvider: (s,p)=>{ providers.lens=p; return {}; },
    registerInlayHintsProvider: (s,p)=>{ providers.inlay=p; return {}; },
  },
};
