// Equipping a splitter creates two flowers, one on each side of the seam
// in the icon. Removing it merges them. Clicking a loaded splitter swaps
// control and starts its cooldown.
//
// Both flowers share an account and loadout. They can't damage each other,
// occupy one reward slot together and normally form a private squad until they merge.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/game_server.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "server/systems/petals.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/predicates.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"
#include "shared/game/terrain.h"

namespace flix {

namespace {

/// How far each half is carried off the cut line, as a multiple of the body's
/// own radius.
///
/// One radius each way, so the two bodies stand edge to edge with the seam
/// between them: any less and the split is invisible under the flowers, any
/// more and they read as two flowers that happened to appear together rather
/// than as one that came apart. The cut itself is vertical because the petal's
/// artwork is, which is also why the halves are a LEFT and a RIGHT one.
constexpr double kSplitSeparationRadii = 1.0;

/// Whether this body is gone, or a corpse waiting on the reaper -- anything
/// but a standing one (isStanding), NULL_ENTITY included.
/// Check the body finished.
/// Time O(1), space O(1).
bool bodyFinished(const World& world, Entity body) {
    return !isStanding(world, body);
}

} // namespace

// List the bodies controlled by the player.
// Time O(1), space O(1).
std::array<Entity, 2> GameServer::bodiesOf(const Session& session) const {
    return {session.entity, session.splitOther};
}

// Get the splitter slot.
// Time O(bytes), space O(1).
int GameServer::splitterSlotOf(Entity body) const {
    if (body == NULL_ENTITY || !world_.isAlive(body)) return -1;
    const Loadout* loadout = world_.tryGet<Loadout>(body);
    if (loadout == nullptr) return -1;
    for (int i = 0; i < kLoadoutActiveSlots; ++i) {
        const LoadoutSlot& slot = loadout->slots[static_cast<std::size_t>(i)];
        // A slot serving its cooldown is still EQUIPPED. Reading a reloading
        // splitter as "not worn" would merge the flower back together the
        // instant it switched halves, which is the one moment it must not.
        if (slot.empty() || !petalIsClickToUse(content().petal(slot.configIndex))) continue;
        // Switched off while the flower is Undead (petalDisabledWhileUndead):
        // on the bar but not out, so the flower does not split, a split one
        // merges back, and a click switches nothing.
        return world_.has<Undead>(body) ? -1 : i;
    }
    return -1;
}

// Park the body.
// Time O(1), space O(1).
void GameServer::parkBody(Entity body) {
    if (body == NULL_ENTITY || !world_.isAlive(body)) return;
    // An empty frame rather than no frame: movement reads PlayerInput every
    // tick, and only the ACTIVE half is ever written by handleInput. Left
    // holding the heading it was abandoned with, the parked flower walks that
    // way forever -- through mobs, over teleporters and into walls.
    if (PlayerInput* input = world_.tryGet<PlayerInput>(body)) {
        const net::InputFrame previous = input->current;
        input->current = net::InputFrame{};
        input->current.sequence = previous.sequence;
        input->current.aimAngle = previous.aimAngle;
        input->current.aimDistance = previous.aimDistance;
    }
    if (Motion* motion = world_.tryGet<Motion>(body)) motion->velocity = {0, 0};
    if (Knockback* knockback = world_.tryGet<Knockback>(body)) *knockback = Knockback{};
}

// Arm the splitter reload.
// Time O(items * bytes + slots + pets), space O(bytes + slots).
void GameServer::armSplitterReload(const Session& session, double nowMillis) {
    // Spend it wherever it can be spent -- that is what takes the petal off
    // the ring and starts the timer.
    double deadline = 0;
    for (const Entity body : bodiesOf(session)) {
        if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
        const int slot = splitterSlotOf(body);
        if (slot < 0) continue;
        petals_->spendSlot(world_, content(), body, static_cast<std::uint8_t>(slot), nowMillis);
        const Loadout* loadout = world_.tryGet<Loadout>(body);
        if (loadout != nullptr) {
            deadline =
                std::max(deadline, loadout->slots[static_cast<std::size_t>(slot)].reloadReadyAtMillis);
        }
    }
    if (deadline <= 0.0) return;

    // Then hold BOTH halves to the later of the two deadlines.
    //
    // The two bodies were born a tick or two apart, so their slots come off
    // their equip cooldowns a tick or two apart -- and a spend refuses a slot
    // that is already reloading, which left the half being switched TO holding
    // a timer that lapsed on the next tick. The player could then switch
    // straight back, and the cooldown the switch is supposed to cost was a
    // single frame. The halves wear ONE logical loadout; this is the slot
    // where that has to be true on the clock as well as in the contents.
    for (const Entity body : bodiesOf(session)) {
        if (body == NULL_ENTITY || !world_.isAlive(body)) continue;
        const int slot = splitterSlotOf(body);
        if (slot < 0) continue;
        Loadout& loadout = world_.get<Loadout>(body);
        LoadoutSlot& entry = loadout.slots[static_cast<std::size_t>(slot)];
        entry.broken = true;
        entry.reloadReadyAtMillis = std::max(entry.reloadReadyAtMillis, deadline);
    }
}

// Synchronize the split progress.
// Time O(items), space O(1).
void GameServer::syncSplitProgress(const Session& session) {
    if (!session.split()) return;
    PlayerProgress* mine = world_.tryGet<PlayerProgress>(session.entity);
    PlayerProgress* theirs = world_.tryGet<PlayerProgress>(session.splitOther);
    if (mine == nullptr || theirs == nullptr) return;

    // XP and stars are credited to the BODY that earned them and there are two
    // of them, so without this a switch rewinds the player to whatever the
    // other half had banked and the save writes back whichever one happened to
    // be active. The higher of the two wins, and the two quantities are
    // levelled SEPARATELY: a kill can pay stars to one half and XP to the
    // other, and following one of them would drag the other backwards.
    //
    // Safe because neither figure ever falls on its own. XP only grows, and a
    // star balance only drops through the shop -- which writes the new balance
    // onto BOTH bodies itself (handleBuyPetal), so the two agree again before
    // this is next asked. A drop written to one half alone is undone here.
    const double xp = std::max(mine->totalXp, theirs->totalXp);
    const double stars = std::max(mine->stars, theirs->stars);
    if (mine->totalXp == xp && theirs->totalXp == xp && mine->stars == stars &&
        theirs->stars == stars) {
        return;
    }
    mine->stars = stars;
    theirs->stars = stars;
    PlayerProgress* behind = mine->totalXp < xp ? mine : theirs;
    if (behind->totalXp >= xp) return;
    behind->totalXp = xp;

    const int level = levelFromTotalXp(behind->totalXp).level;
    if (level == behind->level) return;
    // A level the body did not earn for itself still has to reach its stats,
    // or the parked half comes back at the old size with the old pool. The
    // same three the level-up path writes, and no heal: this body did not
    // level up, it was told what the account's level is.
    behind->level = level;
    const Entity body = behind == mine ? session.entity : session.splitOther;
    const PlayerModifiers* modifiers = world_.tryGet<PlayerModifiers>(body);
    const PlayerSkillTree* tree = world_.tryGet<PlayerSkillTree>(body);
    const Transform* at = world_.tryGet<Transform>(body);
    const bool arena = at != nullptr && at->realm == Realm::Arena;
    const int stat = at != nullptr ? statLevel(at->realm, level) : level;
    if (Health* health = world_.tryGet<Health>(body)) {
        const double fraction = health->max > 0 ? health->current / health->max : 1.0;
        health->max =
            arena ? kArenaMaxHealth
                  : maxHealthForLevel(stat) *
                        (tree != nullptr ? tree->skills.statScale(SkillId::PlayerHealth) : 1.0) *
                        (modifiers != nullptr ? modifiers->maxHealthScale : 1.0);
        health->current = clamp(health->max * clamp(fraction, 0.0, 1.0), 0.0, health->max);
    }
    if (Body* shape = world_.tryGet<Body>(body)) shape->radius = playerRadiusForLevel(stat);
    if (ContactDamage* contact = world_.tryGet<ContactDamage>(body)) {
        contact->amount =
            bodyDamageForLevel(stat) + (modifiers != nullptr ? modifiers->bodyDamageBonus : 0.0);
    }
}

// Split the session.
// Time O(T), space O(S) (including createPlayerBody() and forMember()).
bool GameServer::splitSession(Session& session) {
    if (session.split() || !session.playing()) return false;
    // Never in the PVP ring. A run in there plays on a scratch account with a
    // fixed starter ring, so no splitter can be worn and this cannot fire --
    // but a run's death is settled through the session, and a half dying under
    // the transfer below would hand the ring's score and bag to nobody. Said
    // out loud rather than left to the loadout to prevent.
    if (session.arena || session.realm == Realm::Arena) return false;
    // Nor in the waves: a flower there is one life until the next wave, and
    // game over is decided by who is still standing.
    if (session.realm == kWavesRealm || isTrialRealm(session.realm)) return false;
    const Transform* origin = world_.tryGet<Transform>(session.entity);
    if (origin == nullptr) return false;

    // Along the petal's own cut: its icon is a flower clipped by a jagged line
    // running top to bottom, so the seam is vertical and the halves go left
    // and right of it.
    //
    // Everything the original body is asked for is COPIED OUT here, before a
    // single entity is built. Adding a component moves a row between
    // archetypes and can reallocate the column it came from, so a pointer held
    // across createPlayerBody() below is a pointer into whatever ended up in
    // that slot -- which is how the second flower came out standing somewhere
    // nobody could see.
    const Body* shape = world_.tryGet<Body>(session.entity);
    const double reach = (shape != nullptr ? shape->radius : kPlayerBaseRadius) * kSplitSeparationRadii;
    const Realm realm = origin->realm;
    const Vec2 centre = origin->position;
    const double facing = origin->angle;
    const Health* wounded = world_.tryGet<Health>(session.entity);
    const double healthFraction = wounded != nullptr ? wounded->fraction() : 1.0;
    const double invulnerableUntil = wounded != nullptr ? wounded->invulnerableUntilMillis : 0.0;
    const PlayerProgress* earned = world_.tryGet<PlayerProgress>(session.entity);
    const PlayerProgress progress = earned != nullptr ? *earned : PlayerProgress{};
    const double radius = shape != nullptr ? shape->radius : kPlayerBaseRadius;

    // WHERE A HALF CAN STAND: its whole body clear of every wall, not just its
    // centre. A half whose centre was open but whose body sat in a wall was
    // left pressed into it, and the movement step refuses to carry a body out
    // of an overlap it cannot untangle -- the half was stuck there. So the
    // spot is pushed clear of any wall it touches, and kept only if that
    // comes out clean and the straight path from the flower to it crosses
    // nothing: a half is placed, not walked, and a wall thinner than the hop
    // (the sewers grate's 14-unit rail) would otherwise be stepped clean over.
    // A bigger flower (Air) hops further, so that was a way through every
    // rail on the map.
    // Check whether the splitter is landing.
    // Callback time O(T), space O(S) (including blocked() and segmentBlocked()).
    const auto landing = [&](Vec2 want, Vec2& out) {
        if (terrain_->blocked(want, realm) || terrain_->segmentBlocked(centre, want, realm)) {
            return false;
        }
        const Terrain::WallResolution wall = terrain_->resolveWall(want, radius, realm);
        if (wall.unresolved) return false;
        if (wall.collided) {
            if (terrain_->blocked(wall.position, realm) ||
                terrain_->segmentBlocked(centre, wall.position, realm) ||
                terrain_->resolveWall(wall.position, radius, realm).collided) {
                return false;
            }
        }
        out = wall.position;
        return true;
    };

    // Along the seam first -- left and right -- then turned through the other
    // angles until both halves fit, so a flower against a wall still splits,
    // along the wall instead of into it.
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kSeamTurns[] = {0.0, 0.5, 0.25, 0.75, 0.125, 0.375, 0.625, 0.875};
    Vec2 left = centre;
    Vec2 right = centre;
    bool found = false;
    for (const double turn : kSeamTurns) {
        const Vec2 along{std::cos(turn * kPi) * reach, std::sin(turn * kPi) * reach};
        Vec2 a, b;
        if (landing(centre - along, a) && landing(centre + along, b)) {
            left = a;
            right = b;
            found = true;
            break;
        }
    }
    // No room for both to step off the seam: the flower's own half stays where
    // it stands and the other goes a whole body away, wherever that fits.
    if (!found) {
        Vec2 stay;
        const bool stays = landing(centre, stay);
        for (const double turn : kSeamTurns) {
            if (!stays || found) break;
            for (const double side : {1.0, -1.0}) {
                const Vec2 along{std::cos(turn * kPi) * reach * 2.0 * side,
                                 std::sin(turn * kPi) * reach * 2.0 * side};
                Vec2 b;
                if (landing(centre + along, b)) {
                    left = stay;
                    right = b;
                    found = true;
                    break;
                }
            }
        }
    }
    // Nowhere for a second flower to stand -- a corridor no wider than one.
    // Not yet: the splitter tries again every tick, and splits the moment the
    // flower has room.
    if (!found) return false;

    const Entity clone = createPlayerBody(session, realm, right);
    if (clone == NULL_ENTITY) return false;

    // ONE FLOWER CUT IN TWO, not a second flower issued free. The clone
    // carries the health the original was standing at, in the same proportion
    // -- splitting at a sliver gives you two slivers -- and inherits whatever
    // respawn protection was still running rather than being granted its own.
    if (Health* theirs = world_.tryGet<Health>(clone)) {
        theirs->current = clamp(theirs->max * healthFraction, 0.0, theirs->max);
        theirs->invulnerableUntilMillis = invulnerableUntil;
    }
    if (PlayerProgress* theirs = world_.tryGet<PlayerProgress>(clone)) {
        theirs->totalXp = progress.totalXp;
        theirs->level = progress.level;
        theirs->stars = progress.stars;
    }
    if (Transform* theirs = world_.tryGet<Transform>(clone)) theirs->angle = facing;

    // Re-fetched, never the pointer taken above: see the note there.
    if (Transform* moved = world_.tryGet<Transform>(session.entity)) moved->position = left;
    session.splitOther = clone;
    parkBody(clone);
    shareAfkClock(session);

    // A SPLIT FLOWER SQUADS WITH ITSELF AND NOBODY ELSE. Whatever party it was
    // in is left on the way in -- one person steering two bodies through
    // somebody else's four-flower cap is not a party -- and a private squad of
    // its own takes its place, so the client's party HUD carries the other
    // half's bar and the minimap its dot. Universal contributors stay solo
    // even when splitting, with both halves still counted as one for rewards.
    net::Connection* connection = listener_.find(session.connection);
    if (squads_.forMember(squadIdOf(session)) != nullptr) {
        departSquad(session, connection, squadDisplayName(squadIdOf(session)));
    }
    if (connection != nullptr && !hasUniversalDamage(squadIdOf(session))) {
        if (Squad* own = squads_.create(squadIdOf(session), false, rng_)) {
            sendSquadUpdate(*connection, own);
        }
    }
    return true;
}

// End the split.
// Time O(T), space O(S) (including handOverCredit() and armSplitterReload()).
void GameServer::endSplit(Session& session, double nowMillis, bool armReload) {
    if (!session.split()) return;
    const Entity parked = session.splitOther;
    session.splitOther = NULL_ENTITY;
    // One person, one flower again: what the half coming off did to a mob still
    // standing is the remaining half's, or a boss it hurt most is credited to
    // nobody when it falls.
    handOverCredit(parked, session.entity);
    if (armReload) {
        armSplitterReload(session, nowMillis);
        // And hold the split itself off for the same cooldown. The slot's own
        // flag cannot do this job: a slot serves a full reload whenever its
        // contents change, login included, so gating the split on it would
        // charge ten seconds for merely equipping the petal.
        const int slot = splitterSlotOf(session.entity);
        const Loadout* loadout = world_.tryGet<Loadout>(session.entity);
        session.splitReadyAtMillis =
            slot >= 0 && loadout != nullptr
                ? loadout->slots[static_cast<std::size_t>(slot)].reloadReadyAtMillis
                : nowMillis;
    }

    // A body still standing is taken out of the world outright; a corpse is
    // left to the reaper, which is already holding it and now finds it owned
    // by nobody -- so it takes the ring with it and announces nothing, which
    // is right for the DEATH CARD (the person is not dead, one of their halves
    // is) and wrong for the pop. Say the pop here, once, while the body is
    // still ours to name: a flower that came apart in front of you and then
    // simply stopped existing reads as a dropped frame.
    //
    // Taken out WITH ITS PETS. Each half hatches its own from its own egg
    // slots, and a body that went without them left them wandering the map
    // with no owner -- a free squad per split, kept for good once the petal
    // came off, and another one on every re-equip.
    if (world_.isAlive(parked) && !world_.has<Dead>(parked)) {
        destroyBody(parked);
    } else if (world_.isAlive(parked) && world_.has<NetId>(parked)) {
        const Transform* at = world_.tryGet<Transform>(parked);
        events_.killed(world_.get<NetId>(parked).value, at != nullptr ? at->position : Vec2{},
                       at != nullptr ? at->realm : Realm::Overworld);
    }

    // The squad the split made for itself goes with it. Nobody else can be in
    // one -- every door is refused while split -- so leaving is a disband.
    net::Connection* connection = listener_.find(session.connection);
    if (squads_.forMember(squadIdOf(session)) != nullptr) {
        departSquad(session, connection, squadDisplayName(squadIdOf(session)));
    }
}

// Keep the parked half on its person's AFK clock.
// Time O(1), space O(1).
void GameServer::shareAfkClock(const Session& session) {
    const PlayerInput* steered = world_.tryGet<PlayerInput>(session.entity);
    PlayerInput* parked = world_.tryGet<PlayerInput>(session.splitOther);
    if (steered != nullptr && parked != nullptr) parked->restWith(*steered);
}

// Switch the split half.
// Time O(T), space O(S) (including armSplitterReload() and sendRealmChange()).
void GameServer::switchSplitHalf(Session& session, double nowMillis) {
    if (!session.split()) return;
    // Spent on BOTH halves, so the bar reads the same cooldown whichever body
    // is being steered and a switch back costs the same as a switch out.
    armSplitterReload(session, nowMillis);

    // One person: what they are holding, and how long they have been AFK, goes
    // with them, so switching back and forth never counts as moving.
    const PlayerInput* held = world_.tryGet<PlayerInput>(session.entity);
    PlayerInput* taking = world_.tryGet<PlayerInput>(session.splitOther);
    if (held != nullptr && taking != nullptr) taking->takeOver(*held);

    parkBody(session.entity);
    std::swap(session.entity, session.splitOther);
    shareAfkClock(session);

    // The client learns which flower is its own from the SELF FLAG on a spawn
    // record, and it already holds both of these bodies -- so nothing in the
    // ordinary delta stream could ever tell it the camera moved. Resetting the
    // view restates everything in reach from first sight, with the flag on the
    // other body this time, and the arrival snaps the camera instead of gliding
    // it across the map. It is the same message a teleporter sends, for the
    // same reason.
    const Transform* arrived = world_.tryGet<Transform>(session.entity);
    session.realm = arrived != nullptr ? arrived->realm : session.realm;
    sendRealmChange(session, arrived != nullptr ? arrived->position : Vec2{});
    // An admin steering this flower steers its ACTIVE half, so the switch has
    // just moved them too -- and their client holds the old half flagged as
    // self for exactly the reason this one does.
    followControlledHalf(session);

    // The roster carries wire ids and the two halves have just swapped places
    // in it, so the party HUD would otherwise point at the body the player is
    // now standing in and call it their squadmate.
    if (const Squad* squad = squads_.forMember(squadIdOf(session))) broadcastSquadUpdate(*squad);
}

// Process the splitters.
// Time O(sessions + T), space O(S).
void GameServer::serviceSplitters(double nowMillis) {
    for (auto& entry : sessions_) {
        Session& session = entry.second;
        if (!session.playing()) continue;

        if (session.split()) {
            const bool activeGone = bodyFinished(world_, session.entity);
            const bool parkedGone = bodyFinished(world_, session.splitOther);
            if (activeGone && !parkedGone) {
                // The steered half died and the other one is still standing.
                // The person is not dead -- they are the flower that is left
                // -- so control passes to it BEFORE the reaper meets the
                // corpse, which is what stops a death card being put up over a
                // body the player is no longer in. The corpse is then owned by
                // nobody and the reaper clears it away silently.
                const Entity corpse = session.entity;
                session.entity = session.splitOther;
                session.splitOther = corpse;
                endSplit(session, nowMillis, true);
                const Transform* at = world_.tryGet<Transform>(session.entity);
                session.realm = at != nullptr ? at->realm : session.realm;
                // Around whatever this client is watching, which is somebody
                // else's flower while it is steering one: the half it lost was
                // not on its screen, and snapping the camera onto the one left
                // would only be undone by the next snapshot.
                restateView(session);
                // And an admin steering this flower is now steering the half
                // that is left, so their view moves onto it as well.
                followControlledHalf(session);
                if (const Squad* squad = squads_.forMember(squadIdOf(session))) {
                    broadcastSquadUpdate(*squad);
                }
                continue;
            }
            if (parkedGone) {
                // Only the spare is gone: the split simply ends, and the
                // splitter pays a reload so the spare is not replaced on the
                // next tick. Whoever killed it got a flower, not a free one.
                endSplit(session, nowMillis, true);
                continue;
            }
            // A BANDAGE'S UNDEAD ENDS THE SPLIT, on whichever half it fell
            // (user, 2026-11-23). The half that is not steered is despawned
            // outright -- endSplit always takes splitOther -- so the flower
            // left is the one being steered: Undead and on its way down if
            // the blow fell there, untouched if it fell on the parked half.
            // Either way the bandage never leaves a spare body standing
            // behind a dying one. The reload is paid as for a lost half, and
            // the Undead flower itself cannot split again (splitterSlotOf).
            if (world_.has<Undead>(session.entity) || world_.has<Undead>(session.splitOther)) {
                endSplit(session, nowMillis, true);
                continue;
            }
        }

        if (bodyFinished(world_, session.entity)) continue;
        const int slot = splitterSlotOf(session.entity);

        if (session.split()) {
            // Taken off the bar: the halves come back together. The one left
            // is the one being steered, wherever the other was parked.
            if (slot < 0) {
                endSplit(session, nowMillis, false);
                continue;
            }
            parkBody(session.splitOther);
            shareAfkClock(session);
            // Invert Attack / Invert Defend reach the parked half too: with
            // nobody steering it, it stands as an idle flower of this player's
            // does, so both halves attack with Invert Attack on. Not while an
            // admin is steering the session -- their buttons are not its own.
            if (session.controlledBy == 0) {
                if (PlayerInput* parked = world_.tryGet<PlayerInput>(session.splitOther)) {
                    parked->current.flags = session.parkedInputFlags;
                }
            }
            syncSplitProgress(session);
            continue;
        }

        if (slot < 0) continue;
        // EQUIPPING IT IS ENOUGH. Not "equipping it and then waiting out the
        // slot's reload": every slot serves one the moment its contents change
        // -- that is what stops a swapped-in spare from dodging a cooldown --
        // and honouring it here would make the petal's own advertised effect
        // cost ten seconds every time it was put on. The only thing that ever
        // holds a split off is a half having just been LOST.
        if (nowMillis < session.splitReadyAtMillis) continue;
        splitSession(session);
    }
}

// Handle a request to use a petal.
// Time O(T), space O(S) (including petalIsClickToUse() and splitterSlotOf()).
void GameServer::handleUsePetal(Session& session, ByteReader& reader) {
    const std::uint8_t slot = reader.u8();
    if (!reader.ok() || !session.playing()) return;
    // Budgeted with input rather than with chat: a click on the bar is a
    // gameplay action, and a client that sends nothing else can still send
    // these as fast as it likes.
    if (!spend(session.inputAllowance)) return;
    if (slot >= kLoadoutActiveSlots) return;
    // An admin steering somebody else's flower has their own bar hidden, and
    // their own body is parked off their screen: a click from them would act
    // on a flower they cannot see. The steered player's own click still lands
    // -- a splitter switch is theirs to make, and the control follows it.
    if (session.controlling != 0) return;

    const Loadout* loadout = world_.tryGet<Loadout>(session.entity);
    if (!loadout || loadout->disabled(clockMillis_)) return;
    const LoadoutSlot& entry = loadout->slots[slot];
    if (entry.empty()) return;
    // Only the petals that DO something when they are used answer to this, and
    // only while the slot is loaded. Both are re-asked here rather than
    // trusted from the bar: the client decides what to draw, the server decides
    // what happens.
    if (!petalIsClickToUse(content().petal(entry.configIndex))) return;
    if (entry.broken) return;
    // The switch spends splitterSlotOf()'s slot and nothing else, so that is
    // the only one a click may name. With two splitters worn, a click on the
    // second one -- never spent, so never broken -- switched halves as often
    // as clicks could be sent.
    if (static_cast<int>(slot) != splitterSlotOf(session.entity)) return;

    // A splitter that has not split yet is doing its job on the tick clock --
    // the service above splits on equip -- so a click before that lands has
    // nothing to switch to and must not spend the slot for it.
    if (!session.split()) return;
    switchSplitHalf(session, clockMillis_);
}

} // namespace flix
