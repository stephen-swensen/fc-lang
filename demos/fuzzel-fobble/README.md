# fuzzel-fobble

A Puzzle Bobble / Bust-a-Move clone written in FC — a hex-packed bubble raft, a
rotating launcher with a bounce-accurate aim guide, flood-fill match detection,
gravity for everything you cut loose, and a ceiling that grinds down on you.

It builds on **SDL2** or on **raylib**, from one set of sources. Which one is a
compile-time flag, and the only file that differs between the two builds is the
backend — under 200 lines of code out of 2300. See [Architecture](#architecture).

## Usage

```
./demos/fuzzel-fobble/run-sdl2.sh        # needs an SDL2 dev package
./demos/fuzzel-fobble/run-raylib.sh      # fetches and builds raylib on first run
```

Each script builds with the matching response file, which carries the required
`--flag backend=…`. Building by hand without it is a compile error rather than
a half-wired program:

```
$ fcc @demos/fuzzel-fobble/sdl2.rsp -o ff.c        # fine
$ fcc demos/fuzzel-fobble/main.fc … -o ff.c        # the same files, no flag
demos/fuzzel-fobble/main.fc:614:5: error: static assertion failed: fuzzel-fobble
needs a backend: --flag backend=sdl2 or --flag backend=raylib (run …)
```

**SDL2** requires the library installed for your environment:

- Linux: `libsdl2-dev` (or your distro's equivalent)
- MSYS2 UCRT64: `pacman -S mingw-w64-ucrt-x86_64-SDL2`
- MSYS2 MINGW64: `pacman -S mingw-w64-x86_64-SDL2`

**raylib** has no package to install. `run-raylib.sh` fetches raylib 5.5's
source on first run (~42 MB), builds the seven modules the demo uses into
`demos/shared/raylib/build/<os>/libraylib.a`, and links that in. That tree is
gitignored — nothing third-party is committed; delete it to force a re-fetch.
What you do still need is what raylib itself links against: OpenGL and X11 dev
packages on Linux (`libgl1-mesa-dev libx11-dev libxrandr-dev libxinerama-dev
libxcursor-dev libxi-dev` on Debian/Ubuntu), nothing extra on MSYS2, and the
Xcode command line tools on macOS.

Both scripts forward their arguments to the game:

```
./demos/fuzzel-fobble/run-sdl2.sh --music ~/some-other-song.mid
./demos/fuzzel-fobble/run-sdl2.sh --tuning equal
./demos/fuzzel-fobble/run-sdl2.sh --tuning werckmeister3 --pitch 440
```

| Flag | What it does |
| --- | --- |
| `--music <path>` | Play one Standard MIDI File instead of the notebook |
| `--bank <path>` | Load a `.op2`/`.wopl`/`.ibk`/`.sbi` instrument bank instead of the built-in one |
| `--tuning <name>` | `equal` (default), `werckmeister3`, `kirnberger3`, `vallotti`, `young2`, `meantone` |
| `--pitch <hz>` | The A above middle C — 440 by default, `--pitch 415.3` for baroque chamber pitch |

The music is an ordinary Standard MIDI File, loaded at startup rather than
compiled in, so any `.mid` can be dropped in and heard as an OPL2 would have
played it. Paths are relative to the repository root, which the run scripts
change to. A file that will not load costs the music and nothing else — the
game says which way it failed and runs on, with effects intact. So does a
tuning name it doesn't know, or a bank file it can't read.

The tuning flags override the settings file described below, for the run they
are given on.

Both builds share the best-score file (`~/.fuzzel-fobble/highscore.txt`), the
nine saved games next to it, and the settings file beside those.

## Settings

`~/.fuzzel-fobble/config` — one setting per line, `//` for a comment, blank
lines ignored. The game writes it on a first run and never touches it again,
so it arrives as a document of everything that can be set, with the defaults
spelled out and the alternatives listed beside them, and an edit you make to it
survives every later run. Delete it to get the original back.

```
tuning equal
pitch 440.0
```

`tuning` is one of the six names in the flags table, and `pitch` is the
frequency of the A above middle C, anywhere from 100 to 1000 Hz. The two are
independent: any of the tunings can be sounded at any pitch.

What belongs here is a setting you would want to make once rather than type at
every launch, which is exactly what a tuning is — while `--tuning` and
`--pitch` stay the way to hear two of them against each other, which is the
only way to judge either.

A line that is wrong costs only that line: an unknown name, a pitch that isn't
a number or isn't in range, a setting this build has never heard of — each says
so on stdout and leaves the rest of the file standing. That is the opposite of
how a saved game is read, and deliberately: a save is a snapshot of a running
game and half of one is worse than none, while a config file is written by hand
and a typo in it should not cost you the file.

## Controls

| Key | Action |
|-----|--------|
| Left / Right (or A, D) | Aim — a press nudges, a hold sweeps |
| Up (or W) | Swing the launcher back to straight up |
| SPACE | Fire (also starts / restarts) |
| ENTER | Start / restart |
| TAB | Swap the loaded bubble with the next one |
| P | Pause |
| K | Toggle the colour marks (off by default) |
| M | Mute / unmute the music |
| S then 1-9 | Save the game to that slot |
| L then 1-9 | Load the game in that slot |
| F11 | Toggle fullscreen |
| ESC | Quit |
| C (splash only) | Clear best score |

## Saved games

Nine slots, in `~/.fuzzel-fobble/save1.txt` through `save9.txt`.

`S` arms a prompt showing which slots already hold a game; the digit that
follows writes one. `L` does the same for reading one back. Two keystrokes and
no menu: a save is something you reach for in the middle of a turn, and a game
that stopped to draw a file browser would have cost you the turn. The prompt
lapses after four seconds, and any key that is not a digit cancels it —
including the launcher keys, since a player who has reached for the launcher
has stopped thinking about slots. (That is also why the colour marks moved off
`S` to `K`: a sequence whose first key does something on its own fires a side
effect every time you begin one.)

Saving needs a game to save, so it is offered while playing or paused and
nowhere else. Loading is offered everywhere, the splash included — coming back
to a saved game is exactly what a title screen is for. A game saved while
paused comes back paused.

The file is text, one fact per line:

```
fuzzel-fobble-save 1
level 20
score 1599614
...
row 3 4 3 0 3 0 0 0 6 2 6 3
row 1 5 5 5 5 5 0 0 4 4 4 -1
```

The fourteen `row` lines are the raft from the ceiling down, twelve cells each:
`-1` empty, `0`-`5` a colour, `6` a star, `7` a stone. (A narrow row uses
eleven of the twelve; the last is dead storage the grid carries anyway.) The
whole state is a dozen numbers and that grid, so the terse binary that could
replace it would buy nothing but opacity — where a text file can be read,
diffed, mailed with a bug report, and repaired by hand. The two floats (the
aim angle and any shot in flight) are written to seventeen digits, which is
what it takes for a double to survive the round trip: a save that came back a
millionth of a degree out would quietly resume a *different* game.

The generator's state goes in the file too, so a resumed game deals the
bubbles the saved one was about to. A hand-written file can leave that line out
and keep whatever generator it is loaded into; every other missing line reads
as zero, which the checks below mostly reject.

Loading is all-or-nothing. The parse fills scratch of its own and copies into
the world only if the whole file checked out, so a save from a build that wrote
a different format — the first line carries a format version — or one a full
disk cut in half leaves the board you were looking at exactly as it was, and
says so on screen.

`saves/screenshot-level20.txt` is a hand-written one: the level 20 board this
feature was built against, read back off a screenshot a bubble at a time. Copy
it over `~/.fuzzel-fobble/save1.txt` and press `L` then `1`.

## Rules

- Fire a bubble into the raft. Land it against **three or more** of its own
  colour and the whole group pops.
- Anything left hanging with no path back to the ceiling **falls** — that is
  where the points are. Each bubble that falls **doubles** the payout: one is
  20, two is 40, three is 80, and a dozen is over forty thousand. Popped
  bubbles themselves are only 10 each. Cutting the raft off at the neck is
  not a tidier way to play, it is the whole game.
- The ceiling grinds down one row on a fixed count of **shots landed**.
  Popping pays in points, not in time — the ceiling is a metronome, not a
  penalty for missing. The `DROP IN` pips on the right show what is left.
- That count comes from **how many colours are still on the board**, not from
  the level number: a board down to two colours is an easy board, so it earns
  a faster ceiling. Clearing a colour off tightens the screw immediately.
- **You are on a turn clock.** Deliberate too long and the launcher starts
  flashing `HURRY!`; keep deliberating and it fires wherever you left it
  aimed. Roughly five seconds to the warning, ten to the shot.
- Push the raft past the red line and the run is over.
- Clear the board and the next level starts: more rows and more colours.
  Clearing pays `500 * level` plus a **speed bonus** that starts at 50,000,
  decays every few seconds, and pays nothing at all past 65. The `BONUS`
  readout in the left panel is that number, falling while you watch.
- The launcher is only ever loaded with a colour still on the board, so you
  can never be handed a dead shot.
- **The aim guide only runs on the first two levels.** It draws the bounce for
  you while the geometry is new; after that, reading the angle is the skill —
  and the dotted sight along the barrel is what you read it with. The `CLEAR.`
  screen tells you the guide is going.
- Best score persists to `~/.fuzzel-fobble/highscore.txt`; games persist to
  `~/.fuzzel-fobble/save<N>.txt`, one per slot; settings live in
  `~/.fuzzel-fobble/config`.

## Special bubbles

Three of them, arriving as you go:

| | What it is | What it does |
|---|---|---|
| **Star** (gold star on white) | on the board, from level 2 | Land any colour against it and **every bubble of that colour** goes, wherever it is on the board — adjacency doesn't matter. The star goes too. |
| **Stone** (grey faceted hexagon) | on the board, from level 3 | Indestructible. It never pops, not to a match and not to a metal shot. The only way to be rid of it is to **cut it loose** and let it fall. |
| **Metal** (chrome) | loaded into the launcher, from level 2 | Doesn't stick to anything. It **ploughs straight up through the raft**, popping everything it touches, and leaves at the ceiling. Stones shrug it off — it strikes sparks and a grating scrape off them and carries straight on through. |

A star is worth aiming *at* rather than around — it is the one shot that
ignores the three-of-a-colour rule entirely. A stone is the opposite: it
can't be removed directly, so it turns into an anchor you have to plan
around, and cutting a stone loose is the only way it ever leaves. The
sparks and the scrape off a metal shot are the game saying so: the one
shot that clears anything in front of it strikes off a stone and keeps
going, and you can see and hear that it did rather than being left
wondering whether the hit missed.

Stones never appear in the ceiling row. One there could never be cut loose,
and a board you can't finish isn't a hard board, it's a broken one — so the
generator won't place one, and since the raft only ever moves *down*, none
can arrive there later.

The bubbles can also carry a small mark (diamond, ring, cross, star, square,
tree) so the six colours stay distinguishable without relying on hue. That is
**off** by default; **K** turns it on. The specials are not part of that
setting: a star is a gold star inscribed across its whole face and a stone is
a faceted hexagon rather than a sphere, so both are told apart by shape at
any distance, and neither is the player's to switch off.

## Architecture

Six files, in four layers:

| File | Lines of code | What it is |
|---|---:|---|
| `plat.fc` | 20 | The contract: `struct input`, the nine actions, and the `gfx` interface written out as a comment. |
| `gfx_sdl2.fc` | 173 | `module gfx` on SDL2. |
| `gfx_raylib.fc` | 119 | `module gfx` on raylib. |
| `game.fc` | 1145 | The rules. No pixels, no keys, no library. |
| `art.fc` | 478 | The look, drawn on `gfx`'s four primitives. |
| `sound.fc` | 102 | Ten effect instruments and ten effect scripts. |
| `main.fc` | 363 | Loads the music, hands the pieces to each other, and loops. |

Everything but the backend is shared, byte for byte: **2108 lines of game
against 173 (SDL2) or 119 (raylib) lines of platform.** Adding a rule or
retouching a bubble is one edit, not two edits kept in step.

### How the swap works

`gfx_sdl2.fc` and `gfx_raylib.fc` each declare `module gfx`, and a build takes
exactly one of them. The response files decide which:

```
# sdl2.rsp                      # raylib.rsp
--flag backend=sdl2             --flag backend=raylib
../shared/sdl2.fc               ../shared/raylib.fc
gfx_sdl2.fc                     gfx_raylib.fc
../shared/opl_audio_sdl.fc      ../shared/opl_audio_raylib.fc
plat.fc game.fc art.fc …        plat.fc game.fc art.fc …          <- identical
```

The same trick appears twice: `module gfx` is the renderer, and `module
opl_dev` — the audio device for the shared OPL2 engine — is the same either/or
one directory over (§5 below).

This is deliberately **not** a struct of function pointers. `gfx.disc(...)` is
a direct call resolved at compile time; the layering costs nothing at run time,
which is the only kind of abstraction a language with no GC to foot the bill
should be offering. FC has no interfaces and no traits, and does not need them
here: the interface is a *module name*, and the build says which file defines
it. The compilation unit is the unit of substitution — the same technique a C
project uses when it compiles one of `platform_win32.c` / `platform_posix.c`,
with the difference that FC resolves and type-checks the call at the boundary.

The `backend` flag is required, and it is checked in two places, each catching
a different mistake:

- `main.fc` static_asserts that it is one of the two values at all — a build
  with no flag fails there;
- each backend static_asserts that it names *that* backend — so a unit can't
  end up with one backend's sources and the other's flag.

Nothing in `demos/shared/` reads the flag. The audio engine used to, to pick
its device; now the device is a file of its own that the response file lists
(§5 below), so the flag stays a fact about *this game*, which genuinely has
two answers, rather than something a shared module has to know the answer set
for.

### Where the line falls

The rule the split follows is: **a backend owns everything it is the only one
able to answer, and nothing else.**

- `gfx` gets the window, the frame, the four primitives, and the *translation*
  of key codes into actions. It does not get any decision the game would make
  identically on both — the clear colour is passed in, the logical size is
  passed in, and what SPACE means is `game.fc`'s business.
- `game.fc` gets everything that would be the same on a third backend, which
  is all the rules and all the state. It is handed one `input` per frame and
  never learns what pressed it.
- `art.fc` is the interesting case: it is *not* platform code, because it is
  the same on both, but it is not gameplay either. It draws — on four
  primitives, in logical coordinates, naming no library.

Two edges are worth naming because they are the ones a purist would argue
with. The palette (`cell_rgb`) lives in `game.fc`, not `art.fc`, because the
rules spawn particles tinted by the bubble that popped — the colour is game
data and the shading on top of it is art. And the window title carries the
level, so `main.fc` watches `w.game.level` for a change rather than letting
`game.step` reach out to the window.

### What it cost

Two things, both in the SDL2 backend, and both worth knowing about before you
copy the pattern.

**A global.** SDL2 threads an `SDL_Renderer *` through everything that draws.
For `art.fc` to be shared, that handle cannot be a parameter — so it is a
module-level `let mut` in `gfx_sdl2.fc`. FC allows that (a module-level `let`
is a constant; a `let mut` is a writable global in static storage), but
it means this build, like the raylib one, can have exactly one window. That is
raylib's constraint, adopted as the contract. A program that needs two windows
should thread a handle and not use this design.

**Two tuning knobs, absorbed.** The SDL2 build's `disc` took a band height and
its `hex_fill` took a step, chosen per call site. A parameter that only one
backend can use has no place in a shared interface, so the band is now derived
from the radius inside `gfx_sdl2.fc` — 4px on a bubble, 2px on a spark. Two
call sites out of nineteen render a band coarser or finer than they used to.
This is the general shape of the tax: an interface that both libraries can
implement is slightly less expressive than either one alone.

## SDL2 vs raylib

The demo started as two copies of the same game, one on each library, kept for
the comparison. Collapsing them into one program did not change the answer —
it sharpened it, because what used to be a 1300-line diff is now two files you
can put side by side.

| | SDL2 | raylib |
|---|---|---|
| Bindings | `shared/sdl2.fc`, 182 lines | `shared/raylib.fc`, 258 lines |
| Backend | `gfx_sdl2.fc`, 173 code lines | `gfx_raylib.fc`, 119 code lines |
| Game code | — | identical |
| Generated C | 10128 lines | 10029 lines |
| Linked binary | 260 KB (against a 1.9 MB shared libSDL2) | 1.8 MB (static, no runtime dependency but the system's GL/X11) |
| Library on the machine | distro package | fetched + built by `run-raylib.sh` |

### 1. Real 2D primitives — the biggest win

SDL2's renderer draws points, lines and axis-aligned rectangles. That is all.
Everything round in fuzzel-fobble is built out of rectangles:

```fc
// gfx_sdl2.fc — a filled circle as horizontal scanline bands
let disc = (cx: i32, cy: i32, rad: i32, cr: u8, cg: u8, cb: u8, ca: u8) ->
    let step = band(rad)
    let fr = (f64) rad
    let mut y = -rad
    loop
        if y >= rad then break
        let mid = (f64) y + (f64) step * 0.5
        let inside = fr * fr - mid * mid
        if inside > 0.0 then
            let hw = (i32) math.sqrt(inside)
            if hw > 0 then
                fill(cx - hw, cy + y, hw * 2, step, cr, cg, cb, ca)
        y = y + step

// gfx_raylib.fc
let disc = (cx: i32, cy: i32, rad: i32, cr: u8, cg: u8, cb: u8, ca: u8) ->
    raylib.fill_circle(cx, cy, (f32) rad, rgba(cr, cg, cb, ca))
```

Three of the four primitives collapse this way — `disc` 12 lines to 1,
`thick_line` 11 to 3, `hex` (plus its half-width helper) 18 to 4. That is
most of the 54-line difference between the two backends.

The quality gap is widest on the *small* discs, which is not where you would
expect to look for it. A bubble's specular highlight is `rad = 5` at
`step = 2` — five bands of widths 6, 8, 10, 8, 6, i.e. a lumpy octagon. And
`(i32) math.sqrt(inside)` floors every half-width, biting up to a pixel off
each side, so the shading — which is entirely the crescent between the rim
disc and the body disc — comes out ragged where two staircases of different
riser heights fail to line up. In raylib both are true circles and the
crescent is a clean lune, which is most of why the raylib bubbles read as
glossier rather than merely smoother.

Verdict: **the reason to pick raylib for this kind of game.** It is not only
shorter, it is *better*: the circles are round instead of stepped, and they
cost one draw call instead of a dozen.

### 2. No logical size — the biggest loss

`SDL_RenderSetLogicalSize(ren, 1280, 720)` is one call, at setup, and from then
on SDL letterboxes and scales every frame for you. raylib has no equivalent, so
`gfx_raylib.fc` draws into a `RenderTexture2D` and blits it itself: about 20
lines in `frame_end`, plus a `LoadRenderTexture` at startup and a
`BeginTextureMode` in `frame_begin`. Three traps in it, all of which cost real
debugging time:

- **The source height must be negative.** An OpenGL framebuffer's rows run
  bottom-up; flipping the source rectangle is how raylib says "read it the
  other way". Get it wrong and the game renders upside down.
- **The blit needs `BLEND_ALPHA_PREMULTIPLY`.** raylib's default `BLEND_ALPHA`
  is `glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)` — not the
  `…Separate` variant — so the source alpha scales the target's *alpha*
  channel too. A 62%-opaque white (the bubble specular) leaves its texel at
  alpha 0.62² + 0.38 = 0.764 rather than 1.0, and blitting that back with
  alpha blending multiplies the colour by 0.764. Every translucent thing in
  the frame — highlights, glints, the danger line, particle fades, the
  splash/pause/game-over dimming — renders about 24% too dark. Measured: the
  cherry specular came out `(189,141,146)` against SDL2's `(247,185,191)`,
  the same factor on all three channels, while the opaque body colour matched
  exactly. This one is nastier than the upside-down bug precisely because it
  *looks* fine — the softer highlights read as tasteful until you put a colour
  picker on them. The SDL2 backend blends straight to the backbuffer and never
  meets it; it is a cost of the render texture, not of raylib's blending.
- **`FLAG_WINDOW_HIGHDPI` breaks the arithmetic.** The SDL2 backend passes
  `SDL_WINDOW_ALLOW_HIGHDPI` and logical size absorbs the difference. Under
  raylib's flag on a 2x X11 desktop, `GetScreenWidth()` starts reporting
  physical pixels while raylib's own projection stays in logical ones — so
  every measurement you take from raylib disagrees with the space raylib draws
  into, by exactly the DPI factor, and the letterbox lands at twice its size.
  The demo does not pass the flag. This is not FC's problem or the binding's;
  a C raylib program has the same behaviour, confirmed against a straight C
  reproduction.

Verdict: **the one place SDL2 is plainly better for this game.** A fixed
logical resolution with letterboxing is what nearly every 2D game wants, and in
raylib you write it, own it, and own its bugs.

One accidental consolation, worth naming because it cuts against the verdict:
the two approaches scale *different things*, and raylib's happens to look
better. `SDL_RenderSetLogicalSize` scales **geometry** — every rectangle is
rasterized crisply at the window's real resolution, so a 4px logical band
becomes a hard-edged ~7px staircase on a 2x display. raylib rasterizes into the
1280x720 texture and then bilinearly upscales that **raster**, which
antialiases the polygon edges into gradients. So the raylib build renders at
lower effective resolution than the SDL2 one and still comes out smoother.

### 3. Polled input instead of an event queue

SDL2 delivers keydown/keyup events, so a held key is a state the backend has to
keep for itself. raylib latches the keyboard once per frame inside `EndDrawing`
and answers both `IsKeyDown` and `IsKeyPressed` from the latch. `plat.input`
asks for both — held *and* went-down-this-frame — so each backend gives one for
free and computes the other:

```fc
// gfx_raylib.fc — both come off the latch
private let latch = (inp: input*, key: i32, action: i32) ->
    if raylib.is_key_down(key) then inp.held = inp.held | action
    if raylib.is_key_pressed(key) then inp.tapped = inp.tapped | action

// gfx_sdl2.fc — rebuilt from the queue's edges
inp.held = inp.held | a          // on keydown (repeats excluded)
inp.tapped = inp.tapped | a
inp.held = inp.held & ~action_for(k)     // on keyup
```

Under the old two-copy demo this difference reached into the game: the SDL2
build carried `aim_left` / `aim_right` fields in `game_state` that existed only
to turn edge events back into held state, and the raylib build didn't. Those
fields are gone — turning edges into state is the queue-shaped backend's job,
and now it is done in the backend.

Verdict: **a clear win here, and a trap elsewhere.** Two presses of the same
key inside one frame read as one under raylib, where SDL2 delivers both. At 60
Hz that is not a distinction a human can make and this game has no rhythm
input — but it would be the wrong trade in a fighting game, and it is not a
thing you can opt out of.

Related freebies: `WindowShouldClose()` covers both the window's close button
and the ESC key, and `ToggleBorderlessWindowed()` is the whole of what the SDL2
backend hand-rolls as get-display-bounds / unborder / move / resize — and it
restores the previous geometry on the way back, which the SDL2 version has to
remember to do itself.

### 4. Handles, and by-value structs

SDL2 threads an `SDL_Renderer *`; raylib keeps the window, the GL context and
the draw target in globals of its own. In the two-copy demo this was the single
biggest mechanical diff — ~35 `draw_*` functions and ~130 call sites carrying a
parameter on one side and not the other. Under the layered design it vanishes
into `gfx_sdl2.fc`'s one module-level `let mut`, at the price named in
[What it cost](#what-it-cost).

Note the colour, too: SDL2 sets a colour on the renderer and then draws; raylib
takes a `Color` **by value** on every call. FC handles both — an `extern struct`
is a C struct — but by-value structs are the shape of raylib's whole API
(`Vector2`, `Rectangle`, `AudioStream`, `RenderTexture2D` are all passed and
returned by value), and it was worth confirming FC crosses that boundary
cleanly. It does, including nested structs returned by value.

### 5. Audio: the same design, minus a pointer

Both builds run the OPL2 engine from the host's audio callback, on the host's
audio thread, and both post commands to it over the same lock-free ring.
`demos/shared/opl_audio.fc` is shared *and library-free*: the device is a
separate short file — `opl_audio_sdl.fc` or `opl_audio_raylib.fc`, each
defining `module opl_dev` — and the response file lists one, exactly as it
lists one `gfx` backend. The engine itself names no library and reads no
flag.

The one real difference is that raylib's callback signature is

```c
void (*AudioCallback)(void *bufferData, unsigned int frames)
```

with **no userdata pointer**, where `SDL_AudioSpec` carries one. So the engine
instance the callback drives has to be reachable from file scope —
`gfx_raylib.fc` keeps it in a module-level `let mut` next to the callback that
reads it, which is the same escape hatch the renderer handle uses on the other
side.

Verdict: **a wash, tilting to SDL2.** raylib's audio is easier to *start* —
`InitAudioDevice()` takes no arguments and picks a device — and the buffer it
hands the callback is in the stream's own format (mono i16 here), resampled to
the device downstream, which is one less thing to negotiate than SDL2's
requested-vs-obtained `SDL_AudioSpec`. But a callback with no user pointer is a
design mistake that costs every non-trivial user a global. The push alternative
(`UpdateAudioStream` when `IsAudioStreamProcessed`) avoids the global and was
rejected: its sub-buffer size is silently rounded up to the device period, a
short write is zero-filled rather than queued, and there is no supported way to
ask what the size actually is.

### 6. Dependency shape

SDL2 is a distro package on every platform the demos target, so `run-sdl2.sh`
is five lines and a link flag. raylib is packaged much more thinly, which is
why `run-raylib.sh` fetches and builds it — 42 MB down, ~12 seconds of compile,
once.

That is not free, but it buys something: the resulting binary is self-contained
apart from GL and X11, where the SDL2 build needs a matching libSDL2 on the
machine that runs it. For a demo you hand somebody, static raylib is arguably
the easier delivery. For a demo somebody builds from a clean checkout, the
distro package is.

### Verdict

For this class of game — 2D, procedural art, one window, keyboard, synth audio
— **raylib wins on the drawing and loses on the framing.** The 2D primitives
are the real difference and they are worth a lot: a third of the SDL2 backend
exists only to draw circles and thick lines out of rectangles. Against that,
hand-rolling a letterbox is a fixed one-time cost, and the HighDPI flag being
unusable is a genuine wart.

Neither is a clear default, which is why the demo keeps both. What the exercise
established is that the FC side is a non-issue: raylib's by-value structs, its
struct returns, its nested structs and its bare function pointers all cross
`extern` cleanly, and swapping the platform under a 2100-line game is a
recompile.

## Display

The game draws in a fixed **1280x720 logical space** and the backend puts that
on the window: `SDL_RenderSetLogicalSize` for SDL2, a render texture and a
hand-rolled letterbox for raylib (§2 above). The window is resizable and is
maximized at startup. **F11** toggles a borderless fullscreen — hand-rolled
from the display bounds on SDL2, `ToggleBorderlessWindowed()` on raylib.

## Sound

Everything you hear is FM synthesis on an emulated **OPL2 (YM3812)** — the
chip an AdLib or Sound Blaster card put in a 1990 PC. Nothing is pre-rendered
and no audio file is shipped; the only asset is a MIDI file, which is notes
rather than sound.

`demos/shared/opl2.fc` is the chip (shared with the `wolf-fc` project, which
uses it to play Wolfenstein 3D's own IMF music), with its lookup tables in
`opl2_tables.fc`.
`demos/shared/opl_midi.fc` parses Standard MIDI Files and plays them,
`demos/shared/opl_bank_gm.fc` is the hand-authored General MIDI instrument
bank it plays them through, `demos/shared/opl_audio.fc` is the reusable engine
that mixes everything and talks to the device, and `sound.fc` is this game's
effects — ten instruments and ten scripts.

### The music

`music/minuet.mid` is an arrangement of the **Minuet in G major, BWV Anh.
114** — the one everybody knows from the *Notebook for Anna Magdalena Bach*,
and which scholarship now attributes to Christian Petzold rather than to Bach.
Public domain either way; the credit is the only thing in question.

Both halves are here, all thirty-two bars, melody and bass exactly as the score
has them. What is ours is the scoring. The minuet's two halves are each marked
to be repeated, which gives four sections and sixty-four bars — ninety-six
seconds — and the repeat is where the arrangement changes rather than the
notes:

| Bars | Section | Channel | Program | Part |
|---|---|---|---|---|
| 1–64 | all four | 0 | 10 Music Box | Melody |
| 1–64 | all four | 1 | 48 String Ensemble | Sustained harmony |
| 1–64 | all four | 2 | 32 Acoustic Bass | Bass |
| 1–64 | all four | 9 | — | Hi-hat |
| 17–32, 49–64 | the repeats | 3 | 6 Harpsichord | Keyboard figuration |
| 17–64 | from the repeat on | 9 | — | Kick, tambourine |

The string part is what makes the texture work. It holds a two-note chord for
each whole bar on a patch whose EGT bit is set, so it sustains instead of
decaying, and it sounds 78% of the time against the melody's 90% — where the
first version of this arrangement gave the accompaniment one chord stab and one
held note per bar and got 5% and 2%. You could hear the tune and essentially
nothing else.

The harpsichord is octave-doubled, and the strings drop from CC7 70 to 56 for
the length of each repeat. Both are there for the same reason: a single
plucked eighth measured fifteen decibels under the rest of the mix in its own
strongest band, which is five below the drums, and no amount of velocity was
going to fix it — the patch's carrier already sits at TL 0. A second note an
octave up, a sustain level that lets the string ring, and the harmony stepping
back where the figuration plays put it at −6 dB in that band, which is three
*above* the drums.

Each channel sets its own CC7 volume, so the balance lives in the file where
it can be edited rather than in the player:

| Part | Level | Sounding |
|---|---:|---:|
| Melody | −23 dBFS | 90% |
| Harmony | −27 | 78% |
| Bass | −29 | 77% |
| Harpsichord | −33 | 32% |
| Drums | −34 | 3% |

The drums took three goes. They were at −42 dBFS, which is inaudible, for two
independent reasons: this file wrote the hi-hat at **velocity 44** — 12.75 dB
of attenuation on `opl_midi`'s curve, applied to the quietest voice in the
bank — and the kit itself was faked on melodic voices, which on an OPL2 means
a dense harmonic hash rather than noise. The velocities are now 104–120, and
the kit comes from the chip's **rhythm mode**, whose snare and hats are driven
by a real noise generator.

The measure that matters here is not the flat level but the A-weighted one,
because the complaint was that the drums vanished *at low volume* — and that
is exactly what a kit whose energy sits at both frequency extremes does as the
ear's sensitivity narrows. Against the melody, at a quiet listening level:

| | drums vs melody |
|---|---:|
| Faked kit, velocity 44 | −30 dB |
| Faked kit, relevelled | −22.5 |
| **Rhythm mode, this file** | **−15.0** |

For scale, the harmony sits at −14.6 dB by the same measure.

Six tracks in SMF format 1, five sounding channels, and at most seven
simultaneous notes. It steals zero voices, which is another way of saying the
arrangement was written to fit nine.

`tools/mkmid.fc` is where the music actually lives: the note tables are FC
source, and it writes the `.mid` out. Both are checked in, so the tune stays
editable as music rather than as bytes, and its provenance is unambiguous.

### The rest of the notebook

The minuet is number 4 of forty-two. Clearing a level gets you the next piece
of the book it came from.

`fetch-music.sh` downloads twenty-one pieces of the *Notebook for Anna
Magdalena Bach* from the [Mutopia Project](https://www.mutopiaproject.org/)
into `music/notebook/` — about 280 KB, with a `playlist.txt` naming them. Both run scripts call it before building. Nothing
it downloads is committed, and nothing it downloads is required: with no
network the game plays its own minuet on every level, which is what it did
before any of this existed. It is the same bargain `run-raylib.sh` makes with
raylib itself. `FF_NO_MUSIC_FETCH=1` skips it; `--music <path>` pins the whole
run to one file and leaves the notebook out of it.

Mutopia's MIDI is a by-product of engraving a score rather than a performance —
no dynamics, no rubato, two or three tracks of exactly what is on the page.
For an OPL2 that is the good case: what arrives is the notes, and the chip is
what makes them a sound. Nineteen of the twenty-one are public domain; the Air
(Anh. 131) and the Goldberg Aria are CC Attribution-ShareAlike, and the
`CREDITS` file written beside them names every typesetter.

**The game's own minuet is the title screen's, and the fallback.** It is not a
level's tune, so the notebook is free to play straight through from the top:
level *n* is notebook piece *n*, in the book's own order, and a run long enough
to reach the end starts it again — the wrap goes back to piece 1 rather than to
the splash. Number 4 is in the book at its own place like everything else, so
the two readings of that minuet do meet, eventually, four levels apart.

With no notebook there is only the one entry and every level plays it, which is
what the game did before any of this existed.

**Where it shows.** The window title carries the piece, and the level-clear
banner names the one you have just earned — the reveal is the point, so it is
the last line before the next level builds. A save file does not record any of
this: which tune is playing belongs to the run in front of you, not to the
position you saved, so loading slot 3 picks up whatever piece level 3 plays.

**One player, twenty-two songs.** The expensive half of a MIDI player is the
emulated chip it owns — 68 KB against a song's few thousand events — so a rack
of twenty-two players would be a rack of twenty-two chips to hear one at a
time. `opl_midi.set_song` moves the song under the one player instead, and
`opl_audio.music_select` is how a level change asks for it: an index across
the same lock-free ring every other sound command crosses, so the game thread
still never touches the player.

**Nineteen of the twenty-one carry no program change at all.** LilyPond emits
the notes and leaves the instrument to whoever plays the file, so every channel
sits on General MIDI program 0 and the whole book arrives on the bank's acoustic
piano. Only the Goldberg Aria asks for anything (program 6, harpsichord, both
hands), and it means it. So the notebook is, in effect, one long audition of a
single patch — which is how it came out that the patch was wrong twice over: it
decayed 0.9 dB in half a second, and once that was fixed its bass was a pure
low sine where a real piano's is its eighth partial. It is now measured against
recordings of a real grand rather than reasoned about;
`demos/shared/opl_bank_gm.fc` has the numbers.

**Levels are reported, not managed** — the same rule the bank probe follows.
Measured end to end, the game's own minuet is −20.2 dBFS and the notebook now
runs −18.2 to −23.1, so the book brackets the tune the mix was balanced
against — 2 dB over it at the loudest, 3 under at the quietest. It used to run
−13.3 to −17.7, uniformly hotter, and closing that gap was not a trim: a piano
that holds every note at full level until the next one lands is simply louder
than one that decays, and fixing the patch took 2 to 6 dB off every piece that
uses it. The Goldberg Aria is the one outlier left at −35.3 dBFS,
because it is sparse and slow and its harpsichord is the quietest patch in the
bank. Nothing corrects for that. The minuet's balance lives in its own CC7
volumes because it is ours to edit; a downloaded file's does not, and inventing
a trim for someone else's engraving would be the player managing a level it was
told not to.

### The tuning

The game plays in **equal temperament at A = 440 Hz**, because that is what a
modern ear is tuned to and a game that opened by sounding subtly wrong to most
people would have spent its first impression on a history lesson. Everything
below is one line of `~/.fuzzel-fobble/config` away, and worth hearing.

Everything here is Bach, and none of it was written for equal temperament,
which was a theoretical curiosity in 1725 and did not become the default until
the nineteenth century. Twelve pure fifths overshoot seven octaves by about a
quarter of a semitone, and a tuning system is a decision about where to put
that error. Equal temperament spreads it evenly, so nothing is pure, nothing is
bad, and all twelve keys sound the same. A *well* temperament does not: in
Kirnberger III, C–E is a pure major third, the flat keys stay near it, and the
remote keys tighten. That unevenness is the point — the notebook wanders from F
to C minor and back, and in a well temperament those keys do not sound alike.

Of the readings on offer, **Kirnberger III** (`tuning kirnberger3`) has the
best claim to being *Bach's*. Johann Kirnberger studied with him, published
this tuning as what he had been taught, and said so in print while people who
had known Bach were alive to contradict him. Werckmeister III is what a
recording more often means by "Bach's tuning", and it is the next line down.
`demos/shared/README.md` has the full set and the arithmetic behind each.

**`pitch 415.3`** drops the whole thing a semitone, to roughly where this music
was played. That one is a convention standing in for a fact nobody has: there
was no pitch standard in 1725. Pitch was a local matter, set by whatever organ
or wind band a town already owned, and surviving instruments of the period
range over nearly a whole tone. Bach's Leipzig ran two at once — the organs at
Chorton, around A=465, and everything else at a Kammerton roughly a tone below,
which is why he transposed organ parts to meet the players. The notebook is
domestic keyboard music, a clavichord or harpsichord in the house, so Kammerton
is its pitch, and A=415 is the modern early-music convention for it. It is also
exactly a semitone down, which makes it a transposition rather than a smear.

Pitch and temperament are independent axes — any of the six tunings can be
sounded at any pitch, so the two settings do not interact.

How much survives the hardware: the OPL2 tunes by a 10-bit F-number, which
gives it a grid 1.7 to 3.4 cents wide over the range these pieces use. The
deviations are up to 14 cents and the interval differences larger still, so the
character comes through with about a cent of rounding on each note. Percussion
is exempt from the temperament and follows only the pitch standard — a drum has
no intervals to temper.

### Effects

The other chip is a six-voice effects chip: a launch chirp, a wall tick, a
landing thock, a pop, a falling glissando, a star sparkle, a ceiling grind, a
brass fanfare for a cleared board, and a sagging reed for the end of a run.

Two chips rather than one, because that is eighteen voices instead of nine and
because a burst of pops can then never take a voice away from the tune — nor a
dense bar of music from a sound you are waiting to hear. They meet only in the
final mix.

### The callback

Samples are generated inside **the host's audio callback, on the host's own
audio thread**, at the sound card's rate — never by the game loop. That is not
an implementation detail: a game loop that produces the samples is also their
clock, so every frame that runs long or short bends the music's pitch and
tempo, and a frame slow enough to empty the buffer stops the tune mid-note. A
callback asks for exactly the samples the device needs at exactly the moment it
needs them, so the frame rate cannot reach the sound at all.

The game thread never touches a chip. It posts commands ("play sound 3", "stop
the music") onto a lock-free single-producer ring that the callback drains, so
the chips have exactly one mutator, nothing takes a lock, and no frame ever
waits on audio. A full ring drops the request — a sound nobody hears costs
less than a frame nobody sees.

**M** mutes the music without touching the effects; **P** holds it mid-phrase
and picks it up where it left off.

## Notes on the implementation

**Hex packing without a hex library.** Rows alternate wide (12 bubbles, flush
left) and narrow (11, shifted right by a radius), stored in one flat
`i32[168]` where `-1` means empty. A single `row_parity` field says which kind
row 0 currently is, and `row_is_narrow` derives the rest. The six neighbours
of a cell fall out of that one bit: a narrow row sits half a bubble right of
the wide row above it, so its upward neighbours are `(col, col + 1)` where a
wide row's are `(col - 1, col)`.

**The ceiling descent is a parity flip.** Sliding the raft down a row and
flipping `row_parity` is exactly what preserves every existing row's stagger
— a row moving from index *r* to *r + 1* keeps its own width and offset for
free, so no bubble has to be re-fitted to a new lattice.

**Two flood fills over one stack.** `flood_same_color` gathers the cluster
around the bubble that just landed; `mark_anchored` marks everything still
reachable from row 0. What the second one *doesn't* reach is what falls. Both
run over the same explicit `i32[]` work list — no recursion, no allocation
per shot.

**Nearest-attachable settling.** A landing bubble doesn't snap to the cell it
happens to be standing in; it takes the nearest empty cell that something
could actually hold onto (row 0, or a cell with an occupied neighbour). That
is more forgiving on tight shots and it structurally cannot place a bubble
that is already floating.

**The shot is smaller than it looks.** What stops a shot is a circle three
quarters of the drawn bubble's width, which is the tolerance every arcade
bubble shooter is built on: the sprite says what the board looks like, a
smaller circle says what you can get through. It is the difference between a
threadable gap and a decorative one. A one-bubble hole in a row leaves its
flanking centres 96 apart, so the shot has a 24-wide lane down the middle of
a 48-wide hole — where a full-width test would leave a lane of nothing, and
even a near-full one leaves a lane you could not reliably steer into. The
floor is 27.9, the interstice between three
touching bubbles; go under it and shots tunnel through solid raft. Everything
between those two numbers is a judgement call about how generous the game is,
and the genre has always answered generously.

**The aim keys are read by duration, not by being down.** A press moves the
barrel exactly one small step however long the finger stays on it; holding
past ten frames starts a sweep that begins as that same step repeating once a
frame and takes two thirds of a second to settle into full speed. This is
keyboard auto-repeat, and it is here for the reason auto-repeat exists: a key
is either down or up, so the only way one key delivers both a repeatable
nudge and a fast traverse is to read *how long* the press lasted. A flat rate
per held frame — the obvious implementation, and what this was — can do
neither, because the player does not control how many frames a press lasts.
Five or six is a quick one, and at the old rate that came to ten degrees:
more than a bubble's width off across the board at any range that matters. A
tolerance the collision test is generous enough to offer is not a tolerance
until the controls can reach it, and a 24-wide lane you cannot place a shot
inside is decoration.

The sweep's *shape* turned out to matter more than either end of it, and it
took two goes to find. Ramping linearly spends half the ramp in the top half
of the speed range, so the useful middle — the few degrees between a nudge
and a swing — went past in a fifth of a second and the hold read as two
settings with nothing between them. Squaring the ramp fixed that end and
broke the other: a square curve is at its steepest exactly where it tops out,
and the shot most people actually take is press, sweep, release, which lands
wherever the rate happened to be at the moment the finger came up. Still
accelerating hard at that moment means two frames of reaction time are worth
wildly different amounts depending on when you let go.

What both complaints want is a curve flat at *both* ends, which is the
smoothstep: `t * t * (3 - 2 * t)`. It leaves the crawl gently, so the middle
lasts; it settles into full speed rather than arriving at it, so the last
third of a sweep runs at a rate you can predict and a release lands where it
was aimed.

The last thing to fall out was *range*, and it turned out to be much narrower
than it first looked. The two ends of the sweep started seventeen times apart,
and a curve that has to climb seventeen-fold is steep wherever you put the
bend in it — too slow to be going anywhere at the bottom, too quick to stop
at the top. They are now four times apart, and the bottom one is exactly the
size of a press: a hold *is* the press repeating once a frame, and then
accelerating, which is auto-repeat's own definition and means the two controls
meet rather than being unrelated speeds either side of a delay.

Frozen Bubble is the useful yardstick for the top half, since a flat 0.03 rad
per frame at 50 Hz is what the genre's reference implementation decided a hold
is worth. It crosses half the arc in 0.91 s; this reaches full speed in 0.67 s
and crosses the same half in 0.93 s. So a hold here is worth what a hold is
worth there — while a *press* is worth 0.55° against its 1.72°, which is the
whole point and the half Frozen Bubble never had.

**A key back to the datum.** An incremental aim has no reference point:
every shot is adjusted from wherever the last one left the barrel, so no shot
can be described, remembered or repeated except as a feeling in the hand.
Making the aim finer does not fix that — it makes each adjustment smaller
without giving you anywhere to measure it from. Up (or W) swings the launcher
back to vertical at one brisk rate, snapping the last step rather than
creeping up on zero, and any aim key takes it back mid-swing. That turns the
next shot into "three taps left of straight up", which is a thing a player can
learn. Frozen Bubble has had this since 2002; it is the one part of that
game's aim handling worth taking, and its deadband snap is why the barrel
lands *on* vertical rather than near it.

**The sight is the barrel, drawn long enough to read.** Aim finer than the
instrument you read it off and you have not gained anything: 64 px of barrel
turns one press into 0.6 px of muzzle movement. So past the guide levels a
line of ten fading dots runs 300 px out from the turret, where that same
press moves 2.9 px. It is dead straight, knows nothing about bubbles, and
stops at the wall — there is nothing in it a player could not have read off
the angle of the barrel itself, only sooner and without squinting. It is laid
down before the raft is, so it disappears behind the board rather than
needing to be told where to end, and it wears the launcher's colour rather
than the loaded bubble's so it cannot be mistaken for the guide coming back.
Reading the bounce is still the skill; knowing which way you are pointed was
never meant to be part of it.

**The aim guide is the physics.** The dotted trajectory walks the shot's own
path — wall bounces and all — through the same `hits_bubble` test the live
shot uses, so the preview can never disagree with what happens when you fire.
That means the same *step*, too, not just the same test: a guide that samples
the path more coarsely than the shot does can stride over a graze the shot
will catch, and then it has drawn you through a gap you stick in. It walks
the 3 px substep and thins the dots on the way out. It also lives in `art.fc`
and calls straight into `game.hits_bubble` — the view is allowed to read the
rules, which is exactly why it cannot drift from them.

**One cell value, several kinds of thing.** The grid is still a flat `i32`
per cell — `-1` empty, `0..5` a colour, then a star or a stone. That makes
`>= 0` ("is something here?") and "is this a colour I can index a table
with?" two different questions, which is what `is_color` is for: every site
that treats a cell as a colour — the palette, the cluster fill, the launcher's
colour pool, the interval's colour count — asks it first. The metal shot
shares the same numbering but is a launcher payload only and never reaches
the grid. It also keeps its own collision radius: what the metal ploughs
through is a question about overlap, not about sticking, so loosening the
grab doesn't thin out the plough.

**Pacing is four rules, not a difficulty curve.** There is no level-indexed
table of numbers anywhere. The ceiling counts landed shots; the interval is
read off the colours on the board; the turn clock runs while it is your shot
to take; and the payouts (doubling for drops, decaying for speed) put the
pressure in the scoring rather than in an escalating handicap. Between them
they keep a competent player on a knife edge without the game ever deciding
in advance how hard it should be. All four are longstanding arcade
bubble-shooter conventions rather than anything invented here; the specific
numbers are this demo's own.

## FC features demonstrated

- **Compile-time backend selection** — two files declaring one `module gfx`,
  chosen by which one the response file lists, with `--flag backend=…`
  required and checked by `static_assert`. Conditional compilation appears in
  exactly three places in the whole program, and never in the game.
- **Module-level `let mut` as a writable global** — the SDL2 renderer handle
  and raylib's audio-engine pointer, each in the module that owns it. (A
  module-level table written `const T[] { … }` is the opposite: read-only
  data, in read-only memory.)
- **Cross-file name resolution without imports** — `struct world` and `module
  gfx` are top-level declarations, so every file in `global::` sees them;
  `art.fc` pulls the game's constants in with `import * from game`.
- **Tuples** — `bubble_rgb` returns `{u8, u8, u8}`, `neighbor` returns
  `{i32, i32}`, `cell_center` returns `{f64, f64}`; every caller destructures
  with `let { a, b } = f(…)`. Three-channel colours and grid coordinates
  travel together without a struct declaration apiece.
- **A world struct threaded explicitly** — all mutable gameplay state is born
  in `game.create` and passed as `world*`. The renderer, audio device, and rng
  stay outside it: they are channels (output, output, entropy), not state the
  game owns.
- **Heap slices with `alloc`** — `alloc(world)!`, `alloc(i32[] { len = grid_cells })!`,
  `alloc(faller[] { len = max_fallers })!`; `alloc` zero-fills, so the inline
  `game_state` and `shot` fields start clean.
- **Union types for game phases** — `splash`, `playing`, `paused`,
  `level_clear`, `game_over`, dispatched with `match`. The save prompt and the
  message it leaves behind are two more of them, so "which mode is this" is
  always a `match` over named states rather than an integer with a comment.
- **`std::io` and `std::text` on a real file format** — `io.read_all`,
  `io.exists`, `io.ensure_dir`, `text.split` and the strict `text.parse_*`
  family write and read the saved games. Every parsed field is a `T!` the
  reader has to answer for, which is what makes a refused load a refused load
  rather than half a board.
- **Extern structs and functions** for C interop via `demos/shared/sdl2.fc` and
  `demos/shared/raylib.fc` — including raylib's by-value struct arguments and
  returns.
- **Procedural audio** — two emulated OPL2 chips driven by note-list
  sequencers on the host's audio thread. See **Sound** above.
- **Lock-free threading** — `demos/shared/opl_audio.fc` carries game-thread
  requests to the audio thread over an `spsc.ring<cmd, 64>`, a
  const-generic single-producer queue using `atomic_load_acquire` /
  `atomic_store_release` and a power-of-two capacity enforced by
  `static_assert`. It is the only shared state between the two threads.
- **Drawing primitives built from rectangles** — SDL2 has no circle, so
  `gfx_sdl2.disc` scanlines one out of horizontal bands and `thick_line` walks
  a segment normal. Every bubble, pip, and gloss highlight in that build is
  those two calls; in the raylib build they are one call each.
- **Bitmap font** — 3x5 glyphs packed into an `i32`, scaled up for the HUD
  and overlays.
- **String interpolation** — HUD and popup text via `"%d{w.game.score}"`.
- **Result types** — `io.open` returns `T!`, matched with `ok`/`err`; the
  best-effort `io.close` is dropped with `ignore`.
- **Stdlib modules** — `std::io`, `std::text`, `std::sys`, `std::math`,
  `std::random` (PCG generator).
