// A player's flower: joining the world and leaving it, input, respawning, and
// the body itself -- built from the account, kept in step with it, saved back
// into it and taken out of the world.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/game_server.h"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <utility>

#include "server/achievements.h"
#include "server/chat_moderation.h"
#include "server/game_server_internal.h"
#include "server/routine_log_policy.h"
#include "server/text.h"
#include "server/systems/petals.h"
#include "server/systems/spawning.h"
#include "shared/ecs/components/digger.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/prefabs/player.h"
#include "shared/game/config.h"
#include "shared/game/skills.h"

namespace flix {

namespace {

/// Clamp on the viewport a client may claim, per axis, when nothing it wears
/// pulls the camera out. A client asking to see the whole map is asking for an
/// advantage, and for the server to build it a snapshot of the entire world.
constexpr double kMaxViewportAxis = 2600.0;

/// Headroom on a camera petal's ceiling for the client's own rounding: it
/// reports its window divided by its zoom, rounded, and a design-unit window
/// can come out a unit over 1920.
constexpr double kViewportCeilingSlack = 1.01;

} // namespace

/// The viewport a flower may claim: what its client reported, clamped to what
/// that flower can honestly be drawing.
///
/// The ceiling is not flat, because the camera petals legitimately show more
/// world. Eternal antennae draws ten default screens' worth of width, and a flat
/// 2600 clamp streamed and woke barely a quarter of it: mobs were culled in
/// plain view, and the spawn bands stayed empty outside a box around the
/// flower. So it is the default screen divided by the zoom the body's OWN worn
/// loadout grants -- the rule the client draws by (petalCameraZoom) -- and
/// never below the flat allowance every flower has always had. A client still
/// cannot claim more than its loadout pays for.
/// Get the claimable viewport.
/// Time O(items * bytes), space O(bytes).
Vec2 claimableViewport(World& world, Entity body, const ContentRegistry& content, double width,
                       double height) {
    double zoom = 1.0;
    if (const Loadout* loadout = world.tryGet<Loadout>(body)) {
        for (int i = 0; i < kLoadoutActiveSlots; ++i) {
            // Resolved, as the client resolves it: a mimic beside a third eye
            // pulls the camera out as one at the mimic's tier.
            const EquippedPetal slot = equippedPetal(content, *loadout, i);
            if (slot.empty()) continue;
            zoom = std::min(zoom, petalCameraZoom(content, slot.configIndex, slot.rarity));
        }
    }
    // Guard malformed loadout values without granting an encounter camera override.
    zoom = std::max(zoom, 0.05);
    const double ceilingX = std::max(kMaxViewportAxis, kViewportWidth / zoom * kViewportCeilingSlack);
    const double ceilingY = std::max(kMaxViewportAxis, kViewportHeight / zoom * kViewportCeilingSlack);
    return {clamp(width, 320.0, ceilingX), clamp(height, 240.0, ceilingY)};
}

// Bring a player into the world.
// Time O(items + bytes + T), space O(bytes + S) (expected).
void GameServer::handleJoin(Session& session, net::Connection& connection, ByteReader& reader) {
    const double width = reader.u16();
    const double height = reader.u16();
    std::string where = reader.str();
    const std::string name = reader.str();
    bool wantsPrestige = reader.u8() != 0;
    if (!reader.ok()) return;
    if (!session.authenticated()) return;
    if (session.playing()) return;
    if (helConfinementRemaining(session) > 0.0) {
        where.clear();
        wantsPrestige = false;
        sendNotice(
            connection, net::NoticeSeverity::Warning,
            "Dark Mark binds you to Hel for five minutes. You will return to Hel until it expires.");
    }

    // The nameplate, not the account. Kept on the session so a respawn keeps
    // the name the player typed rather than reverting to their login. Judged
    // as it will be drawn, so after sanitising, and refused as a chat line is.
    // A Bad notice is what takes the client's loading screen back down to the
    // lobby, where the player can change the name.
    const std::string nameplate = sanitizePlayerName(name);
    std::string refusedFor = blockedWordInName(nameplate, database_.chatTerms());
    if (refusedFor.empty() && chatLineReversesText(escapedMarkup(nameplate))) {
        refusedFor = "reverses text";
    }
    if (!refusedFor.empty()) {
        std::printf("[names] refused the nameplate \"%s\" from %s (\"%s\")\n", nameplate.c_str(),
                    session.username.c_str(), refusedFor.c_str());
        sendNotice(connection, net::NoticeSeverity::Bad, "That name is not allowed. Pick another.");
        return;
    }
    session.displayName = nameplate;

    // Remembered on the session so a respawn returns to the spawn point the
    // player chose, rather than quietly sending them back to the beginner
    // ground. A choice no staged map defines is dropped here, once, with a
    // notice -- rather than silently every time they die.
    session.spawnChoice.clear();
    session.trialFloor = 0;
    session.trialRealm = Realm::Overworld;
    if (where.rfind(std::string(kTrialsSpawnChoice) + ":", 0) == 0) {
        if (!trialGroundsUnlocked(session)) {
            sendNotice(connection, net::NoticeSeverity::Bad,
                       "The Trial Grounds have not been discovered on this account.");
            return;
        }
        char* end = nullptr;
        const long requested = std::strtol(
            where.c_str() + std::char_traits<char>::length(kTrialsSpawnChoice) + 1, &end, 10);
        if (end == nullptr || *end != '\0' || requested < 1 || requested > kTrialFloorCount) {
            sendNotice(connection, net::NoticeSeverity::Bad,
                       "That Trial Grounds floor does not exist.");
            return;
        }
        // The gateway holds no chambers; the server the run is sent to finds
        // it one of its own.
        int available = gateway_ ? 0 : -1;
        for (int i = 0; available < 0 && i < kTrialRealmCount; ++i) {
            if (trials_[static_cast<std::size_t>(i)].phase == TrialPhase::Idle) {
                available = i;
                break;
            }
        }
        if (available < 0) {
            sendNotice(connection, net::NoticeSeverity::Bad,
                       "Every Trial Grounds instance is currently in use. Please try again.");
            return;
        }
        if (requested > unlockedTrialFloor(session)) {
            sendNotice(connection, net::NoticeSeverity::Bad,
                       "Clear the previous floors with " +
                           std::to_string(kTrialStarsToUnlockNextFloor) +
                           " or more stars each to unlock that trial.");
            return;
        }
        session.trialFloor = static_cast<int>(requested);
        session.trialRealm = trialRealm(available);
        session.spawnChoice = kTrialsSpawnChoice;
    } else if (where == kAdminArenaSpawnChoice) {
        if (!effectiveAdmin(session)) {
            sendNotice(connection, net::NoticeSeverity::Bad,
                       "Only admins may select the hosted arena. A host can bring you in.");
            return;
        }
        session.spawnChoice = where;
    } else if (where == kMazeSpawnChoice) {
        // The generated maze has no authored spawn rectangle.
        session.spawnChoice = where;
    } else if (where == kCustomSpawnChoice) {
        // The designs and the Custom-mode records are one process's: a
        // sharded game has nowhere that holds them both.
        if (gateway_) {
            sendNotice(connection, net::NoticeSeverity::Bad,
                       "The Custom mode is not available on this server.");
            return;
        }
        if (session.userId.empty()) {
            sendNotice(connection, net::NoticeSeverity::Bad, "Sign in to play the Custom mode.");
            return;
        }
        session.spawnChoice = where;
        // Allowed in all the same -- PVP needs no mobs -- but said, so an
        // empty disc does not look broken.
        bool designs = false;
        for (std::size_t i = content().fileMobCount(); i < content().mobCount() && !designs; ++i) {
            designs = !content().mob(static_cast<std::uint16_t>(i)).creationRetired;
        }
        if (!designs) {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "No mob designs yet: publish one from the Skin Studio's Mob tab to fill "
                       "the Custom mode.");
        }
    } else if (!where.empty() && where != "default") {
        if (worldMaps_.choice(where) != nullptr) {
            session.spawnChoice = where;
        } else if (worldMaps_.door(where) != nullptr) {
            // A door that exists but is not offered: a map marks it
            // `pickable: false`, and it is reached through a pad rather than
            // from the picker. An admin may still name it -- that is how a
            // screenshot rig reaches one -- but anyone else starts where the
            // picker would have let them.
            if (session.admin) {
                session.spawnChoice = where;
            } else {
                sendNotice(connection, net::NoticeSeverity::Warning,
                           "That door is reached from its biome; starting at the default.");
            }
        } else {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "That spawn point is not on this server; starting at the default.");
        }
    }

    // The prestige twin of that door, for a tree that holds the talent. The
    // arena and the maze have no twin, so the flag means nothing there and is
    // dropped rather than refused: the picker hides both while it is set.
    session.prestige = false;
    if (wantsPrestige && session.trialFloor == 0 && session.spawnChoice != kAdminArenaSpawnChoice &&
        session.spawnChoice != kArenaSpawnChoice && session.spawnChoice != kMazeSpawnChoice &&
        session.spawnChoice != kCustomSpawnChoice) {
        if (database_.progress(session.userId).skills.prestigeUnlocked()) {
            session.prestige = true;
        } else {
            sendNotice(connection, net::NoticeSeverity::Warning,
                       "Prestige is a talent; starting in the ordinary biome.");
        }
    }

    // The gateway of a sharded game has checked all of the above and has
    // nowhere to put a body: some server does.
    if (gateway_) {
        gwJoin(session, width, height);
        return;
    }

    const Entity entity = spawnPlayer(session, true);
    if (entity == NULL_ENTITY) {
        sendNotice(connection, net::NoticeSeverity::Bad, "Could not find a spawn point.");
        return;
    }

    const Vec2 viewport = claimableViewport(world_, entity, content(), width, height);
    world_.get<PlayerLocation>(entity).viewport = viewport;

    views_[session.connection].reset();
    welcomeIntoWorld(session, connection);
}

// Update the welcome into world.
// Time O(T), space O(S) (including writeMapGrid() and send()).
void GameServer::welcomeIntoWorld(Session& session, net::Connection& connection) {
    const Entity entity = session.entity;
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::JoinAccepted));
    w.u32(world_.get<NetId>(entity).value);
    w.position(world_.get<Transform>(entity).position);
    w.u32(tick_);
    // Which maze the server is playing: the client builds the same walls from
    // the day number alone.
    w.i64(activeMaze().day());
    // The map the body was put in: which realm, how big it is, and its exact
    // grid. Encoded, so a large map does not sit on the socket's backpressure
    // ceiling; it is the same grid collision runs on and cannot drift from it.
    writeMapGrid(w, *terrain_, world_.get<Transform>(entity).realm);
    connection.send(w);
    sendRiftState(connection);
    // The client's profile is the account's, and a body in the ring plays on
    // the arena kit instead; the maze body is on its own track. Restated here
    // so the panels show what the flower actually has from the first frame.
    sendProfile(session, connection);
    if (session.trialFloor > 0) startTrial(session, session.trialFloor);
}

// Remove a player from the world.
// Time O(T), space O(S) (including leaveTrial() and leaveWorld()).
void GameServer::handleLeave(Session& session, net::Connection& connection) {
    if (!session.playing()) return;
    if (leaveTrial(session)) return;
    // Abandon Game uses the active body's position before it is removed.
    // Continue keeps the original death position, even if the corpse moved.
    if (!session.checkpoint.origin) {
        if (const Transform* at = world_.tryGet<Transform>(session.entity))
            session.checkpoint.origin = RealmPoint{at->position, at->realm};
    }
    leaveWorld(session);
    sendProfile(session, connection);
}

// Leave the world.
// Time O(T), space O(S) (including abandonTrial() and persistPlayer()).
void GameServer::leaveWorld(Session& session) {
    // On the body, not the stage: a re-auth is about to change whose session
    // this is, and a body left on it past that point would be credited with
    // whatever it picks up by the account that comes next. persistPlayer
    // saves only a Playing session's, so a body the stage had stopped
    // vouching for is taken out unsaved -- see spawnPlayer for why.
    if (session.entity == NULL_ENTITY) return;
    abandonTrial(session);
    persistPlayer(session);
    // The body first, then the grant: a grantee steering somebody else's
    // flower lets go of it on the way out of the world, and taking the grant
    // first would move their view back onto a flower that is about to go.
    despawnPlayer(session, true);
    revokeTempAdmin(session.connection);
    session.adminArenaAdmitted = false;
    session.adminArenaHasReturn = false;
}

// Time O(1), space O(1).
bool GameServer::setPetalSpinFraction(Session& session, double fraction) {
    if (!(fraction >= 0.0 && fraction <= 1.0)) return false;
    session.petalSpinFraction = fraction;
    for (const Entity body : bodiesOf(session)) {
        if (PlayerInput* input = world_.tryGet<PlayerInput>(body)) input->petalSpinFraction = fraction;
    }
    return true;
}

// Apply the player's controls.
// Time O(items * bytes), space O(bytes).
void GameServer::handleInput(Session& session, ByteReader& reader) {
    const net::InputFrame input = net::InputFrame::read(reader);
    if (!reader.ok() || !session.playing()) return;
    if (!spend(session.inputAllowance)) return;

    // A replayed or reordered input must not move the player twice. TCP gives
    // ordering, but a client is free to send its own duplicates.
    if (input.sequence <= session.lastInputSequence) return;
    session.lastInputSequence = input.sequence;

    // Which flower the movement, the aim and the two buttons steer. A flower
    // an admin has taken over ignores its own player entirely, whichever half
    // they are in; the admin steers it instead, through whatever half is
    // active NOW, so a splitter switch moves the control with it. Both ends
    // are back-references on the sessions, which keeps this to one lookup on
    // the hottest path the server has.
    Entity steered = session.entity;
    if (session.controlledBy != 0) {
        steered = NULL_ENTITY;
    } else if (session.controlling != 0) {
        const Session* target = sessionFor(session.controlling);
        steered = target != nullptr && target->playing() ? target->entity : NULL_ENTITY;
    }
    if (PlayerInput* state = world_.tryGet<PlayerInput>(steered)) state->current = input;
    // What the other half of a split flower holds: the player's idle stance,
    // which the splitter reconcile writes onto it every tick.
    session.parkedInputFlags =
        static_cast<std::uint8_t>(((input.flags & net::InputInvertAttack) != 0 ? net::InputAttack : 0) |
                                  ((input.flags & net::InputInvertDefend) != 0 ? net::InputDefend : 0));

    // The window the client is drawing rides every input packet, so a resize or
    // a zoom widens what is replicated on the next tick rather than at the next
    // join. Zero means "unchanged", which is what a client that never learned
    // to report it sends.
    //
    // Always onto the sender's OWN body, whatever it is steering: the claim
    // culls this client's stream, decides what this body hears on Local and
    // keeps the spawner from putting mobs down in plain sight of it. An admin
    // watching through another flower is culled to this same claim by
    // replicate(), and the flower they are steering keeps its own player's.
    if (input.viewportWidth > 0 && input.viewportHeight > 0) {
        // Clamped against the loadout as it stands NOW, every frame, so taking
        // the antennae off shrinks the claim on the next packet.
        const Vec2 viewport = claimableViewport(world_, session.entity, content(), input.viewportWidth,
                                                input.viewportHeight);
        if (PlayerLocation* location = world_.tryGet<PlayerLocation>(session.entity)) {
            location->viewport = viewport;
        }
    }
}

// Respawn the player.
// Time O(T), space O(S) (including revokeTempAdmin() and respawnElsewhere()).
void GameServer::handleRespawn(Session& session) {
    if (!session.authenticated()) return;
    // A lent console is lent for one life. Dropping it here rather than on
    // death means the grantee keeps it while they are looking at the death
    // card, which is where the reference leaves it too.
    revokeTempAdmin(session.connection);
    // The map the client is still drawing. A corpse keeps its realm until it
    // is replaced, so this is what the client last heard; a session with no
    // body has told its client nothing since the join, and is restated
    // regardless.
    bool corpseRealmKnown = false;
    Realm corpseRealm = Realm::Overworld;
    if (session.playing() && world_.isAlive(session.entity)) {
        Health* health = world_.tryGet<Health>(session.entity);
        if (health && health->alive()) return; // not actually dead
        if (const Transform* corpse = world_.tryGet<Transform>(session.entity)) {
            corpseRealmKnown = true;
            corpseRealm = corpse->realm;
        }
        if (respawnElsewhere(session)) return;
        despawnPlayer(session, false);
    }
    if (respawnElsewhere(session)) return;
    const Entity reborn = spawnPlayer(session);
    // A flower that died in a map it teleported into comes back where its
    // spawn choice says -- usually another map. The snapshot stream restates
    // the body but never the realm, so the client would keep drawing the map
    // it died on under a body standing somewhere else: the same message a
    // pad sends, for the same reason.
    if (reborn != NULL_ENTITY) {
        const Transform* transform = world_.tryGet<Transform>(reborn);
        if (transform != nullptr && (!corpseRealmKnown || transform->realm != corpseRealm)) {
            sendRealmChange(session, transform->position);
        }
    }
    // A fresh arena run has a fresh kit; the same restatement the join makes.
    sendProfile(session);
}

// Collect the spawn blockers.
// Time O(mobs), space O(1).
void GameServer::collectSpawnBlockers(Realm realm, std::vector<MobDisc>& out) const {
    out.clear();
    Query<MobTag, Transform, Body> mobs{const_cast<World&>(world_)};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity, MobTag&, Transform& transform, Body& body) {
        if (transform.realm != realm) return;
        out.push_back({transform.position, body.radius});
    });
}

// Restore the player after revival.
// Time O(n), space O(bytes).
void GameServer::onPlayerRevived(Entity revived, Entity reviver) {
    Session* session = sessionForEntity(revived);
    if (session == nullptr) return;

    // The corpse's death has already been announced and the reaper has stopped
    // looking at it. Clearing the flag is what lets this body die a second
    // time: without it the next death is silent and the player is left standing
    // as a corpse nobody told them about.
    session->deathReported = false;
    session->checkpoint.origin.reset();
    net::Connection* connection = listener_.find(session->connection);
    if (connection == nullptr) return;

    // Whoever carried the yggdrasil, by the name on their nameplate -- a bot's
    // reads the same way a player's does. A reviver whose own body went away
    // between the raise and this call leaves the client its own fallback.
    std::string reviverName;
    if (reviver != NULL_ENTITY && world_.isAlive(reviver)) {
        if (const PlayerAccount* account = world_.tryGet<PlayerAccount>(reviver)) {
            reviverName = account->username;
        }
    }

    // The counterpart of the `Died` the reaper sent: without it the client
    // keeps the death card up and stops sending input, so a revived player
    // stands in the world unable to move.
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(net::ServerMessage::Revived));
    w.str(reviverName);
    connection->send(w);
}

// Ready may use a checkpoint only in the same biome. Check the live
// population now, since the player can spend any amount of time in the lobby.
std::optional<RealmPoint> GameServer::checkpointForJoin(const Session& session,
                                                        Realm chosenRealm) const {
    const auto& checkpoint = session.checkpoint;
    if (!checkpoint.origin || checkpoint.used >= cluster::RunCheckpoint::kLimit ||
        session.trialFloor > 0 || helConfinementRemaining(session) > 0)
        return std::nullopt;
    const RealmPoint origin = *checkpoint.origin;
    const MapData* map = worldMaps_.forRealm(origin.realm);
    if (!map || biomeOfRealm(origin.realm) != biomeOfRealm(chosenRealm)) return std::nullopt;
    // Avoid a second population scan on maps with only ordinary spawns.
    const auto& elements = map->elements();
    if (std::none_of(elements.begin(), elements.end(),
                     [](const MapElement& band) { return band.checkpoint; }))
        return std::nullopt;

    std::vector<MobDisc> blockers;
    collectSpawnBlockers(origin.realm, blockers);
    const auto point = map->checkpointSpawn(origin.position, *terrain_, &blockers);
    if (!point) return std::nullopt;
    return RealmPoint{*point, origin.realm};
}

// Spawn the player.
// Time O(bytes + T), space O(S).
Entity GameServer::spawnPlayer(Session& session, bool fromTitle) {
    session.marketAccess = false;
    // A fresh body is a new life; a shard Walk restores the same life instead.
    clearHelCorruption(session);
    // Never on top of a body the session still holds. Both callers arrive
    // with none -- handleJoin refuses a session that is playing, and a respawn
    // takes the corpse off first -- so one still attached here is a body some
    // change of stage forgot, which is how a repeated Hello used to strand a
    // flower per join. Overwriting session.entity would leave it standing for
    // good, so it is taken out first, with any control and split it is part
    // of. Removed rather than refused: a refused join leaves the stray body
    // exactly where it is and the socket unable to play. Removed with the
    // ordinary save, which is persistPlayer's to make or refuse, and it makes
    // it only for a Playing session. In the state this exists to catch -- a
    // stage that stopped saying Playing while the body stood -- that is a
    // refusal, and the right one: the account on the session may have changed
    // while the stage said there was no body, and a save then would write one
    // account's flower into another's record. The cost is whatever the stray
    // body earned after the saves stopped seeing it.
    if (session.entity != NULL_ENTITY || session.split()) {
        if (shouldLogRoutineActivity(session.username)) {
            std::printf("[SESSION] %s (connection %u) still held a body at spawn; removing it\n",
                        session.username.c_str(), static_cast<unsigned>(session.connection));
        }
        despawnPlayer(session, true);
        // A split with no active half to end it through, should one ever exist.
        endSplit(session, clockMillis_, false);
    }

    // Where a player appears is a property of the MAP, not of the player.
    // Level deliberately does not enter into it: picking a zone by tier reads
    // as if a high-level flower should start in high-tier ground, and what it
    // actually does is drop everyone into the mythic band in the middle of the
    // world, which nothing can walk out of.
    // The candidate has to be clear of the mobs standing on it, not only of
    // the walls: the reference refuses a spawn point that overlaps a body or
    // that has more than a handful of mobs within 200 units, which is what
    // stops a fresh flower materialising inside a swarm.
    Realm realm = spawnRealmFor(session);
    // A player who dropped while alive comes back where they were, if the
    // join is into the ordinary world and that map is still there. Taken
    // either way: a spot is for the next join, not one some day later.
    LogoutSpot resume;
    if (!session.userId.empty()) {
        const LogoutSpot held = database_.takeLogoutSpot(session.userId);
        bool found = false;
        const Realm heldRealm = held.held() ? worldMaps_.realmOfId(held.map, found) : Realm::Overworld;
        if (found && resumableRealm(realm) && resumableRealm(heldRealm) && session.trialFloor == 0 &&
            helConfinementRemaining(session) <= 0) {
            resume = held;
            realm = heldRealm;
        }
    }
    const auto checkpoint =
        fromTitle && !resume.held() ? checkpointForJoin(session, realm) : std::nullopt;
    Vec2 spawn;
    if (checkpoint) {
        realm = checkpoint->realm;
        spawn = checkpoint->position;
    } else if (resume.held()) {
        // On floor even if the map was edited under the spot.
        const Vec2 left = terrain_->settled(Vec2{resume.x, resume.y}, realm);
        spawn = terrain_->findOpenSpawn(rng_, left, kTileSize, realm);
    } else if (realm == kAdminArenaRealm) {
        spawn = terrain_->findOpenSpawn(rng_, terrain_->spawnPoint(realm), kTileSize, realm);
    } else if (realm == Realm::Arena) {
        spawn = kArenaSpawn;
    } else if (realm == kCustomRealm) {
        // Anywhere on the square: PVP ground with no fixed door to camp.
        spawn = customSpawnPoint();
    } else if (realm == Realm::Maze) {
        // Inside the entrance room, jittered so a party does not stack on one
        // point (src/server/playerManager.ts:168-179), and on floor whatever
        // the jitter did.
        spawn = terrain_->findOpenSpawn(rng_, activeMaze().spawn(), kMazeCellSize * 0.3, realm);
    } else if (isTrialRealm(realm) && session.trialFloor > 0) {
        spawn = kWavesCentre;
    } else {
        std::vector<MobDisc> blockers;
        collectSpawnBlockers(realm, blockers);
        const SpawnChoice* choice = chosenDoor(session);
        const MapData* map = worldMaps_.forRealm(realm);
        // The chosen rectangle first; its own map's default when the rectangle
        // is walled over or crowded; the overworld's default when the player
        // chose nothing at all.
        if (choice == nullptr || map == nullptr ||
            !map->spawnAt(worldMaps_.maps()[static_cast<std::size_t>(worldMapSlot(realm))]
                              .elements()[static_cast<std::size_t>(choice->element)]
                              .spawnId,
                          rng_, *terrain_, spawn, &blockers)) {
            const MapData* fallback = map != nullptr ? map : worldMaps_.forRealm(Realm::Overworld);
            spawn = fallback != nullptr ? fallback->defaultSpawn(rng_, *terrain_, &blockers)
                                        : terrain_->spawnPoint(realm);
        }
    }

    // The realm is settled on the session BEFORE the account is applied, and
    // the arena's scratch record with it: applyAccountToEntity reads both.
    session.realm = realm;
    // A Custom-mode record is kept between bodies, never dropped with one.
    stashCustomRun(session);
    session.arena.reset();
    if (realm == Realm::Arena) session.arena = startArenaRun(database_.progress(session.userId));
    if (realm == kCustomRealm) {
        session.arena = takeCustomRun(session);
        session.customRun = true;
    }
    if (realm == kAdminArenaRealm)
        applyHostedKit(session);
    else {
        session.eventKit.reset();
        session.eventRestricted.reset();
    }

    const Entity entity = createPlayerBody(session, realm, spawn);

    // A FRESH body only: full health and the respawn window. createPlayerBody
    // must never do either -- a splitter's second body is built by it too, and
    // it inherits what the flower it was cut from was carrying.
    Health& health = world_.get<Health>(entity);
    health.current = health.max;
    // Back with the health it left with, never less than a sliver.
    if (resume.held()) health.current = health.max * std::clamp(resume.health, 0.05, 1.0);
    health.invulnerableUntilMillis = monotonicMillis() + kRespawnInvulnerabilitySeconds * 1000.0;

    session.entity = entity;
    session.stage = SessionStage::Playing;
    // Same person, new body: whatever the last one did to a mob that is still
    // standing is this one's now, so a boss it softened up before dying is
    // still credited to them when it falls -- the line names them, not
    // nobody, and the gallery, XP and drops count them in. Only for the
    // account that body played for.
    if (session.lastBody != NULL_ENTITY && !session.userId.empty() &&
        session.lastBodyUserId == session.userId) {
        handOverCredit(session.lastBody, entity);
    }
    session.lastBody = NULL_ENTITY;
    session.lastBodyUserId.clear();
    // A fresh body has a death of its own still to announce.
    session.deathReported = false;
    session.checkpoint.origin.reset();
    session.checkpoint.used = checkpoint ? session.checkpoint.used + 1 : 0;
    // And a fresh life owes nothing to the last one's losses: a splitter on
    // the bar cuts this body in two on the next tick.
    session.splitReadyAtMillis = 0;
    // A player picks their door on the title screen, and a squad they joined
    // before going back to it is a squad they may now be standing three
    // biomes away from. This is the hole the join-time checks cannot close,
    // because nothing about the join goes through them.
    enforceSquadBiome(squadIdOf(session));
    // The roster carries WIRE IDS, and this player just acquired a new one.
    // Without this a squadmate's dot and party bar stay pinned to the body
    // they had before they died.
    if (const Squad* squad = squads_.forMember(squadIdOf(session))) broadcastSquadUpdate(*squad);
    return entity;
}

// Create the player body.
// Time O(bytes + T), space O(bytes + S).
Entity GameServer::createPlayerBody(Session& session, Realm realm, Vec2 spawn) {
    // Petals and pets inherit the body's side and its realm's PvP rules.
    Faction side{Team::Players, realm == Realm::Arena || realm == kCustomRealm ||
                                    (realm == kAdminArenaRealm && hostedArenaPvp_)};
    if (realm == kAdminArenaRealm) side.hostedTeam = hostedTeamFor(session);
    const Entity entity =
        prefab::player(world_, Transform{spawn, 0.0, realm}, side,
                       PlayerAccount{session.userId, session.nameplate(), session.connection,
                                     session.admin, session.username},
                       kPlayerBaseDamage);
    world_.get<PlayerInput>(entity).petalSpinFraction = session.petalSpinFraction;
    if (realm == Realm::Arena) world_.add<ArenaScore>(entity);

    const PlayerRecord& record = liveRecord(session);
    applyAccountToEntity(record, entity);
    // The worn name style is the ACCOUNT's, whatever record the body plays
    // from: a flower in the arena or on an event kit wears it too. Read
    // through the const accessor, so a spawn marks nothing for the journal.
    if (const PlayerRecord* account = std::as_const(database_).findProgress(session.userId)) {
        world_.ensure<PlayerVisuals>(entity).nameStyle = wornNameStyle(*account);
    }

    world_.add<NetId>(entity, NetId{netIds_.next()});
    return entity;
}

// Apply the account to entity.
// Time O(bytes + items), space O(bytes).
void GameServer::applyAccountToEntity(const PlayerRecord& record, Entity entity) {
    // Which realm the body is in decides which of the account's tracks it
    // plays on: the maze has its own XP and its own tree
    // (src/server/playerManager.ts:198-245), and the ring has a flat health
    // pool with talents switched off (src/server/playerManager.ts:812-824).
    const Transform* transform = world_.tryGet<Transform>(entity);
    const Realm realm = transform != nullptr ? transform->realm : Realm::Overworld;
    const bool maze = realm == Realm::Maze;
    // No tree at all where talents do not count (the Custom mode).
    static const SkillSet kNoSkills{};
    const SkillSet& skills = !talentsCountIn(realm) ? kNoSkills
                             : maze                 ? record.mazeSkills
                                                    : record.skills;

    // XP is seeded from the account ONCE, when the body is built. After that
    // the body is the authority: kills pay the live component, and the record
    // only catches up when persistPlayer runs -- at the end of every tick it
    // moved in (syncLiveProgress), on death and on leave. Re-seeding here, which every loadout edit and swap does,
    // rewound the flower to its last save: a level gained since then was
    // shown for a few frames and taken back, and the next save wrote the
    // rewound figure over the XP for good.
    const bool fresh = !world_.has<PlayerProgress>(entity);
    PlayerProgress& state = world_.ensure<PlayerProgress>(entity);
    if (fresh) {
        state.totalXp = maze ? record.mazeTotalXp : record.totalXp;
        state.level = levelFromTotalXp(state.totalXp).level;
    }
    state.stars = record.stars;
    // Copied out: the ensure<>() calls below can move this row to another
    // archetype and leave `state` pointing at whatever took its slot. The
    // level the stats are figured at, which is not always the flower's own.
    const int level = statLevel(realm, state.level);

    // Cosmetic skin bits are account data, and so is the worn custom skin --
    // the body is rebuilt on every respawn, so without this line a player who
    // dies comes back a plain flower. The temporary glitch bit stays on
    // PlayerVisuals and is intentionally not reset by a loadout edit.
    PlayerVisuals& cosmetics = world_.ensure<PlayerVisuals>(entity);
    cosmetics.renderFlags = record.renderFlags;
    cosmetics.equippedSkinId = record.equippedSkinId;

    // The tree is copied onto the body so the tick never reaches into storage.
    // Every path that changes it -- login, respawn, buying a tier, a reset --
    // comes back through here, which is what keeps the two in step.
    world_.ensure<PlayerSkillTree>(entity).skills = skills;

    Body& body = world_.ensure<Body>(entity);
    body.radius = playerRadiusForLevel(level);
    body.mass = 1.0;

    Health& health = world_.ensure<Health>(entity);
    const double previousFraction = health.max > 0 ? health.current / health.max : 1.0;
    health.max = realm == Realm::Arena
                     ? kArenaMaxHealth
                     : maxHealthForLevel(level) * skills.statScale(SkillId::PlayerHealth);
    // Preserve the FRACTION across a max-health change, so levelling up mid
    // fight neither heals you to full nor leaves you proportionally worse off.
    //
    // Clamped DOWNWARD only. This function also runs on every loadout edit and
    // every talent purchase, including ones sent from the death screen -- the
    // client keeps its panels live there and a corpse keeps its session. A
    // rescue that read "empty means full" would refill a dead flower's health
    // bar in front of everyone watching it, and arming respawn protection here
    // would hand out three seconds of immunity for the price of swapping two
    // empty loadout slots, over and over. Both belong to a fresh body, so both
    // live in spawnPlayer.
    health.current = clamp(health.max * clamp(previousFraction, 0.0, 1.0), 0.0, health.max);

    world_.ensure<ContactDamage>(entity).amount = bodyDamageForLevel(level);
    world_.get<ContactDamage>(entity).intervalMillis = 0.0;

    Loadout& loadout = world_.ensure<Loadout>(entity);
    // The Rift's ladders in the Custom mode: what every petal of the bar
    // fields is read through this (equippedPetal).
    loadout.scaling = scalingIn(realm);
    for (std::size_t i = 0; i < kLoadoutSlots; ++i) {
        const WornSlot worn = wornSlot(record, i, realm);
        if (loadout.slots[i].configIndex != worn.petalIndex || loadout.slots[i].rarity != worn.rarity)
            loadout.slots[i].terminalForm = kNoPetal;
        loadout.slots[i].configIndex = worn.petalIndex;
        loadout.slots[i].rarity = worn.rarity;
        // `broken` and `reloadReadyAtMillis` are deliberately NOT touched. They
        // are the ring's own bookkeeping: the petal pass arms a full reload on
        // any slot whose contents changed and leaves an unchanged one alone, so
        // clearing them here would wipe the timer of a slot the player did not
        // touch, and would make re-equipping the same petal over one that just
        // broke a way to dodge its reload entirely.
    }
}

// Apply the account to session.
// Time O(T), space O(S) (including enforceHostedRules() and applyAccountToEntity()).
void GameServer::applyAccountToSession(Session& session) {
    enforceHostedRules(session);
    const PlayerRecord& record = liveRecord(session);
    for (const Entity body : bodiesOf(session)) {
        if (body != NULL_ENTITY && world_.isAlive(body)) applyAccountToEntity(record, body);
    }
}

// Check the resumable realm.
// Time O(maps * bytes), space O(maps).
bool GameServer::resumableRealm(Realm realm) const {
    // One server only: a cluster deals flowers out to shards by map.
    if (shard_ || gateway_ || door_) return false;
    if (isDiscRealm(realm) || isTrialRealm(realm)) return false;
    // Null for the ring, the maze and the hosted arena.
    if (worldMaps_.forRealm(realm) == nullptr) return false;
    // A dungeon copy is one party's, and would not be theirs again.
    return !ubiquitousRealm(realm);
}

// Remember the logout spot.
// Time O(maps * bytes), space O(bytes + maps).
void GameServer::rememberLogoutSpot(const Session& session) {
    if (session.userId.empty() || !session.playing()) return;
    if (session.split() || session.inTrial()) return;
    if (session.arena || session.eventKit || session.adminArenaAdmitted) return;
    if (!world_.isAlive(session.entity)) return;
    const Health* health = world_.tryGet<Health>(session.entity);
    const Transform* transform = world_.tryGet<Transform>(session.entity);
    if (health == nullptr || !health->alive() || transform == nullptr) return;
    if (!resumableRealm(transform->realm)) return;
    LogoutSpot spot;
    spot.map = worldMaps_.forRealm(transform->realm)->id();
    spot.x = transform->position.x;
    spot.y = transform->position.y;
    spot.health = health->max > 0 ? std::clamp(health->current / health->max, 0.0, 1.0) : 1.0;
    database_.setLogoutSpot(session.userId, spot);
}

// Persist the player.
// Time O(log fields + bytes), space O(1).
void GameServer::persistPlayer(const Session& session) {
    if (session.eventKit) return;
    if (!session.playing() || !world_.isAlive(session.entity)) return;
    const PlayerProgress* progress = world_.tryGet<PlayerProgress>(session.entity);
    if (!progress) return;
    // The Custom mode's progress is its own record's, never the account's.
    if (session.customRun) {
        if (session.arena) {
            session.arena->totalXp = progress->totalXp;
            session.arena->stars = progress->stars;
        }
        return;
    }

    // Onto the track the body was playing on: a maze run's XP is the maze's,
    // and writing it into totalXP would destroy the outside level
    // (src/server/playerManager.ts:975-978).
    database_.setLiveProgress(session.userId, session.realm == Realm::Maze, progress->totalXp,
                              progress->stars);
}

// Remove the player.
// Time O(bytes + T), space O(bytes + S) (expected).
void GameServer::despawnPlayer(Session& session, bool persist) {
    session.marketAccess = false;
    if (session.entity == NULL_ENTITY) return;
    // Control needs a flower at both ends, so the body going is the end of
    // any this session is part of: whoever was steering it is put back on
    // their own flower and told why, and a flower this one was steering is
    // handed back to its player. Through the back-references, and while the
    // body still exists to be parked and named.
    endControlOf(session, "left the world", true);
    // The other half first, and with no reload armed: the body it would have
    // been armed on is about to be destroyed as well, and the split is ending
    // because the PLAYER is leaving, not because a flower was lost.
    endSplit(session, clockMillis_, false);
    if (persist) persistPlayer(session);
    // Leaving the ring, by any door, is the end of the run.
    if (session.arena) endArenaRun(session);
    session.eventKit.reset();
    session.eventRestricted.reset();
    session.realm = Realm::Overworld;

    // Remembered past its destruction: the mobs it hurt still have it on their
    // ledgers, and the next body takes those rows over. After endSplit, which
    // has already moved the other half's rows onto this one.
    session.lastBody = session.entity;
    session.lastBodyUserId = session.userId;

    // The petals and pets belong to the body, not the account, so they go
    // with it.
    destroyBody(session.entity);

    session.entity = NULL_ENTITY;
    session.stage = SessionStage::Authenticated;
    views_[session.connection].reset();
    // Same reason as the spawn: the id this member was known by is gone, and a
    // roster still naming it points every squadmate's HUD at nothing.
    if (const Squad* squad = squads_.forMember(squadIdOf(session))) broadcastSquadUpdate(*squad);
}

// Drop the body.
// Time O(T), space O(S) (including persistPlayer() and despawnPlayer()).
void GameServer::dropBody(Session& session) {
    // Saved only while Playing (persistPlayer's own rule), but taken out
    // whenever a body is held at all: nothing names a body once its session
    // has stopped naming it, and one left behind would stand in the world for
    // nobody, streamed to everyone near it, until something killed it. The
    // stage and the body agree on every path there is; this is what keeps one
    // that some day does not from leaking a flower per connection.
    if (session.playing()) persistPlayer(session);
    if (session.entity != NULL_ENTITY) despawnPlayer(session, false);
}

// Update the destroy body.
// Time O(n), space O(1).
void GameServer::destroyBody(Entity body) {
    if (body == NULL_ENTITY || !world_.isAlive(body)) return;
    // The ring is on the Loadout; the pets are on the SLOT STATE, and the only
    // other thing that ever walks those is the ring pass recalling a downed
    // flower's summons (PetalSystem::clearRing). A body destroyed while it was
    // standing is never down, so without this its pets outlived it with a
    // dangling owner -- and an ownerless pet wanders for good.
    //
    // Destroyed, not killed, exactly as a recall does it: nothing dies here,
    // so nothing raises a death event or drops anything. A handle the world
    // already reaped is harmless: handles are generational.
    if (const Loadout* loadout = world_.tryGet<Loadout>(body)) {
        for (const Entity petal : loadout->spawned)
            commands_.destroy(petal);
    }
    if (const PetalSlotState* state = world_.tryGet<PetalSlotState>(body)) {
        for (const PetalSlotState::Slot& slot : state->slots) {
            for (const Entity pet : slot.pets)
                commands_.destroy(pet);
        }
    }
    // And whatever it owns by the time the queue is flushed. The body is only
    // reaped at the end of the tick, and until then it is simulated like any
    // other: a slot whose reload lands this tick puts a NEW petal on its ring
    // -- which the list above never saw -- and with attack still held a
    // missile or a pea fires on that same tick, leaving it at zero health.
    // That petal outlived its flower: ownerless, unhittable (a body at zero
    // is never hit), never placed or reloaded again, and still swinging at
    // every mob that walked over it -- the "ghost petals" a disconnect left
    // on the ground, whose kills named nobody. Deferred commands run before
    // the destroys, so this sees everything the tick made.
    // Only a body that can own anything: a flower (or an NPC wearing a ring).
    // destroyBody is also how a realm is cleared of its mobs, drops and shots,
    // one call each, and a world scan for every one of those was a spike.
    if (world_.has<Loadout>(body) || world_.has<PetalSlotState>(body)) {
        // Apply the queued change to the world.
        // Callback time O(entities + petals + pets), space O(1).
        commands_.defer([body](World& world) {
            std::vector<Entity> owned;
            Query<PetalInstance> petals{world};
            // Collect matching petals.
            // Callback time O(1), space O(1) (amortized).
            petals.each([&](Entity e, PetalInstance& petal) {
                if (petal.owner == body) owned.push_back(e);
            });
            Query<Pet> pets{world};
            // Collect matching pets.
            // Callback time O(1), space O(1) (amortized).
            pets.each([&](Entity e, Pet& pet) {
                if (pet.owner == body) owned.push_back(e);
            });
            for (const Entity e : owned) {
                if (world.isAlive(e)) world.destroy(e);
            }
        });
    }
    commands_.destroy(body);
}

// Update the hand over credit.
// Time O(entities * contributors), space O(contributors).
void GameServer::handOverCredit(Entity from, Entity to) {
    if (from == NULL_ENTITY || to == NULL_ENTITY || from == to) return;
    Query<Bounty> ledgers{world_};
    // Process each ledger.
    // Callback time O(contributors), space O(contributors).
    ledgers.each([&](Entity, Bounty& bounty) { bounty.transferCredit(from, to); });
    Query<WildDigger>{world_}.each([&](Entity, WildDigger& digger) {
        auto& players = digger.looters;
        const auto old = std::find(players.begin(), players.end(), from);
        if (old == players.end()) return;
        if (std::find(players.begin(), players.end(), to) == players.end())
            *old = to;
        else
            players.erase(old);
    });
    // The snapshot a wave nest weighs its ledger against moves with it, or the
    // whole inherited row reads as damage landed this tick and the next wave
    // turns on a flower that has not touched the nest.
    Query<NestWaves> nests{world_};
    // Process each nest.
    // Callback time O(contributors), space O(1).
    nests.each([&](Entity, NestWaves& waves) { Bounty::handOver(waves.ledgerSeen, from, to); });
}

} // namespace flix
