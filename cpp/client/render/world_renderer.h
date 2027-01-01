#pragma once
// Read the current WorldView for positions and terrain. Keep effects such
// as damage numbers and death animations here so they can finish after
// the next snapshot removes their source.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#include "canvas.h"

#include "client/camera.h"
#include "client/chat_bubbles.h"
#include "client/render/darkness.h"
#include "client/render/sprites.h"
#include "client/world_view.h"
#include "shared/game/waves.h"
#include "shared/core/types.h"
#include "shared/game/constants.h"
#include "shared/game/elements.h"
#include "shared/game/skin_format.h"
// TileOrientation and tileOrientation(): the map format owns that transform
// now, because the collision shapes are turned by the same one.
#include "shared/game/tiled_map.h"

namespace flix {

class ContentRegistry;
class GeneratedWorld;
class MapData;
class TiledMap;
class Terrain;
class WorldMaps;
struct MobConfig;

/// The "Summon" under a pet's bar: florr's own colour for it, the Text the
/// plate painter (0x10078cb60) builds for UI/Mob/Summon.
inline constexpr std::uint32_t kPetLabelColor = 0xD2EB34u;

/// Spawn-shield yellow: what a flower's health bar turns while respawn
/// protection holds, and what an NPC's bar always is. One value for every bar
/// that wears it -- the plates in the world and the HUD's own bars alike.
/// An underground flower (a popped shovel) is drawn as a flat silhouette in
/// this colour -- a tint that replaces every colour it paints -- at this
/// alpha, with dirt clods kicked up round it.
inline constexpr Color kUndergroundSilhouette{0, 0, 0, 255};
inline constexpr double kUndergroundAlpha = 0.6;
/// A moderator under "/mod invis", as staff (and the moderator) see them.
inline constexpr double kModInvisibleAlpha = 0.45;
inline constexpr int kDirtClodCount = 7;
inline constexpr double kDirtClodSeconds = 0.6;
inline constexpr std::uint32_t kDirtClodDark = 0x6B4A23u;
inline constexpr std::uint32_t kDirtClodLight = 0x8C6A3Cu;
inline constexpr std::uint32_t kInvulnerableHealth = 0xFAFFC9u;
/// The most mob plate text runs drawn a frame, whatever their length.
inline constexpr int kMaxMobTextDraws = 1000;
/// A flower's health bar while EquipCorruptionHarmless is set. Over every
/// other tint the bar can have.
inline constexpr std::uint32_t kCorruptionHarmlessHealth = 0xFF0000u;
/// How long a health bar takes to bleed from kInvulnerableHealth back to
/// ui::kHealth once the shield drops.
inline constexpr double kInvulnerableFadeSeconds = 0.5;

/// A health bar's colour `secondsSinceShield` after a spawn shield dropped: a
/// straight per-channel lerp from kInvulnerableHealth to ui::kHealth over
/// kInvulnerableFadeSeconds, and ui::kHealth from then on. The world's plates
/// and the HUD's corner bar both fade through this one function -- the HUD
/// once kept a copy of its own, which went on fading toward the green
/// ui::kHealth used to be and then jumped to the one it is.
/// Get the invulnerable fade color.
/// Time O(1), space O(1).
std::uint32_t invulnerableFadeColor(double secondsSinceShield);

/// One piece of an explosion's debris, one petal glint or one grain of a
/// drop's glitter. Velocity and life are per second here; the browser build
/// counts both per frame at 60 Hz.
struct EffectParticle {
    Vec2 position;
    Vec2 velocity;
    double lifeSeconds = 0;
    double maxLifeSeconds = 1;
    /// A disc's radius (debris, glint); a drop grain's side.
    double size = 1;
    /// Radians a drop grain is turned by. A disc looks the same at every
    /// angle, so the others leave it at zero.
    double rotation = 0;
    std::uint32_t color = 0xFFFFFFu;
    /// Exponential slowdown, per second: the velocity keeps e^(-drag dt) of
    /// itself each step. 0 for a particle that coasts.
    double drag = 0;
    /// An explosion's smoke puff, which swells as it fades: its radius runs
    /// from `size` to `size * (1 + growth)` over its life. 0 for debris, which
    /// shrinks with the life left instead.
    double growth = 0;
};

/// A short-lived visual with no gameplay meaning.
struct Effect {
    /// `Sparkle` is the particle-only kind: the high-rarity glint around a
    /// petal, a burst of disc-shaped grains. It has no body of its own -- only
    /// its particles are drawn. A drop's glitter is not one of these: its
    /// grains live in WorldRenderer::dropSparkles_.
    enum class Kind : std::uint8_t { DamageNumber, Explosion, Sparkle };
    Kind kind = Kind::DamageNumber;
    Vec2 position;
    Vec2 drift;
    double value = 0;
    double radius = 0;
    /// World-unit type size for the number kinds: a flower reports its damage
    /// larger than a mob does.
    double textSize = 16.0;
    std::uint32_t color = 0xFFFFFFu;
    ElementalDamage element = ElementalDamage::None;
    double ageSeconds = 0;
    double lifeSeconds = 1.0;
    std::vector<EffectParticle> particles;
};

/// One arm of a lightning strike: the jagged run from where the strike landed
/// to one of the mobs it hit.
///
/// The jitter is rolled ONCE, when the strike arrives, and the polyline is
/// kept. Re-rolling it per frame makes the arc crawl and shimmer instead of
/// flashing; the style reference seeds its own jitter off entity ids to get the
/// same fixed shape, which a stored path gives for free.
///
/// A bolt rather than a strike is the unit here because each arm is jittered on
/// its own. The arms of one strike are born in the same frame and so fade
/// together without having to be grouped.
struct LightningBolt {
    std::vector<Vec2> points;
    double ageSeconds = 0;
    /// A glitch lightning's arm (net::DamageGlitch on the event), drawn green.
    bool glitch = false;
};

/// The flourish a drop plays as it lands: it slides in from a random offset
/// and unwinds a random spin over 400 ms.
struct DropSpawn {
    double angle = 0;
    double distance = 0;
    double rotation = 0;
    double ageSeconds = 0;
};

/// A drop the snapshot has already removed, kept alive locally for the 150 ms
/// its pickup flight or the 300 ms its despawn spin runs. Everything the plate
/// needs is copied: the entity record is gone by the time the removal is seen.
struct DyingDrop {
    std::uint32_t netId = 0;
    Vec2 position;
    std::uint16_t typeIndex = 0;
    Rarity rarity = Rarity::Common;
    /// Who is collecting it. Zero means nobody did: the drop timed out, and
    /// the spin-and-fade despawn plays instead of the flight.
    std::uint32_t takerNetId = 0;
    /// Only meaningful in the live table: a flower OTHER than the viewer has
    /// claimed this drop, and the flight to them is owed the moment the
    /// snapshot stops carrying it. A shared drop pays out one copy per
    /// eligible flower and survives until the last of them has taken it, so
    /// somebody else's pickup is not by itself the end of the item -- see the
    /// PickedUp case in ingestEvents().
    std::uint32_t pendingTakerNetId = 0;
    double ageSeconds = 0;
    /// Only meaningful in the live table: cleared every frame so a drop that
    /// stopped being sent can be told apart from one that is still there.
    bool seenThisFrame = false;
    /// A running Sacrifice keeps its last heading and distance walked so its
    /// legs hold their pose when it is picked up, and how much of a run it is
    /// in, 0 standing to 1.
    bool runner = false;
    double heading = -kPi * 0.5;
    double distance = 0;
    double pace = 0;
};

/// A mob the server has already destroyed, kept alive locally for the 200 ms
/// its death animation runs. Only the handful of fields the body needs are
/// copied: the snapshot record is gone by the time the event arrives.
struct DyingMob {
    std::uint32_t netId = 0;
    Vec2 position;
    double angle = 0;
    double radius = 10;
    std::uint16_t typeIndex = 0;
    Rarity rarity = Rarity::Common;
    /// A summon dies in the colours it lived in.
    bool pet = false;
    double ageSeconds = 0;
};

/// A petal or shot the server has already destroyed, fading out as gardn
/// fades every entity it deletes. The whole record, so it is drawn by the
/// same code as the live ones.
struct DyingPetal {
    RemoteEntity entity;
    double ageSeconds = 0;
};

class WorldRenderer {
  public:
    // Set the content.
    // Time O(1), space O(1).
    void setContent(const ContentRegistry* content) {
        content_ = content;
        droppablePetals_.clear();
    }
    /// A dark map's lights (client/render/darkness.h), or null on a lit map.
    /// While set, nothing over the ground is drawn outside their outer discs:
    /// florr's first dark stage. Held, not copied -- the caller keeps the
    /// vector alive across draw().
    /// Set the light clip.
    /// Time O(1), space O(1).
    void setLightClip(const std::vector<LightDisc>* discs) { lightClip_ = discs; }
    /// The open rift, if any, drawn on the map it is on: a black portal on no
    /// map's element list, because a server opened it at run time.
    /// Set the rift.
    /// Time O(1), space O(1).
    void setRift(bool open, Realm realm, Vec2 position, double radius) {
        rift_.open = open;
        rift_.realm = realm;
        rift_.position = position;
        rift_.radius = radius;
    }
    /// Which biome the waves disc is paved with, and how far it reaches.
    /// Set the wave biome.
    /// Time O(1), space O(1).
    void setWaveBiome(WaveBiome biome) { waveBiome_ = biome; }
    // Set the wave radius.
    // Time O(1), space O(1).
    void setWaveRadius(double radius) { waveRadius_ = radius; }
    /// Also installs this renderer as the cache's RendererPainter, so the
    /// picture of a `$flower` or `$garbage` mob anywhere is
    /// drawRendererMobPicture's.
    /// Connect the sprite cache to the renderer.
    /// Time O(1), space O(1) (registering the painter).
    void setSprites(const SpriteCache* sprites);
    // Release resources held by the world renderer.
    // Time O(1), space O(1).
    ~WorldRenderer();

    /// Turns this frame's server events into effects. Drains `view.events()`.
    /// Turn world events into visual effects.
    /// Time O(events + T), space O(effects + S) (including effect updates).
    void ingestEvents(WorldView& view);

    /// Ages effects and retires expired ones.
    /// Advance animations and retire expired effects.
    /// Time O(effects + particles + events + T), space O(events + S).
    /// Including ritual updates and expiring effects.
    void update(double dt);

    /// Forgets every target dummy's logged damage, so each reads DPS 0 until
    /// it is hit again.
    /// Clear the dummy DPS.
    /// Time O(items), space O(1).
    void clearDummyDps() { dummyDamage_.clear(); }

    /// The hit flash `netId` wears right now, premultiplied, for
    /// Canvas::setColorTint; alpha zero when it wears none. florr's: every
    /// frame's Damage events lay 150 ms of colour over the body, white for its
    /// first tenth and red after, fading linearly from an intensity set by the
    /// share of max health they took (share^0.5 -- florr's is steeper), and
    /// the flashes in flight are composited over one another oldest first,
    /// never past half strength (kHitFlashMaxAlpha).
    /// Hit the tint.
    /// Time O(hits), space O(1) (expected).
    Color hitTint(std::uint32_t netId) const;

    /// The same flash on the tile for the viewer's own loadout slot `slot`,
    /// struck whenever the petal in it is (see net::DamageFlashOnly) --
    /// including the blow that breaks it, which the petal itself is not left
    /// to show. Alpha zero for a slot nothing has hit, or out of range.
    /// Get the slot hit tint.
    /// Time O(hits), space O(1).
    Color slotHitTint(int slot) const;

    /// How far, in screen (design) units, the world is pushed this frame by
    /// hits on the viewer's own flower; zero with screenShake off. A screen
    /// distance, so the shake is the same size however far the camera is
    /// zoomed out -- see shakenCamera(). florr's: every hit adds
    /// its share of max health to a pool that decays (tau 325 ms), a second
    /// level rises toward 1 while the last hit is under 200 ms old (tau 75 ms),
    /// and the push is (cos 0.01t, sin 0.01t) * 5 sin(0.05t) * level *
    /// min(1, 50 * pool), t in ms. Applied to the camera the world is DRAWN
    /// through only -- the camera the cursor steers by stays pinned.
    ///
    /// A sacrifice ritual on screen feeds the same pool, as florr's ritual
    /// does: from when it starts until its mob is out, a push every 100 ms of
    /// half the share of the ritual traced so far.
    /// Shake the offset.
    /// Time O(1), space O(1).
    Vec2 shakeOffset() const { return shakeOffset_; }

    /// `camera` pushed by this frame's shake: shakeOffset() turned into world
    /// units at the camera's zoom. What the world is drawn through.
    /// Apply screen shake to the camera.
    /// Time O(1), space O(1).
    Camera shakenCamera(const Camera& camera) const;

    /// What the renderer actually needs: a set of entities to draw.
    using EntityMap = std::unordered_map<std::uint32_t, RemoteEntity>;

    /// Draws the whole world. `selfDrawn` is where the viewer's own flower is
    /// being drawn this frame -- the same eased position the camera is pinned
    /// to, passed in rather than looked up so the body and the camera cannot
    /// disagree.
    /// Render the game world.
    /// Time O(entities + T), space O(entities + S) (including layers, effects and entity drawing).
    void draw(Canvas&, const EntityMap&, const Camera&, Vec2 selfDrawn, double timeSeconds,
              double serverMillis = 0) const;

    /// The same, reading the entities out of a live view. Taking the map
    /// separately as well is what lets a tool or a replay render a scene it
    /// assembled itself, with no socket behind it.
    /// Render the game world.
    /// Time O(entities + T), space O(entities + S) (including layers, effects and entity drawing).
    void draw(Canvas&, const WorldView&, const Camera&, Vec2 selfDrawn, double timeSeconds) const;

    /// Draws just the flower body, in the artwork's own local space (radius
    /// 25, centred on the origin, no rotation). Public for the HUD avatar
    /// (App::drawHudFlower), which draws the very same body the world does --
    /// a second, HUD-only copy of each skin is exactly how the two would drift.
    /// Render the flower body.
    /// Time O(T), space O(S) (including draw calls).
    void drawFlowerBody(Canvas&, const RemoteEntity&, double timeSeconds) const;

    /// A corpse's body in the same art space: dead eyes, the default colour,
    /// wearing `equipFlags` -- or, when `skinId` names a skin this client
    /// has, that skin, so a flower keeps its look when it dies. `mouth` is
    /// the face's curve control -- 15 smiles, 5 frowns. Public for the death
    /// card's flower and the HUD avatar of a dead flower, which are the
    /// corpse drawn somewhere else.
    /// Render the dead flower.
    /// Time O(T), space O(S) (including draw calls).
    void drawDeadFlower(Canvas&, std::uint16_t equipFlags, double mouth, double timeSeconds,
                        const std::string& skinId = std::string()) const;

    /// A wild digger as the world draws it -- a grey flower carrying a cutter
    /// -- centred on the origin with a body `radius` across, upright and
    /// looking where gardn's still face looks. Public for the mob gallery,
    /// whose digger is this flower and not the mob's SVG.
    /// Render the digger picture.
    /// Time O(n^2), space O(bytes).
    void drawDiggerPicture(Canvas&, double radius, double timeSeconds) const;

    /// The still picture of a mob this renderer draws in code
    /// (SpriteCache::RendererPainter): the digger's, a ring flower's face with
    /// its ring round it, or a garbage pile -- the same code the world draws
    /// them with. Centred on the origin, upright, its body `radius` across,
    /// a face's eyes where gardn's still face looks.
    /// Render the renderer mob picture.
    /// Time O(T), space O(S) (including draw calls).
    void drawRendererMobPicture(Canvas&, std::uint16_t mobIndex, Rarity rarity, double radius,
                                double timeSeconds) const;

    /// What every flower on screen has been heard saying, borrowed from
    /// NetClient. Optional: without it -- a tool, a test, a preview -- nobody
    /// speaks and no bubble is drawn.
    /// Set the chat bubbles.
    /// Time O(1), space O(1).
    void setChatBubbles(const ChatBubbles* bubbles) { chatBubbles_ = bubbles; }

    /// The viewer's own authoritative state, for the one piece of furniture
    /// under a flower that is drawn from the snapshot's self block rather than
    /// from a replicated body: the mana bar. Optional -- a tool, a replay or a
    /// preview has no self and draws no bar.
    /// Set the state of the local player.
    /// Time O(1), space O(1).
    void setSelfState(const SelfState* self) { selfState_ = self; }

    /// The published skin catalog a wearer's id is resolved against, borrowed
    /// from NetClient. Optional: without it -- a tool, a test, a replay -- a
    /// flower wearing a custom skin falls back to the default body, which is
    /// also what a wearer of a skin that was taken down since draws.
    /// Set the skin catalog.
    /// Time O(1), space O(1).
    void setSkinCatalog(const std::vector<CustomSkin>* catalog) { skinCatalog_ = catalog; }

    /// Terrain is optional: a client that has not yet been sent the map draws a
    /// plain biome ground rather than nothing.
    /// Set the terrain.
    /// Time O(1), space O(1).
    void setTerrain(const Terrain* terrain) { terrain_ = terrain; }

    /// Every world map's art and annotations: the tile layers the world is
    /// PAINTED from, the teleporters, and the spawn zones the rarity glow
    /// tints. The renderer picks the map of whichever realm the view is in,
    /// frame by frame. Optional in the same way the terrain is: without it
    /// there is nothing to paint and the realm draws as void.
    /// Set the world maps.
    /// Time O(1), space O(1).
    void setWorldMaps(const WorldMaps* maps) { worldMaps_ = maps; }

    /// The admin arena's map (NetClient::adminArenaMap), and the count that
    /// moves each time it is rebuilt. The one map that changes while it is
    /// drawn, so every per-map cache is dropped when the count moves. Without
    /// it -- or while it has no layers -- the arena draws its bare grid.
    /// Set the admin arena map.
    /// Time O(1), space O(1).
    void setAdminArenaMap(const MapData* map, const std::uint32_t* revision) {
        adminArenaMap_ = map;
        adminArenaRevision_ = revision;
    }

    /// What the settings menu switches off. Presentation only: nothing here
    /// changes what the client sends or is told.
    struct Options {
        bool names = true;
        bool healthBars = true;
        bool damageNumbers = true;
        /// Draws every body's collision circle. A debugging view, and the one
        /// honest way to see how generous a petal's reach really is.
        bool hitboxes = false;
        /// Rings every petal in its tier's colour. Held down rather than
        /// toggled: the App sets it each frame from ALT, not from the settings
        /// menu.
        bool rarityGlow = false;
        /// Shows the "@accountname" over every flower. Held with ALT like
        /// `rarityGlow`, never a setting.
        bool handles = false;
        /// Leaves out every other player's petals and the shots they fire,
        /// and every other player's pets and theirs. The server marks what is
        /// somebody else's (net::SpawnForeign); these only decide whether to
        /// draw it. Hidden things still collide and still hurt -- this is a
        /// view of the world, not a change to it.
        bool hideOtherPetals = false;
        bool hideOtherPets = false;
        /// Leaves out every wild mob (and its body segments and ring seeds)
        /// below this tier, and every drop below `hideDropsBelow`: a rarity
        /// index, Common (0) for "show everything". A view only, to save the
        /// frame: hidden mobs still fight and hidden drops are still picked
        /// up. Pets are never hidden by it.
        int hideMobsBelow = 0;
        int hideDropsBelow = 0;
        /// Damage numbers only for the viewer's own hits (net::DamageByViewer)
        /// and the hits its own flower takes, not every number in a shared
        /// fight. On by default: a boss mobbed by a dozen flowers buries the
        /// viewer's numbers in everyone else's.
        bool hideOtherDamage = true;
        /// Shakes the world when the viewer's own flower is hit (florr's
        /// "Screen Shake", on by default as florr has it).
        bool screenShake = true;
        /// A killed mob balloons and fades out (DyingMob) rather than
        /// vanishing on the tick it dies. On by default, as the TypeScript
        /// client had it.
        bool mobDeathAnimation = true;
        /// Past a map's edge, its boundary wall carries on rather than the
        /// frame going black (drawBoundaryBlocks). Off by default: it is the
        /// one thing an antennae's wide view pays for at a map's side.
        bool dynamicSkybox = false;
        /// Bitmaps the world draws scaled -- the cached sprites, the terrain
        /// chunks -- are filtered rather than taken nearest-texel. What the
        /// TypeScript client's switch did (imageSmoothingEnabled); vector
        /// edges are antialiased either way.
        bool antialiasing = true;
        /// The glint Ultra-and-up petals and drops throw. Off saves its
        /// particles; the drop's plate and the petal itself are unchanged.
        bool ultraParticles = true;
        /// How often a mob's animation (legs, wings, its walk) moves on, in
        /// frames a second; kMobAnimationUncapped or above means every frame.
        /// The body still moves and turns every frame -- only its pose steps.
        double mobAnimationFps = 60.0;
    };
    /// Options::mobAnimationFps at which the mob clock is not stepped at all.
    static constexpr double kMobAnimationUncapped = 60.0;
    Options options;

    /// Whether the entity is invisible or hidden by the viewer's options.
    /// Check whether the entity should stay hidden.
    /// Time O(1), space O(1).
    bool hiddenInWorld(const RemoteEntity& entity) const;

    /// Cap on live effects. A crowded fight can generate hundreds of damage
    /// numbers a second, and past a point they are noise that costs frame time.
    std::size_t maxEffects = 256;

    /// What the last draw() spent in each layer, in milliseconds, for the
    /// stats overlay's "Render avg/peak" line. The TypeScript client timed the
    /// same three sections inside drawGameObjects, and these are the same
    /// cuts: `mobs` runs from the top of the entity passes through the flowers
    /// and their petals (so it carries the ground-effect layer too, as the
    /// browser's did), `items` is the loot lying on the ground, and
    /// `projectiles` is the last pass. Terrain is outside all three, as it was
    /// there.
    ///
    /// Mutable because draw() is const -- it reports what it cost, it does not
    /// change what it draws. `itemCount` is how many drops survived culling,
    /// which is the number beside the items figure in the readout.
    /// Mob bodies drawn last frame; sizes the crowd's bake threshold.
    mutable int mobsDrawn_ = 0;
    struct SectionTiming {
        double mobsMillis = 0;
        double itemsMillis = 0;
        double projectilesMillis = 0;
        int itemCount = 0;
    };
    // Get the section timing.
    // Time O(1), space O(1).
    const SectionTiming& sectionTiming() const { return timing_; }

    /// Drawing calls the world made, split the same way the timings are.
    ///
    /// The timings above only see the client's own arithmetic; what the frame
    /// actually costs is very nearly the op count times what the browser
    /// charges per op, so this is the half that says WHERE a heavy frame is
    /// heavy. Taken and zeroed by the caller once a frame.
    struct SectionOps {
        int terrain = 0;
        int flowers = 0;
        int mobs = 0;
        int petals = 0;
        int items = 0;
        int projectiles = 0;
        int labels = 0;
        int effects = 0;
        int bubbles = 0;
    };
    // Get the section operations.
    // Time O(1), space O(1).
    const SectionOps& sectionOps() const { return ops_; }

    /// What the ground cost this frame, for the stats overlay's "Ground" line
    /// -- the antennae hitch is a ground cost (a new zoom has no chunks yet),
    /// so this is what to read when a zoom stutters. Accumulated by draw(),
    /// taken and zeroed by the caller once a frame.
    struct TerrainFrameStats {
        double millis = 0;     ///< drawing the ground, map elements and rift
        int chunksBaked = 0;   ///< chunk bitmaps made
        int cellsBaked = 0;    ///< cells those covered (ring included)
        int holes = 0;         ///< chunks on screen with no bitmap yet
        int straightCells = 0; ///< cells painted straight into those holes
    };
    // Take the terrain stats.
    // Time O(1), space O(1).
    TerrainFrameStats takeTerrainStats() const {
        const TerrainFrameStats taken = terrainStats_;
        terrainStats_ = TerrainFrameStats{};
        return taken;
    }

    /// Whether the terrain goes through the chunk cache (drawTerrainChunks).
    /// On in the web build and off natively, for the reason art_cache.h gives:
    /// in a browser the tile paths are what cost and a blit is a texture
    /// copy, and in the software rasterizer it is the other way round. Tests
    /// switch it on natively to hold the cache to the direct path's picture.
    /// Set the terrain cache.
    /// Time O(1), space O(1).
    void setTerrainCache(bool on) {
        terrainCache_ = on;
        if (!on) dropTerrainChunks();
    }
    /// Milliseconds a frame may keep baking terrain chunks once its first bake
    /// and its cell allowance are spent, while chunks on screen are still
    /// holes (painted straight, which costs more than baking them). 0 keeps
    /// to the fixed allowance alone: the native default, so the tests' first
    /// frame still leaves chunks to the straight paint they compare against.
    /// Set the chunk bake time in milliseconds.
    /// Time O(1), space O(1).
    void setChunkBakeMillis(double millis) { chunkBakeMillis_ = millis; }
    /// Pixels per design unit to bake at during a resize. Zero follows the live transform.
    void setTerrainCacheDensity(float density) { terrainCacheDensity_ = density; }
    /// The web build's budget (its default).
    static constexpr double kChunkBakeMillisPerFrame = 6.0;
    /// The camera zoom an ease is heading for while one runs (antennae going
    /// on or off), or 0 when the zoom is still. While it runs the terrain is
    /// baked at that zoom and nowhere in between, so nothing baked during the
    /// ease is thrown away and nothing is baked again when it ends.
    /// Set the zoom easing target.
    /// Time O(1), space O(1).
    void setZoomEasingTarget(double zoom) { zoomEasingTarget_ = zoom; }
    /// The camera zoom the player can switch to in one key press -- the other
    /// loadout row's, when it holds antennae this one does not (or the other
    /// way round) -- or 0 when that row would not change the zoom. The terrain
    /// at that zoom is baked ahead, a chunk at a time, so the switch finds it
    /// already there instead of baking a whole screen of it during the ease.
    /// Set the anticipated zoom.
    /// Time O(1), space O(1).
    void setAnticipatedZoom(double zoom) { anticipatedZoom_ = zoom; }
    /// Forgets every picture it keeps on a canvas -- the terrain chunks and the
    /// glitch surfaces -- and they are made again as they are next drawn. For
    /// when the page has lost their pixels: see App::dropCanvasCaches.
    /// Release the cached canvases.
    /// Time O(1), space O(1).
    void dropCanvasCaches();

    /// Chunks the terrain cache holds, and the bytes their bitmaps occupy.
    /// Report terrain cache usage.
    /// Time O(1), space O(1).
    void terrainCacheStats(std::size_t& chunks, std::size_t& bytes) const;

    /// One flower's body, nothing else -- no plate, no ring. Public so a
    /// test can paint it alone onto a transparent canvas.
    /// Render the flower.
    /// Time O(T), space O(S) (including draw calls).
    void drawFlower(Canvas&, const RemoteEntity&, const Camera&, Vec2 at, double timeSeconds) const;

  private:
    /// A world realm, painted from its map's tile LAYERS: the bottom layer
    /// across every visible cell, then the one above it, and so on, each
    /// cell's artwork fitted to its kTileSize square and turned by the flip
    /// bits Tiled gave it. A layer at a time rather than a cell at a time,
    /// and each cell in exactly its own box with every edge on a whole device
    /// pixel, shared with its neighbour: no gap, no overlap (see
    /// paintTerrainCells). Nothing here reads the collision grid -- what a cell
    /// looks like and what it blocks are two answers to two questions, and the
    /// picture is the map file's. Outside the map, and in a cell every layer
    /// left empty, there is the black the frame was cleared to.
    /// Render the terrain.
    /// Time O(n^2 + T), space O(bytes + S).
    void drawTerrain(Canvas&, const Camera&, Realm realm) const;
    /// The visible cells [x0..x1] x [y0..y1] of `map`, through the chunk
    /// cache: the browser build's static-map-cache.ts, done at device
    /// resolution. The map is cut into square chunks of cells fixed to the
    /// world, each painted once into a bitmap and blitted every frame after,
    /// so a frame's terrain is a few dozen drawImage calls however many tiles
    /// are on screen -- where painting them straight is every path of every
    /// tile, every frame, and at the antennae's zoom tens of thousands of
    /// calls. False, having drawn nothing, when the canvas transform is not
    /// one the chunks can be blitted through texel for pixel.
    ///
    /// `source` is where the cells come from: a map file's layers, or the
    /// endless realm's generated chunks. x0..y1 are the cells on screen.
    struct TerrainSource {
        /// What the chunks are OF: a chunk baked for one key is no use to
        /// another, and the cache empties when it changes.
        const void* key = nullptr;
        /// The cells there are, inclusive. Negative in the endless realm.
        int x0 = 0, y0 = 0, x1 = -1, y1 = -1;
        /// Paints cells x0..x1, y0..y1 (inclusive, within the bounds above)
        /// with `side` the bake side and `corner(tx, ty)` the top-left of a
        /// cell on the canvas, on a whole device pixel.
        std::function<void(Canvas&, int x0, int y0, int x1, int y1, double side,
                           const std::function<Vec2(int, int)>& corner)>
            paint;
        /// Whether every cell of that span can be painted now. A chunk is
        /// baked only from cells that are all there, or the hole would be
        /// kept; one that is not is painted straight for the frame. Unset,
        /// always.
        std::function<bool(int x0, int y0, int x1, int y1)> ready;
    };
    // Cache and render visible terrain chunks.
    // Time O(chunks + holes * layers + T), space O(chunks + holes + S).
    // Including tile painting and cache misses.
    bool drawTerrainChunks(Canvas&, const Camera&, const TerrainSource& source, int x0, int y0, int x1,
                           int y1) const;
    /// The annotations of a realm: its entry in the catalogue. Null for the
    /// arena, the maze, any realm nothing was staged for, and every realm
    /// while no catalogue is set.
    /// Look up the map for a realm.
    /// Time O(1), space O(1).
    const MapData* mapFor(Realm realm) const;
    /// Resolves `map`'s art file names to compiled documents, once per map.
    /// Returns an empty span when there is nothing to paint with.
    /// Look up the artwork for a map.
    /// Time O(items + files * bytes), space O(files + bytes) (amortized).
    const std::vector<const SvgDocument*>& artFor(const MapData& map) const;
    /// An ENDLESS realm's ground (shared/game/generated_map.h): the world's
    /// 48x48 chunks on screen, painted from their Tiled documents through the
    /// same chunk cache a map file's cells go through when it is on, and
    /// straight when it is off.
    /// The ground `world` bakes: `reachTiles` each way from (0, 0), the Custom
    /// mode's square (kCustomReachTiles), or with 0 the endless realm, which
    /// has no bound.
    /// Render terrain in the endless world.
    /// Time O(n^2 + T), space O(n^2 + S) (expected, amortized).
    void drawEndlessTerrain(Canvas&, const Camera&, GeneratedWorld* world, int reachTiles) const;
    /// The maze realm: its biome's flat ground colour under rrolf-style walls,
    /// every corridor junction rounded by a quarter-circle fillet, and the
    /// void beyond its square left black. The maze has no map file and so no
    /// artwork of its own -- terrain.h's kBiomes is its whole palette.
    /// Render the maze.
    /// Time O(rows * columns + items^2 + bytes), space O(bytes).
    void drawMaze(Canvas&, const Camera&) const;
    /// The arena realm: a grey gridded floor, carried on past the ring under
    /// flooooio's border, black beyond that.
    /// Render the arena floor.
    /// Time O(columns + rows), space O(1).
    void drawArena(Canvas&, const Camera&) const;
    /// The waves realm: the biome's tile on a disc, black outside it.
    /// Render the wave arena.
    /// Time O(rows * columns + bytes), space O(bytes).
    void drawWaves(Canvas&, const Camera&, double timeSeconds) const;
    /// Teleporters, off the realm's own map.
    /// Render the map elements.
    /// Time O(n^3), space O(1).
    void drawMapElements(Canvas&, const Camera&, Realm realm, double timeSeconds) const;
    /// florr's warp: one pad at a world position. `opening` runs 0 to 1 as a
    /// black portal's cracks grow out, and is 1 for anything already there.
    /// Render the portal.
    /// Time O(branches * items), space O(1).
    void drawPortal(Canvas&, const Camera&, Vec2 centre, double worldRadius, std::uint32_t color,
                    std::uint32_t pad, double timeSeconds, double opening) const;
    /// The open rift, if this view is on its map.
    /// Render the rift.
    /// Time O(branches * items), space O(1).
    void drawRift(Canvas&, const Camera&, double timeSeconds) const;
    // Render a single entity.
    // Time O(items + T), space O(S) (expected, amortized).
    void drawEntity(Canvas&, const RemoteEntity&, const Camera&, Vec2 at, double timeSeconds) const;
    /// A web on the ground at `screen`, `radius` user units across, turned by
    /// `angle`. Queued; drawWebs strokes every queued web from one retained
    /// path in a single batch (world_renderer_ground.cpp).
    /// Render the web.
    /// Time O(1), space O(1) (amortized).
    void drawWeb(Canvas&, Vec2 screen, double radius, double angle, bool electric = false,
                 double timeSeconds = 0.0) const;
    // Render the webs.
    // Time O(items), space O(1).
    void drawWebs(Canvas&, const Camera&) const;
    /// A radiation cloud is not drawn where the entity pass meets it: it is
    /// queued, and drawRadiation lays every queued cloud in one layer at the
    /// end of the ground-effect pass.
    /// Queue the radiation.
    /// Time O(1), space O(1) (amortized).
    void queueRadiation(Vec2 screen, double radius) const;
    // Render the radiation.
    // Time O(items), space O(1).
    void drawRadiation(Canvas&, const Camera&) const;
    // Render the dirt clods.
    // Time O(1), space O(1).
    void drawDirtClods(Canvas&, Vec2 screen, double radius, std::uint32_t seed,
                       double timeSeconds) const;
    // Render the default flower.
    // Time O(n^2), space O(bytes).
    void drawDefaultFlower(Canvas&, const RemoteEntity&, double timeSeconds) const;
    // Render the hitbox.
    // Time O(1), space O(1).
    void drawHitbox(Canvas&, const RemoteEntity&, const Camera&, Vec2 at) const;
    // Render the effects.
    // Time O(n^2 + T), space O(bytes + S).
    void drawEffects(Canvas&, const Camera&, double serverMillis) const;
    // Render the lightning.
    // Time O(items * points), space O(1).
    void drawLightning(Canvas&, const Camera&) const;
    /// Every sacrifice ritual in view: its star turns what lies under it grey,
    /// and its legendary-red pentagram, a fifth of the star's size, is traced
    /// over it. Run after the mob bodies and before the flowers and the mob
    /// the sacrifice summoned (net::SpawnSacrificed), so everything under the
    /// star but those is grey.
    /// Render the sacrifice rituals.
    /// Time O(items + entities), space O(1) (expected, amortized).
    void drawSacrificeRituals(Canvas&, const EntityMap&, const Camera&) const;

    /// One loot drop: the shadow backdrop, the rarity plate, the petal and the
    /// item's name, all in world units. `rotation`, `scale` and `alpha` are
    /// the spawn/pickup/despawn animation's; a drop that is just lying there
    /// still carries its resting tilt, seeded on its net id, and the shared
    /// idle pulse `timeSeconds` drives. The petal artwork itself stays frozen
    /// at frame zero, as the reference bakes it: only the plate breathes.
    /// Render the drop.
    /// Time O(T), space O(S) (including drawItemTile()).
    void drawDrop(Canvas&, const Camera&, Vec2 at, std::uint16_t typeIndex, Rarity, double rotation,
                  double scale, double alpha, double timeSeconds) const;

    /// Everything one mob body needs that does not come from its config. The
    /// death animation replays a mob the snapshot has already dropped, so this
    /// is deliberately a value rather than a reference into the view.
    struct MobDraw {
        std::uint32_t netId = 0;
        Vec2 position;
        double angle = 0;
        /// Collision radius in world units, i.e. half the undecorated body.
        double radius = 10;
        std::uint16_t typeIndex = 0;
        Rarity rarity = Rarity::Common;
        std::uint8_t universalPhase = 0;
        double healthFraction = 1.0;
        /// What the plate draws, eased as florr eases it
        /// (RemoteEntity::plate): the green, the red under it, the white
        /// over it and the whole plate's opacity.
        double barHealth = 1.0;
        double barLag = 1.0;
        double barShield = 0.0;
        double plateOpacity = 1.0;
        /// Locked on to a player. A neutral or hostile mob animates at double
        /// speed while it is.
        bool chasing = false;
        /// Somebody's summon rather than a wild mob. Its plate says so, and
        /// its body wears the flower yellow (kPetBodyColor).
        bool pet = false;
        /// An NPC wearing this mob's config, not a mob at all: its plate is
        /// the mob's, with the bar in its invulnerable state.
        bool npc = false;
        /// Negative for a live mob; 0..1 while the death animation runs.
        double deathProgress = -1.0;
        /// A stinger mob whose missile has just left (net::StateUnloaded): its
        /// sting is growing back and is drawn part way out, or not at all.
        bool unloaded = false;
        bool stingShaking = false;
        bool tentaclesShaking = false;
        /// Still wearing its disguise (net::StateDisguised): its body is drawn
        /// as the mob its config's `disguise` names. See DisguiseSpec.
        bool disguised = false;
    };

    /// `clockSeconds` is the frame clock; a chasing mob's artwork is advanced
    /// at twice that rate, which is where the two names differ.
    /// Render the mob body.
    /// Time O(parts + T), space O(depth + S) (including nested drawing).
    void drawMobBody(Canvas&, const Camera&, const MobDraw&, double clockSeconds) const;
    /// A flower wearing a Disguise petal (RemoteEntity::disguised), drawn as
    /// the mob it passes for: that mob's body at its tier's size, and its
    /// plate. False, with nothing drawn, for a mob this content does not
    /// know -- the caller then draws the flower.
    /// Render the disguised flower.
    /// Time O(T), space O(S) (including drawMobBody() and drawMobLabel()).
    bool drawDisguisedFlower(Canvas&, const RemoteEntity&, const Camera&, Vec2 at,
                             double timeSeconds) const;
    /// The drawn radius of a disguised flower's mob, visual scale included;
    /// the flower's own radius when the mob is unknown.
    /// Disguise the radius.
    /// Time O(1), space O(1).
    double disguiseRadius(const RemoteEntity&) const;
    /// The plate under a mob: florr's (0x10078cb60) -- the name above its bar,
    /// the tier below it, and (for a dummy) DPS under that. A pet's tier row
    /// also says "Summon"; an NPC's bar is its invulnerable one; a chain's
    /// body bead wears the bar alone.
    /// Render the mob label.
    /// Time O(items + bytes + pixels), space O(bytes + pixels) (expected).
    void drawMobLabel(Canvas&, const Camera&, const MobDraw&) const;
    /// The digger: a grey flower carrying a spinning cutter, never its SVG.
    /// Render the digger mob.
    /// Time O(n^2), space O(bytes).
    void drawDiggerMob(Canvas&, const MobDraw&, double radius, double timeSeconds) const;
    /// A mob that carries an orbiting ring of petals: the glitch flower, whose
    /// ring is decoration, and the dandelion, whose ring is ammunition.
    ///
    /// `rotation` and `mirrored` are the ones drawMobBody resolved for the
    /// ordinary artwork path, passed in rather than re-derived: a mob drawn
    /// here has to face the way the same mob would if it had no ring.
    /// `bodyShift` is the resolved `visualOffsetX/Y`, and moves the body only.
    /// A ring mob's DECORATIVE ring of petals about the origin, laid out off
    /// its drawn `radius`; nothing for an ammunition ring.
    /// Render the decorative ring.
    /// Time O(ticks + T), space O(S) (including drawPetal()).
    void drawDecorativeRing(Canvas&, const MobConfig&, Rarity rarity, double radius,
                            double timeSeconds) const;
    // Render the petal ring mob.
    // Time O(T), space O(S) (including draw calls).
    void drawPetalRingMob(Canvas&, const MobConfig&, const MobDraw&, double radius, double rotation,
                          bool mirrored, Vec2 bodyShift, double timeSeconds,
                          const MobMotion* motion = nullptr) const;
    /// How drawMobBody will pose a mob this frame: its animation clock, drawn
    /// size and fade after any death pop, facing, mirroring and art offset.
    /// False when there is nothing to draw. Shared with the web build's glitch
    /// atlas, which has to paint a glitch flower exactly as the entity pass
    /// then places it.
    struct MobPose {
        double timeSeconds = 0;
        double diameter = 0;
        double alpha = 1.0;
        double rotation = 0;
        bool mirrored = false;
        Vec2 bodyShift;
    };
    // Check the pose mob.
    // Time O(1), space O(1).
    bool poseMob(const MobDraw&, const MobConfig*, double zoom, double clockSeconds, MobPose&) const;
    /// The radius a glitch flower's tear has to cover: the ring, not just the
    /// body.
    /// Get the glitch flower reach.
    /// Time O(1), space O(1).
    double glitchFlowerReach(const MobConfig&, const MobPose&) const;
    /// The garbage mob (mobs.json `$garbage`): paintGarbagePile's pile,
    /// seeded on its net id, built from droppablePetals() and drawn with this
    /// renderer's petal artwork.
    /// Render the garbage pile.
    /// Time O(n^2), space O(bytes).
    void drawGarbagePile(Canvas&, std::uint32_t netId, double baseSize, double timeSeconds) const;
    /// The eased eye offset a flower-shaped mob looks along. Keyed by netId so
    /// each mob eases on its own.
    ///
    /// A mob that turns is read straight off its facing. One drawn upright has
    /// none to read: the server pins `hideRotation` mobs at angle zero (see
    /// steerFacing), so its eyes would sit staring east forever. For those the
    /// look direction is recovered from how the BODY is travelling, which is
    /// the same heading the facing would have carried.
    /// Get the mob eye.
    /// Time O(1), space O(1) (expected).
    Vec2 mobEye(const MobDraw& mob) const;
    /// The same idea for a PAINTED eye that looks in any direction -- the
    /// oracle's: a unit-ish vector in world space, eased toward the mob's
    /// facing with the flower eye's own time constant, so the pupil swings
    /// across the socket the way a flower's does rather than snapping. Kept
    /// on the MobEye beside the flower-face offset, which it never shares.
    /// Get the mob gaze.
    /// Time O(1), space O(1) (expected).
    Vec2 mobGaze(const MobDraw& mob) const;
    /// The mob's clock, the ground it has covered and how worked up it is,
    /// advanced to `clockSeconds` -- once a frame however often it is asked,
    /// like mobEye(). What a florr-ported painter animates from.
    /// Get the mob motion.
    /// Time O(1), space O(1) (expected).
    MobMotion mobMotion(const MobDraw& mob, double clockSeconds) const;
    /// How far a stinger mob's loaded missile is out of its tail, 0 (just
    /// fired, nothing to draw) to 1 (loaded). Read off the MobPace that
    /// mobMotion() advanced this frame.
    /// Get the sting load.
    /// Time O(1), space O(1) (expected).
    double stingLoad(const MobDraw& mob, const MobConfig& config) const;
    /// A stinger mob's LOADED missile: the ammunition's own artwork at the
    /// size the server will fire it, on the tail where the shot leaves from.
    /// Drawn under the body, which is what makes it read as coming out of it.
    /// `grown` is the death pop's scale, 1 for a live mob.
    /// Render the loaded sting.
    /// Time O(ticks + T), space O(S) (including drawPetal()).
    void drawLoadedSting(Canvas&, const MobConfig&, const MobDraw&, Vec2 screen, double rotation,
                         double grown, double zoom, double clockSeconds) const;
    /// Regular petal artwork for a garbage pile, in stable file-index order.
    /// Get the droppable petals.
    /// Time O(items * bytes), space O(bytes) (amortized).
    const std::vector<std::uint16_t>& droppablePetals() const;

    /// The spinning saw a worn cutter puts on the flower, in the caller's
    /// radius-25 art space. Drawn before the body so it reads as carried
    /// behind, and never as an orbiting petal -- a cutter takes no ring place.
    /// Render the cutter blade.
    /// Time O(n^2), space O(bytes).
    void drawCutterBlade(Canvas&, std::uint16_t equipFlags, double timeSeconds) const;
    /// An Undead flower's bandage, wrapped over the body in its radius-25 art
    /// space: the petal's own picture, upright, at florr's worn-centre scale.
    /// Render the undead wrap.
    /// Time O(n^2), space O(bytes).
    void drawUndeadWrap(Canvas&, double timeSeconds) const;

    /// The face, at an explicit mouth curve. A corpse is the one caller that
    /// needs a mouth the live attack/defend bits would never produce, and the
    /// digger the one that needs a body that is not flower yellow.
    /// Render the face.
    /// Time O(n^2), space O(bytes).
    void drawFace(Canvas&, std::uint8_t faceFlags, std::uint16_t equipFlags, double eyeX, double eyeY,
                  double mouth, double timeSeconds, std::uint32_t bodyColor = 0xFFE763u) const;

    /// Draws `body` (centred on the origin of the canvas it is handed) through
    /// the scanline tear. Shared by the Glitch cosmetic and the glitch flower.
    /// Render the glitch effect.
    /// Time O(T), space O(S).
    void drawGlitched(Canvas&, Vec2 screen, double radius, std::uint32_t seed, double timeSeconds,
                      const std::function<void(Canvas&)>& body) const;

    /// Name, health bar and level, all below the flower. Drawn BEFORE the body
    /// so a grown flower paints over its own plate rather than under it.
    /// Render the player plate.
    /// Time O(bytes + T), space O(bytes + S).
    void drawPlayerPlate(Canvas&, const RemoteEntity&, const Camera&, Vec2 at,
                         double timeSeconds) const;
    /// "@accountname" in green, centred just over the flower's head: every
    /// flower's, the viewer's own included. Nothing for a bot.
    /// Render the player handle.
    /// Time O(bytes + pixels), space O(bytes + pixels).
    void drawPlayerHandle(Canvas&, const RemoteEntity&, const Camera&, Vec2 at) const;
    /// A flower's health bar alone, at `opacity` of its usual strength: the
    /// plate's, and the one under the viewer's own flower.
    /// Render the flower health bar.
    /// Time O(items), space O(1).
    void drawFlowerHealthBar(Canvas&, const RemoteEntity&, const Camera&, Vec2 at, double timeSeconds,
                             double opacity) const;
    /// The viewer's own health bar, as far under the body as gardn hangs a
    /// flower's. Faded out while the flower is whole and unshielded.
    /// Render the self health bar.
    /// Time O(items), space O(1).
    void drawSelfHealthBar(Canvas&, const RemoteEntity&, const Camera&, Vec2 at,
                           double timeSeconds) const;
    /// How much of the viewer's own health bar is showing, 0 to 1.
    /// Get the self health bar opacity.
    /// Time O(1), space O(1).
    double selfHealthBarOpacity(const RemoteEntity&) const;
    /// The mana bar, in that same slot, sliding down to make room while the
    /// health bar is in it.
    ///
    /// Only the viewer's own flower has one, because mana is not replicated
    /// for anybody else.
    /// Render the self mana bar.
    /// Time O(bytes), space O(bytes).
    void drawSelfManaBar(Canvas&, const RemoteEntity&, const Camera&, Vec2 at) const;
    // Render the corpse.
    // Time O(T), space O(S) (including hitTint() and drawDeadFlower()).
    void drawCorpse(Canvas&, const RemoteEntity&, const Camera&, Vec2 at, double timeSeconds) const;
    /// Every live bubble, over the flower that said it. Drawn last of all, on
    /// top of the whole world: a line somebody is saying must not end up
    /// behind a mob that happens to be standing in front of them.
    /// Render the chat bubbles.
    /// Time O(items + T), space O(S) (including textWidth() and text()).
    void drawChatBubbles(Canvas&, const EntityMap&, const Camera&, Vec2 selfDrawn) const;
    // Render the petal sprite.
    // Time O(n^2), space O(bytes).
    void drawPetalSprite(Canvas&, const RemoteEntity&, const Camera&, Vec2 at,
                         double timeSeconds) const;
    /// The soft disc under an emissive petal. cpp_canvas has no radial
    /// gradient, so this is the same three-stop ramp painted as nested discs.
    /// `bands` buys smoothness with one filled disc each, which is why a glow
    /// the size of the screen asks for fewer of them.
    /// Render the petal glow.
    /// Time O(1), space O(1).
    void drawPetalGlow(Canvas&, double radius, std::uint32_t rgb, int bands = 16) const;

    /// Green, or the invulnerability yellow fading back to green over the
    /// 500 ms after a spawn shield drops.
    /// Get the health bar color.
    /// Time O(items), space O(1) (expected).
    std::uint32_t healthBarColor(const RemoteEntity&, double timeSeconds) const;

    /// How much bigger than the 25-unit artwork this flower draws. Petal size
    /// modifiers are the only thing that moves it, and the server folds them
    /// into the replicated body radius, so it is recovered by dividing that
    /// back out by what the flower's level alone would have asked for.
    /// Get the player size multiplier.
    /// Time O(1), space O(1).
    double playerSizeMultiplier(const RemoteEntity&) const;

    /// The skin a flower is wearing, or null when it wears none, its id is
    /// unknown to this client, or no catalog is set.
    /// Get the worn skin.
    /// Time O(items * bytes), space O(1).
    const CustomSkin* wornSkin(const RemoteEntity&) const;
    /// The same by id: null for an empty or unknown one.
    /// Get the skin by ID.
    /// Time O(items * bytes), space O(1).
    const CustomSkin* skinById(const std::string& id) const;
    /// A skin's shapes in the radius-25 art space, through the bitmap cache.
    /// Render the skin.
    /// Time O(bytes + T), space O(1).
    void paintSkin(Canvas&, const CustomSkin&) const;

    const ContentRegistry* content_ = nullptr;
    /// Which petal is the plain animated rainbow (isPlainRainbowArt), asked
    /// once per content: its shots are drawn as one circle each.
    mutable const ContentRegistry* rainbowCheckedFor_ = nullptr;
    mutable std::uint16_t rainbowIndex_ = 0xFFFF;
    const std::vector<LightDisc>* lightClip_ = nullptr;
    const SpriteCache* sprites_ = nullptr;
    const std::vector<CustomSkin>* skinCatalog_ = nullptr;
    const ChatBubbles* chatBubbles_ = nullptr;
    const SelfState* selfState_ = nullptr;
    const Terrain* terrain_ = nullptr;
    const WorldMaps* worldMaps_ = nullptr;
    const MapData* adminArenaMap_ = nullptr;
    const std::uint32_t* adminArenaRevision_ = nullptr;
    /// The arena revision the caches were filled at. See setAdminArenaMap().
    mutable std::uint32_t adminArenaSeen_ = 0;
    /// The last map artFor() resolved, and its art in artFiles() order. One
    /// entry is enough: a frame draws one realm, and a realm change is rare.
    /// Null entries are files the data directory does not hold, which draw
    /// nothing.
    mutable const MapData* artMap_ = nullptr;
    mutable std::vector<const SvgDocument*> art_;
    /// The wall Dynamic Skybox repeats past artMap_'s edge, once worked out
    /// (pickBoundaryArt). Forgotten whenever artFor() resolves a map again,
    /// which is also what an admin arena rebuilt in place does.
    mutable bool boundaryArtKnown_ = false;
    mutable const SvgDocument* boundaryArt_ = nullptr;
    /// The endless realm's chunks this renderer is holding -- the ones on
    /// screen and a ring round them -- by chunk key, and the art their shared
    /// tileset resolves to (every chunk embeds the same one).
    mutable const void* endlessWorld_ = nullptr;
    mutable std::unordered_map<std::uint64_t, std::shared_ptr<const TiledMap>> endlessChunks_;
    mutable std::vector<const SvgDocument*> endlessArt_;
    std::vector<Effect> effects_;
    struct UniversalEcho {
        Vec2 position;
        double radius = 0;
        double ageSeconds = 0;
    };
    // Separate from combat numbers: a busy fight cannot swallow its wave cue.
    std::vector<UniversalEcho> universalEchoes_;
    struct JellyfishRing {
        Vec2 origin;
        double radius;
        double startedMillis;
        Path2D path;
    };
    std::vector<JellyfishRing> jellyfishRings_;
    Realm universalEchoRealm_ = Realm::Overworld;
    std::uint32_t universalEchoEpoch_ = 0;

    /// Lightning arms still flashing, kept apart from the effect pool for the
    /// same reason the drop shimmer is: one strike lands two dozen of them at
    /// once and would evict every damage number on screen.
    std::vector<LightningBolt> bolts_;

    /// Every grain a drop throws -- the steady shimmer and the burst it lands
    /// with -- kept apart from the effect pool. The grains have no shared
    /// birth, no shared death, and nothing to group them by: one flat pool of
    /// independent particles is what that is. Putting them in `effects_` also
    /// starved them twice over -- a single drop keeps roughly a hundred grains
    /// alive against a 256-effect pool for the whole screen, and the landing
    /// burst arrives in the same tick as a dying mob's damage numbers, which
    /// is exactly when that pool is fullest.
    ///
    /// Drawn at the head of the drop layer, not with the effects: they belong
    /// under the loot they come off.
    std::vector<EffectParticle> dropSparkles_;

    /// The drops on screen, by net id, and what each was last seen holding. A
    /// removal arrives as an absence rather than an event, so the outgoing
    /// animation has nowhere else to read the drop's plate from.
    std::unordered_map<std::uint32_t, DyingDrop> knownDrops_;
    /// Drops still sliding in, and drops the snapshot has already dropped but
    /// that are still flying to their taker or spinning out.
    std::unordered_map<std::uint32_t, DropSpawn> dropSpawns_;
    std::vector<DyingDrop> dyingDrops_;
    /// Composite a departing Sacrifice or an invulnerable fly before fading it.
    mutable std::unique_ptr<Canvas> fadeLayer_;

    /// Mobs the server has destroyed, still playing their 200 ms death
    /// animation. Bounded: past the cap the oldest simply stops animating,
    /// which is invisible in the crowd that produced it.
    std::vector<DyingMob> dying_;
    /// Petals and shots the server has destroyed, the same way.
    std::vector<DyingPetal> dyingPetals_;

    /// The last state each visible mob was drawn in. A Killed event arrives
    /// AFTER the snapshot has already erased the entity, so the death
    /// animation has nowhere else to read the mob's size and artwork from.
    mutable std::unordered_map<std::uint32_t, MobDraw> mobShadows_;

    /// What each flower-shaped mob's eyes are doing, keyed by netId.
    struct MobEye {
        /// The eased pupil offset itself, in the flower's radius=25 space.
        Vec2 offset;
        /// Where the body was DRAWN last frame, and the smoothed step between
        /// frames. Only an upright mob needs them -- it has no facing to look
        /// along, so its travel is where the direction comes from.
        Vec2 lastPosition;
        Vec2 step;
        /// The last direction worth looking along. Held while the mob stands
        /// still, so stopping does not roll the eyes back east.
        double heading = 0;
        /// mobGaze()'s eased look, and whether it has been seeded yet --
        /// separately from `offset`, because the entry may already exist for
        /// another reason by the first frame this is asked.
        Vec2 gaze;
        bool gazeLive = false;
        /// The frame `offset` was last eased in. mobEye() eases once a frame
        /// and answers the same again if asked twice -- a glitched ring mob
        /// is painted into the web glitch atlas and then again in its place.
        std::uint64_t easedFrame = 0;
    };
    mutable std::unordered_map<std::uint32_t, MobEye> mobEyes_;

    /// What each mob's painter animates from (MobMotion), keyed by netId and
    /// advanced once a frame by mobMotion(). florr keeps these numbers on the
    /// mob object it draws, so they start when this client first draws the
    /// mob and live as long as it keeps drawing it.
    struct MobPace {
        double clockMs = 0;
        double distance = 0;
        double speed = 0;
        double aggro = 0;
        double aggroMs = 0;
        /// The frame clock and the drawn position at the last advance.
        double lastSeconds = 0;
        Vec2 lastPosition;
        std::uint64_t advancedFrame = 0;
        /// A stinger's reload as this client saw it: whether the server says
        /// the missile is out, and how long since it went.
        bool unloaded = false;
        double unloadedMs = 0;
    };
    mutable std::unordered_map<std::uint32_t, MobPace> mobPaces_;

    /// The hits each body is still flashing from, oldest first: when the
    /// Damage event was ingested and the intensity it flashes at. Stamped
    /// with the clock of the frame that first DRAWS it (see update()), so the
    /// white first tenth is on screen rather than spent before the frame.
    /// `share` is the total of the hits it stands for: every Damage event
    /// ingested before that frame folds into the one unstamped flash.
    struct HitFlash {
        double atSeconds = -1.0;
        double share = 0.0;
        float intensity = 0.0f;
    };
    std::unordered_map<std::uint32_t, std::vector<HitFlash>> hitFlashes_;
    /// The viewer's own loadout tiles, by slot, flashed the same way.
    std::array<std::vector<HitFlash>, kLoadoutActiveSlots> slotFlashes_;

    /// Folds a hit for `share` of the bar into the flash `hits` is yet to
    /// draw, or starts one.
    /// Combine the hit.
    /// Time O(hits), space O(1) (amortized).
    static void foldHit(std::vector<HitFlash>& hits, double share);
    /// Render the Apex Sacrifice inventory tile running on stick legs, with a face.
    /// Time O(T), space O(S) (including drawItemTile()).
    void drawSacrificeRunner(Canvas&, const Camera&, Vec2 at, const DyingDrop&, double scale,
                             double alpha) const;
    /// Stamps the flashes no frame has drawn yet with this one's clock, and
    /// drops the ones that have run out.
    /// Advance the flashes.
    /// Time O(hits), space O(1).
    void ageFlashes(std::vector<HitFlash>& hits) const;
    /// What `hits` composite to now: see hitTint().
    /// Get the composite flashes.
    /// Time O(hits), space O(1).
    Color compositeFlashes(const std::vector<HitFlash>& hits) const;

    /// The screen shake (see shakeOffset()): the decaying pool of hits on the
    /// viewer's flower, the level eased toward "hit recently", when the last
    /// hit landed and whether it is still being held, and this frame's push.
    double shakePool_ = 0.0;
    double shakeLevel_ = 0.0;
    double shakeHitSeconds_ = 0.0;
    bool shakeHeld_ = false;
    Vec2 shakeOffset_;

    /// Damage landed on each target dummy over the last ten seconds, which is
    /// the window the TypeScript server reported DPS over.
    mutable std::unordered_map<std::uint32_t, std::deque<std::pair<double, double>>> dummyDamage_;

    /// Built on first use from the content registry; the registry is immutable
    /// after load, so one pass is enough.
    mutable std::vector<std::uint16_t> droppablePetals_;

    /// The mobs drawn this frame, drained into the label pass afterwards. In
    /// the browser build every bar is drawn after every body, so a mob drawn
    /// later can never cover an earlier one's name.
    mutable std::vector<MobDraw> mobLabels_;
    /// The mob plate text runs (names, tiers, "Summon", DPS) drawn this frame,
    /// reset with mobLabels_; drawMobLabel stops at kMaxMobTextDraws.
    mutable int mobTextDraws_ = 0;

    /// Advanced by update(), so the parts of the draw and ingest paths that
    /// need a clock (the invulnerability fade, the damage-number throttle) do
    /// not each invent one.
    double nowSeconds_ = 0;
    /// When each sacrifice ritual in view was first drawn, by net id: the
    /// pentagram is traced over kSacrificeRitualMillis from then. A ritual
    /// first seen already complete (StateRitualComplete) is drawn whole.
    mutable std::unordered_map<std::uint32_t, double> ritualSeen_;
    /// The rituals the last draw had on screen still tracing, and how far each
    /// has got -- the draw is where "on screen" is known, and the next update
    /// turns them into shake (see shakeOffset()).
    mutable std::vector<std::pair<std::uint32_t, double>> ritualsTracing_;
    /// Per ritual, the clock its next shake push is due at.
    std::unordered_map<std::uint32_t, double> ritualNextPush_;
    /// The clock at the previous ingest: the drops emit the grains due between
    /// it and now (see grainsDue), and the petals' glint roll is scaled by it.
    double lastIngestSeconds_ = 0;

    /// netId -> the moment invulnerability ended, or -1 while it still holds.
    mutable std::unordered_map<std::uint32_t, double> invulnFade_;

    /// Which realm the view being drawn is in; decides what goes under the
    /// entities. Taken from the WorldView on each draw.
    mutable Realm realm_ = Realm::Overworld;

    struct Rift {
        bool open = false;
        Realm realm = Realm::Overworld;
        Vec2 position;
        double radius = 0.0;
    };
    Rift rift_;
    /// When this client first drew the rift now open; negative when none is.
    mutable double riftOpenedAtSeconds_ = -1.0;
    WaveBiome waveBiome_ = WaveBiome::Garden;
    double waveRadius_ = kWavesStartRadius;
    /// The edge as drawn: it eases out after the server's when the disc grows
    /// (flooooio lerps its MapRadius the same way), and snaps when it shrinks,
    /// which only a new game does.
    mutable double waveRadiusDrawn_ = -1.0;
    mutable double waveRadiusAt_ = 0.0;

    mutable SectionTiming timing_;
    mutable SectionOps ops_;
    mutable TerrainFrameStats terrainStats_;
    /// The op count at the last boundary, so each phase gets the difference.
    mutable int opMark_ = 0;
    // Count canvas operations.
    // Time O(1), space O(1).
    static int canvasOps();
    // Record the cost of a drawing pass.
    // Time O(1), space O(1).
    void chargeOps(int& bucket) const;

    /// Mob damage numbers accumulate for 100 ms before one number is emitted,
    /// so a ring of petals landing in the same tick reads as one hit and not
    /// as a column of tiny ones. Keyed by net id with a poison bit above it:
    /// one shared bucket would let a poison tick land inside a petal hit's
    /// window and repaint the whole total purple.
    std::unordered_map<std::uint64_t, double> damageTextAt_;
    std::unordered_map<std::uint64_t, double> damagePending_;

#ifdef __EMSCRIPTEN__
    // The web build's glitch buffers: ONE atlas holding every body that is
    // bursting this frame, and one tint surface holding its red and cyan
    // copies side by side. Both are drawn once, before the entity pass, and
    // only ever read from after it -- each glitched body then blits its bands
    // and its fringe out of them in its own place in the draw order.
    //
    // Why not a scratch buffer per burst, as native has: in a browser every
    // offscreen canvas that is redrawn in a frame is a GPU raster flush of its
    // own, and redrawing one the page has already drawn from that frame also
    // forces a whole-surface copy first. Per burst that was the body buffer
    // plus a tint surface built twice -- six legendary glitch flowers traced
    // at 9.7 flushes a frame and a crowd of twenty at 41, against 1 for any
    // number of hornets -- and a buffer that only ever grew made each copy
    // the size of the largest glitched body seen all session (92% GPU on an
    // M2 after one 8x flower). The atlas adds two flushes to a frame, however
    // many bodies are glitching: both of those scenes trace at 3. Native
    // writes pixels in place and has neither cost, so it keeps its single
    // buffer below.
    struct GlitchCell {
        int x = 0;
        int y = 0;
        /// The body square it holds, in canvas units -- drawGlitched's `side`
        /// -- and the atlas pixels per unit it was laid down at.
        int side = 0;
        double scale = 1.0;
    };
    struct GlitchAtlas {
        std::unique_ptr<Canvas> bodies; ///< size x size
        std::unique_ptr<Canvas> tints;  ///< 2*size x size: red copies, then cyan
        int size = 0;
        bool overflowed = false; ///< ran out of room last frame: grow
        std::uint64_t usedFrame = 0;
    };
    /// Lays down this frame's bursting bodies and their tints. `onScreen` is
    /// the entity pass's own cull, so only what will be drawn takes a cell.
    /// Prepare the glitch atlas.
    /// Time O(entities + items log items), space O(log items).
    void prepareGlitchAtlas(const EntityMap&, const Camera&, Vec2 selfDrawn, double timeSeconds,
                            const std::function<bool(Vec2, double)>& onScreen) const;
    /// Shelf-packs one body into the atlas and paints it there. False when the
    /// atlas is full, and the body then draws without the effect this frame.
    /// Place the glitch body.
    /// Time O(1), space O(1).
    bool placeGlitchBody(std::uint32_t seed, int side, const std::function<void(Canvas&)>& body) const;
    mutable GlitchAtlas glitchAtlas_;
    /// This frame's cells, by the seed drawGlitched is called with.
    mutable std::unordered_map<std::uint32_t, GlitchCell> glitchCells_;
    mutable int glitchShelfX_ = 0;
    mutable int glitchShelfY_ = 0;
    mutable int glitchShelfRow_ = 0;
    mutable int glitchShelfWidth_ = 0;
#else
    // A single transparent buffer is reused one flower at a time for the
    // Glitch flag. It grows with the largest on-screen flower and never needs
    // to survive a frame, so sharing avoids a canvas allocation per player.
    // Natively the chromatic fringe is folded into a tinted blit, so there is
    // no second surface. The web build's atlas above explains why it cannot
    // work this way.
    mutable std::unique_ptr<Canvas> glitchBody_;
    mutable int glitchSide_ = 0;
#endif
    /// Advanced once per draw(). What mobEye's once-a-frame easing counts by.
    mutable std::uint64_t frame_ = 0;

    /// The terrain chunk cache. Every chunk in it was baked for one source (a
    /// map, or the endless world) at one scale and one chunk size; a frame
    /// that wants any other empties it.
    struct TerrainChunk {
        Canvas bitmap;
        std::size_t bytes = 0;
        /// The frame it was last blitted in, for eviction.
        std::uint64_t usedFrame = 0;
    };
    struct TerrainChunks {
        /// TerrainSource::key.
        const void* source = nullptr;
        /// Device pixels per world unit.
        double scale = 0.0;
        /// Cells along a chunk's side.
        int cells = 0;
        /// By (row << 32 | column) of the chunk.
        std::unordered_map<std::uint64_t, TerrainChunk> chunks;
        std::size_t bytes = 0;
    };
    mutable TerrainChunks terrainChunks_;
    /// The generation baked ahead at the anticipated zoom (setAnticipatedZoom).
    /// When the zoom changes to it, it and terrainChunks_ trade places, so
    /// toggling antennae back and forth swaps two ready generations.
    mutable TerrainChunks terrainAhead_;
    /// The generation before terrainChunks_, kept when the scale changes so a
    /// chunk of the new one not baked yet is drawn from it, rescaled, rather
    /// than painted straight -- which at the antennae's zoom is tens of
    /// thousands of fills, the hitch every zoom change used to be. Evicted
    /// first when the budget is reached.
    mutable TerrainChunks terrainStale_;
    /// Empties all three generations.
    /// Drop the terrain chunks.
    /// Time O(1), space O(1).
    void dropTerrainChunks() const {
        terrainChunks_ = TerrainChunks{};
        terrainAhead_ = TerrainChunks{};
        terrainStale_ = TerrainChunks{};
    }
    /// See setZoomEasingTarget.
    double zoomEasingTarget_ = 0.0;
    float terrainCacheDensity_ = 0.0f;
    /// See setAnticipatedZoom.
    double anticipatedZoom_ = 0.0;

    /// Every web's strands at radius one, built on first use. Geometry only,
    /// so a lost GPU context does not take it with it.
    mutable Path2D webPath_;
    /// The same at a few dozen pixels across: spokes and two straight rings.
    mutable Path2D webLitePath_;
    struct QueuedWeb {
        Vec2 screen;
        double radius = 0.0;
        double angle = 0.0;
        bool electric = false;
        double timeSeconds = 0.0;
    };
    /// This frame's webs, queued by drawEntity for drawWebs.
    mutable std::vector<QueuedWeb> webs_;
    struct RadiationCloud {
        Vec2 screen;
        double radius = 0.0;
    };
    /// This frame's clouds, queued by drawEntity for drawRadiation.
    mutable std::vector<RadiationCloud> radiationClouds_;
    /// One cloud, baked once; and the screen-covering layer they are laid in.
    mutable std::unique_ptr<Canvas> radiationSprite_;
    mutable std::unique_ptr<Canvas> radiationLayer_;
#ifdef __EMSCRIPTEN__
    bool terrainCache_ = true;
    double chunkBakeMillis_ = kChunkBakeMillisPerFrame;
#else
    bool terrainCache_ = false;
    double chunkBakeMillis_ = 0.0;
#endif
};

} // namespace flix
