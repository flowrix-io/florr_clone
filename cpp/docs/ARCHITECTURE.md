# flowrix — architecture

The game is C++: one authoritative server and one client, from one source tree
under `cpp/`, each built natively and, with emscripten, for a JavaScript
runtime. The web build is what the public server runs — the client as a page,
the server under Node. [README.md](../../README.md) has the commands to build,
run and test any of it; this file is how the engine fits together, and why.

It began as a clean-sheet rewrite of a TypeScript version, which served as the
**behavioural reference**: it said what the game feels like and what its data
files mean. None of its structure, workarounds or defects carried across. That
version was deleted on 2026-10-08 and lives on in git history — the last commit
with the whole tree is `d47055a7` (`git show d47055a7:src/<path>`). Comments
here that cite a `src/` file or "the reference" point into it;
[CLAUDE.md](../../CLAUDE.md) says how to follow them.

What was deliberately kept:

* **Gameplay style** — a flower with an orbiting ring of petals, attack/defend,
  tiered mobs, loot that drops and is absorbed into an inventory, crafting up
  the rarity ladder.
* **UI style** — the flat, rounded, high-contrast look: thick dark outlines,
  rarity-coloured panels, chunky text with a stroked outline.
* **The data files' shape** — `data/mobs.json`, `data/petals.json` and
  `data/mob_drops.json` are the JSON the TypeScript version read, grown since
  the rewrite began rather than redesigned. The artwork lives in them too: an
  inline SVG for nearly every petal and a few mobs, the name of a painter for
  most mobs (see Rendering).
* **`inventory.json`** — the account database, read and written in the JSON
  shape the TypeScript server wrote, because live accounts exist in that shape.
  Keys this build does not model are kept and written back untouched
  (`server/db.h`).

What was deliberately *not* kept: the wire protocol, the entity model, the
rendering stack, the DOM UI. **There is no DOM UI.** Every pixel — title
screen, login form, HUD, inventory, chat — is drawn through the `cpp_canvas` 2D
API: into an SDL2 window natively, onto the page's one `<canvas>` in a browser.
The only HTML and CSS are the two shell pages that host that canvas
(`client/web/shell.html`, `offline/shell.html`). Everything else a browser has
to be asked for is a small `EM_JS` function beside the C++ that needs it: the
canvas, input and the hidden text input (Touch) in `cpp_canvas`, text
measurement in `client/ui/`, browser storage and the stale-build reload in
`client/web/`, and the transports in `shared/net/web_channel.cpp`, among
others.

---

## Layout

```
cpp/            the game (below)
data/           mobs.json, petals.json, mob_drops.json -- the content
maps/           the Tiled world maps, their tileset and art (maps/README.md)
dist/           the committed web build: what deploys (dist/ and shipping)
scripts/        the Node scripts behind the npm scripts: build-web.js,
                gen-dev-cert.js, ws-conformance.js, svg-to-skin.js,
                run-cluster.js (Sharding); and
                ctx_capture.js, a canvas recorder pasted into a page's console
tools/          arduino-cpu-matrix -- the test board's CPU-load display
maps_old/       an archive of the retired map format; nothing reads it
```

```
cpp/
  CMakeLists.txt  the one build definition, native and emscripten
  shared/         code both programs link
    core/         json.{h,cpp} types.h process_stats.{h,cpp} text.h file.h
    ecs/          entity.h component.h archetype.h world.{h,cpp}
                  query.h command_buffer.h predicates.h
      components/ entity tags and data, grouped by role
      prefabs/    construction functions for each entity type
    net/          protocol.h -- every message; bytebuffer.h;
                  transport.{h,cpp} -- framing, Listener, Dialer;
                  web_channel.{h,cpp} -- WebSocket/WebTransport/loopback,
                  emscripten; admin_db, admin_dashboard -- the admin tools'
                  messages
    game/         config.{h,cpp} -- the content registry and
                  its hash, stats.cpp for mob and petal calculations,
                  constants.h rarity realm.h npc.h difficulty.h
                  tiled_map terrain map_elements -- the .tmj reader, the
                  collision it builds out of each tile's authored shapes,
                  the annotations; worldgen generated_map -- the
                  procedural world (a port of worldgen.html) and the
                  ENDLESS realm a `generated` manifest entry is, baked a
                  48-tile chunk at a time where someone goes (Terrain holds
                  the chunks; the spawner makes bands of the sections near
                  flowers); spatial -- the broadphase (an endless realm's
                  layer wraps); skin_format
                  skin_likeness -- player skins, and when two are the same
                  picture (publish refusal, the start-up fold); creation --
                  a petal or mob design as a content entry; chat_images ...
  server/         headless authoritative simulation: game_server (the tick;
                  the class is split by area into the files listed at the
                  top of game_server.cpp), session, replication, db,
                  chat_commands, bot_ai, auto_update, squads, splitter
    commands/     player commands, admin handlers, argument parsing and /help
    systems/      movement petals mob_ai combat spawning mode_spawning
                  dungeons npcs loot
  client/         app*.cpp (screens, HUD, chat, minimap), net_*.cpp (messages),
                  world_view (the snapshot mirror and its motion),
                  interpolation.h ease.h camera.h
    render/       world_renderer (draw order; the class is split by area
                  into world_renderer_*.cpp, listed at the top of
                  world_renderer.cpp), sprites, mob_art (painted mobs),
                  skin_render, art_cache
    ui/           menus and panels, text, markup (chat lines),
                  mobile_controls (the touch stick and its three buttons),
                  menu_assets asset_files (the asset browser)
    web/          shell.html (the page), persist (browser storage),
                  reload (stale builds), boot (boot scripts), favicon.ico
      boot/       the debug tools a page load can run instead of the game
  offline/        main.cpp shell.html -- server and client in one page
  tests/          one binary, all tests
  tools/          native diagnostic programs, and font_table (Tests and
                  tools)
  cmake/          prune_staged_content.cmake
  docs/           this file, admin-dashboard.md
  third_party/
    cpp_canvas/   the Canvas2D-alike renderer, a git submodule
```

Includes are repo-relative from `cpp/` — `#include "shared/ecs/world.h"` —
except the canvas headers, which are included by bare name
(`"canvas.h"`). Build directories (`cpp/build`, `cpp/build-web`, ...) are
gitignored.

**The staged content directory.** The server and the client never read `data/`
or `maps/` where they sit. `cpp/CMakeLists.txt` stages them flat, by bare file
name, into `<build>/data` — the three JSON files, `maps/maps.json` and every
map it lists, the tilesets those maps name, the tile art, the title screen's
ground art, and the Ubuntu Bold the configure downloads — and prunes the
directory to exactly that set
first (`cmake/prune_staged_content.cmake`), so a file that stopped being
content is not shipped inside the next wasm. Flat is what makes the references
inside the files resolve: a map names its tilesets as siblings, and the client
looks a tile's art up by bare name. The JSON is staged minified
(`tools/json_minify.cpp`): whitespace between tokens removed, tokens exactly
as written, each source parsed with the game's own reader first so that a
broken file fails the build. The wasm builds embed the directory as
`/data`, minus what each has no use for: the client and the server leave out
the TTF, and only the offline page carries it; the server leaves out the SVG
art as well, which it names but never opens. Both programs take `--data <dir>`, default `data`, so a native binary is
run from its build directory; the repository's own `data/` has no maps and is
not a valid `--data` directory.

### Where to make a change

* **Tutorial text** lives in `client/ui/tutorial_steps.h`. Move a whole card to
  change its order. The counter, dots and crafting highlight follow the cards.
  Run the native client with `--tutorial` to preview the first card, even on
  an account that has finished the tutorial.
* **A frame** starts in `client/app_frame.cpp`. Follow `App::frame` to see
  when a screen handles input, when the world updates and which panel draws
  last. The screen-specific logic lives in `app_game.cpp`, `app_login.cpp`
  and the other `app_*.cpp` files.
* **Client messages** arrive at `NetClient::onMessage` in `client/net_client.cpp`.
  The handlers are grouped by feature. For example, `net_profile.cpp` reads
  full profiles and updates, and `net_inventory.cpp` handles inventory actions.
* **Inventory** lives in `client/inventory.cpp`. The grid iterates stacks in
  the order the server sent them. Count lookups use the first stack for each
  petal and rarity. Older accounts can have more than one, so preserve their
  positions when applying a batch of changes. `server/profile.cpp` writes
  those batches and keeps the server's copy of what the client received.
* **Damage and rewards** start in `shared/ecs/components/bounty.h`. A respawn moves
  credit to the new body and keeps first-hit order for ties. Edit
  `server/loot_eligibility.cpp` for squad scoring and payout rules. The
  damage board shares one set of results per mob within a snapshot pass.
* **Mob populations** are managed by `server/systems/spawning.cpp`.
  `spawn_census.h` tracks live mobs by zone and type and checks spacing
  against nearby bodies. A transformed mob keeps its place in the census.
* **Endless maps** use `shared/game/worldgen.cpp` for both section discovery
  and playable terrain. Both paths use the same biome generator. Discovery
  caches the majority biome of each block and skips the tunnel and wall work.
* **Snapshot order** comes from `server/replication.cpp`. The server packs
  realm, net ID and row into one key. `shared/core/integer_sort.h` sorts
  large batches a byte at a time while reusing scratch storage.
* **Chat commands** start in `server/chat_commands.cpp`. For an admin command,
  look up its aliases in `server/commands/admin_command.cpp`, then open the
  relevant handler file, such as `admin_spawning.cpp`. Keep player-facing
  instructions in `server/commands/help.cpp` in sync with the handler.
* **Balance** starts in `data/petals.json` and `data/mobs.json`.
  `shared/game/config.cpp` loads and validates the data. Follow
  `buildPetalStats` and `buildMobStats` in `shared/game/stats.cpp` to see
  how each rarity changes it. Both the client and server use these tables.
  See [Petal rules](#petal-rules) for triggers, mechanics and rarity overrides.
* **Farming boosts** start in the shop's Bonus tab. `server/shop.cpp` saves
  a one-hour deadline on the account, including time offline. Each activation
  starts at 1x. `server/farming_boost.cpp` tracks the live multiplier and
  `server/rewards.cpp` checks the deadline before crediting kills or extra
  drops. `client/boost_view.cpp` keeps the timer and run loot in sync.

---

## The ECS

The ECS lives in `shared/ecs/`. The storage layer knows only about entity
handles and registered C++ types. A `World` groups entities with the same
component set into an archetype, with one contiguous column per component.
A `Query` caches the archetypes that match its filter.

### Creating game entities

Start with the function in `shared/ecs/prefabs/` for the entity being created.
Each function builds the base components and sets the replication kind for
visible entities. Systems choose gameplay values, apply any optional components and assign
network IDs. For example, the mob AI and petal systems both call
`prefab::projectile` after calculating the flight of a shot.

| Header under `prefabs/` | What it creates |
| --- | --- |
| `player.h` | Human and bot bodies. The caller seeds progress for a new life. |
| `mob.h` | Wild mobs, summoned pets and the separate seeds of a mob's ring. |
| `npc.h` | Service NPCs. They can wear mob art without entering mob queries. |
| `petal.h` | Loadout petals, including loose petals. |
| `projectile.h` | Shots fired by mobs and petals. |
| `drop.h` | Stationary items with pickup claims and an expiry time. |
| `effect.h` | Timed fields, one-shot damage bursts, sacrifice rituals and remains. |

Choose query components by the simulation role. A mob's ring seed and a
loadout petal both appear as `net::EntityKind::Petal` on the wire. Only the
latter carries `PetalTag` and `PetalInstance`. Similarly, a damage burst has
`GroundEffect` and no visible field, while a ritual has an effect on the wire
and no `GroundEffect`.

### Storage and queries

For a custom component set, `World::createWith` takes one value of each type
and creates the row directly in its initial archetype. `World::create()`
remains available for incremental construction.

```cpp
#include "shared/ecs/components/spatial.h"
#include "shared/ecs/query.h"
#include "shared/ecs/world.h"

using namespace flix;

int main() {
    World world;
    Query<Transform, Motion> movers{world};
    world.createWith(Transform{{100, 200}, 0.0}, Motion{{5, 0}});
    constexpr double dt = 1.0 / 30.0;
    movers.each([&](Entity, Transform& t, Motion& m) {
        t.position += m.velocity * dt;
    });
}
```

* Keep queries as system members so their caches survive between ticks.
* Queue structural changes in a `CommandBuffer` while iterating. A create,
  destroy, add or remove can invalidate column pointers. The server flushes
  the queue in the reap phase.
* Use fields for frequently changing state and tags for stable roles.
  Adding or removing a component moves the whole row.
* Put a new component and its `FLIX_COMPONENT(flix::Type);` registration
  together in the appropriate `components/` header. Register at global
  scope after the definition. Shared concerns such as combat, spatial state,
  lifecycle and replication have their own headers.
* Keep rules that inspect several components in `predicates.h`. Add tests for
  new entity roles in `tests/ecs_tests.cpp`.

## Simulation

`net::kTicksPerSecond`: 30 Hz (`shared/net/protocol.h`). The rate is fixed —
contact opportunities, the fixed-step mob AI and every one-tick transition
depend on it — but not every system integrates the same step
(`GameServer::runSystems`):

* **The mob half is fixed-step.** Mob AI, mob and projectile flight and
  spawning are handed `net::kTickSeconds` explicitly, as the TypeScript server
  handed its `moveEnemies` a hard 1/30.
* **The flower half is dt-scaled.** Player movement, petals, combat and loot
  get the smoothed real step: the time since the last tick, clamped to three
  nominal ticks so a stall cannot be paid back as one giant step through a
  wall, then low-pass filtered so tick jitter never reaches the integration.
* **Deadlines run on the real clock.** Poison, slows, reloads, hit cooldowns
  and despawns are compared against when the tick actually ran, not its
  scheduled slot, which would make them all fire late and then jump.
* **A late tick is never replayed.** An overrun makes the next tick come at
  once; it does not run twice to catch up, because a replay would advance the
  fixed-step half once per replay while the dt-scaled half, its delta just
  reset, stood still.

Phase order, once per tick (`GameServer::tick`, `server/game_server.cpp`) —
later phases may rely on earlier ones having run. The names are the ones a slow
tick prints its split under (`[tick] slow tick ... ms:`).

1. **sessions, persist, bot population** — per-session housekeeping (rate
   allowances, squad invites, guild presence), the update and restart
   schedules, the periodic write-back of every playing account, and the bot
   roster. These run on every tick, idle or not.
2. **The idle gate.** With no human in the world — a bot has no session and
   does not count — there is nothing to simulate, and the tick ends here, after
   flushing the command buffer (a disconnect's queued destroy must not keep the
   departed body in the world). The world freezes: mobs stop wandering,
   lifetimes stop burning down, the despawn census does not run. Past a grace
   period with nobody online the bots are retired too.
3. **bot ai** — bots decide against the world as this tick found it, and the
   very next stage consumes the decision.
4. **players, petals** — petal modifiers are folded first, so a speed petal
   equipped this tick moves the flower this tick; then the flowers move, and
   each ring is placed on its owner's committed position.
5. **broadphase** — the player lists (every flower, for the mob LOD and the
   spawner's wake pass; humans only, for the arena and maze fill) and the grid
   are rebuilt from where the flowers now stand. Projectiles keep a broadphase
   of their own, and an intangible mob is in neither.
6. **contact** — afflictions tick first, then flower and petal contact, before
   any mob moves: a mob cannot escape a petal it was already touching by moving
   first.
7. **mob ai, mob movement** — then the projectiles fly, taking their bearing
   from where the mobs ended up; mob-on-mob separation runs after both, and the
   loose petals are settled against where the mobs finally stand. The rings
   mobs carry are placed after their bodies move.
8. **regrid, combat** — the grid is rebuilt, so a cell crossing cannot hide a
   real overlap, then lightning, projectile hits and ground fields.
9. **spawning, modes+npcs** — the bands are stocked and woken; then dungeons,
   the arena and maze fill, and the NPC sites.
10. **loot, banking** — drops and pickups; then pickups and kills are handed to
    the accounts (the loot system knows nothing about the database), and boss
    spawns are announced.
11. **splitters** — a splitter half that died this tick leaves its session
    before the reaper meets it.
12. **control** — flower control, an admin steering another player's flower
    (`server/admin_dashboard.cpp`), is ended here once it stops making sense:
    either flower died or left the world, the two are in different realms, or
    the admin no longer has the standing to hold it. After the splitters, which
    may have moved the steered flower onto its other half, and before the
    reaper, so the admin's view is back on their own flower before either
    corpse is announced.
13. **reap** — `reapDead`, then the `CommandBuffer` is flushed.
14. **replicate** — only on a tick that reaches the snapshot deadline,
    `net::kSnapshotsPerSecond` (20 Hz). Physics and combat want the tick's
    resolution and clients do not, and the per-recipient encode is the largest
    thing in the tick that nothing simulated depends on. The deadline steps
    from itself, so the send rate does not slew with tick jitter, and one-shot
    events are banked across the ticks that send nothing.
15. **send** — every connection's queue is flushed.

Deaths mark `Dead` rather than destroying, so everything later in the same
tick still sees the entity — loot reads a dead mob's contributor list. The
reaper turns each death into a kill event and destroys the dead after every
system has run and before replication, so the snapshot that follows no longer
describes them. A player's corpse is the exception: it keeps its `Dead` tag —
that is what puts the dead face on the wire and makes every system step over
it — and lies where it fell until it is revived or replaced. So does a bot's,
because bots revive each other.

### Checkpoints on death and Abandon Game

On a Tiled `spawns` object layer, set `checkpoint_levels` to one numeric
difficulty such as `85` or a comma-separated string such as `"67, 85, 100"`.
Each number names the entrance to a band of that difficulty on that layer.
Leaving at difficulty 90 in this example selects the entrance to 85.
For an exact match, the player's zone takes precedence over other zones
of the same difficulty.

The server records the position and realm at death or when a living player
uses **Abandon Game**. **Continue** preserves the original death position
even if the corpse moves. On the title screen, **Ready** places the next
body at the checkpoint if the player stays in the same biome. Switching
biomes, even briefly, cancels the pending return.

Deaths and voluntary exits share two checkpoint returns per run across
all levels. A normal spawn starts a new run. A revival clears the pending
death and costs no retry.

The entrance is the nearest safe crossing into the highest lower difficulty
bordering the checkpoint band. Rectangles and polygons can share an edge or
leave up to one tile of unmarked ground between them. The server checks
walls and live mobs on Ready. If no checkpoint applies or the crossing is
blocked, the usual spawn rules apply.

### Petal rules

Each built-in entry in `data/petals.json` can opt into the following rules.
For example, these fields make a petal explode on first contact or when it
breaks, with a faster reload at higher rarities.

```json
{
  "cooldown": 2000,
  "effect": {
    "onCollision": true,
    "consumeOnCollision": true,
    "onBreak": true,
    "blastDamage": 30
  },
  "scaling": { "reloadFactor": 0.85, "minReloadMs": 500 }
}
```

* **`effect`** runs the same actions on each selected trigger. Choose at
  least one of `onSpawn`, `onCollision` (first mob contact), `onBreak` and
  `intervalMs`. The interval shares the timer for non-projectile actions.
  The longest interval wins. `requireAttackOnSpawn` gates only the spawn
  event. `consumeOnCollision` spends the petal and skips the duplicate break
  event from that hit.
* Combine `lightning` (`"nearest"` or `"all"`), `blastDamage`, `heal`,
  `shield` and `selfDamage` in the effect. Negative `heal` charges health
  using the healing curve. `selfDamage` goes through combat mitigation once
  per player per tick. Both costs leave at least one HP.
* **`mechanics`** selects ongoing behavior and its parameters. See `bramble`
  for latching, `battery` for a timed discharge with limited charges, and
  `capacitor` for a discharge that builds up during contact. The loader
  resolves `mimickedAs` to a petal and `contactSummon` to a mob.
  `dungeonOnEquip` names a dungeon entrance mob. Each copy on the active
  row opens one entrance at the petal's tier, up to Ultra. The server
  consumes the equipped copy only when it places the entrance successfully.
  The Key's `dungeon.portal` flag routes its entrance through
  `MapData::stepTeleporters` alongside the map's pads. It uses the default
  portal size and timing at every rarity. The dungeon system resolves the
  destination when the portal fires.
  The Key leads to `dungeon.tmj`. Its `dungeon_player_spawn` layer sets
  the arrival point. On first entry, the server draws `mobsPerRegion`
  enemies from each `dungeon_mob_spawn` polygon's `mobs` table. The
  `infinite` region uses the Infinite biome's mix of groups. One regional
  enemy becomes the boss at the original Key's rarity. Like a nest's queen,
  it bypasses the biome's boss clock. Other enemies cap at Ultra. Clearing
  the dungeon returns everyone to the entrance.
* **`scaling`** adjusts the common stat formulas. For reloads, start with
  `reloadBaseMs` if supplied or the ordinary reload otherwise. Multiply by
  `reloadFactor` raised to the number of steps above Common, add
  `reloadStepMs` per step, then apply the `minReloadMs` floor. Steps stop
  at `reloadCapTier` (Apex by default).
* **`rarityCounts`** changes the piece count from each named tier onward.
  **`rarityStats`** supplies absolute stat or modifier values before
  `rarityBuffs` and the Admin adjustment. Each array needs ten entries in
  order from Common through Apex. Use `null` to keep a calculated value.
  Universal and Admin use the Apex entry.

`shared/game/config.cpp` validates these fields at load time and stores the
typed rules defined in `shared/game/petal_rules.h`. The registry caches the
resulting stats for each rarity and scaling mode. The simulation reads these
fields directly. Player-authored skins cannot opt into the new rule blocks.
Rebuild and ship both web binaries together after editing the catalogue.

## Realms

`shared/game/realm.h`. Every authored map, the PVP arena and the daily maze are
**separate coordinate spaces**, each with its own origin at (0, 0). The first
map in `maps/maps.json` is realm 0, the overworld; the arena and the maze are
realms 1 and 2; every further map, and every copy of one (`copies`), is a realm
of its own from 3 up (`worldRealm()`), up to `kMaxRealms`. Every `Transform`
carries the `Realm` its position is in, copied from whatever spawned the
entity: a petal from its flower, a drop from its mob, a shot from its shooter,
a nest's escort from the nest. A teleporter that leads to another map is a
`RealmChange`: the client clears its view, adopts the new map's grid and snaps
its camera. [maps/README.md](../../maps/README.md) has the manifest's rules.

One more generated realm, `kWavesRealm`, is the disc of the wave survival mode
(`shared/game/waves.h`, `server/waves.cpp`). It is reached only through the rift
`/admin start_waves` opens; see `docs/admin-dashboard.md`.

Another, `kCustomRealm`, is the Custom mode's PVP ground (`server/custom_mode.cpp`):
the endless realm's generator, seeded off the manifest's generated entry
(`seed + "/custom"`, `WorldMaps::customWorld`), but bounded to a square
`kCustomReachTiles` each way from the origin -- four times the arena across
(`Terrain::setEndlessWorld`'s `reachTiles`; past it is solid, and no chunk out
there is streamed or drawn). Like the Infinite, its ground never travels: each
side bakes it from the same seed. `ModeSpawner::runCustom` fills it with
designs from common to ultra (`kCustomTierWeights`) and, every five minutes
someone plays, an apex one (`kCustomApexIntervalMillis`). Its apexes -- spawned,
defeated, and what they drop -- are told only to the flowers in it and to
players whose title-screen picker has it selected (`SetTitlePick`,
`GameServer::hearsCustomNews`). Its mobs are the
skin studio's Mob designs: each published design is a mob type
appended after the files' (`ContentRegistry::putCreationMob`, indices from
`fileMobCount()` up), with the drop rows set in the studio's Drops view. Petal
designs are petal types the same way (`putCreationPetal`), which only those
drop rows hand out. Designs have namespaces of their own, apart from the files'
ids: `custom_mob:<skin id>` and `custom_petal:<skin id>` (also a petal design's
whole bag key, with no `petal_` in front), resolved through the designs' own
tables, and no file may use either prefix. They are not in the content hash;
the server sends them in `CreationDesigns` straight after the Welcome and again
on every publish, edit or delete, and a deleted design is retired in place,
never removed, so every index stays put. The studio's JSON button shows a
design's Stats as its petals.json / mobs.json entry and its Drops as
mob_drops.json rows (`creationEditorText`, `creationDropsEditorText`); the
keys beyond the studio's own numbers are the design's `CreationStats::entry`,
laid over the derived entry by `creationEntry`. `sanitizeCreationEntry`
(`shared/game/creation_json.cpp`) decides what of it loads: keys the loader
reads, less admin, trade, forge, NPC, dungeon and biome-replacement ones;
every mob named must be a design; and shots, pets, summons and broods are
capped. A design names others by those ids, in any order: putting one
re-parses every live design whose entry names it (`relinkCreations`). Spawns
in the Custom realm stop at `kCustomRealmMobCeiling`, whatever asks, and a
retired design never spawns. A flower
there plays on a record of its own, kept in memory between visits
(`GameServer::customRuns_`) and gone with the process, and a death drops the
three rarest petals it holds.

The TypeScript version put the arena at (150000, 150000) and the maze at
(200000, 200000) inside one world space and guarded every clamp, section
lookup and grid individually. Here nothing in one realm can reach another by
construction:

* **Terrain** answers per realm. `Terrain::blocked`, `inWater`,
  `resolveCircle`, `segmentBlocked`, `hasLineOfSight` and `findOpenSpawn` all
  take a `Realm` (no default, on purpose): a world map is its authored
  collision shapes -- the polygons and rectangles each tile carries in Tiled,
  placed per cell from every layer marked `has_collision` and cancelled under
  a layer marked `negate_collision` (a bridge deck, resolved once at load so
  that every view agrees), with the one-value-per-cell tile grid kept beside
  them as the coarse view the flow field and the fast reject use (the minimap
  draws the shapes themselves, through `Terrain::collisionRingsAt`, because a
  coarse cell paints a tunnel shut) -- the maze is `activeMaze()`'s corridor
  lattice, and the arena is open floor inside a ring.
  `Terrain::clampInside` is the realm's closure — the map's rectangle, the
  maze square, or the ring's inside face — and replaces the old world clamp.
* **Broadphase** — `SpatialGrid` keeps one layer per realm; `insert` files an
  entity under its realm and `query` names the realm it asks about, so a
  candidate list never crosses. The movement system's separation grid and the
  petal attraction grid are the same class and follow the same rule. Every
  map layer is ONE cell until `sizeToRealms` fits it to its map, so each grid
  the tick builds must be sized: `GameServer::sizeBroadphases` does all three
  at start and when the hosted arena changes shape. An unsized grid still
  answers correctly, only quadratically (every query returns the whole biome).
* **Replication** streams a viewer only its own realm, squadmates included;
  positional events carry a realm and are filtered the same way.
* **Player lists** are `RealmPoint`s (position + realm): the mob LOD gate, the
  spawn census and the separation gate all pair a mob only with flowers in
  its own space.
* **Population** — `SpawnSystem` stocks the **spawn bands** the map's author
  drew on it, and nothing else. A band owns a population of its own, sized by
  its outline's area (`kTargetMobDensity`), and holds all of it all the time —
  as `LatentMob` records, a position, a type and a tier, which become entities
  only when somebody's viewport reaches them and go back to being records once
  nobody has been near for a while. What the world contains follows its area;
  what the tick simulates follows its players. Bosses and the target dummies
  are placed live and stay live. Ground no band covers grows nothing, ever, and
  a map with no band on it is empty and says so on its load line
  (`NO SPAWN BANDS`); `maps/README.md` has the format. The one mob that stands
  on unbanded ground is a child its parent put there rather than a band — a
  nest's escorts, which come up out of its middle, a centipede's body, laid
  straight back from its head — and the parent is inside a band.
  `ModeSpawner` (`server/systems/mode_spawning.*`) fills the arena (a crowd
  that scales with the duellists, garden roster plus spider) and the maze
  (`kTargetMobDensity` again, a stocked band's density across every corridor,
  depth-zone tiers, ultra bosses in the deepest rooms) whole, with live
  entities, while anyone is inside; the census keeps those mobs alive on the
  same condition and drains them afterwards. Those two realms are generated
  rather than authored — there is no object layer to draw a band on — so they
  are deliberately exempt from the rule above.
* **Joining** — the spawn picker's `"pvp"` and `"maze"` are realm choices, not
  biomes. `JoinAccepted` carries the realm and the maze day; `MazeInfo`
  restates the day when `change-maze` rotates it. The client builds the same
  walls from the day alone and draws the ground the realm calls for (tiles,
  maze walls, or the arena ring), the maze minimap, and the arena scoreboard.
* **The arena run** plays on a scratch `PlayerRecord` (`Session::arena`):
  starter ring, empty bag, no talents, flat 100 health, players hostile to
  each other (`Faction::friendlyFireEnabled`), XP earned doubling as
  `ArenaScore`. `GameServer::liveRecord` is what every inventory and loadout
  handler reads, so the account is never touched by a run; a quarter of the
  run's loot reaches the account when the body leaves, and a death hands the
  run to the killer.
* **The maze track** — a maze body plays the account's loadout one rarity down
  (orbiting slots still above mythic are benched), locked for the run, and its
  XP and talents are `PlayerRecord::mazeTotalXp` / `mazeSkills`, never the
  outside level.

## Database loading and saving

`Database::load` validates the JSON and replays the matching journal before
building the account tables. It reserves space from the table sizes and
moves inventory and kill data into each player record. Rows start clean.
Session expiry compacts the ordered keys in one pass and records each
removal for the journal. The first save uses the row text cached at startup.

The periodic save writes a temporary snapshot in roughly 256 KiB chunks.
It gets a 2 ms time budget per slice and can also run between ticks. After
servicing player traffic, the server starts another slice if more than 8 ms
remain before the next tick, with a 5 ms pause between slices. A busy server
still advances the save on its regular ticks. The server writes changes to
both journals until it has checked the snapshot length, synced the file
and renamed it. The regular snapshot interval remains 30 seconds.

## Sharding

The game runs as one process or as several. `--role alone`, the default, is
everything above: one process, every biome, its own database. Sharded, it is a
**gateway** and two or more **simulation servers** (`server/cluster/`):

| | `--role gateway` | `--role shard` |
|---|---|---|
| clients' sockets | those not in the world (signing in, title screen) | its own players', on its own port |
| database | the one that counts | rows on loan, and a whole copy on disk |
| simulates | nothing, or a share of its own (`--simulate`, and when linked) | the biomes it was given |
| run by | one process | any number, on any machine |

Each is a `GameServer`, running the same handlers and the same systems. What
differs is which realms it hosts (`HostedRealms`) and who is on the other end
of `net::Connection`.

**No server relays a client's traffic.** A client signs in at the gateway's
port. When its flower is put on a server, the gateway sends it a `Redirect`
(host, port, ticket): it dials that server's own port, says `Hello` with its
attaching flag set and then `Attach` with the ticket (`ClientMessage::Attach`,
`ServerMessage::Attached`), and from then on that socket is the session. The
gateway told the server to expect the ticket (`ToServer::Expect`), and what
the server says to the client in between is held and sent after `Attached`
(`kAttachPatienceMillis`, `kMaxTransitBytes`). Leaving the world, signing out
or a server losing the biome redirects it home the same way. A session is an
ADOPTED connection on both sides (`net::Listener::adopt`), under one
gateway-assigned connection id; its sink sends where the socket is: the
gateway's own client port (`Gateway::door`), a server's (`Shard::Door`), or
the link (`ToServer::Deliver`, `ToGateway::ClientFrame`) for the few frames the
other side has to say. A server forwards the gateway's requests -- chat, the
market, guilds, the shop, skins, accounts -- as `ToGateway::FromClient` and
holds what the client sends behind one that spends until the gateway says
`Handled`.

**Behind Cloudflare, every server needs a hostname of its own.** Players reach
the game through the proxy, and the servers' own ports (2096, 2097, ...) are
direct, untrusted connections that a player is never sent to from there. So
each shard is given its own proxied hostname that reaches its port -- a DNS
record with an origin rule for the port, or a tunnel. Hosts can be on unrelated
domains. The proxy must pass WebSocket upgrades for `/ws` on both hosts,
`/link` on the gateway and `/reach` on each shard. A proxy's address cannot
identify the machine behind it. Set the shard's public hostname with
`--public-host` or save it on the gateway in `cluster.domains` by server name.

    /admin shards domain                          every server's, and the gateway's
    /admin shards domain east east.example.com    `[:port]`, 443 when none:
                                                  a player is sent there over
                                                  TLS whatever port and scheme
                                                  it reached the gateway by
    /admin shards domain east none                forget it
    /admin shards domain gateway example.com      the gateway's own (`cluster.address`)

The gateway sends its sign-in address at Welcome and whenever an admin changes
it (`ToServer::Address`). An admin setting overrides `--public-host`. With
neither set, a shard linked over WSS to a domain uses that domain and port
for sign-in. Set the gateway's public hostname explicitly if its link uses a
private domain. A public hostname with no port uses 443 in both directions.

A browser keeps the connection policy of the page it opened, including
across handoffs. The gateway sends the public game addresses with
`ToServer::Reachable` when the cluster changes. The Node listeners add those
destinations to the page's `connect-src` policy. After adding or changing a
domain, reload open game pages so they receive the updated policy. If a proxy
adds its own policy, it must allow HTTPS and WSS to the same public hosts.

**A domain is looked at before anybody is sent there.** The gateway dials it
itself, as a player's page would -- a WebSocket at `/reach`, over TLS on 443
(port 0) and Cloudflare's other https ports, plain on any other -- and sends a
nonce the server at the other end must answer with the cluster key over its
own link's greeting (`Gateway::ReachCheck`, `gwServiceReach`; the server's
side is `shDoorFrame`). So it learns not just that something answers there
but that it is *that* server, and the admin who set the domain is told which.
It looks again every 5 minutes after an answer and every 30 s after none.

A server is given biomes only where players can reach it (`gwPlaceable`): its
domain, if it has one, must not be one found not to lead to it; without one,
only where nobody comes through a proxy (the gateway has no domain of its own
and has seen no proxied client). A biome on a server that stops being
reachable is handed over to one that is (`gwPlace`), and **those biomes run on
the gateway, in a simulation of its own**: the one `--simulate` (or
`/admin cluster connect`) starts, or, for a gateway started without one, one
`ServerHost` starts the moment it is needed (`wantsLocalSimulation`). When it
is the only server players can reach it is given every biome -- the one
exception to the rule below. A domain that then answers gets biomes back from
the balance, or from an assignment. A native gateway speaks no TLS: it cannot
look at a domain on an https port, and believes it.

* the gateway's own simulation: back to the gateway's port, whichever way the
  player came (below);
* through the proxy: the server's domain, or, if it has none or it does not
  reach it, nowhere -- the flower is not put there, the player is told, and the
  gateway logs it once;
* straight to the gateway's port (development, a LAN): the address the server's
  link came from (or the player's own host, for a server on the gateway's
  machine) and the server's own port.

**The gateway's own simulation has no port.** Its players are redirected to the
gateway's own (an empty host and port 0: the one the client dialled), the only
one the gateway's hostname reaches. The gateway knows the tickets it sent them
with (`Gateway::toSimulation`); a socket that attaches with one is released by
the gateway's listener after the poll it spoke in and taken by the
simulation's (`net::Listener::release` / `take`, `Gateway::handOvers`,
`GameServer::takeClient`), socket, buffers and all, in the same process. From
then on it is that simulation's socket exactly as a shard's own would be: the
gateway relays none of its traffic.

TLS ends at Cloudflare, so a server behind it needs no certificate of its own;
a page served over https anywhere else needs one on every server it is sent to
(`--cert`, `--key`).

**Biomes are the unit.** Realms are separate coordinate spaces that nothing
reaches across (Realms), so a biome is already a world that can be simulated
on its own. Each biome -- a map's, its prestige twin's, the maze, the arena, the hosted
arena -- is on exactly one server, and **no server is ever given all of them**
(`cluster::placeOrphans`): with only one server connected, one biome stays shut
-- unless that server is the gateway's own simulation and the others are
connected but unreachable (`ServerLoad::takesAll`, above).
Realms that are generated per run or copied per party -- Trial Grounds chambers,
the waves disc, dungeon copies -- belong to whichever server the flower was
on when it went in; every server has its own (`ubiquitousRealm`).

**Linking servers from the game.** Two servers that each run on their own are
made one game by their admins, with neither restarted by hand
(`cluster/linking.cpp`):

```
on A:  /admin cluster key <key>              (or "new", which makes one up)
on B:  /admin cluster key <the same key>
on B:  /admin cluster connect wss://play.example.com east
on A:  /admin shards domain east shard.example.net
```

**Servers link on the game's own port**, the one players dial: there is no
other port to open. **A link is always a WebSocket, at `/link`**, in either
build (`net::Dialer::serverLink`): the path is how the port tells a server
from a player (`GameServer::onConnect` for a server with a key, waiting to be
joined -- `Door`; `gwDoorOpened` for a gateway). The Node build's WebSocket is
`web_channel.cpp`'s; the native one is `net/websocket.h`, on a listener with
`webSockets` set, which looks at each socket's first bytes -- an HTTP upgrade,
or the plain framing a native client speaks -- before announcing it. Either
way the transport's own byte stream crosses inside it unchanged.

Both `--gateway` and `/admin cluster connect` accept a hostname, `host:port`,
or a URL with an optional `/link` path. A bare DNS domain uses WSS on 443.
A domain with an explicit port uses WSS on 443, 2053, 2083, 2087, 2096 or
8443 and WS on other ports. IPs and single-label names keep the direct game
port and WS. An explicit `wss://` or `https://` selects TLS on any port
(default 443), and `ws://` or `http://` selects plain WebSocket (default 80).
Node verifies the certificate and hostname. A failed WSS connection retries
over WSS. Native builds require a direct WS address or a local TLS proxy.
Membership files from before this change retain their direct WS transport.

B asks first (`Probe`), and nothing changes on either side until
the key has been proven both ways. Then A becomes the gateway **and** a simulation server, two
`GameServer`s in one process, and B becomes a simulation server: each writes its
part to `<db>.cluster`, mode 0600, and `ServerHost` (`cluster/host.h`) starts it
again in place as that says. So everyone reconnects once, and a process
restarted later comes back as what it was. `/admin cluster disconnect
<server|all>`, on the gateway, undoes it.

* Both must be the same build, and a linked server is told to update when the
  gateway is (`ToServer::Update`).
* There is one set of accounts: the gateway's. B's own database is not merged
  and not touched; it is B's again when B is disconnected.
* B's own port stays open, for the players whose flowers are on B. A client
  that dials it fresh is sent to the gateway to sign in (a `Redirect` with no
  ticket), and then back to B if that is where its flower goes.
* The commands need an admin ACCOUNT with the power to update the server, not a
  console granted for a life: whoever holds the key is sent every account. The
  key is kept out of the chat echo and the audit line.
* `--role` on the command line overrides all of it, and turns the commands off.

Or by hand, with the parts on the command line:

```sh
npm run start_cluster -- --shards 3      # a gateway and three servers, kept up
npm run start_cluster -- --shards 2 --shard-hosts s1.example.com,s2.example.com -- --public-host example.com

export FLIX_CLUSTER_SECRET=...           # the same on every one of them
node dist/server.js --role gateway --shards 3 --db dist/inventory.json --web-root dist
node dist/server.js --role shard --gateway 10.0.0.1:2096 --shard-name east --copy dist/copy.json
# then, as an admin in the game: /admin shards domain east east.example.com

# Two machines with unrelated public domains and the same FLIX_CLUSTER_SECRET
node dist/server.js --role gateway --simulate --public-host play.example.com --db dist/inventory.json --web-root dist
node dist/server.js --role shard --gateway wss://play.example.com --public-host shard.example.net --shard-name east --copy dist/copy.json --web-root dist
```

The link is authenticated both ways (`cluster::linkProof`, an HMAC challenge
over the whole greeting) and everything after that is sealed with
ChaCha20-Poly1305 under keys of that connection (`cluster::LinkCipher`). Its
secrecy is the key's: the game's port is open to everyone, and a guessable key
can be guessed offline by anyone who can reach it, so prefer `cluster key new`.
A server linked when servers had a link port of their own (3100, in its
`<db>.cluster`) dials the gateway at its own game port instead the next time
it starts (`ServerHost::boot`).

**The database is on every server** (`cluster/copy.cpp`). A server that keeps a
copy receives an initial snapshot in batches of roughly 256 KiB before
compression. A single large row can exceed the batch target. The gateway
rotates between joining replicas, using the same gaps between ticks as
background saves. It pauses a snapshot when its link has more than 2 MiB
queued. The gateway groups later writes by row every 125 ms and packs each
batch once for all replicas. Changes
to active players use a common base once all replicas have finished their
snapshots. Joining or reconnecting starts a new snapshot and resets those
bases. Each replica journals and saves an ordinary database at `<db>.replica`.
Tick scheduling, network and disk delays can add to that interval.
Reads and writes are the gateway's. Nothing promotes one by itself, because a
server that cannot hear the gateway cannot tell a dead one from a cut cable,
and two gateways are two histories. For a gateway that is not coming back, stop
a linked server and start it once with `--promote`: its copy becomes its
database, its own is moved to `database_independent.json`, and it is the
gateway. Any other server of the lost one is started once with `--unlink`, and
told to `cluster connect` to the new one. With nobody left to
link, `/admin cluster disconnect all` makes it a server of one, with that
database and every biome. Never start the old gateway again as a gateway.

**No database is written over.** Where a copy or a promotion would put one
database on top of another, the one that was there is first moved, journal and
all, to `database_independent.json` beside it (`cluster::setAside`;
`database_independent-2.json` and so on when that is taken, since it is a
database too). If it cannot be moved, nothing is written. A copy is saved only
over an earlier state of the same database, which `<copy>.of` is the record of.

**Which server has which biome** is the balance's to say (below) except where
an admin has:

```
/admin shards                               what is where, and how loaded
/admin shards assign <server> <biome...>    keep these on that server
/admin shards unassign <biome...|all>       leave them to the balance again
/admin shards move <biome> <server>         move one, now, and no more than that
/admin shards balance on|off                let nothing unassigned be moved
/admin shards domain [<server>|gateway <host[:port]>|none]
                                            the hostname proxied players reach it at
```

An assignment is kept in the database (table `cluster`), so it outlives a
restart and is in every copy. An assigned biome goes to its server whenever
that is up, is never rebalanced away, and is somebody else's only while it is
down. Assigning every biome to one server is refused.

**One ordered link per server** (`cluster/link.h`) carries everything between
it and the gateway, and the design rests on the order. A server puts the rows a
tick changed on the link ahead of anything that follows from them
(`GameServer::shSendRows`), so whatever the gateway does next it does on the
new rows.

`cluster/replication_codec.cpp` sends only the changed span of a leased
player row. The grant supplies the first base, and each subsequent base
is the exact previous row from that shard, before merging any concurrent
gateway edits. Unchanged rows still carry new patch acknowledgements.
The database and lease journal keep their original formats. Large row
spans, grants, tables and replica batches use fast zlib compression before
sealing when the block is at least 2 KiB and saves at least 1/16 of its
size. Decoding happens after authentication and caps each block at the
link frame limit. Gameplay packets stay on the direct client connection.

**Rows are journalled where they are shown.** The bytes a player sees leave
from the server it is on, not the gateway, so the gateway cannot promise to
hold a row before the byte that shows it leaves. The server's lease journal
(`cluster/lease_journal.h`; `<db>.leases`, or `--lease-journal`) does: every row
it lends, changes or hands back is appended there before any byte leaves for a
client (`Listener::beforeWrite`), and kept until the gateway says it has the
row in its own journal (`ToServer::RowsTaken`, a sequence number the gateway
keeps in table `leaseJournals`). A server that crashed, or lost the gateway,
sends what was never taken when it is linked again (`ToGateway::Recovered`), as
a difference from the row the gateway last took, which lands on whatever the
gateway holds now. An edit of the gateway's that reached the row on loan
(`RowPatch`: a sale, loot banked at a crossing) is journalled too, and laid on
that base first, so the difference is only what the server did and the gateway
never pays its own edit twice. A server whose disk is lost with it loses what its players
saw since the last row the gateway took: well under a second.

**Rows are lent.** While a flower is in the world its `PlayerRecord` is the
server's, under a lease the gateway granted (`Gateway::Lease`), and a row comes
home with the flower's last word on it (`LeaseReturned`) before it is lent
again: two servers never hold one row. The gateway refuses a row from anybody
without its lease. It still has things of its own to change in a lent row -- a
market sale, a star code, an admin's `give` -- and does, with the handlers it
always had; the DIFFERENCE is what crosses (`cluster/row_merge.h`): XP, stars
and stacks as amounts, the rest as values. Amounts commute, so a sale and a
pickup that cross on the wire both land. Edits the server has not acknowledged
are put back on top of any row that arrives without them (`gwTakeRow`).

**A request that spends is fenced.** A craft is the server's and a purchase the
gateway's, over one bag. A purchase sent to the server the flower is on reaches
the gateway behind every row the server changed before it, and the server holds
what the client sends after it until the gateway says `Handled`; one that
reaches the gateway any other way waits until the server has carried out
everything before it (`Fence`, `FenceAck`) and the rows are level.
`whereHandled` (`cluster/link.h`) says which request is whose; steering and
pings never wait.

**Moving between biomes** (`crossToServer`) is a lease home and a lease out with
a `FlowerState` between: position, health, shield, mana, the ring with its
reloads, the way back out of a hosted game, a Disguise already rolled and a
corruption with what is left of its harmless opening. The client is redirected to the
other server's port, and there sent the same `RealmChange` any pad sends. Pets hatch again; a split ends. A pad
into a biome no server has says so and does nothing. **Eternal and higher drops**
reserved for a player who walked or respawned elsewhere or returned to the title
screen go to the gateway for their bag (`ToGateway::CreditLoot`).
`shBankAbsentLoot` checks immediately at a crossing and once a second for absent
players. The same cutoff applies to kills that land after the player left
(`LootSystem::creditsGoneBody`). Super and lower drops stay on the ground for
normal pickup. The ring's drops (the arena, the hosted arena) belong to the run
and stay where they lie.

**Balance** (`cluster/placement.h`, plain arithmetic, tested as such). Every
server reports its tick time and what is in each realm once a second; a biome's
cost is its share of its server's tick. New and orphaned biomes go heaviest
first to the quietest server. Every fifteen seconds one move may be made: an
empty biome whenever that closes a real gap, one with people in it only off a
server past two thirds of its tick, and never one with an eternal or an apex
standing. A handed-over biome takes its players, the drops on its ground and
its boss clocks along (and the Infinite its discovered areas, joined on the
gateway rather than overwritten), and is stocked with mobs afresh. `/admin shards` shows
the deal; `/admin shards move <biome> <server>` makes one by hand.

**When something dies.** A server: its biomes are dealt to the others, and its
players, whose sockets went with it, reconnect to the gateway and sign in
again. The gateway: every server drops what it was
holding and redials. A server that is told to stop hands everything back first;
a gateway calls every lease in first. `/admin update` restarts the servers with
the gateway, and a server of another build is refused at the link and exits to
be restarted.

**What is whose.** Accounts, guilds, the market, shop, skins, polls, global
chat, whispers, the leaderboard and the database editor are the gateway's.
Squad members share a biome. Each member must be within the leader's level
range. The maximum difference starts at 5, grows by 5 at each multiple of 50
and stops at 35 at level 300. Teammates can occupy opposite ends of that range.
The gateway sends each player's level to shards that have no local body for
them. The biome's server checks membership before pooling rewards each tick.
A squad whose only body walks to another server goes along (`SquadMoved`). An
admin command runs where what it acts on is (`gwServerForCommand`): `give` at
the gateway, `teleport bob` on bob's server, `killall` on all of them. Bots are
kept by each server in proportion to the bot biomes it has (`botShareOf`). Net
ids carry the server's slot in their top six bits, so none is ever used twice.

Rules for new code:

* A handler that changes an account's row from the gateway goes through
  `Database::progress`, as anywhere; `gwPassEdits` finds it. If it SPENDS, its
  message goes in `whereHandled` as fenced.
* Something said to everyone goes through `broadcastChat`, `addNotification`,
  `announceByPlace` or `broadcastToAuthenticated`, which know who hears what;
  never a bare walk of the sessions.
* Anything that populates a realm asks `HostedRealms` first.
* Any change to what crosses the link bumps `cluster::kLinkVersion`.
* Never send a client's bytes over the link to be passed on: what is the
  client's goes from wherever its socket is (`gwDeliver`, `shDeliver`).
* A player on another server is `session.elsewhere`, not `session.entity`:
  on the gateway nobody is ever `playing()`.

## NPCs

`shared/game/npc.h`, `server/systems/npcs.*`. An NPC is its own entity type —
`NpcTag` on the server, `net::EntityKind::Npc` on the wire — built out of a
MOB's config: a mobs.json entry with an `npc` block saying which side it
stands on and what service it offers. That one entry is two creatures:

* **the NPC**, placed by a map's `npcs` layer or by `spawn_npc` on the admin
  console. No Motion and no AI, and not a MobTag entity, so nothing that hunts,
  farms, homes on, drifts or recycles mobs can see it. One whose mob flies
  like a bee cruises about its home on the bee's own step (`stepBeeCruise`,
  which the bee AI runs too), leashed by `NpcSystem`. Flowers are pushed out
  of every NPC's body in the player movement pass
  (`MovementSystem::pushOutOfNpcs`), and loose petals in theirs
  (`collideLooseBodies`); nothing else collides with one. It wears its mob's
  Health, Armor and Afflictions at its tier, and its pool NEVER MOVES —
  applyDamage lands a hit on it (flash, number, DPS) and takes nothing off. On
  the players' team it refuses every hit outright (`CombatSystem::canHit`); on
  another — the target dummy, on the hostiles' — it takes every hit its side
  allows, and carries its mob's `ContactDamage`, so its body bumps and bites a
  flower and a petal striking it pays its recoil, as on the mob. Flower-vs-NPC
  body contact is measured with `kNpcTouchSlack`, because the flower is always
  flush, never overlapping. The dummy's DPS readout counts only damage events
  the replicator marks `net::DamageByViewer` (the viewer's own hits, either
  split half included). `NpcSystem` keeps every map site stocked and sets each
  NPC's facing -- a cruiser's is the step it just took, a stander's the
  nearest flower -- which is all its eye needs. The client draws the mob's
  plate over it, the bar full and in the spawn-shield yellow a flower's turns;
* **the mob**, from an admin's `spawn` — an ordinary enemy with that entry's
  stats and AI.

The Bounty Keeper near Garden spawn trades five Kill Coins for one random
petal. The server rolls the displayed rarity odds first. Within that tier,
each eligible petal starts with a weight of 0.01. Each mob that names it
adds its drop probability scaled by the mob's spawn or replacement weight
and the minimum mob tier for that drop. The server builds these lists once
at startup in `buildKillCoinPool`.

The `kill_coins` service comes from `data/mobs.json` and its position from
the `npcs` layer in `maps/garden.tmj`. The server checks distance and
charges the account in `GameServer::handleRollKillCoins` in `server/shop.cpp`.

What each service does, what it costs and how often, and how a map places an
NPC, is the author's view in [maps/README.md](../../maps/README.md) (`npcs`);
the numbers are constants in `shared/game/npc.h`, the oracle's price
`oracleCraftCost` in `rarity.h`. The engine side is the same for the oracle,
the trader, the titan and the assemblers:

* **Reach is checked by the server.** Standing within `kNpcServiceReach` of
  one turns the craft key's panel into that service's (`OraclePanel`,
  `TradePanel`, `TitanPanel`, `AssemblerPanel`). The request
  (`ClientMessage::OracleCraft`, `Trade`, `TitanForge`, `Assemble`) names no
  NPC: the server finds the nearest one itself and refuses unless the body
  stands at one, so a client cannot claim an NPC it is nowhere near. An
  Assemble names only the assembler's TIER, which picks between two standing
  close, and the recipe that assembler offers: each assembler rolls one of
  its mob's `npc.recipes` when it is put down (`Npc::recipe`, sent in its
  spawn record), and the server refuses any other.
* **Waits live in memory.** The oracle's and the trader's per-account waits
  (`GameServer::oracleReadyAt_`, `traderReadyAt_`, keyed by userId, on the tick
  clock) are never written to the database: a relog keeps them, a restart
  clears them. The profile carries what is left of each as a duration, so the
  client's countdown never depends on its own clock agreeing with the server's.
* **They are painted** (Rendering), not documents, because each one looks at
  something: its facing arrives as an attribute and moves its eyes. The
  oracle (`$oracle`) waves its tendrils and turns its eye. The trader
  (`$trader`) is a player's own face -- its eyes drawn by the one
  `paintFlowerEyes` every flower uses, at a flower's eye travel -- in a ring of
  basic petals outlined only on the outside. The titan (`$titan`) is a grey
  cog round a flower's face set to a scowl, its glints moved as a flower's
  pupils are.

The assemblers (`$assembler`, florr's machine on a tread: gears turning on the
mob clock, dial needles twitching) are placed by an AREA rather than a point:
`computer.tmj`'s one `npc` rectangle says `rarity: all`, which
`NpcSystem::loadSites` turns into a roaming site per ladder tier, and
`placeMissing` picks each a fresh spot inside it whenever it puts one down --
so there is one assembler of each tier at a time. Their block says `still`
(`Npc::still`): `NpcSystem::run` neither cruises nor turns them, so each faces
east where it was put down and never moves. They are a hornet's size at
every tier (mobs.json `size`, on the mob ladder). An
assembly is all or nothing: every input is counted at the assembler's tier
before any is taken.

The titan has more engine to it than the other two:

* **A universal forged there is exclusive.** `GameServer::takeUniversals`
  takes every universal of that petal from every OTHER account, bag and
  loadout, online or not, refunding each holder and telling a live one at
  once; a forge of a petal the forger already holds at universal is refused.
  An admin account is outside the rule both ways: its forge takes nothing from
  anyone, and nobody's forge takes its universals.
  Picking a petal on the card asks `ClientMessage::TitanHolder` who holds it,
  and the card quotes the titan remembering forging it for them; the server
  answers only a flower standing at the titan, at most every
  `kTitanHolderQueryMillis` per session, from a short memo a forge updates.
* **It is the one NPC that FIGHTS.** Its mobs.json `npc.petals` is a loadout,
  worn at `npc.petalRarity`, and `PetalSystem` runs that ring through the very
  passes a flower's goes through (`ringNpcs_` beside `players_`) — everything
  player-only in them is read as optional, and `recomputeModifiers` stops short
  of the flower's level-sized body for it. Its petals carry its players'
  Faction, so they hit mobs, never flowers, and credit nobody: a mob only the
  titan hit pays no XP and drops nothing. Its body bites mobs too, and it
  cruises about its point on the oracle's leashed flight (`bee_ai`). It stands
  at universal on its plate (an NPC alone may; its stats read apex).

The craft key's cards -- `CraftingPanel`, `OraclePanel`, `TradePanel`,
`TitanPanel`, `AssemblerPanel` -- are one SLOT CARD (`menus.h`, `ui/menu_slot_card.cpp`), laid
out against the trade reference shot: the frame and its anchoring, the slot
and the action button either side of the centre line, the line of text, the
tier grid (`SlotGrid`, through eternal, or through apex for the trader) and the
oracle's and trader's landing (`SlotFlourish`). Each panel keeps its own
staging, animation and input, and says per cell what its grid shows; the forge
turns its ring of five about the slot's centre where the other two hold one.
The titan's card is the same card cut down to one row of `SlotTierGrid` (every
apex stack, greyed below the forge cost), with florr's own forge ring --
full-size slots on a pentagon -- and three lines of text. The assembler's is
florr's 356-tall card with no grid, read out of florr's client: the recipe's
inputs on seats about the slot's centre (one on it, two 45 either side, three
to five on a ring 90 out from the top), each counting what the bag holds; an
Assemble button; under it a count field between a take-one-off and an
add-one triangle, the count held to what the bag can make while the field is
not being typed in; and florr's one line of instructions.

## Networking

`shared/net/`. `[u32 length][u8 type][payload]`, little-endian, no type tags
inside a payload. Over TCP natively and over WebSocket or WebTransport in an
emscripten build -- see Transports below; the framing is the same either way.
`protocol.h` is the single source of truth for message ids and field order;
both sides read it.

* `Listener` (server) and `Dialer` (client) both drive a `poll()` loop and hand
  whole frames to a `TransportHandler`.
* A malformed length prefix — anything over `kMaxFrameBytes` — drops the
  connection before anything is allocated; a truncated frame yields a zeroed
  message the handler discards. Neither can corrupt state.
* **The handshake.** A client's first message is `Hello`: its
  `kProtocolVersion` and the hash of the content it was built with. The server
  answers `Welcome`, accepting, or refusing with a reason and closing — before
  either side can misread a byte of the other's. **Bump `kProtocolVersion`
  whenever any message layout in `protocol.h` changes**, and ship the client
  and the server together. This file deliberately pins no version number;
  `protocol.h` holds it.
* **Once per socket.** The client sends `Hello` from `NetClient::onConnect`,
  which the transport calls once per dial, and the server closes a connection
  that sends a second one. A repeat used to put the session back to its
  signed-out stage with its flower, its account and any temporary grant still
  attached, and everything that looks after a body asks whether the session is
  playing — so the flower stood in the world for nobody, unsaved, and every
  (Hello, Resume, Join) a script sent left another. The close goes through the
  ordinary disconnect, which saves the flower and takes it out. As a second
  line, every path that takes a body out (the disconnect, a sign-out, a re-auth
  from inside the world) keys on the session holding a body rather than on its
  stage, and a join never puts a new body down over one still held.
* **Signing in.** After `Welcome` a client presents its stored session token
  (`ResumeSession`) or, on a first visit with nothing stored, asks for a guest
  (`RegisterGuest`): the server makes and names the account (`User` and eight
  digits, `Database::createGuest`) with a random password nobody is told, so
  the token in the `AuthResult` is its only credential. Two server-held flags
  on the account row say what it may still do, and ride the `Profile`
  (`AccountFlags`): `guest` — it may pick its name, once (`SetUsername`,
  `Database::renameUser`, which moves the session records and the guild
  roster with it); and `passwordChosen: false` — `ChangePassword` takes no
  current password, and the token's 30-day term restarts on every resume.
  A third flag is the owner's own choice: `profileHidden`, the Account
  card's privacy switch (`SetProfileHidden`), keeps the account's
  `/profile` card from everyone but its owner and an admin.
  Guest creation shares Register's limits (`server/account_limits.h`), which
  size each address by its STANDING — how many accounts it made that went on
  to be played — so a school or a carrier NAT full of real players scales up
  while a source of accounts nobody plays stays at the base rate; a source
  refused faster than people ask is boxed for ten minutes. Guests are hashed
  at bcrypt's minimum cost, since nobody guesses a random 256-bit password and
  a first visit should not be a quarter-second of CPU anyone can ask for. The
  login form is only what a refused guest, a dead token or a Log Out falls
  back to; the Account card (`client/ui/menu_account.cpp`) is where a signed-in
  player names the account, sets its password and signs in to another.
* **The content hash** (`ContentRegistry::contentHash`, folded in
  `ContentRegistry::load`, `shared/game/config.cpp`) is FNV-1a over the raw
  bytes of, in this order, `mobs.json`, `petals.json`, `mob_drops.json`,
  `maps.json`, and every map the manifest names, in manifest order, each
  followed by the tilesets it names. The bytes of the staged, minified copies,
  so re-indenting a source file changes nothing but any other edit is a
  mismatch, including one that leaves a number's value alone and only changes
  how it is spelled; the drop table because both sides read it — the server's loot
  rolls it, the client's gallery quotes its chances; the tilesets because
  every collision shape lives in them.
* **A refused client does not redial** — the server would refuse the same
  build every time. The browser client reloads the page once instead
  (`client/web/reload.h`): the bytes that would agree are on the server that
  refused it, and only a page load fetches them. The guard is a
  `sessionStorage` key, cleared by the next handshake that succeeds, so a
  second refusal in one page session — a half-finished deploy, a proxy serving
  yesterday's wasm — shows the refusal rather than reloading forever. A native
  client has nothing to reload and shows the refusal.
* Snapshots are per-client and viewport-scoped: what is near the viewer's view
  in every snapshot, and a far band past it in one snapshot of every few
  (`Replicator::farSnapshotStride`). An entity entering view is sent once as a
  spawn record (net id, kind, type, rarity, flags, and its current position,
  facing, size, health and state); afterwards only the fields in its
  `UpdateFields` mask, and only when they differ from what that client was
  last told.
* `NetId` is a never-reused u32, distinct from `Entity`, so a client that missed
  a removal cannot apply an update to the wrong thing.

## Client motion

The client predicts nothing (`client/interpolation.h`). It runs no movement
simulation of its own — not even for the viewer's flower — so there is nothing
to reconcile and nothing to snap back. It used to predict and reconcile, and
two things made that jitter badly: the prediction integrated velocity with no
terrain at all, so walking into a wall predicted straight through it and was
yanked back on every snapshot; and the camera is pinned to the flower, so a
correction of any size jolts the whole world. The cost is input latency of
about half a round trip plus the ease's time constant, and it is the trade the
TypeScript client — and gardn before it — made on purpose.

What it does instead, per kind (`WorldView::interpolate`,
`client/world_view.cpp`):

* **Flowers** — every flower, the viewer's included, eases toward its latest
  authoritative position with one time constant, the settings panel's
  Interpolation slider. A gap wider than `kTeleportSnapDistance` is a portal, a
  respawn or a maze rotation, and is cut rather than glided across. Facing
  comes straight off the wire, because it drives the eyes and an eased one makes
  the pupils swim.
* **Mobs and NPCs** — played back from a short sample history, behind the
  render clock by an adaptive delay: the longest gap the snapshot cadence
  produces (one tick and two, alternately) plus the worst lateness the
  connection has shown lately, bounded by `kMobRenderDelayMillis` and
  `kMaxMobRenderDelayMillis`, and slewed rather than set, because changing the
  delay is changing playback speed. Every snapshot adds a sample to every
  buffered mob, the ones it did not mention included: the server leaves out
  what has not moved, and absent means "where you last had it". Past the
  newest sample a mob is extrapolated at most one sample, then held. Facing is
  eased, because passive AI turns up to 180 degrees in one server step.
* **Petals** — a ring petal is eased in its owner's frame (or its owner's moon)
  and put back on the owner's DRAWN position, so a ring never trails the flower
  it hangs off. A loose petal, like a drop, a projectile or an effect, eases its
  absolute position.

Every ease goes through `client/ease.h`: `1 - e^(-step / tau)` of the remaining
gap per frame — a fixed time constant rather than a fixed fraction — stepped by
the display's smoothed frame period rather than the frame's measured delta,
whose noise reads as a shimmer on anything moving. A bare
`value += (target - value) * k` tracks twice as fast at 120 Hz as at 60; do not
write one. Snapshot arrivals and mob playback are measured on one clock,
`renderClockMillis()`: two clocks were once a constant offset that pushed
playback permanently outside the sample window.

## Touch

A phone gets the same client, with three things added to it.

**The mirrored pointer.** `Window` turns the first contact down into the left
mouse button — position, press and release. Every panel, button and drag in
the client is written against `mousePressed`/`mouseDown`, and none of them
learns the difference. A finger that stays down keeps the pointer; a second
one is ignored rather than teleporting it.

**The claimed contacts.** An on-screen stick cannot be one mouse: it has to
track a finger while another holds a button. `Window::setTouchClaimHandler` is
asked the instant a contact lands, and a claimed one is kept out of the mirror
entirely — otherwise dragging the stick would drag the pointer across the HUD
underneath. `client/ui/mobile_controls.*` is what claims them: a virtual stick
that moves and aims, and Attack, Retract and the yellow row swap standing in
for their keys. It is a port of the TypeScript client's `src/graphics/mobile-controls.ts` (in history
at `d47055a7`), with every size multiplied by the design units a CSS pixel is
worth on a phone (see the file's header) and shrunk further on a viewport too
narrow to lay them out side by side.

They come up on a coarse pointer, or once the window has seen a touch, without
being asked, and the Settings panel's **Request Mobile** row is what overrules
that in either direction (`ClientSettings::touchControlsWanted`). `--mobile`
(`?mobile` on the web page) forces them, which is how a scripted screenshot run
shows them on a desktop.

**The keyboard.** A canvas takes no keyboard focus, so a phone browser opens
no keyboard for one however many text fields are painted on it. The web build
keeps an invisible `<input>` that IS focusable, and focusing it summons the
keyboard; the keystrokes bubble to the window, where the client's own key
handler already listens.

Two rules make that focus actually work on a phone, and both are easy to get
wrong because a desktop browser's touch emulation forgives either:

* It happens on **`click`**, not on `touchstart`. A browser only raises its
  keyboard for a focus made from a real gesture, and `click` is the event
  every one of them honours. (The TypeScript client focused its own hidden
  input from a click handler too, which is the evidence this follows.)
* The tap that asks for a keyboard is the one gesture the window does **not**
  `preventDefault`. A consumed touch produces no click at all, and a browser
  will not raise its keyboard off a touch it was told to ignore. The mouse
  events the page then synthesises from that gesture are dropped instead
  (`Impl::ghostUntilMillis`) because the mirror already delivered them —
  without that, a field tap lands twice, which the field's own click-streak
  logic reads as a double-click.

Deciding this inside the gesture is a frame earlier than any client code runs,
so every field records its box as it is painted or hit-tested
(`ui::TextFieldRegions`), the window is handed the set at the end of the
frame, and the touch and click handlers answer from it.

## Rendering

`third_party/cpp_canvas`, a Canvas2D-shaped API (`save`/`restore`,
`translate`/`rotate`/`scale`, paths, `fill`/`stroke`, `fillText`,
`drawCanvas`). It is a git submodule of
[sussybite8888/cpp_canvas](https://github.com/sussybite8888/cpp_canvas), built
through its own `CMakeLists.txt`; a change to it is made in that repository and
reaches the game as a bump of the submodule commit. A frame is one draw list
issued against it, and the two builds consume that list differently:

* **Natively** it is a software rasterizer — calls are recorded, culled where
  later opaque drawing covers them, and a large fill is split across scanline
  bands on a small thread pool — presented through an SDL2 window. The
  native client is CPU-bound by it, which is why even the dev flavour is
  optimised.
* **On the web** nothing is rasterised in wasm and no framebuffer is
  allocated there. Each call is written into a buffer in wasm memory and the
  frame's worth is handed to the page's `CanvasRenderingContext2D` at once —
  at the end of the frame, or earlier when something has to observe the calls
  (a switch to another render target, a readback, a blit). Each call used to be
  its own crossing into JavaScript, and a profile put about a third of the
  main thread in those crossings. Style strings are interned and sent once.
  The web link carries no SDL or WebGL layer at all.
* **On the web with `-DFLIX_RENDERER=skia`** the same calls go to Skia
  instead (`third_party/cpp_canvas/canvas_skia.cpp`), linked from a prebuilt
  static Skia for wasm and drawing into one WebGL context on the page's
  canvas: every `Canvas` is a GPU surface, and the window's is copied to the
  drawing buffer at the end of the frame. The client code is unchanged; the
  run-level text atlas stands down, since Skia keeps glyphs in its own. It is
  an opt-in build (`npm run build:skia`), not what `npm run build` ships. See
  the library's README for what it does differently.

A GPU process dying under the page empties every canvas, and a phone's OS does
that to a backgrounded browser as a matter of course. So anything kept on a
`Canvas` between frames -- the terrain chunks, the art cache, the text atlas, the
minimap -- has to be given up in `App::dropCanvasCaches()`, along with anything
measured by reading one back. Forgetting one is not a crash: it is that picture
blank until the page is reloaded. The console line each recovery prints counts
the surfaces that outlived the drop, and it should say 0. The Skia build reloads
the page instead.

A mobs.json or petals.json entry's `image` is one of two things:

* **An inline SVG document**, compiled once by `SvgDocument::fromString()` into
  canvas calls and fitted into whatever box a call site asks for
  (`client/render/sprites.*`). Nearly every petal is one, and a few mobs.
  `$sponge:<body>,<detail>` is a palette marker that expands into one built-in
  document (flooooio's sponge mob). It may name several palettes, `;` between
  them; a mob in the world then wears palette `netId % count` -- the sponge
  is one of three colours -- and the gallery wears the first.
* **A `$marker` naming a painter** in `paintMobArt`
  (`client/render/mob_art.h`) — most mobs now, and the moon petal. A painter
  generates its geometry every frame from the radius and a clock, which a
  fitted document cannot: a bigger rock has more facets rather than bigger
  ones, legs step with the ground covered, the oracle's eye looks at
  something, a leech is one tube through its segments. Painters are pure
  functions of their attributes, so the world, the gallery and a contact sheet
  all draw the same picture.

Draw order per frame in game (`App::frame`, `client/app_frame.cpp`): the world,
the HUD (minimap and touch controls included), the chat, the menu layer
(the icon strip, the death card, the loadout bar, and the open panel over all
three), the disconnect banner and the stats corner when they are up, the
tutorial card, the text-selection highlight, and the scene wipe last of all.
There is no drawn cursor: the window sets the system cursor's shape each
frame.

Within the world (`WorldRenderer::draw`, `client/render/world_renderer.cpp`):
the ground — the map's tile layers and map elements, the maze's walls, or the
arena ring — then entities **by kind, not by position**, in the order `kOrder`
declares: `Effect` (ground effects) → `Npc` → `Mob` → `Player` → `Petal` →
`Drop` → `Projectile`; then the transient effects, lightning under the damage
numbers; then chat bubbles, over everything. Petals go over players on
purpose: petals below players was the visible error, a petal passing in front
of a flower going behind its face. Three exceptions: a loose petal lies in the
NPC layer, a mob's own ring of petals goes down in the mob layer under the
bodies, and holes and wave-sending nests go first among the mobs, so what comes
out of them stands on them.

## Building

[README.md](../../README.md) has the commands and the prerequisites;
`cpp/CMakeLists.txt` and `scripts/build-web.js` explain their own choices in
their comments. One tree builds both ways. Natively it yields
`flowrix_server`, `flowrix_client`, `flix_tests` and the tools; under
`emcmake` it yields the web build below. The tools and the tests are native
only.

`-DFLIX_BUILD` picks the flavour, and is the only build knob: `CMAKE_BUILD_TYPE`
follows from it rather than being set alongside it, so there is one way to say
which build this is.

* **`dev`** (cmake's default) — `-O2 -g`, `assert()` live, frame pointers kept.
  Still optimised, because the native client rasterises every pixel on the CPU
  and an `-O0` build does not reach a frame rate anything can be judged by. It
  also defines `FLIX_DEV_BUILD`, which leaves the account abuse limits
  unenforced (`server/account_limits.h`) — a compile definition rather than a
  runtime flag, so that a release build cannot be talked into it.
* **`release`** — what ships: `-O3`, `NDEBUG`, no debug info. The npm scripts
  pin it (`build:dev` aside) rather than reading the environment, because they
  are the commands that produce what ships.

Two things the configure needs that are easy to miss: natively it requires
pkg-config, SDL2, threads and zlib 1.2.9 or newer, and the first
configure of a build directory downloads Ubuntu Bold — from Google Fonts'
repository, at a pinned revision, checked against its SHA-256 — into the
staged content directory, so it needs the network once. The Emscripten
server uses the toolchain's zlib port, cached on the first build.

## The web build

`emcmake cmake` builds the same tree for a JavaScript runtime: the client as a
page, the server as a Node program, and the offline page that is both (below).
`scripts/build-web.js` is what `npm run build` runs: it configures
`cpp/build-web`, builds the two deployment targets and stages them in `dist/`.
Its header and the comments in `cpp/CMakeLists.txt` are the reference for the
exact outputs and link flags; what they add up to:

* **The names are the TypeScript build's.** The page's script is `bundle.js`
  and the server is `server.js`, so nginx, pm2 and the update zipball did not
  have to learn new ones when the C++ build replaced it; the link names the
  page `bundle.html` and staging renames it `index.html`. Only the web build is
  renamed, by `OUTPUT_NAME` at the link: the native binaries are
  `flowrix_client` and `flowrix_server`.
* **The two files the page downloads ship deflated as well**, as
  `bundle.js.bin` and `bundle.wasm.bin`. `compress()` in `build-web.js` writes
  them; the loader in `client/web/shell.html` prefers them, inflates them with
  the browser's own `DecompressionStream` and hands the wasm to
  `compileStreaming`, so the module compiles while it is still arriving. A
  first visit downloads about a fifth of the bytes. The uncompressed files
  still ship and are what the loader falls back to: a build served straight
  out of `cpp/build-web` has no `.bin` beside it, because compressing is a
  staging step and not part of the link, and older browsers lack
  `DecompressionStream`. The TypeScript client's build deflated its bundle the
  same way (`scripts/compressbundle.js`, in history); this extends it to the
  wasm, which is where the bytes are now.
* **A flavour switch is a rebuild.** `build-web.js` deletes `cpp/build-web`
  when the flavour changes: the Makefile generator does not make an object
  depend on the flags it was compiled with, so reconfiguring in place would
  relink the previous flavour's objects with the new flavour's name on them.
  The release client's link is pinned at `-O3`; a dev link keeps the
  configuration's own `-O2 -g`, because wasm-opt at `-O3` is most of the wait
  on a relink, and turns emscripten's assertions and stack-overflow check on.

Both are the same programs as the native ones — the same tick and the same
systems issuing the same Canvas-shaped draw list. The builds otherwise differ
in three places.

* **Who owns the loop.** Natively `App::run()` and `GameServer::run()` do. In a
  page the event loop belongs to the browser, and under Node it belongs to
  Node; either way, blocking it is exactly what would stop every message from
  ever being delivered. So both `main.cpp`s hand `step()` to
  `emscripten_set_main_loop_arg` and return.

* **What carries the bytes.** See Transports. The framing does not change:
  `[u32 length][u8 type][payload]` is what finds message boundaries, and it
  does so identically whether the bytes arrived as discrete WebSocket messages
  or as a QUIC stream that split and coalesced them however it liked.

* **Where the content lives.** `--embed-file <build>/data@data`, not
  `--preload-file`: the whole staged content directory is inside each wasm.
  The client reads all of it synchronously during `start()`, so there is
  nothing to gain from a fetch it would have to wait for; a single artifact
  cannot half-deploy the way a `.wasm` and a stale `.data` beside it can; and
  the server has no page to run a preload from at all. The staged files are
  link dependencies, so a data-only edit relinks both wasms. The server's one
  real directory is its database's, mounted from the host
  (`mountDatabaseDirectory`, `server/main.cpp`), with a relative `--db`
  resolved against Node's working directory.

`client/web/shell.html` is the page. It does no rendering and picks no
transport: it fetches the glue and the wasm (compressed, as above), hands the
wasm the canvas element and the argv `main()` would have had natively, and
links Ubuntu Bold from Google Fonts for the canvas to draw its text in. The
wasm carries none of the face, only its metrics, compiled in: `font_table`
(below) writes every advance and the em box out of the pinned TTF at build
time, and `client/ui/face_metrics.cpp` measures each run from that table, to
the same bit as the full face would, before the webfont has arrived as well as
after. The browser's `measureText` is asked only for a run with a character
Ubuntu lacks, which the page draws in a fallback face (remembered per string
and size, `client/ui/text.cpp`), and for the ink box of a run the text atlas
bakes, which has the browser's kerning in it. It
defaults to its own origin, so an untouched URL already points at the server
that served it; `?host=`/`?port=` are only for a client build hosted somewhere
else.

## dist/ and shipping

`dist/` is committed because it is what deploys: `/admin update` installs the
`dist/` out of the `web` branch's GitHub zipball, so the branch IS the build,
and a fresh clone runs the committed one with `npm run start_nobuild` and no
toolchain. It holds exactly what `scripts/build-web.js` stages for `all` —
`index.html`, `bundle.js`, `bundle.js.bin`, `bundle.wasm`, `bundle.wasm.bin`,
`server.js`, `server.wasm`, the favicon, the PWA manifest and icons, and
`push-worker.js`. The live database beside them (`dist/inventory.json`, and its
`.tmp` while a save lands), Web Push state and the offline pages are gitignored, which is also
why the archive can never carry a database. README.md's "Shipping a change" is
the checklist; the reasons behind it:

* **A build embeds its tree.** Both wasms carry the staged content, and the
  handshake compares a hash of its bytes. A `dist/` built from a tree with
  an uncommitted data or map edit holds a client that handshakes with nothing
  but a server built from that same tree, and one built with uncommitted code
  ships code the commit does not have. Build what you commit from a clean
  checkout of it — a `git worktree` of HEAD will do.
* **A `.bin` travels with its file.** The page prefers the `.bin`, so a
  `bundle.wasm` shipped without its `.bin` is served as yesterday's client,
  whose only symptom is a refused handshake.
* **No npm runtime dependency.** The update never runs `npm install` and leaves
  each box's `node_modules` alone (it holds native builds for that host), so a
  package the server reached for would be missing on every deployed box, and
  the server would not start. That is why the WebSocket server is written out
  in `web_channel.cpp`; the only packages are the optional WebTransport pair,
  which a box installs for itself.

`/admin update [now|<N>(s|m|h)|status|cancel]` (`server/auto_update.*`) is the
Node build's alone: a native binary is not in the zipball, and the offline
page has no directory to install into.

1. The database is backed up first, by the server rather than the installer;
   a failed backup aborts before a file is touched. The snapshot goes in
   `db_backups/` one level above the database's directory — `~/db_backups`
   for a server in `~/dist` — which is outside `dist/`, and so outside the one
   directory the Node build used to mount from the host: every snapshot landed
   in the wasm's in-memory filesystem, reported a real-looking path, and was
   gone at the restart it was taken for. `server/main.cpp` now mounts that
   directory too, by the same rule the writer uses
   (`Database::backupDirectoryFor`), and `Database::backup` asks Node's own
   `fs` whether the file is on the host's disk at its full length before it
   counts — so a mount that failed is a refused backup and an aborted update,
   never a phantom. The directory is shared with whatever wrote snapshots there
   before (the TypeScript server, an operator), under the same
   `inventory-<time>-<label>.json` pattern this server used to write, so this
   server names its own `….snapshot.json` and prunes only those, to the newest
   30 (`kMaxDatabaseBackups`); every other file there is listed by
   `backup_db list` and never deleted.
2. The zipball is downloaded (`codeload.github.com/flowrix-io/florr_clone`,
   branch `web`; `FLORR_UPDATE_REPO`, `FLORR_UPDATE_BRANCH` or
   `FLORR_UPDATE_URL` override it), unzipped with the host's `unzip`, and
   searched for the `dist/` that holds a `server.js`.
3. That is **overlaid** onto the directory the running `server.js` was loaded
   from: every file copied over, none ever deleted, and `inventory.json`,
   `node_modules`, `db_backups`, `cert.crt` and `cert.key` at the top level
   never touched. Safe while the server runs, because Node read the build into
   memory at start-up. The client's files (`index.html`, `bundle.js`,
   `bundle.wasm`, their `.bin` copies, the icon) are the exception: the
   static handler reads those from disk per request, so overlaid now they
   would hand every page loaded before the restart a client the running
   server refuses at the handshake. They go to `.client-pending/` instead,
   with a `SERVER` stamp (the new `server.js`'s SHA-256) written last.
4. A restart is scheduled — a minute out unless told otherwise — and the
   restart is what loads the new server. Before its listener opens, that
   server moves the pending client into place
   (`autoupdate::installPendingClient`, from `server/main.cpp`), if the stamp
   names it; a pending client without a stamp, or beside a `server.js` copied
   in by hand since, is discarded.

Because the overlay never deletes, a box keeps whatever a later `dist/`
dropped — the compiled TypeScript that used to sit there, for one. That is
harmless: the static handler serves only the web build's own names (Serving
the client). Until the restart, pages get the old client, which matches the
old server; an open page that the restarted server refuses reloads itself once
(Networking). A page that is still refused after its reload, or that the server
refuses for speaking a NEWER protocol, is newer than the server it reached and
redials every five seconds until the restart lands
(`NetClient::waitForServerRestart`).

**The server's exit code says whether it wants to come back.** An ordinary
shutdown — SIGINT or SIGTERM, which is what Ctrl-C, `pm2 stop` and
`pm2 restart` send — ends the loop the ordinary way: every playing account and
the database are written (`GameServer::shutdown`) and the process exits 0.
Natively `std::signal` catches both. Under Node a C handler is never called
and a signal nothing listens for kills the process with nothing saved, so
`server/main.cpp` listens for both with `process.on` once the server is up,
and the main loop makes the same `stop()` on its next pass. A `restart`, and
the restart `update` schedules once its install lands, exit **1**, the one code
every supervisor restarts on. pm2's default `autorestart` restarts a process
after any exit, 0 included, but systemd's `Restart=on-failure` (like docker's
`on-failure`, and pm2 once 0 is in its `stop_exit_codes`) reads 0 as "this
process was meant to end" and leaves a cleanly-exited server down, which would
turn a restart into a shutdown with a countdown and nothing coming to undo it.
`GameServer::exitCode()` carries which of the two it was out of the loop, and
`server/main.cpp` returns it — natively as the process's status, and under
Node through `process.exit`, because a Node that merely runs out of work
exits 0, and with the listeners in, a signal no longer ends it by itself.

## Serving the client

The wasm server serves the client itself, over the same port it plays the game
on:

```
node cpp/build-web/server.js --port 4242 --db cpp/build-web/inventory.json
# serves cpp/build-web: the web root defaults to the module's own directory
```

One process and one origin for the page, the WebSocket, the QUIC listener and
`/transport-info`. Nothing else has to be running, and the page is same-origin
with its server — which is what a secure context needs before WebTransport is
possible at all. `npm start` and `npm run start_nobuild` run the staged build
from the repository root, as `node dist/server.js --port ${PORT:-2096}` with
`--db dist/inventory.json --web-root dist`.

* **Web Push** is off until the player enables **Settings → Advanced → Push
  Notifications** in a supported browser on HTTPS or localhost. The browser
  subscription is the setting for that device. Once enabled, the player can
  choose which craft tiers, Universal spawns, star codes and server notices
  trigger an alert. All types start on. The feed's display filters are
  independent of these choices. The server that owns the global feed filters
  new entries from `GameServer::addNotification` for each subscription.
  The browser keeps a copy of the choices in Cache Storage for subscription
  renewal and re-enabling alerts. On startup, the server's saved choices
  take precedence for an existing subscription.
  Loading older entries does not send alerts. Each push requests a separate
  system notification and shows a six-second banner in the game. A background
  tab shows the latest message when it becomes visible again.
  The **Test** button runs the same display code locally, only in the requesting
  tab and its system notifications. It does not publish anything to the feed.
  If the game banner appears alone, check the browser's notification permissions,
  the operating system's alert settings for that browser and any active Focus mode.
  For local development, open `http://localhost:2096` (or the configured
  port). Browsers allow workers on HTTP loopback and reject the self-signed
  development certificate for worker registration. With an auto-detected
  `dev-cert.crt`, the same port accepts the local HTTP page and its WebSocket
  only from loopback, with a matching local Host. Remote requests and
  explicitly configured TLS keep their existing HTTPS behaviour.
  HTTP and HTTPS have separate browser storage and notification permissions.
  Serve `/push-worker.js` at the origin root. Forward `GET /push/key`,
  `POST /push/subscription` and `DELETE /push/subscription` to the Node
  server on that origin.
  The server uses Node's built-in `fetch` and `crypto`. It creates the VAPID
  key and stores subscriptions in `<db>.webpush/` on first use. Keep this
  directory private and preserve it across deployments. Set
  `FLIX_PUSH_SUBJECT` to an operator contact URL or `mailto:` URI when
  hosting elsewhere. The default is `https://flowrix.sussybite.dev`.
  Run `npm run test:push` to exercise delivery locally.
* **HTTPS when there is a certificate.** `--cert`/`--key` name a pair; with
  neither, `cert.crt`/`cert.key` (a real certificate, installed by hand) and
  then `dev-cert.crt`/`dev-cert.key` (the localhost pair `npm run dev:cert`
  writes) are looked for in the working directory. **Validity decides, not
  order**: the first unexpired pair wins, because either can be left lying
  there past its dates while the other is current, and serving the dead one
  would cost every browser the connection and cost WebTransport its pinnable
  digest. Finding nothing serves plain HTTP, and WebSocket is then the only
  transport on offer. No certificate is committed, so a fresh clone serves HTTP
  until one is made.
* **Nothing regenerates a certificate.** An expired one is reported in the log
  and served anyway, and browsers refuse it. `scripts/gen-dev-cert.js`
  (`npm run dev:cert`, which needs the `openssl` command) is the one writer of
  the dev pair, and a real certificate is renewed by whoever installed it; two
  writers is how those files come to disagree. The dev pair is ECDSA P-256
  with a 13-day life because the server publishes a digest (`certHashes` at
  `/transport-info`) only for a certificate valid 14 days or less — the only
  kind a browser accepts pinned by hash, which is what lets localhost
  WebTransport work with no trust-store setup. The flip side is that it expires
  quickly, and is made again by hand.
* **Behind nginx or Cloudflare, the limits key on the visitor.** Every
  account-creation and login limit is keyed on the client's address
  (`clientAddress` in `server/account_limits.h`), which the WebSocket upgrade
  reads from `X-Forwarded-For`, `X-Real-IP` and `CF-Connecting-IP`. They are
  believed only when the TCP peer is loopback (nginx on the box) or a
  Cloudflare edge; a client dialling the game port directly is its own peer
  whatever it writes. Behind a trusted peer the hop list is read from the
  right, a Cloudflare hop is answered by `CF-Connecting-IP`, and if nginx's
  two headers disagree neither is believed. So nginx must set them itself —
  a header it does not set is passed through from the client:

  ```nginx
  proxy_set_header X-Real-IP $remote_addr;
  proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
  ```

  Without either, every proxied visitor is one address (loopback) again and
  the limits treat the whole site as one network. Cloudflare's edge ranges
  are compiled in (`kCloudflareBlocks`); an edge missing from them only
  leaves its visitors sharing that edge's bucket.
* **`--web-root`** is the directory served, defaulting to the directory the
  server module was loaded from — which is where the client build already is.
  **Only the web build's own files are served**, by name, from the top of the
  root: `index.html` and `bundle.html` (either answers `/`), `bundle.js`,
  `bundle.wasm` and their `.bin` copies, the favicon, PWA manifest and icons,
  `push-worker.js`, and the offline pages
  where they have been built. Any other path gets the same 404 whether or not
  the file exists. The root is not a directory of web content: on a deployed
  box it is `dist/`, which is also the server's working directory, so the live
  database and the certificate pair sit beside the page — and a handler that
  served whatever a path named handed every account's password hash and the
  TLS private key to anyone who asked. The game's content is embedded in the
  wasm, so the page needs nothing else from here. Paths are still decoded,
  normalised and required to stay under the root; `.wasm` is served as
  `application/wasm` so the browser will stream-compile it; and every file is
  sent `no-cache` and read from disk per request.
* **Unchanged files cost a 304, not a download.** `no-cache` means "ask every
  time", and asking needs something to ask about: every file goes out with a
  strong `ETag` (its size and modification time, to the nanosecond) and a
  `Last-Modified`, and a request whose `If-None-Match` names that tag — or,
  with no `If-None-Match`, whose `If-Modified-Since` is no earlier than the
  file — is answered `304` with no body and no read of the file, for `GET` and
  `HEAD` alike. The page fetches its bundle with `cache: 'no-cache'`
  (`client/web/shell.html`), so a reload of an unchanged build revalidates the
  megabyte of wasm instead of downloading it again, and a rebuilt file, whose
  tag has moved, is downloaded in full. Without the validators every load was
  a full download.
* **`/transport-info`** is the server's advertisement: whether it offers
  WebTransport, on which port and path, and the certificate digest when there
  is one to pin. See Transports.

## The offline build

The third web target is the whole game in one file:

```
cmake --build cpp/build-web --target flowrix_offline   # -> offline.html
npm run build:offline                                  # the same, staged as dist/offline.html
```

`offline.html` opens from disk — double-click it, or `file:///…/offline.html`
— with no server running and no network. It is not a third program:
`offline/main.cpp` starts the shipping `GameServer` and the shipping `App` in
one wasm and steps both from one `requestAnimationFrame` callback, the server
first so that this frame's input is simulated before this frame is drawn. The
two talk over the same `Listener`/`Dialer` pair as the network build, over the
in-page loopback described under Transports. Bots, the maze, squads, the
console commands — everything the server does, it does here, for one player.

What makes it one file is `-sSINGLE_FILE`: the wasm is embedded in the script
and the script in the page, so nothing is fetched. That is the whole
requirement — a page opened from a `file://` URL may not fetch a `.wasm` beside
itself — and it is also why the page references nothing else: no stylesheet,
no favicon, and no Google Fonts. It is the one build that embeds Ubuntu Bold
itself, and registers it with the document (`FontFace`) at startup, so the
canvas draws in the face whose compiled-in metrics the client measures with.
The file is
several megabytes, and `dist/offline.html` is gitignored so a rebuild does not
land in every commit of the otherwise committed `dist/`.

State lives in the browser's localStorage, under the `flowrix-offline/` prefix
so that a copy of the page served from the game's own origin never presents the
online client's session token to a server that has never heard of it:

* the client's settings and session token, through the same
  localStorage-backed WasmFS mount the online client uses
  (`client/web/persist.cpp`);
* the account database, mirrored **by path** (`restoreFile`/`mirrorFile` in
  the same file): copied back into memory before the server opens it, compared
  against storage once a second and written when it changed, and flushed,
  along with every playing account (`GameServer::persistAll`), whenever the
  page is hidden or goes away (`pagehide`, and a hidden `visibilitychange`).
  It cannot share the mount, because the mount pairs a storage key with the
  file object it created and the database is written atomically — a temp file
  renamed over the old one — so every save would be a new object the mount has
  no name for.

A scheduled `restart` is honoured the way a process restart would be: the
page reloads, which is "the same build, started fresh". `update` answers that
there is nothing to install into. Without storage (a private window) both
halves still run and simply forget, as the online client does.

One thing this page has that no other build does: an **Admin toggle**, in
Settings > Advanced. The server is in the player's own tab and the world is
nobody else's, so every account created in that local database may enable or
disable its own console. The button calls `GameServer::setLocalAdmin` directly,
in-process, through `AppConfig::setAdmin` — a hook only `offline/main.cpp` sets
— and hands it the session token the page's own client was issued, never a
name: the server resolves the account from that token
(`Database::resolveSession`), so the change lands on whichever account the
client is signed into and nothing a player types can aim it. Nothing on the
wire carries the toggle, so a client dialling a real server draws no button and
the shipping server gains no way to hand itself the console. What it changes
is the permanent `Account::admin` flag (not the one-life loan
`/admin grant_admin` lends), and the server answers by resending the skin
catalog, whose leading flag is where a client learns its own standing. The
page's database editor key is fixed (`ServerConfig::fixedAdminDbKey`, set by
`offline/main.cpp` and by nothing else) rather than read from a key file, and
since this page has no file anybody opens, the server says it when admin is
enabled and in `/admin db`'s usage line and wrong-key refusal. The key in a
server's file (`admin_db_key.txt`, every other server) is never said at all.

And one more: **Add to game**, on the skin studio's petal and mob designs. The
studio's Skin / Petal / Mob chips make a petal or a mob with the skin editor's
shapes, plus a few numbers (`CreationStats`); `shared/game/creation.h` turns
the two into the entry `data/petals.json` or `data/mobs.json` would hold (the
shapes as an inline SVG `image`, the price and the `xp` table derived), which
every build can copy with Export JSON. Online, a design is published to the
skin catalogue under its own kind: listed and voted on apart from skins,
compared for look-alikes only with its own kind, and never worn. Here, the
studio's request goes to `AppConfig::addCreation` (again set only by
`offline/main.cpp`, again with the session token): the entry is test-loaded
with the rest of the content, kept in storage (`session-creations`), a common
one -- a mob's egg -- is put in the account's bag
(`GameServer::grantLocalPetal`), and the page reloads. At every start, before
either half loads content, the kept entries are written into the in-memory
`petals.json` and `mobs.json` (`mergeCreations`), so both load them as they
load everything else -- every table sized for them, a mob's egg generated, its
`groups` spawning it, and the two content hashes equal. A kept entry never
replaces one the shipped files have, and a set that would not load is dropped
for that start rather than stopping the page.

### Without WebAssembly

```
cmake --build cpp/build-web --target flowrix_offline_asmjs  # -> offline-asmjs.html
npm run build:offline:asmjs                                 # staged as dist/offline-asmjs.html
```

The same page for a browser with no wasm engine — an old one, or one where it
is switched off. `-sWASM=0` runs the linked module through wasm2js, which
rewrites it into the JavaScript the asm.js era compiled to, and the glue
carries a `WebAssembly` shim of its own so nothing reaches for the engine's.
Everything else is the link the wasm page uses, stated once in
`FLIX_OFFLINE_LINK_OPTIONS` so the two cannot drift into different programs.

Two differences that are not optional:

* **no `-msimd128`.** wasm2js cannot translate SIMD, and the link fails if
  `-flto`'s codegen emits any. Nothing here writes intrinsics, so this costs
  the autovectoriser and nothing else.
* **not in `all`.** wasm2js re-codegens the whole module, which takes minutes,
  so the target is `EXCLUDE_FROM_ALL` and built by name.

The page it produces is bigger than the wasm page, and slower to start and to
run. That is the trade for playing where wasm cannot.

## Transports

`shared/net/web_channel.h` is the seam. Natively `transport.cpp` moves bytes
with `socket()`, `connect()`, `accept()` and `recv()`; a browser tab has none
of those, and emscripten's BSD-socket emulation offers WebSocket and nothing
else. So the emscripten build asks this layer for whatever the runtime has:

| | native | emscripten (Node server, page client) | emscripten (offline page) |
|---|---|---|---|
| client → server | TCP | WebTransport, else WebSocket | in-page loopback |
| server listens on | TCP, and WebSocket for a link (`webSockets`) | WebSocket, plus WebTransport with a certificate | an in-page port |
| server → server (a link) | WS at `/link` | WS or WSS at `/link` | -- |

The loopback is what the offline build plays over. A `listen()` in a page —
where there is nothing to bind and nobody outside to serve — registers an
in-page listener under its port, and a `connect()` from the same page to
`127.0.0.1` or `localhost` on that port is resolved to it directly: the two
ends are made together as a pair of queues, each one's `send` feeding the
other's receive queue, both open at once. Any other host still goes over the
network, so the Advanced Settings field can point the offline client at a real
server. Under Node the same `listen()` is a real HTTP(S) server and nothing
below changes.

Between a page client and a Node server the choice is made per connection, by
the client, while it connects:

1. `GET /transport-info` asks the server what it offers. No answer means
   WebSocket, which is the safe assumption anyway.
2. WebTransport is attempted only if the runtime implements it, the page is a
   secure context (the API requires it), and the server said yes. A
   development certificate that no public CA vouches for is pinned by the
   `certHashes` digest the server publishes, which is what makes it work on
   localhost with no trust-store setup.
3. Anything at all going wrong — no UDP path, an untrusted certificate, a
   timeout — falls through to WebSocket. One wasted round trip is the whole
   cost of trying, and it is paid once: the failure is remembered per origin
   in `sessionStorage` for the life of the tab, so a reconnect goes straight
   to WebSocket. That matters behind a proxy that carries only TCP —
   Cloudflare's, for one — where the server still advertises WebTransport on
   its own port and the handshake can never succeed.

The page dials the port it was served on: `location.port`, or the scheme's
default when the URL names none. Behind nginx or Cloudflare that is 443,
which the proxy forwards to the server's own port; only a page with no origin
port at all falls back to 2096.

The server's QUIC listener is equally best-effort: `@fails-components/webtransport`
is an optional native dependency and needs a certificate, and failing either
costs the deployment WebTransport and nothing else. Without a certificate the
listener is plain HTTP and WebSocket only, because WebTransport is
secure-context only and there would be nothing to offer — see Serving the
client above for how one is found.

Only `Connection`'s byte movement and `poll()` differ between the backends.
The framing, the frame loop, the backlog rule and the conditions that end a
connection are one implementation — `Listener::service()` — shared by all of
them, because a copy of those rules per backend is how they would come to
differ in more.

**The two pairs do not interoperate.** A native client speaks TCP and a wasm
server speaks WebSocket; neither knows the other's transport. That is a
deployment choice, not an accident: giving the native build a WebSocket client
would mean carrying an HTTP upgrade and a frame codec in C++ for a case that
has not come up.

## Chat markup

Chat content is not plain text on the wire. The server sends
`<b style="color: #2bffa4;">A super crab has spawned!</b>` and joins a long
listing's lines (`/help`, `/guild-info`) with `<br/>`. `shared/game/markup.h`
parses that subset into styled runs; the transcript in `App::drawChat` lays
those out rather than splitting the raw string on spaces, which used to print
the tags.

* `b`, `strong`, `i`, `em`, `u`, `blink`, `span`, `font`, `color` and `br` are
  honoured in every build; they are the only tags the server emits. There is
  no italic face, so `<i>` is sheared, the way a browser synthesises a missing
  one.
* `<code>` and `<pre>` are what a player types to quote something: both are
  drawn on a dark plate, and `<pre>` is a block of its own that keeps its
  spaces and line breaks.
* `<img src="https://...">` becomes a span of its own in every build, but only
  a browser can show it: the page fetches and decodes it as an ordinary image
  and draws it straight onto the canvas (`client/ui/remote_image.h`), so no
  image codec or TLS stack is linked into the wasm, and a native transcript
  prints a placeholder. Only https links on a listed image host are allowed
  (`shared/game/chat_images.h`), because a chat picture makes every reader's
  browser fetch the URL — a way to put anything on everyone's screen, or to log
  every reader's address. Both halves read that one list: the server strips a
  picture from anywhere else before the line goes out and tells the sender
  why, and the client refuses to fetch one that arrives anyway.
* `<a>` needs somewhere to navigate, so it is honoured only under
  `FLIX_WEB_BUILD` and dropped — with its content, as any unknown tag is —
  natively. Even there it is underlined rather than followed: making it
  clickable means hit-testing a chat column that overlaps the play area.
* **`script` and `iframe` are dropped with their content in every build.** The
  TypeScript client offered a "click to run" button for one and a "click to
  show embed" button for the other. Nothing here reinstates either, and no code
  path in this client executes or embeds what a chat line asks it to. If you
  are adding a tag, that is the line not to cross.

The parser lives in `shared/` because the server reads lines with it too.
**Chat auto-moderation** (`server/chat_moderation.h`) refuses a line a player
says to others — Global, Local, squad, guild or whisper, all through
`GameServer::screenChatLine` — when it draws a blocked word or is spam, and
tells the speaker why; nothing of it reaches anyone. Spam is a line repeating
what the speaker said to the same place in the last 30 seconds (compared
folded: "Hi!!" is "hi"), a line that is mostly one short stretch over and over
("aaaa…", "spam spam spam spam spam"), and a line that draws nothing; flooding
is the session's rate limit, which every channel spends, squad and guild lines
included. Admin announcements get the word check only. Every check judges what
a client will *draw*, not the raw bytes: `fu<b></b>ck`, `f&#117;ck` and
`fu<x>junk</x>ck` all draw a word their source does not spell, so the word
check parses the line both ways a client may (with and without `<a>`) and
folds look-alike and "fancy text" letters, stand-ins (`sh1t`, `a$$`), held
letters, punctuation and spelled-out letters. Each listed word says whether it
may sit inside a word, must start one, or must be the whole word, which is what
keeps "class", "assassin" and "Scunthorpe" clean. The built-in lists are at
the top of `chat_moderation.cpp`; chat moderators and admins edit them in game
with `/mod terms` (see `cpp/docs/admin-dashboard.md`), and a server's edits are
the database's `chatTerms` table, kept as changes over the built-in lists
(`ChatTermEdits`) and applied by `Database::chatTerms()`, which every caller
passes to the check. A refused line is logged with the word that matched. A line (or announcement) that draws a control making a browser reorder
Latin letters — U+202B, U+202E, U+2067 or U+2068, typed or as a character
reference — is refused outright, because the word check reads stored order and
`\u202Ekcuf` draws a word it never sees.

**Chat deletion** uses one message ID across recipients, speech bubbles and
the sign-in backlog. The gateway assigns IDs in a cluster, so the shard sends
it the list of Local or Squad recipients. Each session remembers the last
`net::kChatLines` IDs it received. The server checks the requester's current
moderation rights and that list before removing a message from the backlog
and sending `ChatDeleted` to its original recipients. A fresh connection
reloads the public backlog so deletions missed while offline take effect.

**Names** go through the same word list. A new username (`Database::validUsername`,
so registering and a guest's rename), a nameplate (`handleJoin`, which also refuses
those reversing controls) and a skin's name, on publish and on edit, are each
refused with a sentence that does not repeat the word, and the log has the word
under `[names]`. `blockedWordInName` differs from the chat check in two ways. A name is
plain text wherever it is drawn, so it is read without parsing markup. And it has no
spaces to end a word with, so whole-word entries are also read where capitals and
digits start a new word (`BigAss`, `dick4u`) and after a lead-in (`bigdick`,
`kissmyass`). Only new names are judged: an account already holding a blocked name
still signs in, and a published skin keeps its name until its author next saves it,
when the name has to pass. The spam checks are not applied to names, and guild
names and descriptions are not moderated.

## The debug panel

The debug panel (Settings > Enable Debug Menu, then J or the bug button) has
three tabs. Graphs keeps two minutes of client frame time and memory and of
the server's tick time and memory. Profiling breaks down this frame's drawing
calls. Server shows the last second of the server's tick, phase by phase. The
phases are the `markTickPhase` stamps in `GameServer::tick`, which also feed
the `[tick] slow tick` log line. `foldTickPhases` sums them over the second,
and the `DebugStats` packet carries the sums: per phase, the total, the worst
single tick and how many ticks the phase ran in. A new stamp shows up in the
tab without any client change. Tick time that no stamp covers is reported as
`other`.

## The asset browser and boot scripts

The debug panel has an Assets button, which opens the asset browser: `client/ui/menu_assets.cpp` for
the panel, `client/ui/asset_files.h` for its file and text rules (listing,
line index, colouring, undo), which the tests cover without a window. It is
gated on the same switch as the debug panel and closes with it.

**Files.** The places are, in the browser, `/data` (the content embedded in the
wasm: in memory, so an edit lasts until the page reloads, and the game read
what it needed at startup), `/persist` (browser storage: the settings, the
session and the boot pair), `/boot` (the embedded tools) and `/`; natively,
the `--data` directory and the working directory, and "Up" stops at a place's
root. A text file opens in an editor that edits by `text_input.h`'s rules,
scrolls both ways (horizontally by bytes into every line, so a map's
single-line tile layer costs what is on screen), colours JSON, scripts and
markup a line at a time, undoes by diffs rather than snapshots, and saves on
Ctrl+S, which the editor claims from the browser while it has the caret
(`Window::setClaimedShortcuts`; every other Ctrl/Cmd combination stays the
browser's). An SVG gets a live preview; anything that is not UTF-8 text opens
as a hex dump. Saving the settings file reloads the settings from it, or the
client would write its own copy back over the edit on the way out. A new file
cannot be made in `/persist` and nothing there can be deleted: the mount keeps
only the names it was given, bound to the file objects it made
(`client/web/persist.h`).

**Boot.** What the next page load runs INSTEAD of the game. Choosing a script
writes its text and its path into `/persist/boot-script` and
`/persist/boot-path` (`client/web/boot.h`); copied, because the page has to
run it before there is a wasm to read `/boot` from. The online shell reads the
two keys out of localStorage before it fetches anything, runs the script with
`window.eval`, and hands it `Module.flixBoot` -- `path`, the storage `prefix`,
`startGame()` and `clear()` -- so a tool that never starts the game costs no
download, and one that does sets itself up first. The offline page cannot keep
its inline game from loading, so it holds `main()` back with `noInitialRun`
and `startGame()` calls `callMain`. Both shells
read `?boot=game` (skip the script once) and `?boot=reset` (forget it) with
nothing from the client, so no script can lock anyone out, and a script that
throws on the way in gets a screen with both ways out. A page started through
a script says so in chat on every load.

Neither shell starts anything before `DOMContentLoaded`: the boot script and
then the game run from that one point, because the game reaches for the
page's elements as soon as `main()` does, and a start that raced the parser
worked or not by timing.

Both page builds link the game `-sMODULARIZE` (`createFlowrix`), and the
shells hand the factory the object the game is to be. Without a boot script
that object is also the page's global `Module`; with one, the global is a
fresh `{ flixBoot, canvas, print, printErr }` the script has to itself -- the
canvas is the page's `#canvas`, the one the game draws on, so a script that
takes a WebGL context on it should not also start the game -- because a boot
script may be an
emscripten program, and its glue takes the global `Module` as its own -- it
had been picking up the game's arguments, `noInitialRun` and
`instantiateWasm`. The game's module stays reachable as
`Module.flixBoot.game`, and its arguments as `Module.flixBoot.arguments`.

A script sees the client's files, not the web server's
(`client/web/boot_files.js`, which the configure writes into both shells): a
GET or HEAD by `fetch` or `XMLHttpRequest` of a file under `data/`, `boot/` or
`persist/` is answered from `FS.readFile`. A relative path is looked up beside
the script first and then from the root -- an emscripten glue run by `eval`
has no script URL, asks for its `.wasm` by bare name, and finds it beside its
`.js` -- and goes to the network if neither has it and it would not have been
one of the game's files from the root (`bundle.wasm`); a rooted path, or a
same-origin URL under the page's directory, is that one path, and a 404 when
missing. The online page loads the runtime for the first such request, quietly
and with `noInitialRun`, so the game does not start until the script calls
`startGame()`, which then calls `callMain`; both links export `FS` and
`callMain` for this. `persist/` is read straight out of localStorage until
`main()` has mounted it.

**The tools** are `client/web/boot/*.js`, embedded at `/boot` in the client and
offline links (globbed: a script dropped in is a tool, and its first comment
line is its summary on the Boot tab): `console.js` (the game under an
on-screen console with a JavaScript prompt, F2), `netlog.js` (the game with a
WebSocket monitor: rates, totals, busiest message types by first byte, close
codes, F3), `recovery.js` (the page's browser storage, decoded, editable,
exportable, without the game) and `diagnostics.js` (a report of what the
browser supports, whether the server answers, and how fast the game downloads
and compiles). The page's stylesheet pins every `<canvas>` full-size, which a
tool drawing a canvas of its own has to override.

## Admin

Admin rights come only from state the server holds: the account's `admin`
flag in the database (`Account::admin`, copied into `Session::admin` at
sign-in), or a one-life loan — `/admin grant_admin`, which only a flagged admin
can give or take back, and which ends when the grantee respawns, leaves the
game, logs out, disconnects or signs in as another account on that
connection; a sign-in sent from inside the game takes the old body out first,
saved, as a leave does. A sign-in as another account also leaves the squad
the connection was in and drops any squad invitation pending for it, and so
does a logout: both are keyed by the connection, and would otherwise pass to
whoever signs in on it next. The database editor (`/admin db`) asks for the
flag, not the loan, and for a key besides: the one in `admin_db_key.txt` beside
the database (`server/admin_db_key.h`), which the server writes on a first
start, reads again on every attempt, and nothing in the game can change -- the
operator edits the file. The offline page's key is fixed instead, and said out
loud; see The offline build.
Nothing a player chooses grants or targets a privilege: an admin command
resolves a player by account name only — bots, which have no account, by
nameplate — never by a display name, which is any string a client sent.
[README.md](../../README.md) says how to set the flag on a server you run; the
in-game dashboard is [admin-dashboard.md](admin-dashboard.md).

## Tests and tools

`flix_tests` is the one test binary, native only, built from every
`cpp/tests/*.cpp` — globbed, so a new file needs no list edit — and registered
as ctest's single test. Tests use `tests/test.h` (`TEST`, `CHECK`, `CHECK_EQ`,
`CHECK_NEAR`); a failed check is reported and the run carries on. What the
test files share is in headers beside them: `test_data.h` (where content comes
from, and the scratch files fixtures are written to), `server_harness.h` (a
real `GameServer` and real clients over loopback for the end-to-end tests, and
the synthetic maps they can boot on), `render_rig.h` (the font, camera and
pixel diff a render test reads its frame back with) and `fixture_content.h`
(hand-written mob and petal JSON with the mandatory fields filled in). Content
comes from the staged content directory, compiled in as `FLIX_TEST_DATA_DIR`,
so the binary runs from anywhere and a test sees what a server from the same
build would load.

An end-to-end test reaches the server from outside: its socket, and the world
and database it exposes. The one way past that is `GameServerPeer` in
`server_harness.h`, a friend of `GameServer` that hands a test a session by
account name. It is for the few tests that must put a session into a state no
message leads to any more — a stage that stopped saying Playing while its body
stood — to see that the guards against that state still work
(`reauth_tests.cpp`, and the split's case in `splitter_tests.cpp`).

`FLIX_TEST_FILTER=<substring>` runs only the cases whose name contains it, and
the summary then says how many of the registered cases ran; a filter that
matches none fails the run, because a run that ran nothing proved nothing. It
is also the way past a case that crashes: the suite is one process, so an
abort ends the run there, with no summary line, and every case registered
after it goes unrun.

`npm run test:ws` (`scripts/ws-conformance.js`) builds nothing: it starts the
`dist/server.js` that is already there and speaks raw TCP at it. The WebSocket
server is written out rather than taken from npm, and a client library would
hide exactly the cases that matter — an unmasked frame, a reserved bit, a
1 GiB length prefix. Rebuild the server first if you changed it.

The tools in `cpp/tools` are native only, but for one the build runs itself,
and each file's header says how to run it:

* `font_table` — the build step that writes the font's metrics out as C++
  (`<build>/generated/face_metrics_table.inc`) for `client/ui/face_metrics.cpp`.
  Built on every configuration, web included, where it is compiled for and run
  under Node. `face_metrics_tests.cpp` holds the table to the bit against
  `Font` reading the same file.

* `svg_smoke` — every mob and petal artwork in the config files, compiled and
  drawn into one contact sheet (a PPM); anything not drawable is marked in
  place rather than left blank. It reads the build's staged copy
  (`FLIX_TEST_DATA_DIR`, baked in by CMake) unless handed a directory — the
  repository's `data/` shows an edit without a rebuild.
* `raster_parity` — one fixed scene through the software rasterizer, as a PPM.
  Build it either side of a `canvas.cpp` change and diff the two byte for
  byte: an optimisation moves no pixels.
* `bot_probe` — boots the real server with a real bot population for a few
  simulated minutes and prints what the bots did: how often they had something
  in reach, walked into it, killed it, and how much ground they covered.
* `projectile_bench` — what a loadout full of projectile petals costs a server
  tick, and what the shooter's client downloads.
* `mob_render_bench` — what one mob type costs the mob layer, in milliseconds
  per mob, through the real `WorldRenderer`.
* `hitbox_fit` — measures each mob's artwork through the client's own sprite
  path and prints the `visual_scale` and `visualOffsetX/Y` to paste into
  `data/mobs.json`, which it reads from the source tree, so an edit is
  measured without a rebuild.

## Style

Match the surrounding code:

* C++17. `snake_case` files, `PascalCase` types, `camelCase` functions and
  variables, `kCamelCase` constants.
* Comment *why*, not *what*. A comment earns its place by explaining a
  non-obvious decision, an invariant, or a trap. No banner comments restating
  a function's name.
* No exceptions in the tick path. Bad input is clamped or dropped, never thrown.
* Tests go in `cpp/tests/`, use `tests/test.h` (`TEST`, `CHECK`, `CHECK_EQ`,
  `CHECK_NEAR`), and must cover the edge cases — not just the happy path.
* No DOM UI. Every pixel of UI is drawn through `cpp_canvas`; HTML and CSS stay
  in the two shell pages, and a browser API is reached through a small `EM_JS`
  function beside the C++ that needs it — never by putting visible UI into the
  page.
