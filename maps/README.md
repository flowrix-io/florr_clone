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
it), generated **chunk by chunk wherever someone goes**. The value is the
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
There is no edge anyone will reach: the world goes on 2^30 tiles (2.7e11
units, about 28 years of non-stop walking) in every direction, as far as the
engine's 32-bit tile indices go (`Terrain::realmBounds`). Positions are
doubles in the simulation and on the wire (`ByteWriter::position`), so they
stay exact to a fraction of a unit all the way out.

What a chunk holds:

- **Ground, with rounded walls everywhere.** The generator's cells are read as
  the **corners** of the tiles, which is what the tileset's corner Wang sets
  want, so every wall in every biome ends in an authored `_l` / `_tl` / `_tri`
  edge piece, turned by flip bits — dirt, water, sewage, the **circuit board**
  (`computer_*_0.svg`) and the Infinite's **prism** (`prism_*_0.svg`). No wall
  is a square full tile facing open ground, except in the sewers, which are
  built as `sewers.tmj` is: sewage over the whole floor (colliding), a
  `grate_c` deck on a `negate_collision` layer wherever all four of a tile's
  corners are walkway, and the grate set's `grate_l` / `grate_tr` /
  `grate_tli` railings round the decks. A corner pair the tileset has no
  piece for (two opposite corners) is opened in two passes that read only a
  few cells round it, so a chunk bakes the same whatever was baked beside it
  and meets its neighbours corner for corner. Microchips are props on the
  board. Like the page's world, not every pocket of ground is connected to the
  door.
- **Biomes** — all of the page's: plains, desert, ocean, computer, the three ant
  nests (all three on the `dirt2` ground `ant_hell.tmj` and
  `termite_mound.tmj` use), the
  sewers' grate walkways, and the rainbow **Infinite**: open prism
  plains (`rainbow_c_0`..`11`, the hue turning along the diagonal) between prism
  crystal walls.
- **Sections.** The biome layout is cut into zones about 32 tiles across, and
  each section — one biome in one zone — is **one spawn band at one whole-tier
  difficulty**, the rarity rolled from the section's own key and **nothing to
  do with distance**: common to **ultra** in every ordinary biome (weighted
  toward the low tiers), **epic to super in the Infinite**, the only ground
  that grows supers. The door's own zone is common outside the Infinite, so a
  flower walking in is not met by ultras. A section grows its biome's mob
  group; the Infinite grows every group. The sections tile the ground, so every
  point is in exactly one band. The spawner makes a band of every section near
  a flower (`SpawnSystem::refreshEndlessZones`) and retires it, its slot reused,
  once nobody is near and none of its mobs is awake. **Supers here are as on a
  prestige twin** (`SpawnZone::supersAreStock`): the bands' everyday stock,
  never announced nor mourned, asleep when nobody is near, and never upgraded —
  the realm keeps no boss clock, so no eternal or apex rises there. Unlike a
  twin, nothing is rolled a tier up. ALT on the minimap (a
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
  out on the negative side as on the positive, out to near the last chunk,
  chunks bake and meet, mobs spawn, and the client's position and walls are
  the server's to a fraction of a unit.
- `an_infinite_super_is_neither_announced_nor_mourned_nor_upgraded`.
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
