# Project rules

## The TypeScript version is gone — recover it from git history

The TypeScript implementation was deleted on 2026-10-08: the browser client
(`src/`, `src/graphics/`, `src/title_screen/`, ...), the Node server
(`src/server/`, `src/ecs/`), the tsc/webpack toolchain, and the compiled
JavaScript that used to sit in `dist/`. `cpp/` is the only implementation:

- client — rendering, UI, menus, input, effects: `cpp/client/`
- server: `cpp/server/`
- shared code: `cpp/shared/`; tests: `cpp/tests/`; tools: `cpp/tools/`;
  the single-file offline build: `cpp/offline/`

Do not re-add TypeScript sources, tsconfig/webpack configs or compiled TS
output, and do not port a change "back" to TypeScript.

To see how the TypeScript version did something, read it out of history. The
last commit with the full TypeScript tree is **`d47055a7`**:

```sh
git ls-tree -r --name-only d47055a7 -- src/          # what existed
git show d47055a7:src/server/enemySpawner.ts         # read one file
git grep -n getEnemySizeScale d47055a7 -- src/       # search it
git log --oneline d47055a7 -- src/database.ts        # its history
```

Many comments in `cpp/` cite a TypeScript file as the reference a port was
taken from (`src/mobs.ts getEnemySizeScale`, `playerState.ts:2751`, "the
reference", "the browser build"). Those paths resolve in that history. A cited
line number is from whatever `src/` looked like when the comment was written:
`git blame` the C++ line, then `git show <that commit>:src/<file>`, or search
by symbol. "The browser build" in older comments usually means the TypeScript
version; in `cpp/client/web/`, the text and markup code and
`cpp/third_party/cpp_canvas/` it can mean the emscripten web client.

## Game data

- `data/mobs.json`, `data/petals.json`, `data/mob_drops.json` and `maps/`
  (Tiled maps — see `maps/README.md`) are the source of truth.
  `cpp/CMakeLists.txt` stages them flat into `<build>/data`, which the wasm
  builds embed as `/data`. The repo-root `data/` is not a valid `--data`
  directory by itself (it has no maps); run binaries from their build dir.
- The handshake compares a content hash taken over the bytes of the three
  JSON files, `maps.json`, every map it lists and their tilesets, as staged
  (minified by `cpp/tools/json_minify.cpp`), so any edit to them other than
  whitespace means client and server are rebuilt and shipped together.

## dist/

- `dist/` is committed: the in-game `/admin update` installs the `web`
  branch's zipball `dist/`, and prod runs `dist/server.js` + `dist/server.wasm`.
- What is committed there is exactly what `npm run build` stages
  (`scripts/build-web.js`): `index.html`, `bundle.js`, `bundle.js.bin`,
  `bundle.wasm`, `bundle.wasm.bin`, `server.js`, `server.wasm`,
  `favicon.ico`, and the PWA files (`manifest.webmanifest`, `icon-192.png`,
  `icon-512.png`, `icon-maskable-512.png`, `apple-touch-icon.png`). `dist/inventory.json` (the live database) and the offline
  pages (`npm run build:offline`) are gitignored; never commit them.
- Rebuild it with `npm run build` from a clean tree and commit it with the
  source change. A `.bin` always moves together with its plain file.
- The C++ server takes no npm runtime dependency (the update never runs
  `npm install`); the only packages are the optional WebTransport pair.

## Protocol

Bump `kProtocolVersion` in `cpp/shared/net/protocol.h` whenever any message
layout changes, wherever it is written (`cpp/shared/net/`, `writeMapGrid`, the
skin format), and ship client and server together.

## Menus use the design tokens

Every menu, panel, card and window — including new ones — is built from the
shared UI tokens instead of hand-picked colours and hand-drawn frames:

- Theme: give the menu a `PanelSkin` in `cpp/client/ui/menu_theme.h`, set
  from its fill alone (`PanelSkin{0xRRGGBBu}`). Its border is always
  `borderOf(fill)` (`cpp/client/ui/theme.h`); never write a border colour
  by hand, for a frame, a button, a chip, a slot or an inset box.
- Frame and chrome: `panelCard`, `panelTitle` / `panelHeading`,
  `closeButtonRect` + `closeButtonHit` + `panelClose`, `chip`, `inlaid`
  and `labelStyle` from `cpp/client/ui/menu_style.h`, and the `kMenu*`
  metrics. `ui::button` already derives its outline from its fill.
- Buttons: every action button on a menu (Claim, Start, Use, Join, Confirm,
  ...) is `ui::button` (`cpp/client/ui/draw.h`) with a `ButtonStyle` whose
  fill is a token, never a hex picked for the button: `kContinue` for claim /
  confirm / continue, `kAccent` for an "on" or active state, `kDanger` for a
  destructive one, `kControlMid` grey for one that can't be pressed right
  now (nothing to claim), and the skin's `border` (or the rim it sits on,
  `borderOf(fill)`) for a secondary or waiting button. Don't
  hand-draw a button, and don't use `chip` or `pillButton` for an action
  button: those are for small header chrome (Refresh, Mark All Read, Switch).
  Checkboxes are `ui::toggleBox` (`cpp/client/ui/menu_widgets.h`).
- Inset boxes on a card are filled with the skin's `border` (or `accent`).
- Florr-ported windows (craft key, talents, shop) keep `drawFlorrPanel`,
  still fed a `PanelSkin`.
- Not covered: item tiles, craft slots/cells, loadout slots, the talent
  tree's ink (`slotCardShade`), black `kInk` outlines and text inputs keep
  their own shades.

The Trial Grounds picker (`App::drawTrialPicker`, `kTrialsSkin`) is a small
example to copy.

## Account database

`dist/inventory.json` is a snapshot saved every 30 s; every change in between
is appended to `inventory.json.journal` before any byte is sent to a client
(`Database::flushJournal`, called from `net::Listener::beforeWrite`), and
replayed on load. The periodic save is spread over ticks, ~2 ms each
(`Database::beginBackgroundSave`); `Database::save()` does it all at once and
is for shutdown and explicit commands only, never a per-tick path. So:

- Change the database only through `Database` (`progress()`, `findUser()`,
  `rawTable()`, ...): those are what mark a row for the journal. Never hold a
  mutable row pointer across a send or a tick.
- A path that only reads uses the const accessors (`findProgress`,
  `storedTable`, `GameServer::viewRecord`). A mutable accessor marks the
  whole row for rewriting, and on a timer that is every online player's row,
  every time (`a_flower_doing_nothing_writes_nothing_to_the_journal`).
- XP and stars live on the body (`PlayerProgress`); the record follows it
  every tick (`syncLiveProgress`). Pay XP or stars to a playing flower on the
  body, as crafting does, or the next tick puts the old figure back.

## Admin rights

Admin rights come only from server-held state: the account's `admin` flag in
the database, or a one-life `/admin grant_admin`. Never grant, check or target
a privilege by username, display name or any other string a player chooses.

## Reference clones

- `~/rysteria_gardn` — the visual/style reference (C++ client). Petal, mob and
  UI rendering should follow it.
- `~/gardn` — the movement/physics feel reference.

## Docs

`README.md` (build, run, test), `cpp/docs/ARCHITECTURE.md` (engine),
`maps/README.md` (map authoring), `cpp/docs/admin-dashboard.md` (admin tools),
`cpp/third_party/cpp_canvas/README.md` (the canvas library).

`cpp/third_party/cpp_canvas` is a git submodule
(https://github.com/sussybite8888/cpp_canvas; the CMake configure runs
`git submodule update --init` for a clone made without `--recursive`). A
change to the library is made and pushed in that repository, then the
submodule commit is bumped here.

Do not edit README.md
Do not commit changes until the user says so