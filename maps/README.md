# The world maps

Every world the server runs lives here, in [Tiled](https://www.mapeditor.org)'s
own format. Open a `.tmj` in Tiled and edit it; there is no other map source and
there is no build step.

```
maps/
  maps.json      the manifest: which maps exist, in the order that fixes realms
  garden.tmj     a map: its art layers, its collision and every annotation
  tileset.tsj    the tile palette: one entry per tile, and its art
  tiles/*.svg    one artwork per tile
  ground/*.svg   the nine title-screen backdrops (not map data any more)
  README.md      this
```

## The manifest

`maps.json` is the authority on which maps exist, and its **order is the
contract**: entry 0 is realm 0, entry 1 is realm 1, and so on. A client and a
server that read this file agree about which realm is which map, which is what
makes a teleporter's `targetMap` and a saved spawn choice mean the same thing on
both ends. Reorder it and everyone standing in a map moves to another one.

A map's **id is its file stem** — `garden.tmj` is the map `garden` — and that is
what a teleporter aims at and what qualifies a spawn point's id. At most
`kMaxWorldMaps` (62) maps can be loaded at once. The directory is never scanned:
a map nobody listed is not a realm, and a listed map that is missing fails the
build rather than the server.

An entry may carry **`copies`**: `{ "file": "termite_mound.tmj", "copies": 8 }`
loads that one file into eight consecutive realms, each a private instance of
the same place. That is how every termite mound gets a dungeon of its own: a
mound claims a free copy when the first flower walks in and gives it back when
the dungeon is cleared or left empty (`cpp/server/systems/dungeons.h`). The
first copy keeps the plain id (`termite_mound`); the rest are `termite_mound#2`
and up. Every copy counts against the 62-map limit. A pad drawn on a `copies`
map leads out beside the nest that copy was entered through, whatever its
`targetMap` says; the shipped mound has none, so clearing it is the way out,
and everyone inside is carried back out beside the nest.

An entry may carry **`prestige`**: `{ "file": "garden.tmj", "prestige": true }`
also loads the map's **prestige twin**, `prestige_garden`, into a realm of its
own after every entry's realms (so turning it on renumbers nothing). A twin
is the same place for players who bought the Prestige talent and flipped the
yellow arrow on the title screen: every mob its bands grow comes out one
rarity higher, capped at super, and no eternal or apex ever spawns there (no
boss clocks). Its biome and mob group are the plain map's; its doors are not
offered on their own (a join asks for the plain door with the prestige flag);
every pad on a twin leads to the twin of the map it names, when that map has
one. A `copies` entry cannot also be `prestige`. Each twin counts against the
62-map limit. See `cpp/shared/game/prestige.h`.

The manifest's bytes, every map's and every tileset's are covered by the
content hash, so a client running a different map than the server it dials is
refused at the handshake rather than discovered by walking into a wall nobody
else can see.

### `generated` — an endless realm nobody drew

An entry may say **`generated`** instead of `file`:

```json
{ "generated": "infinite", "seed": "infinite-640" }
```

There is no `.tmj`, and no edge: the realm is the procedural world of the viewer
page at the repository root, `worldgen.html` (type the seed into the page to see
it; it opens on the shipped seed, labels every area with its name and
difficulty, marks the door, and finds an area by name), generated **chunk by
chunk wherever someone goes**. The value is the
realm's id (`infinite`). The server and the client each bake the same 48×48-tile
Tiled chunk out of the seed and the staged `tileset.tsj` the moment they need it
— the server for the ground round its flowers (and anything a query touches),
the client for what is on screen and under the minimap — and let it go when
nobody is near. Nothing of the ground travels: the realm's map grid goes out
empty, and each side collides against its own bake, which is the same bake.
The world is `GeneratedWorld` in `cpp/shared/game/generated_map.cpp`; the
generator is `cpp/shared/game/worldgen.cpp`, a cell-for-cell port of the page,
and `worldgen_matches_the_viewer_page_cell_for_cell` holds the two in step.

Unlike a drawn map, the endless realm is centred on (0, 0) and runs into
negative coordinates as far as positive ones; the door stands by the origin.
There is no edge: about 2^30 tiles out (2.7e11 units, about 28 years of
non-stop walking) the same world comes round again, with no seam where it joins,
and goes on repeating in every direction (`worldgen::kPeriodCells`, a whole
number of every lattice the generator draws on — a new lattice scale has to
divide `kPeriodUnit`). Areas repeat with their ground: a copy has the same name,
difficulty and discovery. Tile, chunk and zone indices stay 32-bit because a
query is answered in the copy round the origin and moved back
(`endlessLapOffset`). Positions are doubles in the simulation and on the wire
(`ByteWriter::position`); a double gets too coarse to walk in some
thousands of copies out, so anyone sent past sixteen copies (a teleport, a
checkpoint, a login) is put down on the same ground in the copy round the origin
(`endlessSettled`). No coordinate is out of range.

What a chunk holds:

- **Ground, with rounded walls everywhere.** The generator's cells are read as
  the **corners** of the tiles, which is what the tileset's corner Wang sets
  want, so every wall in every biome ends in an authored `_l` / `_tl` / `_tri`
  edge piece, turned by flip bits — dirt, water, sewage and the Infinite's
  **prism** (`prism_*_0.svg`). No wall is a square full tile facing open
  ground, except on the **circuit board**, which is square-edged as
  `computer.tmj` is: every trace a whole `computer_ground_green` tile (layer
  `wall`), or a `water_computer` tile (layer `computer_water`) where the
  generator laid a bus or a nest of outlines in water, about one 64-cell block
  in three — and in the sewers, which are
  built as `sewers.tmj` is: sewage over the whole floor (colliding), a
  `grate_c` deck on a `negate_collision` layer wherever all four of a tile's
  corners are walkway, and the grate set's `grate_l` / `grate_tr` /
  `grate_tli` railings round the decks. A corner pair the tileset has no
  piece for (two opposite corners) is opened in two passes that read only a
  few cells round it, so a chunk bakes the same whatever was baked beside it
  and meets its neighbours corner for corner. Microchips are props on the
  board. Like the page's world, not every pocket of ground is connected to the
  door.
- **Bridges.** Where the generator cut a crossing through a river of the
  plains or the desert, the river runs on under it and planks lie over it, as
  `garden.tmj` lays them: `bridge_r_0` at each bank and `bridge_c_0` /
  `bridge_c_1` between (turned for a crossing that runs down), on a topmost
  `bridge` layer with `negate_collision`, so the planks are the dry, walkable
  way across. A crossing that steps a row sideways is planked through the
  step. (The page draws its ocean crossings as floor, and so does the game.)
- **Biomes** — all of the page's: plains, desert, ocean, computer, the three ant
  nests (all three on the `dirt2` ground `ant_hell.tmj` and
  `termite_mound.tmj` use), the
  sewers' grate walkways, and the rainbow **Infinite**: open prism
  plains (`rainbow_c_0`..`11`, the hue turning along the diagonal) between prism
  crystal walls.
- **Area names.** Every section is an area with a name of its own, made from
  its key in its biome's own vocabulary — "Verdant Glade", "Coradell Reef",
  "The Dunes of Korvalen", "Thessa's Mainframe", "The Molten Furnace" — the
  same on every client and every bake. In the Infinite the caption under the
  minimap names the area the flower is standing in rather than the map.
- **Sections.** The biome layout is cut into zones about 32 tiles across, and
  each section — one biome in one zone — is **one spawn band at one
  difficulty**, a whole number from **0 to 130** read off one smooth field laid
  over the whole realm: fractal Perlin noise sampled at the zone
  (`GeneratedWorld::zoneDifficulty`). The ground rises and falls steadily —
  about half a tier from one zone to the next, in hills of hard ground about
  256 tiles apart with valleys of easy between, never common beside ultra —
  and each band is a blend of the two tiers either side of its difficulty, up
  to about 90% ultra and 10% super at the top. The rainbow **Infinite** sits a
  little harder than the ground beside it. Round the door the field eases down
  to common, so a flower walking in meets easy ground that climbs as it goes.
  Only the endless realm reads this
  field; drawn maps keep their own bands. A section grows its biome's mob
  group; the Infinite grows every group. The sections tile the ground, so every
  point is in exactly one band. The spawner makes a band of every section near
  a flower (`SpawnSystem::refreshEndlessZones`) and retires it, its slot reused,
  once nobody is near and none of its mobs is awake. **Supers here are as on a
  prestige twin** (`SpawnZone::supersAreStock`): the bands' everyday stock,
  never announced nor mourned, asleep when nobody is near, and never upgraded —
  no eternal rises there. The realm keeps one boss clock (its biome,
  `infinite`), and it hands out one apex only: the **Lurker**, in a **Jungle**
  section. A stand-in that exists only at apex (`min_rarity: apex`), with an
  apex `replace_chance` and a `replace_biomes` naming a section biome outright,
  claims that biome's sections (`SpawnSystem::endlessApexMob`): when the clock
  is ready, a super there may come out that stand-in at apex, as a biome's
  super comes out its apex, and an overdue clock places one in such a section.
  Every other section keeps no apex. A boss in the Infinite is announced with
  the name of the area it stands in, to everyone, rather than "somewhere".
  Unlike a twin, nothing is rolled a tier up. ALT on the minimap (a
  window of 3×3 chunks round the flower here) tints the sections.
- **One door**, `infinite`, on roomy plain, desert or reef ground nearest the
  generator's origin, filed under the picker tab **Infinite** with the rainbow
  backdrop (`ground/infinite.svg`). Bots are never sent there.

Its seed is in the manifest's bytes, so the content hash covers it; what it
bakes into is the generator's and the baker's code, so a change to either that
moves a single cell or tile bumps `worldgen::kWorldGenVersion`, which the hash
folds in. The entry takes a realm like any other, and with it the shipped
manifest fills every one of `kMaxWorldMaps` (36 today:
`cpp/shared/game/realm.h`), so the next (infinite-map) layer is refused by name,
with the fix in the message.

## A map is a Tiled map, in Tiled's idiom

There is no house format layered over Tiled's. A map has as many tile layers as
the author wants, drawn bottom to top in file order; it may name any number of
tilesets; tiles may be flipped and rotated; and the edge and corner art is
chosen by Tiled's **terrain (Wang) brushes**, not by a script of ours. Two
conventions carry the rest: one about the grid, which is checked on load rather
than assumed, and one about what a layer means.

**One Tiled pixel is one world unit.** The tile size is 256×256, which is
`kTileSize` in `cpp/shared/game/constants.h`, and it is the size the tile art is
drawn at, so a tile lands on its cell 1:1. Because they match, an object's
`x`/`y`/`width`/`height` in the file is already a world rectangle and nothing is
scaled on the way in. A map saved at a different tile size is refused rather
than guessed at — there is no scale factor that is right for the grid *and* the
objects. An infinite or non-orthogonal map is refused for the same reason.

**A layer's name is a note to the author; its `has_collision` is not.**
`background`, `water`, `dirt`, `castle` mean nothing to the game, there is no
layer that "is" the terrain, and nothing reads a layer by name. The one thing
the game does read off a layer is a custom boolean, `has_collision`, and that
boolean says whether the layer collides at all — see below. There is a second,
`negate_collision`, which says the layer *removes* collision; that is what the
bridge is. Otherwise the layers are drawn bottom to top and that is all they do.

### Flips

Tiled packs three flip bits into the top of a gid — horizontal `0x80000000`,
vertical `0x40000000`, anti-diagonal `0x20000000` — because one edge tile serves
all four rotations of itself. The reader carries them through per cell
(`kTileFlipHorizontal` / `Vertical` / `Diagonal`) and the renderer applies them
in **Tiled's order: the anti-diagonal flip first (transpose), then horizontal,
then vertical**. Any other order draws three of the four rotations wrong.

Collision goes through **the same transform, from the same function**
(`flix::tileOrientation`, in `cpp/shared/game/tiled_map.h`): a tile's collision
shapes are turned and mirrored exactly as its art is, so a rotated edge blocks
where the rotated picture draws. Deriving that transform twice is how collision
and art drift apart, so there is only one of it.

## Collision: the layer says *whether*, the tile says *where*

Two things decide collision, and they answer different questions.

**A layer's `has_collision` says whether this layer collides at all.** A tile
layer may carry one custom boolean in Tiled, under *Layer → Custom Properties*:

| property | meaning |
| --- | --- |
| `has_collision` | tiles painted on this layer block movement, in the shapes they draw |
| `negate_collision` | tiles painted on this layer *cancel* the collision the layers **below** contributed — see below |
| `minimap_solid` | the minimap paints this layer's tiles as wall (their own collision shapes), whatever the layer does to movement. For a fake wall: `garden.tmj`'s `secret_passage` is drawn dirt with no collision, and this keeps it off the minimap |

They are opposites. A layer carrying **both** says nothing coherent: negation
wins for that layer's cells, the layer blocks nothing of its own, and the load
report names the layer rather than quietly picking one.

**A tile's collision shapes say where inside its cell it blocks.** Those are the
shapes you draw in Tiled's *Tile Collision Editor* (select the tile in the
tileset, then *View → Tile Collision Editor*), and they are what the game
actually collides against:

```
blocked(point) <- the point is inside a collision SHAPE of the tile painted
                  on some layer with has_collision = true, placed at that
                  cell, turned by the cell's flip bits and scaled from the
                  tile's own image size onto the map's cell size
kind           <- the TOPMOST shape containing the point belongs to a tile
                  tagged `water` ? water : wall
else              ground
```

So a cell is **not** solid corner to corner just because something is painted on
it. `castle_l_0` draws its wall body across the left 130.5 of its 256-unit tile
and its collision rectangle is exactly that wide, so on a 256-unit cell the wall
face lands 130.5 units in — and a flower walks right up to the edge of the
drawn stone instead of stopping half a cell short of it. An edge tile has a
walkable rim; a diagonal tile has a diagonal you can slide along.

**A tile with no collision shapes blocks nothing, even on a colliding layer.**
That is Tiled's own semantic, and it is what makes the rule above usable: the
scenery tiles carry no shapes and so can sit on any layer at all. It also means
a structural tile nobody drew a shape for is a hole in a wall, so the loader
counts those cells and names the tiles on stderr at start-up. On `garden.tmj`
that count is zero.

Shape kinds Tiled can write are all read: a rectangle (with `rotation`), a
polygon (concave included — the authored dirt edges are), and an ellipse, which
is polygonised. A **polyline is an open shape and is not collision**: it is
skipped, with a warning naming the tile.

A layer with `has_collision` absent or false **never** blocks, whatever art it
holds, and whatever shapes its tiles carry; a map that sets it nowhere has no
walls at all.

### `negate_collision`: a layer that takes collision away

Tick `negate_collision` on a tile layer (again *Layer → Custom Properties*) and,
**where that layer has a tile**, the collision the layers *below* it contributed
is cancelled. That is what a bridge is: a deck painted over a river, which the
flower crosses on planks instead of swimming.

```
negated(cell) <- a layer with negate_collision = true has a tile here, and
                 that tile decks the cell:
                     no collision shapes at all   -> the WHOLE cell
                     shapes that cover the cell   -> the whole cell (same
                                                     thing, drawn out)
                     shapes covering only part    -> only that shape, and
                                                     only for point tests
                                                     (see the warning below)
kind          <- a negated cell is OPEN, with no shape left to be water: a
                 flower on a bridge over a river is on planks, and
                 `inWater()` is false.
```

**No shapes means the whole cell here — the opposite of what it means on a
colliding layer.** That asymmetry is deliberate, and it is the one thing about
this property worth remembering:

| the tile has no collision shapes | on `has_collision` | on `negate_collision` |
| --- | --- | --- |
| what it does | nothing at all | decks the whole cell |
| why | a wall-looking tile that does not block is nearly always a mistake, so the loader refuses to guess and counts the cells | a deck covers its square; that is what a deck *is*, and asking every bridge tile in the tileset to carry a hand-drawn 256-square rectangle would be ceremony, not safety |

**It reaches down, not everywhere.** The layers are a stack. A `negate_collision`
layer cancels what is *below* it and nothing above, so a wall layer added over a
bridge still blocks on it. `garden.tmj`'s `bridge` happens to be the topmost
layer, so today it cancels `water`, `dirt` and `castle` alike — but move it down
the layer panel and it will only cancel what it now sits over. **A deck placed
*under* the thing it meant to cancel does nothing at all**, which is the most
common way to get this wrong; the load report warns about exactly that.

**It reaches everything.** Negation is resolved once, when the map loads — the
cancelled shapes are never filed in the first place — so the coarse grid, the
shapes, the minimap, the bots' flow field, spawn placement, the wire and every
query agree without any of them knowing negation exists. A bridge reads as a
walkable channel straight across the river on the minimap, and the water either
side of it still blocks.

**A deck tile that carries its own shapes.** Drawing Tiled's whole-tile
rectangle on the bridge tile is fine — it means the same whole-cell deck and is
treated identically. A shape covering only *part* of the cell is the one case
this cannot resolve: cancelling half a cell means subtracting one authored ring
from another, which the loader does not do. Such a tile cancels only the point
tests over its own shape; the coarse grid keeps the cell blocked, so the
minimap, the flow field and the swept tests still see the blocker and a body may
not be able to stand on the plank at all. The loader warns, with the count, and
the fix is one click: give the deck tile a whole-tile shape, or no shape.

**The worked example.** `garden.tmj`'s `bridge` layer is 14 cells at row
`y = 123`, `x = 83…96`, painted with `bridge_c_0`, `bridge_r_0` and
`bridge_c_1`. None of those three tiles carries a collision shape, and under
every one of them is the `water` layer with `water_tl_0` / `water_l_0` /
`water_tri_0` / `water_c_0`, each of which does. So the river blocks everywhere
except those 14 cells, where the deck cancels it: a flower walks the run end to
end, is dry the whole way (`inWater()` is false on the deck), and is stopped one
cell north and one cell south of it, where the river (and, at the west end, the
dirt bank) still blocks.

The load report says what it resolved to — the negating layers by name, and how
many of each layer's painted cells it actually opened:

```
[map] data/garden.tmj: collision from water, dirt, castle; negated by bridge
(14 of 14 cells cleared); scenery background; 8141 solid, 8243 open cells;
93 shape sets over 8141 shaped cells, 14 cells decked over
```

`14 of 14` is the number to read after ticking the box. It counts cells where
something was **cancelled**, never cells that merely held something, so a deck
over dry land reads `0 of 14` and earns a warning:

```
[map] WARNING data/garden.tmj: layer "bridge" has "negate_collision" set but
cancels no collision in any of its 14 painted cells; negation only reaches the
layers BELOW it, so check it is not under what it means to cancel
```

A deck tile with a part-cell shape is counted apart (`0 of 1 cells cleared, 1
partial`) and warned about in its own line, because it is the half-supported
case above.

### The coarse grid, which is still per cell

Beside the exact shapes the engine keeps a one-value-per-cell grid, `Open` or
`Solid`, meaning *"some shape in this cell blocks"* and nothing more — it has no
wall or water kinds. It is what the bots' flow field
walks, what spawn placement rejects conservatively, the fast reject before any
shape test, and the only collision that goes over the wire. It over-states walls
— a cell with a sliver of wall in it reads as solid — which is the safe
direction for all three of those. Anything that asks about a POINT (`blocked`,
`inWater`, the push-out, the segment tests, line of sight) goes to the shapes
and is exact.

The **minimap is not one of them**. It draws the rings themselves
(`Terrain::collisionRingsAt`), because the coarse grid's over-statement is not
safe in a picture: a third of this map's solid cells are only partly solid, and
a corridor that runs between two of them is painted shut — the minimap would
show a wall where the player can walk, and hide the way through. It falls back
to filling a cell's square only where there are no shapes to draw, which is the
same cell-wide solid `blocked()` itself falls back to there.

A client whose content directory has no map for the realm it is in falls back to
whole-cell collision from that wire grid. It believes in more wall than there
is, never less, which is the harmless way to be wrong.

**Why the split.** *Whether* is a layer property because a layer is a thing the
author can see, name and toggle, and paints a whole region of wall in one go.
Whether used to be a `solid` boolean on each tile, and a Wang brush is exactly
the thing that defeats that: a brush paints a family's centre, edge and corner
tiles interchangeably, so one corner tile nobody remembered to tag was a hole in
a wall that no amount of repainting would close, and finding it meant walking
into it. A layer has one switch and the author has already decided which layer
the walls go on.

*Where* is a tile property because it is a property of the drawing: the same
`castle_l_0` blocks the same shape wherever it is painted, and the shape is
already sitting in the tileset next to the picture it belongs to. The two
questions do not fail the same way either — forgetting the layer switch makes a
whole region walkable and is obvious the moment you walk it, while a missing
tile shape is one tile's worth of hole, which is why the loader counts those and
names them.

The cost used to be that **stacking did not subtract**: a tile painted on top of
a colliding cell added its own shapes and could never take the cell's existing
ones away, so opening a hole through a colliding layer meant erasing the cell on
that layer with the brush's eraser. That is still how you delete a wall — and it
is still the right tool when what you want is *no wall there*. What a layer
**can** now do is cancel the wall while keeping the art: `negate_collision`,
next.

Only two tile values ever come out of the reader — open and solid — and that is
all the engine's `Tile` enum holds. Water blocks movement like any other shape
on a colliding layer; what makes it water is the shape, below.

### The tileset's `water`, which is a kind and not a verdict

A tile in `tileset.tsj` may carry a `water` boolean. It answers **what kind of
blocker this tile's shapes are**, never **whether they block**, and it stays on
the shapes — the coarse grid never hears of it:

| property | meaning |
| --- | --- |
| `water` | where a colliding layer paints this tile, its shapes are water rather than wall; the topmost shape over a point names the kind |
| `covers_everything` | a drawing hint, not collision: see below |

The difference is visible rather than physical — the minimap paints a water
shape its own colour, and `Terrain::inWater()` is what anything asking "is this
thing in the drink" reads — because water already blocked before any of this.
Tagging a tile `water` and painting it on a non-colliding layer produces plain
ground: the kind is only ever asked about a shape that already blocks.

With `solid` gone there is nothing left in the tileset that can contradict the
engine: `water` is a label on a decision the layer already made.

### What is tagged today

`tileset.tsj`'s tiles carry two tags between them:

| tag | tiles |
| --- | --- |
| `water` | `ocean_c_0`…`ocean_c_3`, `water_c_0`, `water_l_0`, `water_tl_0`, `water_tri_0`, `sewage_c_0`, `sewage_l_0`, `sewage_tl_0`, `sewage_tri_0` — 12 |
| `covers_everything` | the full-square centre tiles: `desert_c_0`…`desert_c_4`, `grass_c_0`…`grass_c_3`, `ocean_c_0`…`ocean_c_3`, `pvp_c_0`…`pvp_c_3`, `castle_c_0`, `dirt_c_0`, `dirt2_c_0`, `dirt2_c_1`, `water_c_0`, `sewage_c_0` — 23 |

Everything else is untagged, which costs nothing: an untagged tile whose shapes
block is a wall like any other. Note that `water` is asked about the tile whose
SHAPE contains the point, so a bridge drawn over a pond reads as a bridge where
its own shape covers — and a bridge on a `negate_collision` layer is not water
at all, because there is nothing left in that cell to be water.

`garden.tmj` puts its layers to work as `background` (no collision) under
`water`, `dirt` and `castle` (all three colliding), with `bridge` on top of them
negating. Roughly half its cells hold something that blocks — but because
collision is the authored shapes rather than the cells, rather less of the map
is actually solid than the cell count suggests, and a good share of the cells
the coarse grid calls wall have walkable ground inside them. That difference is
the edge tiles, and it is what a player feels as walking along a wall rather
than along a staircase. Read the counts off your own start-up line rather than
off this one, which is only what the map happened to say the day it was written:

```
[map] data/garden.tmj: collision from water, dirt, castle; negated by bridge
(14 of 14 cells cleared); scenery background; 8141 solid, 8243 open cells;
93 shape sets over 8141 shaped cells, 14 cells decked over
```

A second line appears when a collision shape reaches outside the tile it was
drawn on — which the shipped tileset does, by a third of a world unit, from one
polygon vertex at x = −0.333 on `water_tl_0` and `sewage_tl_0`:

```
[map] data/garden.tmj: a collision shape reaches 0.333 world units outside its
own tile; it still blocks, in every cell it reaches, but check it was meant
```

That is legal — a shape is filed in every cell it touches, so it collides there
and the coarse grid marks those cells too — but it is nearly always a slip of
the mouse in the Tile Collision Editor, and nothing in Tiled shows it, so it is
reported.

### `covers_everything`

A tile with `covers_everything` fills its whole 256-unit square opaquely, so
nothing painted under it can show through. The renderer uses it to stop drawing
a cell's stack early. It is a drawing hint and nothing about the game depends on
it; a tile that claims it wrongly shows as art missing under a translucent edge,
never as a collision bug.

## The object layers

Annotations are grouped by kind, one Tiled object layer each, so a set can be
hidden while another is worked on. **These four layer names are read**, unlike
the tile layers':

| layer | holds |
| --- | --- |
| `spawns` | mob bands and mob regions — **polygons** |
| `player_spawns` | doors: where a player arrives — rectangles |
| `teleporters` | pads: where a player leaves — points |
| `npcs` | NPCs: who stands where — points, or areas they stand somewhere in |

The game never sees the grouping beyond the kind: every reader filters by kind
before it looks at order, so only the order *within* a layer is observable, and
that is preserved.

An object's **Class** (Tiled's *Class* field; *Type* in older Tiled) may be left
empty, or set to its kind (`spawn`, `player_spawn`, `teleporter`, `npc`) or to
its layer's name (`npcs` on the `npcs` layer, say). Any other class is an object
on the wrong layer: it is skipped, and the load says so on stderr.

### `spawns` — bands and regions

A `spawn` object answers up to two independent questions, and which properties
it carries decides which kind of object it is:

| property | meaning |
| --- | --- |
| `difficulty` | **how dangerous** this ground is, a number from 0 up, or `-1` for the random spread. Makes this a **band**. |
| `mobs` | the **distribution**: what actually appears here |
| `singular` | a bool. This band holds **exactly one mob**, however large it is drawn. Bands only. |
| `respawnSeconds` | a number. How long a mob killed **where a player can see it** waits before its replacement appears, instead of the usual 1–4 s roll. `0.5` makes a band breed. Bands only. |

- A shape with `difficulty` is a **band**. It owns a population of its own,
  stocked to a density scaled by the outline's area. **Bands are the only thing
  that spawns anything.** This is where the map's difficulty progression lives.
- A shape with only `mobs` is a **region**: it says what grows on this ground
  and owns nothing. It spawns nothing by itself — a band standing on it that
  named no `mobs` asks it *what* to grow, and that is all it does.

> **If there is no band, there are no mobs.** Ground no band covers grows
> nothing, ever, and a map with no band on it is empty. That is the rule, not a
> bug: the author draws where the mobs are. A region drawn over unbanded ground
> is still empty ground — it answers a question nothing is asking. The map's
> load line says so out loud when it happens:
>
> ```
> [map] sketch: 64x64 tiles, biome "sketch", mobs "sketch", NO SPAWN BANDS --
> no mobs will spawn on this map, 1 region, 3 art files, 2 layers, doors: main
> ```
>
> **What still appears regardless**, because none of it is ground being filled:
>
> - A **child of a mob a band placed** — a nest's escorts and waves, a
>   centipede's body segments. Escorts climb out of their parent's middle and
>   segments trail behind the head, and either legitimately ends up over the
>   band's edge on ground nothing fills. They are not spawned *on* unbanded
>   ground, they are spawned *by* something standing inside a band, so they are
>   deliberately not gated.
> - **Pets, admin spawn commands and the drop/loot system**, none of which ask
>   the ground anything.
> - **The PVP arena and the daily maze**, the two realms that are not authored
>   maps at all: they are generated, they carry no object layer to draw a band
>   on, and `cpp/server/systems/mode_spawning.h` populates each of them whole on
>   its own terms. "No band, no mobs" is a rule about map ground, and those two
>   are deliberately exempt from it.
> - **A dungeon's brood.** A `copies` map such as `termite_mound.tmj` is
>   authored but carries no band, so its load line says `NO SPAWN BANDS`, and
>   that is right: the nest that claims a copy fills it with the brood listed
>   in the `dungeon` block of its `data/mobs.json` entry, spread over the doors
>   that block names (`cpp/server/systems/dungeons.cpp`).

A band with `difficulty: 0` is still a band — it owns its population and grows
commons. It is the *presence* of the property that makes it one, not its value.

#### `singular` — one mob, not a population

A band's population is its **area** times a density, which is the right rule
for ground and the wrong one for a creature there is meant to be *one* of. Tick
`singular` and the band's target is **1**, whatever its area:

```
difficulty = 105
mobs       = queen_ant
singular   = true
```

Draw it over everywhere the queen may be. The size now buys **reach, not
numbers**: one queen, placed somewhere inside the outline, and when she is
killed the replacement is rolled over the **whole outline** again rather than
handed back within about 900 units of the corpse the way an ordinary band's
population is. That is the difference between a hunt across the hell and a farm
at one coordinate.

A singular band is deliberately **invisible to both rarity overlays** — the
minimap's while ALT is held and the world one — because it claims a district
while stocking one mob, and tinting the district in that mob's tier would both
promise a district's worth of ultras and bury every real band under it. The
bots skip it as a hunting ground for the same reason: it is one creature's
range, not ground that grows anything. It is still counted in the map's load
line, with how many of the map's bands are singular said separately:

```
[map] ant_hell: 128x128 tiles, biome "ant_hell", mobs "ant_hell", 15 bands
difficulty 0 (common)..130 (ultra), 2 singular, 0 regions, ...
```

`singular` on a shape with no `difficulty` does nothing — a region owns no
population to cap — and the loader says so on stderr rather than ignoring it.

The two have different shapes on purpose: danger runs in bands along a
coastline, while "this is the desert" covers a quarter of the map.

Bands are **polygons**. Draw one with Tiled's polygon tool and it can follow a
coastline or a canyon; a rectangle over the same ground either spills mobs onto
the next tier's territory or leaves a wedge of its own permanently empty. Every
broadphase question still goes to the bounding box — is this zone near a
viewport, is it worth looking at — and only three go to the outline: is this
point inside, how large is it, where inside should this mob go. **The boundary
is inside**, as it was when these were rectangles. A rectangle object still
loads and stays a rectangle.

#### `difficulty` — which number is which rarity

One open-ended number, and it buys a *mixture* of two adjacent tiers rather than
one tier outright. That is why it replaced a band naming a tier (`spawnType:
rare`): a tier name can only ever say one of ten things, and it cannot say
"mostly ultras with the odd super in them" at all.

The number is read through four anchors — 0 is fully common, 100 is ultra with a
two-per-cent chance of super, 200 is fully super, 300 is eternal with a
five-per-cent chance of apex — and it is linear between them. Past 300 it keeps
the last segment's slope toward apex rather than capping, so a bigger number
always means at least as dangerous.

**Whole tiers.** On the curve, these difficulties are one rarity and nothing
else:

| difficulty | rarity |
| ---: | --- |
| 0 | common |
| 16.6 | uncommon |
| 33.2 | rare |
| 49.8 | epic |
| 66.4 | legendary |
| 83.1 | mythic |
| 99.7 | ultra |
| 200 | super |
| 295.2 | eternal |
| 390.5 | apex |

**Everything else is a blend**, including three of the four anchors themselves:

| difficulty | spawns |
| ---: | --- |
| 10 | 39.8% common, 60.2% uncommon |
| 25 | 49.5% uncommon, 50.5% rare |
| 50 | 99% epic, 1% legendary |
| 75 | 48.5% legendary, 51.5% mythic |
| **100** | **98% ultra, 2% super** |
| 150 | 49% ultra, 51% super |
| **200** | **100% super** |
| 250 | 47.5% super, 52.5% eternal |
| **300** | **95% eternal, 5% apex** |
| 350 | 42.5% eternal, 57.5% apex |
| 390.5 and up | 100% apex |

The ladder is deliberately not evenly spaced: the first seven rarities fit in
the first hundred points and the last three take the next three hundred. The
early climb is short and the top of it is long, which is what the four anchors
say.

**A band grows nothing above super, though.** Its roll is stopped there, and a
wild eternal or apex is a super that its biome's boss clock upgraded
(`cpp/server/systems/spawning.h`): while a clock is ready, each super the
biome's bands spawn has a one-in-ten chance of coming out at that tier, which
starts the clock again — twenty minutes for an eternal, two hours for an apex —
and a biome holds at most one of each alive. So past 200 the curve describes
the ground (the minimap, the load line and the bots read it), not what the band
rolls.

Luck is the only thing that moves a band's roll off the curve, and it only moves
it up — every point of luck above neutral adds a hundredth of a tier, a
percentage point of the tier above. A band belongs to nobody's screen, so its
rolls are charged to the flower nearest its centre in its realm, or to neutral
luck when that realm is empty. There is no downward drift: a difficulty-0 band
is fully common for everyone, always.

#### `difficulty: -1` — the random band

One value is not a point on that curve at all. **`-1` means "don't grade this
ground": roll the whole natural spread here**, common through mythic side by
side, with no progression across the shape.

| rarity | share |
| --- | ---: |
| common | 40% |
| uncommon | 30% |
| rare | 15% |
| epic | 10% |
| legendary | 4% |
| mythic | 1% |

That table is `kNaturalRaritySpread` in `cpp/shared/game/difficulty.h`, copied
from the TypeScript server's `ENEMY_TIERS` — what every ambient mob there rolled
when it was *not* standing in a spawn zone — so a `-1` band is the old unbanded
world, drawn as a shape. Luck works on it exactly as it does on the curve: a
hundredth of a tier per point above neutral, here spent as that much chance of
one tier up.

Ultra and above are **not** in the spread; luck can lift one of its mythics to
an ultra, and nothing further. A boss is something a band asks for by
difficulty; random ground never hands one out.

Two consequences worth knowing before drawing one:

- **The engine never *infers* a random band as beginner ground.** Its spread
  reaches mythic, so a bot's birthplace and the fallback a door-less map uses
  both refuse it, exactly as they refuse anything at difficulty 16.6 or above —
  the sentinel being numerically *below* zero does not make it safe. **A door
  you actually drew inside one still stands**, though: that rectangle in that
  band is two deliberate statements, and `hel`'s door is exactly that.
- **Anything that has to paint one colour on it** — the minimap, the world's
  rarity overlay, a bot sizing up where to farm — reads the spread's *average*
  (tier 1.11, a shade past uncommon). That is an appraisal, not what it rolls.
  The load line counts random bands apart instead: `hel` reports
  `1 band, all random (common..mythic)`.

`hel.tmj` is the map drawn this way: one band over the whole thing, `-1`.

The curve lives in exactly one place, `cpp/shared/game/difficulty.h`. Its anchor
table is the design statement; move it and every number in this section moves
with it, including the threshold that keeps a door off dangerous ground. That
threshold is **tier 1 — difficulty 16.6**, the top of pure uncommon: the last
difficulty whose blend cannot contain a rare at all. Not tier 2, which is where
the ground is *entirely* rare and which would have called a band that rolls rare
98.7% of the time (difficulty 33) safe for a level-one flower. Derived from the
curve rather than written down twice.

**What the shipped map says today.** `garden.tmj`'s bands run from 0, on the
ground the `garden` door stands on, up to 100. Most name the map's own `garden`
roster and the rest a distribution of their own (such as
`ladybug 95% garden 5%` or `ant_hell 50% ant_hole 50%`), and one region
(`bee 95% garden 5%`) is drawn among them. Everything outside the bands is empty
ground. The author moves and renumbers them as the map is balanced, so the count
below is whatever the file said the day this was written; the start-up line is
the thing to read:

```
[map] garden: 128x128 tiles, biome "garden", mobs "garden", 26 bands difficulty
0 (common)..100 (ultra), 1 region, 81 art files, 5 layers, doors: garden
```

### `player_spawns` — doors

A door is where a player arrives: from the title screen's picker, from a
teleporter, or on respawn.

| property | meaning |
| --- | --- |
| `spawnId` | what a teleporter or a saved preference names this door by. Unique within its map; the picker offers it bare while no other map has a door of that id, and as `<map id>:<spawn id>` once one does |
| `label` | what the picker's button says. Empty falls back to the id, title cased |
| `color` | the button's colour: `#rrggbb`, or the `#aarrggbb` Tiled's colour picker writes (the alpha is dropped) |
| `order` | where the button sits in its row; ties break by map order |
| `backdrop` | the artwork tiled behind the picker while this button is chosen, by file name. Empty falls back to the spawn id, so a door called `desert` gets `desert.svg` |
| `biome` | which tab of the picker files this door. Empty falls back to the map's `biome`, then to the map's id |
| `pickable` | whether the title screen **offers** this door. Default `true` |

**A door needs no properties at all.** Three places an author might have put the
id are tried in order, so a door drawn with Tiled's default fields still works:

1. the `spawnId` property, or the object's **name** (Tiled's name field);
2. a slug of the `label` — lower-cased, every run of punctuation or space
   collapsed to one underscore, so `"Garden"` becomes `garden`;
3. the **map's id**, which every map has.

That is why the one nameless door in `garden.tmj`, whose only distinguishing
property is `label: "Garden"`, is the pickable door `garden`.

Only a map with several unnamed doors can now collide, and that shows up as a
duplicate id rather than as a door that silently vanished.

`pickable` is the main-area rule: a biome's sublevels are entered from inside
the game (through a pad, or a dungeon's nest), so their doors are arrival
points and nothing more, and only the main area's door is a button. A
non-pickable door is still joinable — by an admin, by name.

### `teleporters` — pads

A pad is a **point**. The usual way to wire one is in pairs, by name:

| property | meaning |
| --- | --- |
| `id` | this pad's name, which another pad's `to` aims at. Falls back to the object's name |
| `to` | the `id` of the pad this one leads to, on this map or any other. Write `<map id>:<pad id>` if a bare id is used on more than one map |

Two more properties set how a pad looks, as florr's own warps do:

| property | meaning |
| --- | --- |
| `color` | the portal's colour, a Tiled colour (`#AARRGGBB`, alpha ignored). White when left out |
| `radius` | the portal's size in world units; 100 when left out. The pad's pull (150 at the default) and the reach it takes a flower from (60) grow with it in proportion |

A flower that goes through a pad comes out on the pad its `to` names, so a
two-way portal is two pads that name each other (`ah_portal_garden` ↔
`ah_portal_ant_hell`). The pad it comes out on does nothing until the flower
steps off it, so a player who stands still is not sent straight back. A pad
with an `id` and no `to` is a one-way exit. The server reports a `to` that
names no pad when it loads the maps.

The older properties still work, and `targetMap` wins over `to`:

| property | meaning |
| --- | --- |
| `targetMap` | the id of the map this pad leads to |
| `targetSpawn` | the door in that map to arrive at. Empty means its default |
| `teleportToX`, `teleportToY` | an explicit arrival point in the target map's coordinates, for a pad that wants somewhere no door covers. `targetSpawn` wins when both are given |

A pad naming no map is scenery: it charges up and goes nowhere, and that is
reported at load rather than at the moment a player stands on it. Stepping
through one is a `RealmChange`, because each map is its own coordinate space —
as is a respawn that crosses maps.

### `npcs` — NPCs

An `npc` object stands one NPC in the world, where it is drawn:

| property | meaning |
| --- | --- |
| `npc` | **which** NPC: the mobs.json id of a mob that has an `npc` block — `oracle`, `trader`, `titan`, `assembler`, `target_dummy` |
| `rarity` | the tier it stands at: its size, the pool on its plate and the tier the plate names. `common` when left out; spelled like mobs.json's tiers, in any case. An NPC may stand at `universal`, which sizes it as apex. `all` stands one NPC of **every** ladder tier, common through apex, from the one object — never two of a tier |

Drawn as a **point**, the NPC stands on it. Drawn as a **rectangle or
polygon**, it stands somewhere inside the shape instead: the server picks a
spot on open, dry ground — its body clear of the walls when it can find one —
each time it puts the NPC down, so after a restart it is somewhere else. Such
an area gets no dot on the minimap, as it has no one spot to mark.

An NPC is a mob's artwork, size and tier standing in the world without being a
mob: nothing that hunts, farms or recycles mobs sees it, flowers cannot walk
through it, and its health bar is drawn **invulnerable** — full, in the yellow
a flower's bar turns under spawn protection, because its pool never moves. An
NPC whose mob flies like a bee (`bee_ai`, as the oracle's does) cruises about
its point the way a bee does, on a leash that turns it back a little over 250
units out, and looks where it is flying; any other stands still and turns to
watch the nearest flower. Which side it is on is the mob's business, in its mobs.json `npc` block:

| `npc` block | side | what hits it |
| --- | --- | --- |
| `{ "service": "oracle" }` | the players' (the default) | nothing — every hit is refused |
| `{ "service": "trader" }` | the players' | nothing — every hit is refused |
| `{ "service": "titan", "petals": [...] }` | the players' | nothing — every hit is refused. It wears `petals` as a ring that orbits it as a flower's does (at `petalRarity`, universal by default), and the ring and its body hit mobs |
| `{ "service": "assembler", "still": true, "recipes": [...] }` | the players' | nothing — every hit is refused. `still` holds it completely still: it never cruises and never turns, facing east where it was put down |
| `{ "team": "hostile" }` | the hostiles' | every hit a flower lands: it flashes, it is numbered and a dummy counts its DPS — each viewer's own hits only — and it loses nothing. It hits back as its mob does: a flower touching it is bumped and bitten, and a petal striking it pays for the hit out of its own health |

The server keeps one standing on every object here — at start-up, and again on
the next tick if anything removed it. Draw it as a **point** (Tiled's *Insert
Point*) where its middle should be — for a cruiser, the middle of where it
flies. An NPC meets walls as a point, as its mob does, so the server only moves
its centre off a wall; the room its body needs is the author's to leave. The
load line lists every NPC a map places (`npcs: oracle`), and an `npc` that is
not in mobs.json, or has no `npc` block, is reported and nothing stands there.

What a service does is the mob's business too: `oracle` turns the craft panel
of any flower within reach of it into a guaranteed craft at a fixed price
(`oracleCraftCost` in `cpp/shared/game/rarity.h`) — one upgrade per craft,
and one craft per account every 30 minutes (held in server memory, so a
restart clears every wait). `trader` turns it into the trade panel: one petal
for one `coin` of the same tier, any petal whose petals.json entry does not say
`"tradable": false`, one trade per account every 24 hours (held in server
memory the same way). `titan` turns it into the universal forge: five apex
petals of one kind for one universal of it, which lasts until another player
forges the same petal — then every other account's universal of it is taken
and refunded at four apex apiece. `assembler` turns it into the assemble
window. Each assembler offers ONE of its block's `recipes`, rolled when it is
put down (as florr's assemblers each offer one): `{ "from": ["mimic", "ram"],
"to": "sawblade" }` takes one of each petal in `from` for one `to`, and a
stack may carry a count — `{ "from": [{ "petal": "honey", "count": 3 }],
"to": "wax" }` — and `to` may list several. Every petal is at the ASSEMBLER's
tier, and the recipe runs as many times over as the player asks, with no roll
and no wait. The shipped list is the user's mimic + RAM and every one of
florr's own recipes whose petals all exist here. `still` (any NPC's block) holds
it completely still: no cruise whatever its mob's `bee_ai`, and no turning to
watch a flower. The same mob is still an
ordinary enemy to `spawn oracle <rarity>` on the admin console; `spawn_npc
<mob> [rarity] [players|hostile|neutral]` stands the NPC where the admin is,
which is how the maze and the arena — which have no map to draw on — get one.
The console takes ANY mob, not just one with an `npc` block: the side comes from
the command when it names one, else from the block, else the players' (what an
empty block means). A map is stricter, and only places mobs that have a block.

`ocean.tmj` places one common oracle, `desert.tmj` one common trader on
the open ground west of its door, and `jungle.tmj` one universal titan out in
its far south-east, clear of the target dummies. The titan needs the room: it
is some fourteen hundred units across, its ring orbits forty past its edge, and
it cruises about its point as the oracle does — meeting walls with its centre
only — so give it a clear circle of about a thousand units' radius round its
point. `computer.tmj` draws one `assemblers` area over the whole map with
`rarity: all`: one assembler of each tier, common through apex, each wherever
the server puts it.

## The map's own properties

Set these in Tiled under *Map → Map Properties → Custom Properties*.

| property | meaning | default |
| --- | --- | --- |
| `displayName` | the caption under the minimap | the map's id |
| `biome` | which tab of the spawn picker this map's doors file under | **the map's id** |
| `defaultMobGroup` | the mob group a band with no `mobs` of its own, and no region under it, spawns from | **`biome`** |
| `minimap` | `false` hides the minimap on this map (florr's own property, and its default) | `true` |
| `darkness` | a colour (Tiled's *color* type) that makes the map dark: everywhere but round what gives off light (flowers, pets, emissive petals, drops and mobs) the world is shaded down toward it and nothing on the ground is drawn. florr's pyramid uses `#120d00` | none: lit |

Both defaults exist so that a one-biome map does not have to say its own name
three times. `garden.tmj` declares none of them and is therefore the map
`garden`, in biome `garden`, growing `garden` mobs.

`pyramid.tmj` is the one map written by a program rather than drawn:
`node scripts/generate-pyramid-map.js` lays its maze out with rrolf's maze
generator and writes the file. It is an ordinary Tiled map afterwards and can
be edited as one, but running the script again replaces it. It is also the map
that sets `minimap: false` and a `darkness`.

There is deliberately **no map-wide difficulty**. There used to be a
`defaultDifficulty` property, for "how dangerous the ground no band covers is",
and it was read by exactly one thing: the per-viewer density fill that stocked
that ground. That fill is gone, so no mob is ever rolled against such a number
and the property configured nothing. Difficulty belongs to a band.

## Mob groups

A distribution row is a **name and a weight**:

```
mobs = garden 50% hornet 50%
mobs = ocean 20% jellyfish 80%
mobs = hornet
```

The name is a **mob group** when `data/mobs.json` defines one by that name, and a
**mob id** otherwise; groups win, so naming a group is never ambiguous. The
groups are names such as `garden`, `ocean`, `ant_hell` and `fire_ant_hell`, and
there is no separate list of them: they are the union of the names the mobs
claim:

```json
"groups": ["garden", "jungle"]           // in both, at spawn_weight
"groups": {"garden": 1, "jungle": 0.4}   // weighted per group
```

A weight of zero is meaningful and kept: a centipede's body segments belong to
the garden — tools should say so — but are only ever spawned by the head.

Weights are relative and need not sum to 100: `ocean 1 jellyfish 4` is the same
distribution as `ocean 20% jellyfish 80%`. Commas, percent signs, `=` and
newlines are all just separators. A bare name takes weight 1. A name the content
does not define is reported once on stderr rather than silently spawning nothing
forever.

Whether a name is a group or a mob is resolved **by the spawner**, once, when
it builds its bands out of the maps and the content, never here: the map layer
has no view of the content registry and must not grow one. Resolving it in the
map layer is what made the old nine hard-coded section presets impossible to add
to.

Naming a mob directly also bypasses the group's exclusions, which is the only
way a band grows a `neverAmbient` mob.

## Art and staging

The build stages this directory **flat, by bare file name**, into the staged
content directory (`<build>/data`, embedded as `/data` in the wasm builds; see
`cpp/CMakeLists.txt`), alongside the JSON from the repository's `data/`. That
flatness is what makes the references inside the files resolve: a map names its
tilesets as siblings, a tileset names its art under `tiles/`, and the client's
sprite cache looks a tile's art up by bare name. `maps/tileset.tsj` and
`maps/tiles/grass_c_0.svg` both land directly in that directory.

The maps, the tilesets and `maps.json` are staged **minified**: the whitespace
Tiled writes between tokens is removed, which halves them, and every token is
left as written. Save them however Tiled likes. A map that does not parse fails
the build, with the line and column in the file you edited.

- The **maps** come out of `maps.json`, never globbed.
- The **tilesets** are read out of the maps at configure time, so a map that
  starts naming a second `.tsj` stages it on the next build.
- The **tile art** and the **ground art** are globbed, because the tileset — not
  a list anyone maintains — decides what exists. So an `.svg` in `tiles/` that
  no tileset names yet still ships.

So **adding a tile is two things**: drop a `.svg` in `tiles/`, add a tile to
`tileset.tsj` in Tiled (and tag it `water` if that is what it is). Nothing is
generated and nothing is regenerated. Whether it blocks is decided later, by
which layer it gets painted on.

Art files are 256×256, which is the grid size (`tilerendersize: grid`), but
matching it is a convenience rather than a rule: `SvgDocument::renderFitted`
maps a viewBox into whatever box it is handed, so the client fits every tile to
its 256-unit cell whatever the art's own dimensions say. **Collision** is fitted the
same way and from the same number — each tile's shapes are read in **that tile's
own image size** and scaled onto the cell — so a tile of any size may be added
without touching anything that already exists. That matters because `tileset.tsj`
is an image collection (`"columns": 0`), and for one of those Tiled rewrites the
tileset-level `tilewidth`/`tileheight` to the size of the *largest* image in it:
reading shapes in that space would silently rescale every shape in the game the
first time a bigger tile arrived. The tileset's own size is used only for a
spritesheet tileset, whose tiles have no image of their own. A file the tileset names
but the directory lacks is one warning in the client, not a failure — the cell
simply does not draw. Outside the map is black void, which the camera shows when a
flower is near an edge.

The nine `ground/*.svg` are **no longer map data**: a map's own bottom layer is
its ground now. They are still staged because the title screen paints its
backdrop with them, by bare name. A biome may name a tile instead: the
pyramid's backdrop is its own floor, `pyramid_floor_c_0.svg`. It could not be a
`ground/pyramid.svg`, because everything is staged into one flat directory and
that name is already `tiles/pyramid.svg`'s -- one file would silently replace
the other.

## Layer data format

Save with **CSV or uncompressed** layer data (*Map → Map Properties → Tile Layer
Format*). The reader takes a plain array or uncompressed base64; it deliberately
does not decompress, because adding zlib to the shared library for a map file
would put a decompressor in the wasm build too. A compressed or chunked
(infinite-map) layer is refused by name, with the fix in the message.

## What is not here any more

The **old generated-map machinery is gone** (the `generated` manifest entry
above is new and unrelated: it bakes Tiled chunks as they are walked, with the
authored tiles). There used to be a tile-art generator
(`scripts/lib/tileArt.js`, `scripts/tileArt/*`), an edge-mask solver that chose
a `wall_edge_<sides>` variant for every cell (`scripts/edgeTiles.js`), a biome
map generator (`scripts/generateBiomeMaps.js`), a converter from the retired
`MapData` literal (`scripts/mapToTiled.js`) and the two palettes those wrote
(`terrain.tsj`, `ground.tsj`). Tiled's Wang brushes do the edge work now, and
the author draws the art, so all of it has been deleted along with the engine's
tile-skin and edge-mask system. The TypeScript server's compiled copy of the old
map (`src/map_bundle.ts`, from `scripts/encodeMap.js`) went with the TypeScript
tree; nothing in the C++ engine read it.

`maps_old/` is the author's archive of the 47 generated maps this replaced,
tracked in git on purpose. Nothing stages it and nothing reads it. Leave it
alone.

**Zone rarities are gone**, and with them the machinery that hung off them: a
band naming `spawnType: rare`, the per-section "natural" rarity spread the
density fill used to roll, the one-tier drift that nudged every spawn up or down
on a die roll, the one-in-a-hundred super an ultra band used to produce, and the
boss pass — the pass that kept exactly one ultra alive in the world and one
super per section and placed them by hand. That pass cannot coexist with a scale
on which a difficulty-100 band is *full* of ultras, so on this scale an ultra or
a super comes from the ground it stands on, and an eternal or an apex from a super
its biome's clock upgraded (see `difficulty` above). What survives is the
announcement: a super, eternal or apex spawning is still worth telling the server
about — except a super on ground where more than 3% of spawns come out a boss
(`kQuietBossChance`), which is that band's stock and spawns and dies without a
line in chat. A difficulty-100 band (2%) still announces its supers; anything
past about 101 does not. Eternals and apexes announce wherever they stand.

## What guards this

Every name below is a test in `cpp/tests`, with what it pins written after it.
The list was checked against the files rather than remembered, so a name that
has drifted is a bug in one of the two. The only exception is a name introduced
as a *former* name — "(it replaced …)", "(formerly …)" — which is deliberately
a test that no longer exists, kept so that someone searching for the old
behaviour finds where it went.

**The collision rule — `cpp/tests/tiled_map_tests.cpp`** (the reader: which
shapes a cell ends up with)

- `collision_is_the_layers_and_the_topmost_blocker_names_the_kind` — a
  colliding layer's tile over a non-colliding one, and which of the stack names
  wall or water.
- `a_layer_that_does_not_collide_never_blocks_whatever_it_holds` — the same
  castle-and-water painting on `has_collision: false` and on a layer with no
  such property, blocking nothing either way, and still drawing.
- `an_empty_cell_on_a_colliding_layer_is_still_ground`.
- `a_tile_with_no_collision_shape_blocks_nothing_even_on_a_colliding_layer` —
  and the authoring warning counts such a cell **once**, not once per layer.
- `every_shape_kind_tiled_can_write_arrives_except_the_open_one` — rectangle,
  rotated rectangle, polygon, ellipse and rotated ellipse all arrive; the
  polyline is skipped with the tile named.
- `a_shape_is_read_in_its_own_tiles_image_not_the_tilesets_display_grid` —
  the image-collection case above: a 256 tile and a 512 tile in one tileset
  both fill their cell, and a spritesheet tile with no image of its own falls
  back to the tileset's size.
- `a_tiles_shapes_are_scaled_from_the_tilesets_tile_size_onto_the_cell` — the
  scale onto the 256-unit cell. (Its name predates the fix above and now says
  the wrong space; what it checks is the scaling, and it is correct.)
- `flip_bits_reach_the_art_and_turn_the_collision_shapes` and
  `all_eight_orientations_put_a_shape_where_the_art_is` — the three bits
  composed in Tiled's order, on the art and on the shapes, from the one
  `tileOrientation`.
- `the_shipped_map_loads` and
  `the_shipped_map_collides_with_authored_shapes_everywhere` — the real
  `garden.tmj`: its art list, its per-layer cells, and that every
  cell it marks blocked got there from a shape.
- `water_art_painted_only_where_it_cannot_block_is_reported`,
  `the_derived_grid_reaches_a_client_through_terrain_and_the_wire`,
  `a_map_with_no_object_layers_loads`, `the_object_layers_become_elements`.
- `a_map_the_engine_cannot_read_is_refused_with_a_reason` — two tilesets
  fighting over a gid, a compressed layer, a tile size that is not the game's,
  a gid no tileset defines, and a layer of the wrong length.

**The geometry — `cpp/tests/terrain_tests.cpp`** (what the shapes then do)

- `a_rect_shape_blocks_inside_itself_and_leaves_the_rest_of_the_cell_walkable`
  and `a_concave_shape_blocks_its_arms_and_not_its_notch` — the notch stays
  open, which whole-cell collision could not express.
- `an_unshaped_tile_on_a_colliding_layer_blocks_nothing_in_terrain` — the same
  rule as the reader's, asked of `Terrain` rather than of the file.
- `all_eight_orientations_block_where_the_art_is`.
- `a_circle_stops_on_the_diagonal_edge_a_shape_draws_not_on_the_cell_boundary`
  and `a_body_resting_against_a_wall_stops_at_the_flat_face` — the push-out
  against a turned polygon and against a flat one.
- `a_body_wedged_between_two_shapes_is_reported_unresolved_not_relocated` — the
  four-pass contract: a centre the passes cannot untangle is reported, never
  moved somewhere it did not earn.
- `the_segment_tests_agree_with_the_point_tests_along_the_same_line`.
- `water_is_the_shape_it_is_drawn_as_and_the_topmost_layer_names_the_kind`.
- `a_shape_that_leaves_its_tile_blocks_and_is_reported_in_every_cell_it_reaches`
  — the overhang line above: a shape is filed in every cell it touches and the
  coarse grid marks those cells, so the coarse view stays conservative.
- `the_shipped_garden_stops_a_body_where_its_art_does` — the real map, with
  every expected number derived from the file rather than written down.
- `a_realm_keeps_its_shapes_only_while_they_still_describe_its_grid` and
  `writing_a_tile_by_hand_drops_the_realms_authored_shapes` — shapes and grid
  never describe two different maps.

**Negation — `cpp/tests/terrain_tests.cpp`** (`negate_collision`: the bridge)

- `an_unshaped_negating_tile_clears_its_whole_cell` — the ordinary deck: the
  coarse grid, the point tests, the rings, the swept test and the push-out all
  say open.
- `a_deck_tile_that_covers_its_cell_is_the_same_deck_as_an_unshaped_one` — the
  two spellings of one deck, resolved to the same thing everywhere, including
  `nearestOpenTile` and the report's counts.
- `a_body_walks_onto_a_deck_whose_tile_carries_a_whole_cell_shape` — the same
  fixture through the real movement step, because a cell the queries call open
  that no body can reach is not a bridge.
- `a_shaped_negating_tile_clears_only_its_own_shape` and
  `a_partial_deck_that_overlaps_no_collision_is_reported_as_clearing_nothing` —
  the half-supported part-cell deck, and that the report counts what was
  **cancelled** rather than what was merely there.
- `a_negating_layer_does_not_cancel_a_colliding_layer_above_it` — negation
  reaches DOWN. The shipped bridge is the topmost layer, so only a fixture can
  say this.
- `a_negated_water_cell_is_ground_and_is_not_water` — `inWater()` is false on
  the planks.
- `the_coarse_grid_and_the_exact_queries_agree_on_a_negated_cell` — one answer
  for the minimap, the flow field, spawn placement, the wire and the shapes.
- `a_layer_with_both_collision_properties_is_reported_and_negates`.
- `a_negating_layer_over_open_ground_cancels_nothing_and_says_so` — the numbers
  the "cancels no collision" warning is printed from.
- `the_shipped_bridge_is_a_walkable_channel_and_the_river_still_blocks` — the
  real `garden.tmj`, with the run derived from the file: every decked cell open
  and dry, a clear segment end to end, the rows either side still blocking in
  every column, and the minimap drawing no solid on the deck.

**The client — `cpp/tests/client_collision_tests.cpp`**

- `a_client_collides_against_the_same_shapes_the_server_enforces`.
- `a_client_with_no_local_map_collides_with_whole_cells` — the conservative
  fallback.
- `a_realm_change_rebuilds_the_clients_collision_shapes`.

**The object layers — `cpp/tests/spawn_tests.cpp`** (read off the shipped map,
derived from the file rather than pinned, because the author is still drawing)

- `the_shipped_catalogue_loads_and_resolves_its_defaults` (formerly
  `the_shipped_map_loads_and_resolves_its_defaults`, which pinned a catalogue of
  exactly one map) — **every** map `maps/maps.json` names loads with no
  `WorldMaps` warning (no pad that leads nowhere, none aimed at a door that is
  not there), realm *i* is the manifest's *i*th entry both ways round, each map
  resolves the `biome` and `defaultMobGroup` defaults (a `copies` map instead
  names the biome its entrance stands in), each load line reports its bands (a
  count and a range, or the `NO SPAWN BANDS` the termite mound prints), and
  the overworld carries at least one band. Neither the number of maps nor the
  number of bands is pinned, because the author adds both.
- `every_shipped_door_is_named_by_its_label_and_is_offered` (formerly
  `the_shipped_door_is_named_by_its_label_and_is_pickable`) — the name → label
  slug → map id fallback asked of every door in the catalogue, each resolving to
  a real map and filed under that map's biome (a door's own `biome` has to spell
  its map's exactly, case included), with the pickable ones offered on the join
  list; the catalogue is required to be non-empty and self-consistent rather
  than a fixed size.
  `the_shipped_door_stands_on_open_ground`.
- `an_authored_band_and_region_still_parse`,
  `a_zone_outline_excludes_what_its_bounding_box_includes`,
  `a_zone_boundary_counts_as_inside`, `a_zone_area_is_the_outlines_not_the_boxs`,
  `a_spawn_in_a_polygon_zone_lands_inside_it` — the polygon rules above.
- `a_distribution_parses_the_authored_syntax`,
  `a_distribution_accepts_the_shapes_an_author_will_type`,
  `a_broken_distribution_is_reported_not_guessed_at`.
- `the_live_server_grows_what_the_ground_under_each_mob_declares` — the same
  rule asked of a real `GameServer` on the real map, with a real client joined
  through the real door: every mob it grew is judged against the hardest band
  on the map it stands on, and a mob clear of every band may only be a borrowed
  body segment or a nest's escort.
- `every_pickable_door_stands_on_safe_open_ground`,
  `a_door_that_is_not_pickable_is_joined_only_by_an_admin`,
  `a_teleporter_carries_a_player_to_another_map`,
  `a_spawn_choice_the_maps_do_not_define_falls_back`.

**`difficulty` — `cpp/tests/spawning_tests.cpp`** (the curve, and what reads it)

- `the_difficulty_curve_hits_the_four_authored_anchors` — 0, 100, 200 and 300
  give exactly the four sentences at the head of this section.
- `difficulty_ramps_past_three_hundred` — above 300 the curve keeps climbing
  and stops at apex.
- `a_negative_difficulty_rolls_the_whole_natural_spread` — `-1` is the random
  band: the 40/30/15/10/4/1 spread, nothing above mythic, appraised at the
  spread's mean, and never beginner ground the engine picks for itself.
- `a_higher_difficulty_never_spawns_a_lower_tier` — the curve is monotonic all
  the way up.
- `luck_shifts_the_curve_upward_and_never_down`.
- `safe_ground_is_ground_that_cannot_roll_a_rare` — the door threshold, pinned
  from both sides.
- `a_band_is_the_only_ground_that_grows_anything` — commons inside a
  difficulty-0 band, and *nothing at all* on the map beside it. (It replaced
  `a_bands_difficulty_beats_the_maps_default`, whose second half asserted that
  the ground around the band grew the map's `defaultDifficulty`.)
- `a_map_with_no_band_at_all_grows_nothing` — a map with a default group and a
  region over the whole of it, and still no mobs. It also pins that load line's
  bands clause word for word, through `MapData::bandSummary()`, because at boot
  that line is the only warning the author gets.
- `a_harness_with_no_map_at_all_grows_nothing` — no maps means no bands means
  no mobs, stated on its own so that a harness which places its own mobs cannot
  quietly start passing for the wrong reason.
- `every_ambient_mob_on_the_shipped_map_stands_inside_a_band` — the invariant
  itself, driven over `garden.tmj` with the real spawn pass: every live mob is
  inside a band, or is the escort or body segment of one that is. There is no
  third case.
- `a_band_converges_to_the_population_its_own_area_buys` and
  `a_band_stocks_its_own_outline_and_never_the_open_ground_beside_it` — a
  band's target is its outline's area times `kTargetMobDensity`, and every mob
  it places lands inside that outline. (The two used to be
  `population_converges_to_the_target_near_a_player` and
  `ambient_mobs_spawn_inside_the_buffered_viewport`, which measured the deleted
  per-viewer fill; they now measure the band.)
- `the_shipped_map_never_spawns_above_the_difficulty_its_ground_declares` — no
  band exceeds the tier its own difficulty buys.
- `the_region_under_a_spawn_decides_its_group` and
  `the_shipped_map_grows_its_own_biomes_roster` (formerly
  `the_shipped_map_stocks_its_default_group`) — the band → region →
  `defaultMobGroup` fallback, which `spawn_tests.cpp`'s
  `the_shipped_map_falls_back_to_its_own_mob_group_wherever_nothing_says_otherwise`
  checks again off the real map.
- `a_hard_band_is_where_every_boss_in_the_world_comes_from`,
  `a_soft_band_announces_nothing`,
  `an_announced_boss_carries_the_map_it_spawned_on` — what replaced the boss
  pass, and the announcement that outlived it.
- `a_super_is_announced_only_where_supers_are_rare` and `spawn_tests.cpp`'s
  `a_super_on_ground_thick_with_them_is_neither_announced_nor_mourned` — the
  3% line on a super's announcement.
- `min_rarity_still_floors_a_named_mob_whatever_the_ground_says` and
  `a_neverambient_mob_never_comes_from_a_group_roll_however_hard_the_ground` —
  the two mob properties a zone's number does not override.

**The handshake — `cpp/tests/config_tests.cpp`**

- `the_content_hash_covers_the_staged_maps` — `maps.json`, every map's bytes
  **and every tileset's**, which is where the shapes and the `water` tag live.
  Drawing one shape on one tile changes the hash, so a client with a stale
  tileset is refused rather than left predicting against different geometry.
  It pins `mob_drops.json`, which is not map data, the same way.

**The endless realm — `cpp/tests/worldgen_tests.cpp`**

- `worldgen_matches_the_viewer_page_cell_for_cell` — fingerprints of chunks
  covering every biome, taken from `worldgen.html` under node.
- `endless_areas_are_named_as_the_viewer_page_names_them` — the page's names,
  biomes and difficulties for an area of each biome of the shipped realm,
  near the door and far off.
- `endless_chunk_bakes_the_same_whatever_was_baked_before_it` — and paints no
  colliding tile without a shape.
- `endless_chunks_meet_their_neighbours_corner_for_corner` — no wall ends at a
  chunk seam.
- `endless_walls_end_in_rounded_edge_pieces` — no full-square wall faces open
  ground (the sewers' sewage floor aside).
- `endless_sewer_walkways_are_grate_decks_over_the_sewage` — decks are walked
  on, undecked sewage is not, and no rounded sewage bank is drawn there.
- `endless_sections_are_one_rarity_each_and_only_the_infinite_reaches_super`
  — whole tiers only, ultra at most outside the Infinite, epic..super inside it
  with at least one super, a common door, every biome of the page near it, one
  section over every point, and the same spread of tiers 10^6 tiles out.
- `endless_world_is_whole_both_ways_to_hundreds_of_billions_of_units` and
  `a_flower_billions_of_units_out_stands_exactly_where_the_server_says` — far
  out on the negative side as on the positive, and copies of the world away,
  chunks bake and meet, mobs spawn, and the client's position and walls are
  the server's to a fraction of a unit.
- `the_endless_world_repeats_without_a_seam` — the ground, walls and areas a
  period away are the ones at home, chunks and bands join across the edge of a
  copy, and a circle, a sight line and a body's neighbours work across it.
- `an_infinite_super_is_neither_announced_nor_mourned_nor_upgraded`.
- `an_overdue_infinite_apex_is_a_lurker_in_a_jungle_section_announced_by_area`
  — only the Jungle's sections field an apex, an overdue clock puts a Lurker
  in one, and the server is told its area's name.
- `endless_areas_have_their_own_generated_names` — every area named in its
  biome's words, the same in a world started afresh, most of them unique.
- `endless_river_crossings_are_planked_dry_and_reach_the_bank` — every planked
  tile is walkable and not water, has the river drawn under it, and is joined
  through planks to dry land.
- `a_flower_in_the_infinite_is_surrounded_by_its_sections_mobs` — on a server:
  bands follow a flower, the client's walls are the server's, ticks stay cheap.

**Realms — `cpp/tests/realm_tests.cpp`** — `each_realm_draws_its_own_ground`
and `a_respawn_into_another_realm_sends_the_client_that_realms_map`: a map is
its own coordinate space and its own grid.

Nothing today guards the client's *missing tile art* warning
(`sprites.cpp`'s "tile …: unreadable, drawing nothing"); `art_cache_tests.cpp`
covers the SVG cache itself and not that path.

And the real thing, which is the check that matters: `flowrix_server` boots on
the staged maps and prints `[map]` lines for each — the collision summary and
the load report, plus a note for anything the map should look at, such as the
overhang line — and the native client draws the map and stops where the art
says it should. Garden's, from a boot of the map as it stands, which the author
is still redrawing, so read your own boot lines rather than these numbers:

```
[map] data/garden.tmj: collision from water, dirt, castle; negated by bridge
(14 of 14 cells cleared); scenery background; 8141 solid, 8243 open cells;
93 shape sets over 8141 shaped cells, 14 cells decked over
[map] data/garden.tmj: a collision shape reaches 0.333 world units outside its
own tile; it still blocks, in every cell it reaches, but check it was meant
[map] garden: 128x128 tiles, biome "garden", mobs "garden", 26 bands difficulty
0 (common)..100 (ultra), 1 region, 81 art files, 5 layers, doors: garden
```

A client joining through that door should meet only mobs born inside one of
those bands, or the brood of a hole that was. Check that against the band that
owns a mob — `AmbientMob::zone` (`cpp/server/systems/spawning.h`), which a
nest's brood and a centipede's segments leave unset — and not against where it
is standing, because a mob wanders off its band's edge. Once someone has joined,
the spawner also prints a `[spawn] map "…" has no spawn band on it` line for
every bandless map. For the `termite_mound` copies that is expected (a dungeon
is stocked by its nest, see `spawns` above); for any other map it means the map
lost its bands.
