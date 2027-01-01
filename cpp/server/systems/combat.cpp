// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "server/systems/combat.h"
#include "shared/ecs/components/digger.h"
#include "shared/ecs/components/drop.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/game/petal_effects.h"
#include "server/systems/shot_range.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include "server/loot_eligibility.h"
#include "server/systems/movement.h"
#include "shared/game/difficulty.h"
#include "shared/game/map_elements.h"
#include "shared/game/npc.h"
#include "shared/game/admin_arena.h"
#include "shared/game/trials.h"
#include "shared/game/universal_phase.h"
#include "shared/game/universal_laser.h"

namespace flix {

namespace {

using Element = ElementalDamage;

// Mark the index.
// Time O(1), space O(1).
constexpr int markIndex(Element element) {
    return static_cast<int>(element) - static_cast<int>(Element::Pyro);
}
// Mark the bit.
// Time O(1), space O(1).
constexpr unsigned markBit(Element element) {
    return 1u << markIndex(element);
}
constexpr double kElementMarkMillis = 4000.0;
/// How long a mob goes on after a Honey's flower once it is out of its reach.
constexpr double kHoneyLureMillis = 90000.0;
/// The lure lasts far longer than this, so it is not swept for every tick.
constexpr double kHoneySweepMillis = 250.0;
constexpr double kReactionMillis = 5000.0;
constexpr double kReactionTickMillis = 750.0;
/// Players whose own damage-over-time pulse one mob carries at once
/// (ElementalStatus::dots); past it the weakest gives way.
constexpr std::size_t kMaxReactionDots = 8;

struct ReactionRule {
    Element damage;
    unsigned elements;
    double scale;
    Element upgrade = Element::None;
    double upgradeScale = 0;
    double tickShare = 0;
};

constexpr std::array<ReactionRule, 9> kReactionRules{{
    {Element::Vaporize, markBit(Element::Pyro) | markBit(Element::Hydro), 2.0,
     Element::RapidVaporization, 2.5},
    {Element::Freeze, markBit(Element::Hydro) | markBit(Element::Cryo), 1.2, Element::DeepFreeze, 1.5},
    {Element::Melt, markBit(Element::Cryo) | markBit(Element::Pyro), 1.5},
    {Element::Conduct, markBit(Element::Cryo) | markBit(Element::Electro), 1.4, Element::Superconduct,
     1.9},
    {Element::Charged, markBit(Element::Hydro) | markBit(Element::Electro), 1.6, Element::Supercharged,
     2.1},
    {Element::Burning, markBit(Element::Pyro), 1.25, Element::None, 0, 0.12},
    {Element::ExtremeCold, markBit(Element::Cryo), 1.2, Element::None, 0, 0.10},
    {Element::Venom, markBit(Element::Toxo), 1.25, Element::None, 0, 0.14},
    {Element::Overload, (1u << 5) - 1, 3.5},
}};

// React to hit.
// Time O(items), space O(1) (amortized).
Element reactToHit(World& world, Entity target, Entity player, Entity source, Element element,
                   bool application, double now, double& amount) {
    if (element == Element::Glitch) {
        auto* status = world.tryGet<ElementalStatus>(target);
        if (status == nullptr) return element;
        for (std::size_t i = 0; i < kReactionRules.size(); ++i) {
            const auto& rule = kReactionRules[i];
            auto& active = status->reactions[i];
            if (active.until <= now || active.damage != rule.damage || rule.upgrade == Element::None)
                continue;
            active.damage = rule.upgrade;
            active.until = now + kReactionMillis;
        }
        return element;
    }

    auto& status = world.ensure<ElementalStatus>(target);
    const unsigned hit = markBit(element);
    unsigned recent = 0;
    int distinct = 0;
    for (std::size_t i = 0; i < status.marksUntil.size(); ++i) {
        if (status.marksUntil[i] > now) {
            recent |= 1u << i;
            ++distinct;
        }
    }
    status.marksUntil[markIndex(element)] = now + kElementMarkMillis;
    const unsigned mix = recent | hit;
    if ((recent & hit) == 0) ++distinct;
    bool priorApplication = (recent & hit) != 0;
    if (element == Element::Toxo) {
        // A Toxo petal can hit and apply poison at the same instant. Count
        // that as one application; its later poison ticks cannot add another.
        application =
            application && (status.lastToxoApplication != now || status.lastToxoSource != source);
        priorApplication =
            status.lastToxoApplication >= 0.0 && now - status.lastToxoApplication < kElementMarkMillis;
        if (application) {
            status.lastToxoApplication = now;
            status.lastToxoSource = source;
        }
    }

    // Whether a reaction's owner is still here to be credited with it: alive
    // and on this map. One who left, died or crossed over leaves a reaction
    // that anybody's next qualifying hit may take over.
    const Transform* targetAt = world.tryGet<Transform>(target);
    // Check whether the entity is present.
    // Callback time O(1), space O(1).
    const auto present = [&](Entity owner) {
        if (!world.isAlive(owner) || world.has<Dead>(owner)) return false;
        const Transform* ownerAt = world.tryGet<Transform>(owner);
        return ownerAt != nullptr && (targetAt == nullptr || ownerAt->realm == targetAt->realm);
    };

    Element converted = element;
    double scale = 1.0;
    for (std::size_t i = 0; i < kReactionRules.size(); ++i) {
        const auto& rule = kReactionRules[i];
        if ((rule.elements & hit) == 0) continue;
        auto& active = status.reactions[i];
        bool ready;
        if (rule.damage == Element::Overload) {
            ready = distinct >= 4;
        } else if (rule.elements == hit) {
            ready = application && priorApplication;
        } else {
            ready = (mix & rule.elements) == rule.elements;
        }
        if (active.until <= now) {
            if (!ready) continue;
            active = {rule.damage, now + kReactionMillis, amount * rule.tickShare,
                      now + kReactionTickMillis, player};
            if (rule.damage == Element::Overload) {
                status.marksUntil.fill(0);
            }
        } else if (ready && rule.tickShare <= 0.0 && !present(active.source)) {
            active.source = player;
        }
        // This player's own pulse of a damage-over-time reaction: started or
        // fed by every qualifying hit of theirs, whoever else is burning the
        // mob, and the shared state kept up for as long as any pulse runs.
        if (ready && rule.tickShare > 0.0) {
            const double tick = amount * rule.tickShare;
            auto mine = std::find_if(
                status.dots.begin(), status.dots.end(),
                // Check the entry against the requested rule and source.
                // Callback time O(1), space O(1).
                [&](const ElementalStatus::Dot& dot) { return dot.rule == i && dot.source == player; });
            if (mine == status.dots.end()) {
                status.dots.erase(
                    std::remove_if(status.dots.begin(), status.dots.end(),
                                   // Identify expired dots.
                                   // Callback time O(1), space O(1).
                                   [&](const ElementalStatus::Dot& dot) { return dot.until <= now; }),
                    status.dots.end());
                ElementalStatus::Dot dot;
                dot.rule = static_cast<std::uint8_t>(i);
                dot.damage = rule.damage;
                dot.source = player;
                dot.tickDamage = tick;
                dot.nextTick = now + kReactionTickMillis;
                dot.until = now + kReactionMillis;
                if (status.dots.size() < kMaxReactionDots) {
                    status.dots.push_back(dot);
                } else {
                    auto weakest = std::min_element(
                        status.dots.begin(), status.dots.end(),
                        // Compare dots by tick damage.
                        // Callback time O(1), space O(1).
                        [](const ElementalStatus::Dot& a, const ElementalStatus::Dot& b) {
                            return a.tickDamage < b.tickDamage;
                        });
                    if (weakest->tickDamage < tick) *weakest = dot;
                }
            } else {
                mine->tickDamage = tick;
                mine->until = now + kReactionMillis;
            }
            active.until = std::max(active.until, now + kReactionMillis);
        }
        const double candidate = active.damage == rule.upgrade ? rule.upgradeScale : rule.scale;
        if (candidate > scale) {
            converted = active.damage;
            scale = candidate;
        }
    }
    amount *= scale;
    return converted;
}

/// How far a common colony mob reaches to link with another (the psionic
/// connection), centre to centre. It grows with rarity exactly as a mob's
/// body does (kMobSizeScale, relative to common), and NOT with the config's
/// `size`: a baby termite connects as far as a soldier of its tier.
constexpr double kColonyLinkRange = 100.0;

/// What a uranium pulse deals a flower, as a share of what it deals a mob at
/// the same distance: the petal's "-75% damage versus other flowers".
constexpr double kRadiationFlowerDamageScale = 0.25;

// Get the colony reach.
// Time O(1), space O(1).
double colonyReach(const World& world, Entity e) {
    const MobType* type = world.tryGet<MobType>(e);
    const Rarity rarity = type != nullptr ? type->rarity : Rarity::Common;
    const std::size_t tier = static_cast<std::size_t>(ladderIndex(clampRarity(rarityIndex(rarity))));
    return kColonyLinkRange * kMobSizeScale[tier] / kMobSizeScale[0];
}

/// The entity one step up the ownership chain, or NULL_ENTITY at the top.
///
/// A projectile prefers creditTo over owner because a pet's shot is fired by
/// the pet but answerable to the player; every other link has one owner.
/// Find the owner of the entity.
/// Time O(1), space O(1).
Entity ownerOf(const World& world, Entity e) {
    if (const MobRingPetal* ring = world.tryGet<MobRingPetal>(e)) return ring->mob;
    if (const Projectile* projectile = world.tryGet<Projectile>(e)) {
        return projectile->creditTo != NULL_ENTITY ? projectile->creditTo : projectile->owner;
    }
    if (const PetalInstance* petal = world.tryGet<PetalInstance>(e)) return petal->owner;
    if (const Pet* pet = world.tryGet<Pet>(e)) return pet->owner;
    if (const GroundEffect* effect = world.tryGet<GroundEffect>(e)) return effect->owner;
    return NULL_ENTITY;
}

// A mob and the real petals/projectiles it owns are one combatant even when
// the mob fights its own faction (Gambler). Resolve ownership before allowing
// free-for-all damage so it cannot grind down its own ring or hit itself.
// Get the combat owner.
// Time O(1), space O(1).
Entity combatOwner(const World& world, Entity e) {
    for (int hop = 0; hop < kMaxOwnerHops && e != NULL_ENTITY; ++hop) {
        const Entity parent = ownerOf(world, e);
        if (parent == NULL_ENTITY) return e;
        e = parent;
    }
    return NULL_ENTITY;
}

struct UniversalHit {
    Entity root = NULL_ENTITY;
    std::uint8_t phase = 0;
    bool lethal = false;
};

// Get the universal hit.
// Time O(1), space O(1).
UniversalHit universalHit(const World&, Entity, Entity, DamageKind) {
    // Universal phases and their lethal attacks have been removed.
    return {};
}

// Calculate the universal body phase scale.
// Time O(1), space O(1).
double universalBodyPhaseScale(const World& world, Entity body, bool alreadyScaled = true) {
    const auto* type = world.tryGet<MobType>(body);
    const auto* event = world.tryGet<UniversalEvent>(body);
    if (!type || type->rarity != Rarity::Universal || !event) return 1.0;
    const auto* boss = world.tryGet<UniversalBoss>(event->root);
    return boss ? universalPhaseStats(boss->phase).bodyDamageScale /
                      (alreadyScaled ? universalPhaseStats(1).bodyDamageScale : 1.0)
                : 1.0;
}

// Compare the defense lifes.
// Time O(bytes), space O(1).
bool sameDefenseLife(const PlayerAccount& first, const PlayerAccount& second) {
    if (!first.userId.empty() || !second.userId.empty()) {
        return !first.userId.empty() && first.userId == second.userId;
    }
    return first.connection != 0 && first.connection == second.connection;
}

// Get the universal defenses.
// Time O(archetypes * items + T), space O(1).
UniversalDefenseCharges universalDefenses(const World& world, Entity victim, Entity root) {
    UniversalDefenseCharges saved;
    saved.root = root;
    // Combine the recorded Universal defense history.
    // Callback time O(entries), space O(1).
    const auto merge = [&](Entity body) {
        if (const auto* history = world.tryGet<UniversalDefenses>(body)) {
            if (const auto* state = history->find(root)) {
                saved.secondChanceSpent |= state->secondChanceSpent;
                saved.graceUntilMillis = std::max(saved.graceUntilMillis, state->graceUntilMillis);
            }
        }
    };
    merge(victim);
    const auto* account = world.tryGet<PlayerAccount>(victim);
    if (!account || (account->userId.empty() && account->connection == 0)) return saved;
    // Read-only archetype traversal also works from canHit's const World.
    for (const auto& archetype : world.archetypes()) {
        if (!archetype->has(componentId<PlayerTag>()) ||
            !archetype->has(componentId<PlayerAccount>()) || archetype->has(componentId<Dead>()))
            continue;
        const auto* accounts = archetype->data<PlayerAccount>();
        for (std::size_t i = 0; i < archetype->count(); ++i) {
            const Entity body = archetype->entities()[i];
            if (body != victim && sameDefenseLife(*account, accounts[i])) merge(body);
        }
    }
    return saved;
}

// Store the universal defenses.
// Time O(bodies * entries + players + T), space O(1).
void storeUniversalDefenses(World& world, Entity victim, const UniversalDefenseCharges& state) {
    std::vector<Entity> bodies{victim};
    if (const auto* account = world.tryGet<PlayerAccount>(victim);
        account && (!account->userId.empty() || account->connection != 0)) {
        Query<PlayerTag, PlayerAccount> players{world};
        players.without<Dead>();
        // Collect matching players.
        // Callback time O(bytes), space O(1) (amortized).
        players.each([&](Entity body, PlayerTag&, PlayerAccount& other) {
            if (body != victim && sameDefenseLife(*account, other)) bodies.push_back(body);
        });
    }
    UniversalDefenses combined;
    // Include the entity's Universal event in the damage calculation.
    // Callback time O(items), space O(1) (amortized).
    const auto merge = [&](const UniversalDefenseCharges& entry) {
        const auto* event = world.tryGet<UniversalEvent>(entry.root);
        const auto* health = world.tryGet<Health>(entry.root);
        if (!event || event->root != entry.root || !health || health->current <= 0.0 ||
            !world.has<UniversalBoss>(entry.root) || world.has<Dead>(entry.root))
            return;
        for (auto& saved : combined.encounters) {
            if (saved.root != entry.root) continue;
            saved.secondChanceSpent |= entry.secondChanceSpent;
            saved.graceUntilMillis = std::max(saved.graceUntilMillis, entry.graceUntilMillis);
            return;
        }
        combined.encounters.push_back(entry);
    };
    // Merge every active encounter before moving rows. This also drops dead
    // or reaped roots so repeat testing cannot grow a life's history forever.
    for (Entity body : bodies) {
        if (const auto* history = world.tryGet<UniversalDefenses>(body)) {
            for (const auto& entry : history->encounters)
                merge(entry);
        }
    }
    merge(state);
    for (Entity body : bodies)
        world.add<UniversalDefenses>(body, combined);
}

struct TeamInfo {
    Team team = Team::Neutral;
    bool friendlyFire = false;
    bool known = false;
};

/// The side an entity fights on, walking up to whoever owns it.
///
/// A petal carries no Faction of its own: it is on its flower's side by
/// definition, and giving each of the eight a copy would be eight more fields
/// to keep in step with a player joining a PvP arena.
/// Get the team.
/// Time O(1), space O(1).
TeamInfo teamOf(const World& world, Entity e) {
    Entity current = e;
    for (int hop = 0; hop < kMaxOwnerHops && current != NULL_ENTITY; ++hop) {
        if (const Faction* faction = world.tryGet<Faction>(current)) {
            return {faction->team, faction->friendlyFireEnabled, true};
        }
        current = ownerOf(world, current);
    }
    return {};
}

/// Whether a flower has been turned hostile to every other flower.
///
/// Corruption is the Flower petal's 5% break outcome and it is symmetric on
/// purpose: a corrupted flower may attack anyone anywhere in the world and
/// anyone may fight it back, because a one-way version would leave it
/// untouchable by everything except mobs.
/// Check whether the player is corrupted.
/// Time O(1), space O(1).
bool isCorrupted(const World& world, Entity player) {
    if (player == NULL_ENTITY) return false;
    const PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(player);
    return visuals != nullptr && visuals->isCorrupted();
}

/// Whether a flower is still in the harmless opening of its corruption, which
/// stops it damaging other players -- and only it: they may hit it meanwhile.
/// Check the corruption harmless.
/// Time O(1), space O(1).
bool corruptionHarmless(const World& world, Entity player) {
    if (player == NULL_ENTITY) return false;
    const PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(player);
    return visuals != nullptr && visuals->corruptionHarmless;
}

/// Whether two flowers are one person: the two bodies a splitter gives one
/// connection (server/splitter.cpp). False for anything that is not a flower
/// with an account, and for two bots, whose connection is 0.
/// Check one connection.
/// Time O(1), space O(1).
bool oneConnection(const World& world, Entity a, Entity b) {
    const PlayerAccount* first = world.tryGet<PlayerAccount>(a);
    const PlayerAccount* second = world.tryGet<PlayerAccount>(b);
    return first != nullptr && second != nullptr && first->connection != 0 &&
           first->connection == second->connection;
}

/// Two egg pets of two different flowers: egg wars may put them at each
/// other's throats (CombatSystem::canDamage has the squad rule).
bool eggWarPair(const World& world, Entity a, Entity b) {
    if (a == NULL_ENTITY || b == NULL_ENTITY) return false;
    const Pet* first = world.tryGet<Pet>(a);
    const Pet* second = first != nullptr ? world.tryGet<Pet>(b) : nullptr;
    return second != nullptr && first->fromEgg && second->fromEgg && first->owner != second->owner;
}

/// Whether `e` is a petal that ignores mobs (PetalConfig::ignoresMobs).
/// Check the ignores mobs.
/// Time O(1), space O(1).
bool ignoresMobs(const World& world, Entity e) {
    const PetalInstance* petal = world.tryGet<PetalInstance>(e);
    return petal != nullptr && petal->ignoresMobs;
}

/// Whether `e` is a mob's doing: a mob's or an NPC's body (a pet's too), a
/// seat on a mob's ring, or a shot or field one of them put out. Walks the
/// FIRER rather than the credit -- a pet's shot answers to its flower, but a
/// mob fired it.
/// Check the mobs doing.
/// Time O(1), space O(1).
bool mobsDoing(const World& world, Entity e) {
    Entity current = e;
    for (int hop = 0; hop < kMaxOwnerHops && current != NULL_ENTITY; ++hop) {
        if (!world.isAlive(current)) return false;
        if (world.has<MobTag>(current) || world.has<NpcTag>(current) ||
            world.has<MobRingPetal>(current)) {
            return true;
        }
        if (world.has<PlayerTag>(current)) return false;
        const Projectile* shot = world.tryGet<Projectile>(current);
        current = shot != nullptr ? shot->owner : ownerOf(world, current);
    }
    return false;
}

/// Whether `e` is the doing of a wild Eternal or anything above it -- its body,
/// a seat on its ring, or a shot or field it put out: any hit of theirs breaks a
/// moon outright.
/// Check the hit breaks moons.
/// Time O(1), space O(1).
bool breaksMoons(const World& world, Entity e) {
    Entity current = e;
    for (int hop = 0; hop < kMaxOwnerHops && current != NULL_ENTITY; ++hop) {
        if (!world.isAlive(current) || world.has<PlayerTag>(current) || world.has<Pet>(current)) return false;
        if (const MobRingPetal* seat = world.tryGet<MobRingPetal>(current)) {
            current = seat->mob;
            continue;
        }
        if (world.has<MobTag>(current)) {
            const MobType* type = world.tryGet<MobType>(current);
            return type != nullptr && rarityIndex(type->rarity) >= rarityIndex(Rarity::Eternal);
        }
        const Projectile* shot = world.tryGet<Projectile>(current);
        current = shot != nullptr ? shot->owner : ownerOf(world, current);
    }
    return false;
}

/// Whether `e` is an NPC's doing: its body, a seat on its ring, or a shot or
/// field it put out.
/// Check the NPCs doing.
/// Time O(1), space O(1).
bool npcsDoing(const World& world, Entity e) {
    Entity current = e;
    for (int hop = 0; hop < kMaxOwnerHops && current != NULL_ENTITY; ++hop) {
        if (!world.isAlive(current)) return false;
        if (world.has<NpcTag>(current)) return true;
        if (world.has<PlayerTag>(current)) return false;
        const Projectile* shot = world.tryGet<Projectile>(current);
        current = shot != nullptr ? shot->owner : ownerOf(world, current);
    }
    return false;
}

/// Whether one flower's petals may swing at another's.
///
/// The two ways are not the same shape. BOTH duellists must be in the arena --
/// friendlyFireEnabled is the flag the arena sets -- while EITHER side being
/// corrupted is enough. Nothing here looks at distance: the caller only
/// reaches it after an overlap test, and the arena sits far enough from the
/// world that no pair spanning the two could ever touch.
/// Check whether the petals can hurt this player.
/// Time O(1), space O(1).
bool canPetalsDamagePlayer(const World& world, Entity attacker, Entity victim) {
    if (corruptionHarmless(world, attacker)) return false;
    if (isCorrupted(world, attacker) || isCorrupted(world, victim)) return true;
    const Faction* attackerFaction = world.tryGet<Faction>(attacker);
    const Faction* victimFaction = world.tryGet<Faction>(victim);
    return attackerFaction != nullptr && attackerFaction->friendlyFireEnabled &&
           victimFaction != nullptr && victimFaction->friendlyFireEnabled;
}

/// The actor behind a hit: a shot's mob, a petal's flower, a pet's owner.
///
/// Damage arrives from the thing that touched the victim, but "who killed me"
/// has to name something the player recognises -- a projectile handle is
/// already gone by the time the Died message is written.
/// Get the attributed source.
/// Time O(1), space O(1).
Entity attributedSource(const World& world, Entity source) {
    Entity current = source;
    for (int hop = 0; hop < kMaxOwnerHops; ++hop) {
        const Entity owner = ownerOf(world, current);
        if (owner == NULL_ENTITY || !world.isAlive(owner)) return current;
        current = owner;
    }
    return current;
}

/// The tier a slow is landing against. Players have no rarity of their own and
/// count as common, so stallPower() neither helps nor hinders a slow on them.
/// Get the rarity.
/// Time O(1), space O(1).
Rarity rarityOf(const World& world, Entity e) {
    if (const MobType* type = world.tryGet<MobType>(e)) return type->rarity;
    if (const Replicated* replicated = world.tryGet<Replicated>(e)) return replicated->rarity;
    return Rarity::Common;
}

/// The tier of whatever LANDED a hit, which is the tier a salt measures
/// itself against: the mob or pet that bit, or the shot, petal, field or ring
/// seed that touched -- each made at a tier of its own, which for a mob's shot
/// or seed is the mob's. Read off the thing's own component rather than its
/// Replicated copy, which a body that is never sent does not have.
/// Get the hit rarity.
/// Time O(1), space O(1).
Rarity hitRarity(const World& world, Entity source) {
    if (const MobType* type = world.tryGet<MobType>(source)) return type->rarity;
    if (const Projectile* shot = world.tryGet<Projectile>(source)) return shot->rarity;
    if (const PetalInstance* petal = world.tryGet<PetalInstance>(source)) return petal->rarity;
    if (const GroundEffect* effect = world.tryGet<GroundEffect>(source)) return effect->rarity;
    if (const MobRingPetal* seed = world.tryGet<MobRingPetal>(source)) {
        if (const MobType* type = world.tryGet<MobType>(seed->mob)) return type->rarity;
    }
    return rarityOf(world, source);
}

/// How a hit from this petal, or from a shot it fired, is reported. A glitch
/// form is green whatever else it copied from the petal it is a form of.
/// Get the petal hit kind.
/// Time O(1), space O(1).
DamageKind petalHitKind(const ContentRegistry& content, std::uint16_t petalIndex) {
    if (petalIndex == kNoPetal) return DamageKind::Direct;
    if (content.isGlitchForm(petalIndex)) return DamageKind::Glitch;
    return content.petal(petalIndex).lightningDamage ? DamageKind::Lightning : DamageKind::Direct;
}

/// Whether a projectile should test against this entity at all. Drops and
/// ground effects are in the broadphase because they have bodies, not because
/// they are targets.
///
/// Other SHOTS are targets, and deliberately so: two of them meeting is the
/// bullet-vs-bullet rule, and canDamage() is what keeps a volley from
/// detonating against itself -- both shots resolve to the same player or the
/// same team and are refused before any damage is exchanged.
/// Check whether the target can be shot.
/// Time O(1), space O(1).
bool isShootable(const World& world, Entity e) {
    return !world.has<DropTag>(e) && !world.has<GroundEffectTag>(e);
}

/// What being hit COSTS the shot that hit it.
///
/// Symmetric with the damage flowing the other way: a shot pays the victim's
/// body damage, and a victim that happens to be another shot charges its own
/// damage stat. That is the whole of penetration -- nothing counts hits, the
/// pool simply runs out.
///
/// A PETAL charges its damage stat, the same way another shot does. A ring
/// eating an incoming volley is a real defence and it has to survive this
/// change: a basic petal's ten points is a common missile's whole pool, so the
/// ring still stops what it always stopped, and only a shot fat enough to
/// outlast it now gets through. It is read off the config rather than off a
/// component because a petal carries no ContactDamage -- the melee pass
/// resolves a ring's damage from the registry too.
///
/// A FLOWER is the exception and returns infinity. It has no body damage to
/// charge with, and post-hit invulnerability means a shot that survived would
/// sit inside the victim until its range expired rather than landing again.
/// Mob shots have always been consumed by the flower they hit, and they still
/// are.
/// Get the body damage.
/// Time O(1), space O(1).
double bodyDamageOf(const World& world, const ContentRegistry& content, Entity victim) {
    if (world.has<PlayerTag>(victim)) return std::numeric_limits<double>::infinity();
    if (const Projectile* shot = world.tryGet<Projectile>(victim)) return shot->damage;
    if (const PetalInstance* petal = world.tryGet<PetalInstance>(victim)) {
        const double damage =
            content.petalStats(petal->configIndex, petal->rarity, petal->scaling).damage;
        return damage > 0.0 ? damage : kProjectileDefaultBodyDamage;
    }
    if (const ContactDamage* contact = world.tryGet<ContactDamage>(victim)) return contact->amount;
    return kProjectileDefaultBodyDamage;
}

/// Fold the live poison stacks back into the scalar summary on Afflictions.
///
/// The stacks are what tick; the summary exists because replication asks
/// Afflictions::poisoned() whether to light the poisoned state bit, and
/// because "how fast is this mob losing health" is worth having in one place.
/// Rates ADD, exactly as poisonStackSystem applies every live stack in turn.
/// Summarize the poison.
/// Time O(stacks), space O(1).
void summarisePoison(Afflictions& afflictions, double nowMillis) {
    double total = 0;
    double until = 0;
    double strongest = 0;
    Entity owner = NULL_ENTITY;
    for (const PoisonStack& stack : afflictions.poisonStacks) {
        if (stack.untilMillis <= nowMillis || stack.perSecond <= 0.0) continue;
        total += stack.perSecond;
        until = std::max(until, stack.untilMillis);
        // Named for the client and for a kill notice, both of which want one
        // culprit; the ledger credit is per stack and does not go through here.
        if (stack.perSecond > strongest) {
            strongest = stack.perSecond;
            owner = stack.source;
        }
    }
    afflictions.poisonPerSecond = total;
    afflictions.poisonUntilMillis = until;
    afflictions.poisonSource = owner;
}

/// The victim radius a ground field reaches with, which is deliberately not
/// the same number for every kind.
///
/// A pollen puff tests the mob's CONFIG radius for its tier -- the reference
/// kept that from the legacy loop and says so at ecsRuntime.ts:745 -- so a mob
/// that rolled a big body is no easier to dust than one that rolled a small
/// one. A web and a uranium cloud test the body that is actually there.
/// Calculate the field target radius.
/// Time O(1), space O(1).
double fieldTargetRadius(const World& world, const ContentRegistry& content, Entity victim,
                         GroundEffectKind kind, double bodyRadius) {
    if (kind == GroundEffectKind::Poison) {
        if (const MobType* type = world.tryGet<MobType>(victim)) {
            return content.mobStats(type->configIndex, type->rarity).radius;
        }
    }
    return bodyRadius;
}

/// What a petal pays to land a hit: the mob's own `damage` stat, which is
/// exactly what its body would have dealt anyway. One, not zero, for a victim
/// carrying no stats at all -- the reference's explicit fallback.
/// Get the contact damage.
/// Time O(1), space O(1).
double contactDamageOf(const World& world, Entity mob) {
    const ContactDamage* contact = world.tryGet<ContactDamage>(mob);
    return contact != nullptr ? contact->amount : 1.0;
}

/// What a wild mob's hit is worth against a PETAL or a PET, over what it is
/// worth against a flower: the plain 3x petal ladder over the mob damage
/// ladder. 1 at every tier but apex (and universal, which reads apex), where
/// mob damage jumps fifty-fold over eternal for the flowers' sake. Petals and
/// pets climb 3x a tier, and an apex bite at the full jump broke every one of
/// them on contact -- so at apex the order of petals stopped being the order
/// of how good they are (user's rarity-ladder rule, 2026-12-09).
/// Get the petal side mob scale.
/// Time O(1), space O(1).
double petalSideMobScale(const World& world, Entity mob) {
    const MobType* type = world.tryGet<MobType>(mob);
    if (type == nullptr || world.has<Pet>(mob)) return 1.0;
    const Rarity tier = ladderRarity(clampRarity(rarityIndex(type->rarity)));
    return petalStatScale(tier) / mobDamageScale(tier);
}

/// The hit a mob's body currently deals, before the victim's defences. The
/// spawner already applies mob rarity and division to ContactDamage; looking
/// at live state also follows later changes. Unlike recoil's fallback above,
/// a creature with no body attack returns zero. Its own modifiers are applied
/// exactly as in gatherContact, never the mirror owner's petal bonuses.
/// Get the mirrored body damage.
/// Time O(1), space O(1).
double mirroredBodyDamage(const World& world, Entity victim) {
    const ContactDamage* contact = world.tryGet<ContactDamage>(victim);
    if (contact == nullptr) return 0.0;
    double damage = contact->amount;
    if (const auto* modifiers = world.tryGet<PlayerModifiers>(victim)) {
        damage *= modifiers->damageScale;
    }
    if (const auto* undead = world.tryGet<Undead>(victim)) damage *= undead->bodyDamageScale;
    return std::isfinite(damage) ? std::max(0.0, damage) : 0.0;
}

/// What one strike from this mob takes off.
///
/// The spec's own number when it states one, and otherwise the mob's tier-
/// scaled `damage` -- which is what lets a mythic jellyfish shock harder than a
/// common one without a second rarity ladder in mobs.json.
/// Get the lightning damage.
/// Time O(1), space O(1).
double lightningDamageOf(const MobConfig& config, const MobStats& stats) {
    return config.lightning.damage > 0.0 ? config.lightning.damage : stats.damage;
}

/// The gap between two strikes from this mob: the spec's, else the mob's own
/// attack cadence, else the default. Deliberately NOT rarity-scaled -- neither
/// is the `cooldown` a volley reads.
/// Get the lightning cooldown.
/// Time O(1), space O(1).
double lightningCooldownOf(const MobConfig& config) {
    if (config.lightning.cooldownMillis > 0.0) return config.lightning.cooldownMillis;
    if (config.cooldownMillis > 0.0) return config.cooldownMillis;
    return kDefaultLightningCooldownMillis;
}

/// Write a swing into the victim's contributor ledger.
///
/// The number SWUNG, never the number that fitted in the health that was left.
/// trackDamage() stores what the caller computed, and the ledger is what ranks
/// contributors for the mob's four to twenty-five loot slots -- clamping to the
/// remainder would rank whoever lands the killing blow by the sliver they took
/// rather than by the hit they threw, and sort them under the chip damage that
/// softened it up.
/// Damage the credited player.
/// Time O(1), space O(1).
Entity damageCreditedPlayer(const World& world, Entity source) {
    Entity credited = CombatSystem::creditedPlayer(world, source);
    // A petal the Champion's Crown lent is entered under the crown's wearer
    // (PetalInstance::creditTo) -- the ledger alone: who the petal may hit,
    // and whose number rises off the mob, are still its own flower's.
    if (const PetalInstance* petal = world.tryGet<PetalInstance>(source)) {
        if (petal->creditTo != NULL_ENTITY && world.isAlive(petal->creditTo) &&
            world.has<PlayerTag>(petal->creditTo)) {
            credited = petal->creditTo;
        }
    }
    return credited;
}

// A Digger's body and its Universal ring share one hit between the nest's
// looters. Ownership stays with the Digger for targeting and damage checks.
template <class CreditHit>
void forDamageCredits(const World& world, Entity source, double amount, CreditHit credit) {
    const Entity credited = damageCreditedPlayer(world, source);
    if (credited != NULL_ENTITY) {
        credit(credited, amount);
        return;
    }
    const auto* digger = world.tryGet<WildDigger>(combatOwner(world, source));
    if (!digger || digger->looters.empty()) return;
    const double share = amount / static_cast<double>(digger->looters.size());
    for (Entity player : digger->looters) credit(player, share);
}

// Credit one player's share of a swing to the mob and any nest behind it.
void creditPlayerSwing(World& world, Entity victim, Bounty& bounty, Entity credited, double amount) {
    bounty.credit(credited, amount);
    // Remember the boss-tier mobs this flower is fighting, for its damage
    // board. A list append on a component that is already there: nothing
    // structural. Only Super and above are worth a board, so nothing else is
    // recorded, and the list is capped.
    if (const MobType* tier = world.tryGet<MobType>(victim)) {
        if (tier->rarity == Rarity::Super || tier->rarity == Rarity::Eternal ||
            tier->rarity == Rarity::Apex || tier->rarity == Rarity::Universal) {
            if (PlayerLocation* location = world.tryGet<PlayerLocation>(credited)) {
                auto& list = location->damagedBoardMobs;
                if (list.size() < 16 && std::find(list.begin(), list.end(), victim) == list.end()) {
                    list.push_back(victim);
                }
            }
        }
    }

    // A swing inside a dungeon is a swing on the nest outside it, by the rule
    // an ambush nest's brood follows below: the nest cannot be hit, and its
    // ledger is what decides who it pays when its dungeon is cleared.
    if (const DungeonDweller* dweller = world.tryGet<DungeonDweller>(victim)) {
        const Entity nest = dweller->entrance;
        if (!world.isAlive(nest)) return;
        const DungeonEntrance* entrance = world.tryGet<DungeonEntrance>(nest);
        const Health* nestHealth = world.tryGet<Health>(nest);
        Bounty* nestBounty = world.tryGet<Bounty>(nest);
        if (entrance == nullptr || nestHealth == nullptr || nestBounty == nullptr ||
            !(entrance->broodHealth > 0.0)) {
            return;
        }
        nestBounty->credit(credited, amount * nestHealth->max / entrance->broodHealth);
        return;
    }

    // A swing on an ambush nest's brood is a swing on the nest: the nest itself
    // cannot be hit, and its ledger is what decides who it pays out to when it
    // falls with the last of them. Scaled so the whole brood is worth the
    // nest's full health -- the ledger's loot floor is a share of THAT, and
    // a super hole's ultra-capped ants would otherwise never reach it.
    //
    // A nest that fell earlier this tick still takes the credit, as any corpse
    // does: its drops are not rolled until the loot pass.
    const HoleTether* tether = world.tryGet<HoleTether>(victim);
    if (tether == nullptr) return;
    const Entity nest = tether->hole;
    if (!world.isAlive(nest)) return;
    const AmbushNest* ambush = world.tryGet<AmbushNest>(nest);
    const Health* nestHealth = world.tryGet<Health>(nest);
    Bounty* nestBounty = world.tryGet<Bounty>(nest);
    if (ambush == nullptr || nestHealth == nullptr || nestBounty == nullptr ||
        !(ambush->broodHealth > 0.0)) {
        return;
    }
    nestBounty->credit(credited, amount * nestHealth->max / ambush->broodHealth);
}

void creditSwing(World& world, Entity victim, Entity source, double amount) {
    Bounty* bounty = world.tryGet<Bounty>(victim);
    if (bounty == nullptr) return;
    forDamageCredits(world, source, amount, [&](Entity player, double share) {
        creditPlayerSwing(world, victim, *bounty, player, share);
    });
}

/// Which segment of a shared-health chain holds the pool: the one at the FRONT
/// of whatever is still joined to `e`.
///
/// A leech is one animal, so its health has to be one number, one ledger and
/// one death -- which means one entity has to own all three. The front segment
/// is that entity because it is already the chain's root everywhere else: the
/// AI steers it, the followers trace it, and repairChains() promotes whatever
/// ends up at the front when a leader is lost. Resolving by WALKING rather than
/// by reading `chainHead` is what keeps a half that outlived its head a whole
/// animal instead of a body with no pool.
///
/// Returns `e` itself for anything that is not a shared chain, which is every
/// mob in the game but the leech.
/// Get the pool owner.
/// Time O(1), space O(1).
Entity poolOwner(const World& world, Entity e) {
    const BodySegment* segment = world.tryGet<BodySegment>(e);
    if (segment == nullptr || !segment->sharedHealth) return e;

    Entity owner = e;
    // Bounded by the longest chain that can exist, plus the head. A cycle is
    // cut by the AI pass on the tick after it forms, and until then this walk
    // must end rather than spin the tick.
    for (int hop = 0; hop <= kCentipedeSegmentCount; ++hop) {
        const BodySegment* link = world.tryGet<BodySegment>(owner);
        if (link == nullptr || !link->sharedHealth) return owner;
        const Entity ahead = link->ahead;
        // A leader the world has taken away -- despawned off-screen, or reaped
        // after a tick this one somehow survived -- leaves this segment at the
        // front. A leader marked Dead is NOT skipped: the pool is empty and
        // the hit belongs to the corpse, where canHit() refuses it.
        if (ahead == NULL_ENTITY || !world.isAlive(ahead)) return owner;
        owner = ahead;
    }
    return owner;
}

/// What a swing lands on `victim`: `damage`, plus a claw's `critDamage` while
/// the victim is still above kClawCritHealthFraction of its health.
///
/// Asked of the ANIMAL, as every status is: a leech's beads all draw on one
/// pool, and whether the bonus is due is a question about that pool. Read
/// before the hit, so the blow that carries a mob below the line is the last
/// one to get it.
/// Get the swing damage.
/// Time O(1), space O(1).
double swingDamage(const World& world, double damage, double critDamage, Entity victim) {
    if (!(critDamage > 0.0)) return damage;
    const Health* health = world.tryGet<Health>(poolOwner(world, victim));
    if (health == nullptr || !(health->max > 0.0)) return damage;
    return health->fraction() > kClawCritHealthFraction ? damage + critDamage : damage;
}

/// Fang's heal: `amount` back onto the flower, never past its max, and through
/// the gates every heal in the game passes -- a dandelion's lockout, and a
/// corpse, which only a revive may stand back up.
/// Steal the life.
/// Time O(1), space O(1).
void stealLife(World& world, Entity player, double amount, double nowMillis) {
    if (!(amount > 0.0) || !world.isAlive(player) || world.has<Dead>(player)) return;
    if (CombatSystem::healingBlocked(world, player, nowMillis)) return;
    Health* health = world.tryGet<Health>(player);
    if (health == nullptr || !health->alive()) return;
    CombatSystem::landHeal(world, player, *health, amount);
}

} // namespace

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

struct CombatSystem::Queries {
    // Initialize the queries.
    // Time O(1), space O(1).
    explicit Queries(World& world)
        : afflicted(world), auras(world), flowers(world), contact(world), strikers(world),
          petals(world), projectiles(world), filedShots(world), fields(world), cooldowns(world),
          auraCooldowns(world), colony(world) {
        // A dead flower projects nothing, which is the same guard the
        // reference's pre-movement pass opens with.
        auras.without<Dead>();
        // A corpse stops fighting the instant it is marked, not at the end of
        // the tick when the reaper gets to it -- otherwise a mob killed by the
        // first petal in the ring still gets its contact hit in.
        afflicted.without<Dead>();
        // Petals and projectiles carry their damage in their own config and
        // component; a ContactDamage on either would otherwise be counted a
        // second time by this pass.
        contact.without<PetalInstance, Projectile, Dead>();
        petals.without<Dead>();
        projectiles.without<Dead>();
        fields.without<Dead>();
        strikers.without<Dead>();
        colony.without<Dead>();
        flowers.without<Dead>();
    }

    Query<Afflictions, Health> afflicted;
    /// Flowers that might be wearing a raindrop. Every loadout is walked each
    /// tick rather than cached: a slot's petal, tier and broken flag all change
    /// under the ring pipeline, and ten array reads are cheaper than keeping a
    /// second copy of them honest.
    Query<PlayerTag, Loadout, Transform> auras;
    /// Every flower, for a bean asking whether another is in its owner's view.
    Query<PlayerTag, Transform> flowers;
    /// Petals are excluded and handled separately: their damage, reload and
    /// riders all come out of the petal config, and reading it once beats
    /// mirroring six numbers onto every petal entity every tick.
    Query<ContactDamage, Transform, Body> contact;
    /// Mobs that might shock at range. Every mob is walked and the config
    /// decides -- the same trade gatherAuras makes with loadouts: one config
    /// read per mob per tick beats keeping a second copy of the spec honest
    /// through summons, rarity rolls and a hot content reload.
    Query<MobTag, MobType, Transform, Body> strikers;
    Query<PetalInstance, Transform, Body> petals;
    Query<Projectile, Transform, Body, Motion> projectiles;
    /// Every shot with a body, corpses included: the set the server's main
    /// grid leaves out, filed by fileShots() instead. Dead ones are kept for the
    /// same reason the main grid keeps them -- the passes refuse a corpse
    /// themselves, and filing is not the place to decide what they may see.
    Query<ProjectileTag, Transform, Body> filedShots;
    Query<GroundEffect, Transform> fields;
    Query<HitCooldowns> cooldowns;
    Query<AuraCooldowns> auraCooldowns;
    /// Every standing colony mob: who a hit on one of them may be shared with.
    Query<ColonyMember, Transform> colony;
};

// Initialize the combat system.
// Time O(1), space O(1).
CombatSystem::CombatSystem() = default;
// Release resources held by the combat system.
// Time O(1), space O(1).
CombatSystem::~CombatSystem() = default;

// Bind the combat system to the world.
// Time O(1), space O(1).
void CombatSystem::bind(World& world) {
    if (boundWorld_ == &world && queries_) return;
    jellyfishWaves_.clear();
    queries_ = std::make_unique<Queries>(world);
    boundWorld_ = &world;
}

// ---------------------------------------------------------------------------
// Faction and credit
// ---------------------------------------------------------------------------

// Get the credited player.
// Time O(1), space O(1).
Entity CombatSystem::creditedPlayer(const World& world, Entity source) {
    Entity current = source;
    for (int hop = 0; hop < kMaxOwnerHops && current != NULL_ENTITY; ++hop) {
        if (!world.isAlive(current)) return NULL_ENTITY;
        if (world.has<PlayerTag>(current)) return current;
        current = ownerOf(world, current);
    }
    return NULL_ENTITY;
}

// Check whether the attacker can damage the target.
// Time O(1), space O(1).
bool CombatSystem::canDamage(const World& world, Entity source, Entity victim) {
    if (victim == NULL_ENTITY || source == victim) return false;
    if (source != NULL_ENTITY && combatOwner(world, source) == combatOwner(world, victim)) return false;

    // Resolving BOTH sides to the player behind them covers every self-harm
    // pair at once -- petal vs own flower, pet vs own petal, shot vs the pet
    // that fired it -- without a rule per pair.
    const Entity sourcePlayer = source != NULL_ENTITY ? creditedPlayer(world, source) : NULL_ENTITY;
    const Entity victimPlayer = creditedPlayer(world, victim);
    if (sourcePlayer != NULL_ENTITY && sourcePlayer == victimPlayer) return false;
    // ONE PERSON, HOWEVER MANY BODIES. A splitter gives one connection two
    // flowers, and in the PVP ring -- the one place flowers may hurt each
    // other at all -- the pair would otherwise be duellists: the parked half
    // stands there while the steered one walks its ring through it, and the
    // petal killed you with your own petals. Asked of the CONNECTION rather
    // than of any split bookkeeping, because that is the thing the two bodies
    // actually share and because combat has no business knowing what a
    // splitter is. A bot's connection is 0 and two bots are still enemies.
    if (oneConnection(world, sourcePlayer, victimPlayer)) return false;
    if (sourcePlayer != NULL_ENTITY && victimPlayer != NULL_ENTITY) {
        const auto* a = world.tryGet<Faction>(sourcePlayer);
        const auto* b = world.tryGet<Faction>(victimPlayer);
        const auto* at = world.tryGet<Transform>(sourcePlayer);
        const auto* bt = world.tryGet<Transform>(victimPlayer);
        if (a && b && at && bt && at->realm == kAdminArenaRealm && bt->realm == kAdminArenaRealm &&
            a->hostedTeam > 0 && a->hostedTeam == b->hostedTeam)
            return false;
    }
    // A petal that ignores mobs (basil) and anything a mob does pass through
    // each other, either way round. Here rather than in each pass so a body,
    // a ring seat, a shot, a field and a shock are all one rule.
    if ((ignoresMobs(world, source) && mobsDoing(world, victim)) ||
        (ignoresMobs(world, victim) && mobsDoing(world, source))) {
        return false;
    }
    // Underground (a popped shovel): the flower and everything credited to it
    // neither deal nor take damage, from anyone, until it comes back up.
    if (burrowed(world, sourcePlayer) || burrowed(world, victimPlayer)) return false;
    // Newly corrupted: nothing of this flower's harms another player or
    // anything of theirs, in a PvP region either. Mobs are hit as ever.
    if (victimPlayer != NULL_ENTITY && corruptionHarmless(world, sourcePlayer)) return false;

    // Egg wars: two different flowers' egg pets fight when they touch, unless
    // the flowers are squadmates. Bodies only: their shots, and everyone's
    // petals, keep the ordinary rules.
    if (const Pet* mine = source != NULL_ENTITY ? world.tryGet<Pet>(source) : nullptr) {
        const Pet* theirs = world.tryGet<Pet>(victim);
        if (mine->fromEgg && theirs != nullptr && theirs->fromEgg && mine->owner != theirs->owner &&
            !oneConnection(world, mine->owner, theirs->owner)) {
            const SquadBadge* a = world.tryGet<SquadBadge>(mine->owner);
            const SquadBadge* b = world.tryGet<SquadBadge>(theirs->owner);
            const bool squadmates = a != nullptr && b != nullptr && a->squad != 0 && a->squad == b->squad;
            if (!squadmates) return true;
        }
    }

    const TeamInfo attacker = teamOf(world, source);
    const TeamInfo defender = teamOf(world, victim);
    // An entity with no side at all is scenery or a hazard: it hurts, and is
    // hurt by, everything. Refusing here instead would silently disarm any
    // spawner that forgot a Faction.
    if (!attacker.known || !defender.known) return true;
    if (attacker.team != defender.team) return true;
    // Corruption is checked on the resolved PLAYER and not on the Faction
    // beside it, because a petal is spawned with a copy of its flower's
    // Faction: a flower corrupted after its ring was strung would otherwise
    // keep swinging harmlessly.
    if (isCorrupted(world, sourcePlayer) || isCorrupted(world, victimPlayer)) return true;
    // An NPC on the players' side is nobody's duellist: in a PvP region (the
    // Custom mode's titan) it no more hurts a flower than a flower hurts it
    // (canHit). Only a flower's side can be flagged for PvP.
    if (attacker.team == Team::Players && npcsDoing(world, source)) return false;
    // Either side being in a PvP region is enough. Requiring both would leave
    // a duellist's pets -- which carry no flag of their own -- unable to fight.
    return attacker.friendlyFire || defender.friendlyFire;
}

// Get the ricochet target.
// Time O(mobs + T), space O(1).
Entity CombatSystem::ricochetTarget(World& world, Entity petal, double nowMillis) {
    const auto* instance = world.tryGet<PetalInstance>(petal);
    const auto* at = world.tryGet<Transform>(petal);
    const auto* owner = instance ? world.tryGet<Transform>(instance->owner) : nullptr;
    if (!instance || !at || !owner) return NULL_ENTITY;
    const auto& flight = instance->ricochet;
    // Check whether the value is valid.
    // Callback time O(T), space O(1) (including visitedMob() and canHit()).
    const auto valid = [&](Entity mob) {
        const auto* target = world.tryGet<Transform>(mob);
        const auto* faction = world.tryGet<Faction>(mob);
        return target && std::isfinite(target->position.x) && std::isfinite(target->position.y) &&
               world.has<MobTag>(mob) && target->realm == at->realm && !world.has<Pet>(mob) &&
               (!faction || faction->team != Team::Players) && !flight.visitedMob(mob) &&
               (flight.hits < 2 || distanceSq(target->position, owner->position) <= 450.0 * 450.0) &&
               canHit(world, mob, petal, nowMillis);
    };
    if (valid(flight.target)) return flight.target;
    Entity best = NULL_ENTITY;
    double nearest = flight.hits < 2 ? std::numeric_limits<double>::infinity() : 180.0 * 180.0;
    Query<MobTag, Transform, Body> mobs{world};
    // Check the matching mob.
    // Callback time O(T), space O(1).
    mobs.each([&](Entity mob, MobTag&, Transform& target, Body&) {
        const double gap = distanceSq(target.position, at->position);
        if (gap < nearest && valid(mob)) {
            nearest = gap;
            best = mob;
        }
    });
    return best;
}

// Check whether the target can be hit.
// Time O(T), space O(1) (including universalDefenses()).
bool CombatSystem::canHit(const World& world, Entity victim, Entity source, double nowMillis,
                          DamageKind kind) {
    if (!world.isAlive(victim) || world.has<Dead>(victim)) return false;
    const Health* health = world.tryGet<Health>(victim);
    if (!health) return false;
    // A body already at zero is a corpse this tick has not reaped yet. Hitting
    // it again would mark it Dead a second time and pay its bounty twice.
    if (health->current <= 0.0) return false;
    const UniversalHit encounter = universalHit(world, victim, source, kind);
    // God mode stays absolute. Lethal encounter attacks ignore temporary
    // shields, but a consumed encounter save grants its own short grace.
    if (health->invulnerableUntilMillis > nowMillis && std::isinf(health->invulnerableUntilMillis))
        return false;
    if (!encounter.lethal && health->shielded(nowMillis)) return false;
    if (encounter.root != NULL_ENTITY &&
        nowMillis < universalDefenses(world, victim, encounter.root).graceUntilMillis)
        return false;
    // Kept out of every broadphase already; this is for whatever reaches a
    // victim some other way.
    if (world.has<Intangible>(victim)) return false;
    // The players' own NPCs are not something anybody hits: their own side
    // cannot, and nothing on the other side is meant to be fighting them --
    // a mob wandering through the oracle is not an attack on it. An NPC on any
    // other side takes its hits (see applyDamage), which is what a target
    // dummy is for.
    if (world.has<NpcTag>(victim)) {
        const Faction* faction = world.tryGet<Faction>(victim);
        if (faction == nullptr || faction->team == Team::Players) return false;
    }
    return canDamage(world, source, victim);
}

// ---------------------------------------------------------------------------
// The one damage path
// ---------------------------------------------------------------------------

// Update the universal domain wave.
// Time O(entities + players + T), space O(S) (including applyDamage()).
void CombatSystem::universalDomainWave(World& world, Entity root, Vec2 centre, Realm realm,
                                       double radius, double nowMillis) {
    if (!std::isfinite(radius) || radius <= 0.0) return;
    std::vector<Entity> victims;
    Query<PlayerTag, Transform, Body> players{world};
    players.without<Dead>();
    // Collect matching players.
    // Callback time O(1), space O(1) (amortized).
    players.each([&](Entity player, PlayerTag&, Transform& at, Body& body) {
        if (at.realm != realm) return;
        const double reach = radius + std::max(0.0, body.radius);
        if (distanceSq(at.position, centre) <= reach * reach) victims.push_back(player);
    });
    // A death or a saved hit adds components, so no query row survives here.
    for (Entity victim : victims) {
        const UniversalHit hit = universalHit(world, victim, root, DamageKind::UniversalDomain);
        if (hit.root == root && hit.lethal) {
            applyDamage(world, victim, root, 1.0, nowMillis, DamageKind::UniversalDomain);
        }
    }
}

// Update the universal lasers.
// Time O(entities + targets + T), space O(S) (including applyDamage()).
void CombatSystem::universalLasers(World& world, Entity root, double visualScale, double fromMillis,
                                   double nowMillis) {
    const auto* boss = world.tryGet<UniversalBoss>(root);
    const auto* at = world.tryGet<Transform>(root);
    const auto* body = world.tryGet<Body>(root);
    if (!boss || !at || !body || !isStanding(world, root) || boss->phase < 3) return;
    const double age = nowMillis - boss->phaseStartedAtMillis;
    if (age < kUniversalLaserWarningMillis) return;
    const auto shape = universalLaserShape(body->radius, visualScale);
    const double from = universalLaserAngle(boss->phase, fromMillis - boss->phaseStartedAtMillis);
    const double to = universalLaserAngle(boss->phase, age);
    const Vec2 centre = at->position;
    const Realm realm = at->realm;
    std::vector<Entity> victims;
    Query<Transform, Body, Health> targets{world};
    targets.without<Dead>();
    // Collect matching bodies.
    // Callback time O(1), space O(1) (amortized).
    targets.each([&](Entity e, Transform& target, Body& hitbox, Health&) {
        if (target.realm != realm ||
            (!world.has<PlayerTag>(e) && creditedPlayer(world, e) == NULL_ENTITY))
            return;
        if (universalLaserHits(target.position - centre, hitbox.radius, shape, from, to))
            victims.push_back(e);
    });
    for (Entity victim : victims)
        applyDamage(world, victim, root, 1.0, nowMillis, DamageKind::UniversalLaser);
}

// Apply damage and trigger hit effects.
// Time O(targets + T), space O(depth + S) (including triggered effects).
DamageResult CombatSystem::applyDamage(World& world, Entity victim, Entity source, double amount,
                                       double nowMillis, DamageKind kind, ElementalHit elemental) {
    DamageResult result;
    const UniversalHit encounter = universalHit(world, victim, source, kind);
    const bool execution = encounter.lethal;
    // A lethal encounter hit is a finite health-bar loss, never an oversized
    // damage number that mitigation can absorb or defer.
    if (execution) amount = 1.0;
    // Non-finite damage reaches here from a config that multiplied a zero by
    // an infinity; it must cost a refused hit, not a NaN health bar that no
    // comparison can ever bring back below zero.
    if (!std::isfinite(amount) || amount == 0.0) {
        result.refused = true;
        return result;
    }

    // A shared chain answers as ONE mob from here down: armour, the ledger,
    // the XP, the loot slots and the death all belong to the pool's owner,
    // whichever of its ten bodies the hit actually landed on. Done at the top
    // rather than at the health write so there is no second rule about which
    // of the two entities each of those consequences attaches to.
    //
    // The struck segment is kept for exactly one purpose: the floating number
    // pops where the player hit, not up at the head.
    const Entity struck = victim;
    victim = poolOwner(world, victim);
    if (!canHit(world, victim, source, nowMillis, kind)) {
        // One refusal still pays the ledger. Every reference path writes the
        // contribution BEFORE it tests whether the mob is already dead --
        // trackDamage() at playerState.ts:2751 and creditDamage() at
        // projectileCollision.ts:437 both sit above their `isDead` continue --
        // so a swing that lands on something another petal killed earlier in
        // this same tick still buys its dealer a loot slot. That is the
        // difference between two players sharing a kill and one of them
        // getting nothing.
        //
        // Only that refusal: a same-side hit never reaches trackDamage at all,
        // and there is no ledger left on an entity the reaper has taken.
        const Health* health = world.tryGet<Health>(victim);
        const bool corpse = world.isAlive(victim) && health != nullptr &&
                            (world.has<Dead>(victim) || health->current <= 0.0);
        if (corpse && canDamage(world, source, victim)) {
            creditSwing(world, victim, source, amount);
        }
        result.refused = true;
        return result;
    }

    // Trial blessings only apply inside their challenge. Resolve a shot or
    // petal back to its flower, but test projectile-ness on the actual source.
    const bool reactionTick = kind == DamageKind::Periodic && elemental.damage >= Element::Vaporize;
    if (!execution && amount > 0.0 && !reactionTick && inTrialGrounds(world, victim) &&
        !sharingColonyHit_ && !sharingRelicHit_) {
        const Entity player = creditedPlayer(world, source);
        TrialBuff* blessing = world.tryGet<TrialBuff>(player);
        if (blessing != nullptr) {
            const auto buff = static_cast<TrialBuffKind>(blessing->kind);
            if (buff == TrialBuffKind::AllDamage) {
                amount *= kTrialAllDamageMultiplier;
            } else if (buff == TrialBuffKind::ProjectileDamage && world.has<Projectile>(source)) {
                amount *= 1.2;
            } else if (buff == TrialBuffKind::LightningDamage &&
                       (kind == DamageKind::Lightning || elemental.damage == Element::Electro)) {
                amount *= 1.2;
            } else if (buff == TrialBuffKind::ProjectileCritical && world.has<Projectile>(source) &&
                       nowMillis >= blessing->projectileCritReadyAtMillis) {
                amount *= 1.5;
                blessing->projectileCritReadyAtMillis = nowMillis + 4000.0;
            }
        }
    }

    // An apex mob bites a petal or a pet on the petal ladder (see
    // petalSideMobScale); flowers still take the full apex jump.
    // Once per blow: a colony's or a relic's shares come back through here
    // already scaled.
    if (amount > 0.0 && !sharingColonyHit_ && !sharingRelicHit_ &&
        (world.has<PetalInstance>(victim) || world.has<Pet>(victim))) {
        amount *= petalSideMobScale(world, source);
        // A moon is no wall against a boss, whatever health it has.
        if (world.has<RingAnchor>(victim) && breaksMoons(world, source)) {
            amount = std::max(amount, world.get<Health>(victim).current);
        }
    }

    Element element = elemental.damage;
    bool bypassArmor = bypassesElementalArmor(element);
    // Resolve the element.
    // Callback time O(items), space O(1).
    const auto resolveElement = [&] {
        if (execution || sharingColonyHit_ || reactionTick ||
            !(world.has<MobTag>(victim) || world.has<PlayerTag>(victim) || world.has<NpcTag>(victim)))
            return;
        // Only what petals.json says: a hit's element is its petal's
        // `element`, never guessed from the kind of damage it does.
        const Element base = element;
        if (base == Element::None) return;
        const Entity player = creditedPlayer(world, source);
        if (player == NULL_ENTITY) return;
        amount *= elemental.scale;
        element = reactToHit(world, victim, player, source, base, isDirectHit(kind), nowMillis, amount);
        bypassArmor = bypassesElementalArmor(base) || element == Element::Overload;
    };

    // A colony shares the hit. Whatever one termite is struck for is split
    // evenly over every colony mob CONNECTED to it (see below) that this
    // source could hit right now, the struck one included, and each share
    // comes back through here as its own hit -- so the ledgers, the numbers
    // and the deaths all land on the termite that took the share (the dodge
    // and the armour are taken once, by the struck one -- below), and a
    // cluster of twenty takes a twentieth each. Anywhere, not only in a
    // dungeon: the connection is distance and nothing else. Positive damage
    // only: a heal is not shared, and a lone termite has nobody to share with.
    if (!execution && amount > 0.0 && !sharingColonyHit_ && world.has<ColonyMember>(victim) &&
        world.tryGet<Transform>(victim) != nullptr) {
        // Only the termites CONNECTED to the struck one share: those
        // standing within reach of it -- the larger of its reach and
        // theirs (colonyReach). Directly, never through a neighbour: a
        // termite next to a connected one but out of the struck one's
        // reach takes nothing.
        colonyScratch_.clear();
        const Transform& struckAt = world.get<Transform>(victim);
        const Realm realm = struckAt.realm;
        const Vec2 centre = struckAt.position;
        const double struckReach = colonyReach(world, victim);
        bind(world);
        // Collect matching colony.
        // Callback time O(T), space O(1) (including canHit()).
        queries_->colony.each([&](Entity member, ColonyMember&, Transform& transform) {
            if (member == victim || transform.realm != realm) return;
            const double reach = std::max(struckReach, colonyReach(world, member));
            if (distanceSq(transform.position, centre) > reach * reach) return;
            if (canHit(world, member, source, nowMillis)) colonyScratch_.push_back(member);
        });
        if (!colonyScratch_.empty()) {
            // The hit is dodged and blunted ONCE, by the termite it struck,
            // and only what gets through is shared. Blunting each share
            // instead would let every termite's flat armour come off a
            // twentieth of the hit -- a colony of twenty with one point
            // each would shrug off anything under twenty.
            if (rollDodge(world, victim, nowMillis, kind)) {
                result.dodged = true;
                return result;
            }
            resolveElement();
            if (armorBlunts(kind) && !bypassArmor) {
                const double armor = effectiveArmor(world, victim, nowMillis);
                if (armor != 0.0) amount = std::max(0.0, amount - armor);
            }
            if (amount <= 0.0) return result;
            return shareHit(world, colonyScratch_, victim, source, amount, nowMillis, kind,
                            sharingColonyHit_, {element});
        }
    }

    // A relic's wearer shares what it takes with the other wearers in its
    // squad: the hit is split evenly over every one of them in the same realm
    // that this source could hit right now, the struck flower included, and
    // each share comes back through here as that flower's own hit -- its own
    // dodge, armour, shield and cotton. Positive damage only, and never a
    // share of a share. Nobody squadded, or no other wearer: the flower takes
    // it all, as it would without the relic.
    if (!execution && amount > 0.0 && !sharingRelicHit_ && squads != nullptr &&
        world.has<PlayerTag>(victim)) {
        const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(victim);
        const Transform* struckAt = world.tryGet<Transform>(victim);
        const std::vector<SquadBody>* squad = squads->membersOf(victim);
        if (modifiers != nullptr && modifiers->sharesDamage && struckAt != nullptr &&
            squad != nullptr) {
            const Realm realm = struckAt->realm;
            relicScratch_.clear();
            for (const SquadBody& member : *squad) {
                const Entity body = member.body;
                if (body == victim || !world.isAlive(body) || world.has<Dead>(body)) continue;
                if (!world.has<PlayerTag>(body)) continue;
                const PlayerModifiers* theirs = world.tryGet<PlayerModifiers>(body);
                const Transform* at = world.tryGet<Transform>(body);
                if (theirs == nullptr || !theirs->sharesDamage || at == nullptr || at->realm != realm) {
                    continue;
                }
                if (canHit(world, body, source, nowMillis)) relicScratch_.push_back(body);
            }
            if (!relicScratch_.empty()) {
                return shareHit(world, relicScratch_, victim, source, amount, nowMillis, kind,
                                sharingRelicHit_, elemental);
            }
        }
    }

    // TypeScript's mob health writer is `max(0, health - amount)`.  Glitch is
    // authored with negative damage, so its contact deliberately heals mobs;
    // PVP's separate player damage path rejects non-positive values.  Preserve
    // that asymmetry instead of sanitising the content into another petal.
    if (amount < 0.0) {
        if (!world.has<MobTag>(victim)) {
            result.refused = true;
            return result;
        }
        // Negative damage is a HEAL, and a dandelion's lockout refuses it like
        // any other. This is the one heal that arrives down the damage path,
        // which is why the lockout has to be asked here as well as in the
        // petal system -- a lockout that covered every route but this one
        // would be a glitch petal quietly topping up the mob a dandelion is
        // holding down.
        //
        // Only the health WRITE is skipped. The contact still happened, so the
        // swing is not refused: the petal that delivered it flashes the mob
        // and pays for the swing out of its own health exactly as it does when
        // nothing is locked, which is the rule resolveMelee states as "a swing
        // of nothing is still a swing".
        const bool blocked = healingBlocked(world, victim, nowMillis);
        Health& health = world.get<Health>(victim);
        if (!blocked) {
            const PetalInstance* petal = world.tryGet<PetalInstance>(source);
            if (petal != nullptr && petal->rarity == Rarity::Admin) {
                // Admin Glitch tops up the touched mob instead of healing a
                // fixed negative-damage amount. It still obeys heal lockouts.
                amount = -std::max(0.0, health.max - health.current);
            }
            health.current -= amount;
        }
        if (isDirectHit(kind)) {
            health.flashUntilMillis = std::max(health.flashUntilMillis, nowMillis + kHurtFlashMillis);
        }
        result.applied = blocked ? 0.0 : amount;
        if (!blocked) creditSwing(world, victim, source, amount);
        mirrorSharedChain(world, victim, false, NULL_ENTITY);
        return result;
    }

    // Dodge before resolving elements or spending any defences. A colony
    // already rolled once on the struck member before splitting the hit.
    if (!execution && !sharingColonyHit_ && rollDodge(world, victim, nowMillis, kind)) {
        result.dodged = true;
        return result;
    }
    resolveElement();

    // A hit that was not dodged ends a disguise for good (DisguiseSpec),
    // whatever the armour below leaves of it and whoever landed it.
    if (amount > 0.0) {
        if (MobAi* ai = world.tryGet<MobAi>(victim); ai != nullptr && ai->disguised) {
            ai->disguised = false;
        }
    }

    // Armour: the victim's flat reduction on every DIRECT hit, less whatever a
    // bur has stripped. Mobs carry one, and so does a bone petal -- whose
    // armour also comes off the Recoil it pays for its own hits, which is the
    // one blow a petal on the ring routinely takes.
    //
    // DIRECT ONLY: poison and a sponge repayment arrive as a per-tick drip --
    // thirty slivers a second -- and a flat subtraction from each of them is not a tax, it is immunity.
    // Armour answers hits; poison is what gets through it.
    //
    // Below zero the subtraction ADDS, which is what a stripped mob is for.
    // A colony's share was blunted whole, before it was split (above).
    if (!execution && armorBlunts(kind) && !sharingColonyHit_ && !bypassArmor) {
        const double armor = effectiveArmor(world, victim, nowMillis);
        if (armor != 0.0) amount = std::max(0.0, amount - armor);
    }

    const bool directPlayerHit = isDirectHit(kind) && world.has<PlayerTag>(victim);

    // Root's armour, which is the flower's answer to the Armor a mob carries
    // above -- and the opposite kind of thing. A mob's is a standing property
    // of the mob; a flower's is AMMUNITION the petal system banked, and one
    // stack is spent here to blunt this hit by what the stack is worth.
    //
    // Spent even when it absorbs the blow whole. A stack that survived the
    // hits it stopped would make ten of them a permanent reduction rather
    // than a bank, and the post-hit window below is what keeps a single mob
    // from draining the bank in one tick's worth of contact.
    //
    // Direct only, for the reason the mob's armour is: a flat subtraction
    // from each sliver of a poison drip is immunity, not a tax.
    if (!execution && directPlayerHit && !bypassArmor) {
        if (ArmorStackState* armor = world.tryGet<ArmorStackState>(victim)) {
            if (armor->stacks > 0 && armor->perStack > 0.0) {
                --armor->stacks;
                amount = std::max(0.0, amount - armor->perStack);
            }
        }
    }

    // A nazar, after everything that can take a hit down to nothing, so it
    // never pays a charge for a blow that was never going to land. Before the
    // shield, so what it spares is spared from every pool behind it.
    //
    // Direct only, for the reason armour is: three charges would be gone in a
    // tenth of a second to a sliver of poison drip.
    if (!execution && directPlayerHit && amount > 0.0) amount *= spendWardCharge(world, victim);

    // A shield is extra HP laid over the flower's own: it takes the damage
    // first and runs down as it does, and only what it could not hold reaches
    // the bar. EVERY kind drains it, drips included -- a flat per-hit
    // subtraction had to spare poison because it never ran out, but a pool
    // that empties is a tax on a drip, not immunity to it. After the root
    // stack, so a stack's blunting is never paid for out of the shield.
    if (!execution && world.has<PlayerTag>(victim)) {
        if (ShieldState* shield = world.tryGet<ShieldState>(victim)) {
            const double absorbed = std::clamp(shield->amount, 0.0, amount);
            shield->amount -= absorbed;
            amount -= absorbed;
        }
    }
    if (amount <= 0.0) {
        // The flower still gets the brief post-hit protection after a shield
        // absorbs the full number; this was a legitimate hit, not a rejected
        // target. Callers therefore still arm their attacker cooldown.
        //
        // The FLOWER only. A mob's invulnerability window is shared by
        // everything attacking it, so granting one here would let the weakest
        // petal in a ring -- the one armour happens to absorb whole -- lock the
        // mob for 50 ms against every other petal and every other player.
        // Nothing but armour can zero a mob's hit, so this is where that would
        // have started.
        if (directPlayerHit) {
            Health& health = world.get<Health>(victim);
            health.hitCooldownUntilMillis =
                std::max(health.hitCooldownUntilMillis, nowMillis + kPostHitInvulnerabilityMillis);
        }
        return result;
    }

    if (!execution && directPlayerHit) {
        const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(victim);
        const double durationMillis = modifiers ? modifiers->spongeDamageDurationMillis : 0.0;
        if (durationMillis > 0.0) {
            SpongeDamageEffect effect;
            effect.remainingDamage = amount;
            effect.damagePerSecond = amount / (durationMillis / 1000.0);
            effect.source = source;
            world.ensure<SpongeDamageState>(victim).effects.push_back(effect);
            Health& health = world.get<Health>(victim);
            health.hitCooldownUntilMillis =
                std::max(health.hitCooldownUntilMillis, nowMillis + kPostHitInvulnerabilityMillis);
            return result;
        }
    }

    // Cotton is the LAST thing between the damage and the bar: it takes what
    // is left in the flower's place, up to what it has left, and only the
    // overflow lands. Every kind, drips included, so poison and a sponge's
    // repayment wear it down as well. Behind the sponge on purpose -- a hit the
    // sponge defers is caught here a tick's worth at a time as it is repaid,
    // not up front.
    if (!execution && world.has<PlayerTag>(victim)) {
        amount = soakIntoCotton(world, victim, source, amount, nowMillis, kind);
        if (amount <= 0.0) {
            // Caught whole. A landed hit still earns the flower the post-hit
            // window, or mob contact -- paced by that window and nothing else
            // -- would strip the cotton on the very next tick. Re-fetched: a
            // cotton breaking relocates rows.
            if (directPlayerHit) {
                Health& health = world.get<Health>(victim);
                health.hitCooldownUntilMillis =
                    std::max(health.hitCooldownUntilMillis, nowMillis + kPostHitInvulnerabilityMillis);
            }
            return result;
        }
    }

    Health& health = world.get<Health>(victim);
    if (execution) amount = health.current;
    // Icosahedron gets one protected trip to a confirmed second enemy, even
    // against a mob whose contact damage exceeds its whole health pool.
    // Once the second hit lands, normal lethal recoil resumes immediately.
    if (const auto* petal = world.tryGet<PetalInstance>(victim); petal && !execution) {
        const auto& flight = petal->ricochet;
        if (flight.enabled && flight.active && !flight.returning && flight.protectSecondHit &&
            flight.hits == 1 && nowMillis < flight.deadlineMillis) {
            amount = std::min(amount, std::max(0.0, health.current - 1.0));
        }
    }
    // What the health bar actually lost, which is what the caller is told and
    // what the floating number reads. The LEDGER is credited the full swing
    // instead -- see creditSwing().
    const double applied = std::min(amount, health.current);
    // Ordinary monsters retaliate when a hostile mob's petal strikes them;
    // this does not grant player loot credit to either monster.
    const Entity instigator = combatOwner(world, source);
    if (applied > 0 && instigator != NULL_ENTITY && world.has<MobTag>(instigator)) {
        if (MobAi* ai = world.tryGet<MobAi>(victim); ai && ai->target == NULL_ENTITY)
            ai->target = instigator;
    }
    // The same loss against the whole bar, for the client's hit flash. Taken
    // now: `health` dangles past trySecondChance below.
    const double share = health.max > 0.0 ? applied / health.max : 0.0;
    // An NPC's bar never moves. The hit LANDS -- armour took its share above,
    // it flashes, it is numbered and a target dummy counts it -- and nothing
    // comes off, so nothing an NPC is hit by can kill it.
    const bool invulnerable = world.has<NpcTag>(victim);
    if (!invulnerable) {
        health.current -= applied;
        if (health.current < 0.0) health.current = 0.0;
    }
    bool fatal = !invulnerable && health.current <= 0.0;
    // A salt's repayment flashes the attacker as gardn's does, though it is
    // no hit of its own anywhere else in this function.
    if (isDirectHit(kind) || kind == DamageKind::Reflect) {
        health.flashUntilMillis = std::max(health.flashUntilMillis, nowMillis + kHurtFlashMillis);
    }
    result.applied = applied;
    if (directPlayerHit) {
        health.hitCooldownUntilMillis =
            std::max(health.hitCooldownUntilMillis, nowMillis + kPostHitInvulnerabilityMillis);
    }

    // Second Chance turns a killing blow on a flower into 1 HP. It is asked
    // here rather than at the call sites because every lethal path in the game
    // funnels through this function, where the reference has to remember to
    // ask on five of them -- one of which is a poison tick.
    //
    // `health` dangles from this call on: the lockout is a component, and
    // adding one relocates the victim's row.
    if (fatal && encounter.root != NULL_ENTITY) {
        fatal = !tryUniversalDefense(world, victim, encounter.root, nowMillis);
    } else if (fatal && trySecondChance(world, victim, nowMillis)) {
        fatal = false;
    }
    // A worn bandage turns what is left of a killing blow into Undead: the
    // flower stands at 1 HP until the bandage's time is up, and dies then.
    // After Second Chance, which spares the flower outright.
    if (fatal && tryUndead(world, victim, source, nowMillis)) fatal = false;

    creditSwing(world, victim, source, amount);

    // All health references above have finished being used: the callback can
    // add the event ledger and relocate this entity's component storage.
    if (applied > 0.0 && onPlayerDamage && world.has<MobTag>(victim)) {
        forDamageCredits(world, source, applied, [&](Entity player, double share) {
            onPlayerDamage(victim, player, share);
        });
    }
    if (applied > 0.0 && onUniversalDamage) {
        const UniversalEvent* event = world.tryGet<UniversalEvent>(victim);
        if (event != nullptr && event->root == victim) {
            forDamageCredits(world, source, applied, [&](Entity player, double share) {
                onUniversalDamage(victim, player, share);
            });
        }
    }

    // Every kind narrates itself. A poison tick and a sponge repayment reach
    // the reference's client as ordinary damage on the same two channels a
    // petal hit does -- markPoisonDamaged() and emitPlayerDamaged() -- and the
    // client already colours and offsets a poison number away from the petal
    // hit that landed in the same tick, so nothing is buried by reporting one.
    //
    // Those two channels are the whole of what is NUMBERED: `enemiesDamaged`
    // carries mobs and `playerDamaged` carries flowers. An NPC is numbered
    // like the mob it is built from: a target dummy that showed no numbers
    // would have nothing to count. Everything else that holds a pool -- a
    // petal paying for its swing, a seed on a mob's ring, a shot -- is
    // reported for the flash alone (flashStruck).
    const bool numbered =
        world.has<MobTag>(victim) || world.has<PlayerTag>(victim) || world.has<NpcTag>(victim);
    if (!numbered) flashStruck(world, victim, applied, share, fatal);
    if (events_ != nullptr && numbered) {
        // Reported against the body that was HIT. For everything but a leech
        // that is the victim itself; for a leech it is the segment the petal
        // touched, so the number rises off the bead the player is looking at
        // while the pool it came out of lives up at the head.
        const Entity shown = world.isAlive(struck) ? struck : victim;
        const MobType* mob = world.tryGet<MobType>(shown);
        // The target may already be gone when the client handles a lethal hit.
        // Suppress the number here while we still know it was invisible.
        if (const NetId* id = world.tryGet<NetId>(shown);
            id != nullptr && !(mob != nullptr && mob->spawnOptions.invisible)) {
            const Transform* transform = world.tryGet<Transform>(shown);
            std::uint8_t flags{0};
            if (kind == DamageKind::Poison) flags |= net::DamagePoison;
            // Every strike in the game reaches here as DamageKind::Lightning --
            // the petal cutter's burst, a jellyfish's reach and a firefly's
            // touch alike -- so the cyan is decided once, where the number is
            // reported, rather than at each of the three triggers.
            if (kind == DamageKind::Lightning) flags |= net::DamageLightning;
            if (kind == DamageKind::Glitch || kind == DamageKind::GlitchDrip) {
                flags |= net::DamageGlitch;
            }
            // Whose hit it was, for the one viewer it belongs to (see
            // net::DamageByViewer). Resolved now, while the source still
            // exists: a petal that breaks on this very swing is gone by the
            // time the snapshot is written.
            const Entity dealer = creditedPlayer(world, source);
            const PlayerAccount* account =
                dealer != NULL_ENTITY ? world.tryGet<PlayerAccount>(dealer) : nullptr;
            auto& event = events_->damage(id->value, applied, transform ? transform->position : Vec2{},
                                          transform ? transform->realm : Realm::Overworld, flags,
                                          dealer, account ? account->connection : 0, share, shown);
            event.otherNetId = static_cast<std::uint8_t>(element);
        }
    }

    // Salt: a share of what this hit took off the flower goes back to whoever
    // is behind it, as gardn's `damage_reflection` does. The health bar's
    // loss, not the swing, so armour, a shell, a cotton and overkill shrink the
    // repayment exactly as they shrank the hit -- and a killing blow still
    // took something, so it is still repaid.
    //
    // The share is the salt's against its own tier and climbs the tier ladder
    // from there: three times it for every tier the thing that landed the hit
    // is below the salt, a third for every tier above.
    //
    // Direct hits only, like everything else a flower wears against hits.
    // gardn reflects poison as well, but here a drip is thirty slivers a
    // second and each would be its own number over the mob. A sponge's
    // deferred repayment is a drip too, so what a sponge holds back is never
    // reflected.
    //
    // Nested, as cotton's soak is. The attacker's row may move under this
    // call, which every caller already allows for: none of them carries a
    // pointer into the world across an applyDamage().
    if (!execution && directPlayerHit && applied > 0.0) {
        const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(victim);
        if (modifiers != nullptr && modifiers->damageReflection > 0.0) {
            const double share =
                modifiers->damageReflection *
                reflectionScale(modifiers->damageReflectionRarity, hitRarity(world, source));
            const Entity target = reflectionTarget(world, source);
            if (target != NULL_ENTITY) {
                applyDamage(world, target, victim, applied * share, nowMillis, DamageKind::Reflect);
            }
        }
    }

    // A dandelion sheds a seed when it is hit. Booked here rather than fired
    // here: letting one go retires an entity and creates another, and the
    // damage path is walked by every system that deals any. The mob AI pass
    // pays it off (see MobAiSystem::tickPetalRings).
    //
    // DIRECT hits only, so the poison already on a dandelion does not empty it
    // thirty times a second, and never a fatal one -- a corpse fires nothing.
    // Capped at the seats it HAS rather than the seats still filled: counting
    // the live ones means walking the ring on every hit, and the pass that
    // spends the debt drops whatever it cannot fill anyway.
    if (isDirectHit(kind) && !fatal) {
        if (MobPetalRing* ring = world.tryGet<MobPetalRing>(victim)) {
            if (!ring->orbiting && ring->pending < static_cast<int>(ring->seats.size()))
                ++ring->pending;
        }
    }

    if (fatal) {
        // Marked, never destroyed here. Loot, the death notice and replication
        // all still have to read this entity later in the same tick; the
        // reaper is the only thing that removes it.
        //
        // `health` dangles from this line on: adding a component relocates the
        // entity to another archetype.
        const Entity killer = attributedSource(world, source);
        world.add<Dead>(victim, Dead{killer});
        result.killed = true;
        deaths_.push_back({victim, killer, world.has<PlayerTag>(victim), true});
        // A player drops nothing: the account keeps the inventory, and the
        // Died message the server sends is the whole of the consequence.
        if (!world.has<PlayerTag>(victim)) awardBounty(world, victim);
        mirrorSharedChain(world, victim, true, killer);
        collapseClearedNest(world, victim, killer);
        return result;
    }
    mirrorSharedChain(world, victim, false, NULL_ENTITY);
    return result;
}

// Get the share hit.
// Time O(entities + T), space O(S) (including applyDamage()).
DamageResult CombatSystem::shareHit(World& world, std::vector<Entity> group, Entity victim,
                                    Entity source, double amount, double nowMillis, DamageKind kind,
                                    bool& guard, ElementalHit elemental) {
    // `group` arrives as a copy: the shares re-enter applyDamage, which
    // reuses the scratch list it was gathered into.
    group.push_back(victim);
    const double share = amount / static_cast<double>(group.size());
    guard = true;
    DamageResult total;
    total.refused = true;
    for (const Entity member : group) {
        const DamageResult part = applyDamage(world, member, source, share, nowMillis, kind, elemental);
        total.applied += part.applied;
        if (!part.refused) total.refused = false;
        if (member == victim) {
            total.killed = part.killed;
            total.dodged = part.dodged;
        }
    }
    guard = false;
    return total;
}

// Flash the struck.
// Time O(1), space O(1).
void CombatSystem::flashStruck(World& world, Entity body, double amount, double share, bool fatal) {
    if (events_ == nullptr) return;
    // A petal in one of its flower's loadout slots has a tile on that
    // flower's bar, which flashes with it. Not a lent Basic: its slot is
    // kLentPetalSlot, and the borrower's bar has no tile for it.
    Entity wearer = NULL_ENTITY;
    std::uint8_t slot = 0;
    if (const PetalInstance* petal = world.tryGet<PetalInstance>(body)) {
        if (petal->slot < kLoadoutActiveSlots) {
            wearer = petal->owner;
            slot = petal->slot;
        }
    }
    if (fatal && wearer == NULL_ENTITY) return;
    const NetId* id = world.tryGet<NetId>(body);
    const Transform* transform = world.tryGet<Transform>(body);
    if (id == nullptr || transform == nullptr) return;
    WireEvent& event = events_->damage(id->value, amount, transform->position, transform->realm,
                                       net::DamageFlashOnly, NULL_ENTITY, 0, share, body);
    event.wornBy = wearer;
    event.wornSlot = slot;
    event.wearerOnly = fatal;
}

// ---------------------------------------------------------------------------
// Shared segment health
// ---------------------------------------------------------------------------

// Mirror the shared chain.
// Time O(entities), space O(1) (amortized).
void CombatSystem::mirrorSharedChain(World& world, Entity owner, bool fatal, Entity killer) {
    const BodySegment* head = world.tryGet<BodySegment>(owner);
    if (head == nullptr || !head->sharedHealth) return;
    const Health* pool = world.tryGet<Health>(owner);
    if (pool == nullptr) return;

    // Read the pool out before anything structural happens below, and walk the
    // chain into a list for the same reason: adding Dead to a segment moves it
    // to another archetype and invalidates every column pointer this walk
    // would otherwise still be holding.
    const double fraction = pool->fraction();
    const double flashUntil = pool->flashUntilMillis;

    chainScratch_.clear();
    Entity at = head->behind;
    for (int hop = 0; hop < kCentipedeSegmentCount && at != NULL_ENTITY; ++hop) {
        if (!world.isAlive(at)) break;
        const BodySegment* link = world.tryGet<BodySegment>(at);
        if (link == nullptr || !link->sharedHealth) break;
        chainScratch_.push_back(at);
        at = link->behind;
    }

    for (const Entity segment : chainScratch_) {
        if (Health* health = world.tryGet<Health>(segment)) {
            // By FRACTION, not by the number: the pool is the owner's bar, and
            // a segment authored with a different max would otherwise show a
            // bar that disagrees with the animal it belongs to. What the client
            // is sent is the fraction anyway.
            health->current = health->max * fraction;
            health->flashUntilMillis = std::max(health->flashUntilMillis, flashUntil);
        }
        if (!fatal || world.has<Dead>(segment)) continue;
        // One animal, one death. The segments carry no contributor ledger --
        // every swing was credited to the pool's owner -- so they pay no XP,
        // reserve no loot slot and enter nobody's kill gallery. They are the
        // body of a mob that has already paid out, and this is what takes them
        // off the map with it.
        world.add<Dead>(segment, Dead{killer});
        deaths_.push_back({segment, killer, false});
    }
}

// Build the fell.
// Time O(T), space O(S) (including awardBounty()).
void CombatSystem::fell(World& world, Entity victim, Entity killer, bool struck) {
    if (!world.isAlive(victim) || world.has<Dead>(victim)) return;
    if (Health* health = world.tryGet<Health>(victim)) health->current = 0.0;
    world.add<Dead>(victim, Dead{killer});
    deaths_.push_back({victim, killer, world.has<PlayerTag>(victim), struck});
    if (!world.has<PlayerTag>(victim)) awardBounty(world, victim);
}

// Update the collapse cleared nest.
// Time O(entities + T), space O(S) (including awardBounty()).
void CombatSystem::collapseClearedNest(World& world, Entity fallen, Entity killer) {
    const HoleTether* tether = world.tryGet<HoleTether>(fallen);
    if (tether == nullptr) return;
    const Entity nest = tether->hole;
    if (!world.isAlive(nest) || world.has<Dead>(nest)) return;
    const AmbushNest* ambush = world.tryGet<AmbushNest>(nest);
    if (ambush == nullptr || !ambush->released) return;
    for (const Entity member : ambush->brood) {
        if (member != fallen && world.isAlive(member) && !world.has<Dead>(member)) return;
    }

    // The last of them, so the nest goes with it: the same death any kill is
    // -- marked, recorded and paid off its ledger -- with the one who finished
    // the brood as the one who finished the nest. Its ledger holds every swing
    // its brood took (creditSwing), which is what the drops and the XP rank.
    //
    // `ambush` dangles from here on: adding Dead relocates the nest's row.
    world.add<Dead>(nest, Dead{killer});
    deaths_.push_back({nest, killer, false});
    awardBounty(world, nest);
}

namespace {
// Calculate the knockback taken scale.
// Time O(1), space O(1).
double knockbackTakenScale(const World& world, Entity e);
} // namespace

// Update the pop bubbles.
// Time O(n^2 + T), space O(deaths + S) (including query()).
void CombatSystem::popBubbles(World& world, const SpatialGrid& grid, const ContentRegistry& content) {
    // Gathered first, pushed after: adding Knockback moves a body between
    // archetypes, and a bubble's own death record must not dangle meanwhile.
    struct Pop {
        Vec2 at;
        double radius;
        Realm realm;
        Entity bubble;
    };
    std::vector<Pop> pops;
    for (const DeathRecord& death : deaths_) {
        if (death.wasPlayer || !world.isAlive(death.entity)) continue;
        const MobType* type = world.tryGet<MobType>(death.entity);
        if (type == nullptr || content.mob(type->configIndex).id != "bubble") continue;
        const Transform* at = world.tryGet<Transform>(death.entity);
        if (at == nullptr) continue;
        const Body* body = world.tryGet<Body>(death.entity);
        pops.push_back({at->position, body != nullptr ? body->radius : 0.0, at->realm, death.entity});
    }

    // A blast from the bubble's skin, not a throw handed to its killer: every
    // flower and mob whose edge is within kBubblePopReach of the bubble's --
    // or, for a flower, whose petal ring reaches it -- is shoved straight away
    // from its centre, whoever popped it. The full kBubbleMobPopDistance
    // anywhere in reach, divided by the body's mass (a boss barely rocks) and
    // by worn rubbers, and delivered through Knockback like any
    // other shove -- momentum for a flower, a spent carry for a mob -- so
    // walls stop it as they stop everything else.
    // A shove of `reach` covers reach * (1 - decay) on its first tick and
    // less after, so this is the most one may owe and still not outrun the
    // substeps or the client's snap distance.
    const double tickDecay = std::pow(1.0 - kMoveFriction, net::kTickSeconds * kFrictionReferenceRate);
    const double ceiling = kMaxPopTickTravel / (1.0 - tickDecay);
    if (pops.empty()) return;
    // The farthest any flower's ring reaches past its edge, so the grid query
    // finds a flower whose petals are held out further than the blast alone.
    double farthest = kBubblePopReach;
    // Find the matching aura.
    // Callback time O(1), space O(1).
    queries_->auras.each([&](Entity e, PlayerTag&, Loadout&, Transform&) {
        const PetalRing* ring = world.tryGet<PetalRing>(e);
        const Body* body = world.tryGet<Body>(e);
        if (ring == nullptr) return;
        farthest = std::max(farthest, ring->radius - (body != nullptr ? body->radius : 0.0) +
                                          kBubblePopRingSlack);
    });
    for (const Pop& pop : pops) {
        candidates_.clear();
        grid.query(pop.realm, pop.at, pop.radius + farthest + kBroadphasePad, candidates_);
        for (const Entity e : candidates_) {
            if (e == pop.bubble || !world.isAlive(e) || world.has<Dead>(e)) continue;
            const bool flower = world.has<PlayerTag>(e);
            if (flower ? !isStanding(world, e) : !world.has<MobTag>(e)) continue;
            if (world.has<NpcTag>(e) || !world.has<Motion>(e)) continue;
            const Transform* transform = world.tryGet<Transform>(e);
            if (transform == nullptr || transform->realm != pop.realm) continue;
            const Body* body = world.tryGet<Body>(e);
            const Vec2 offset = transform->position - pop.at;
            const double distance = offset.length();
            if (distance < 1e-6) continue; // dead centre: no direction to push along
            const double gap =
                std::max(0.0, distance - pop.radius - (body != nullptr ? body->radius : 0.0));
            double reach = kBubblePopReach;
            if (flower) {
                // Wherever its petals swing: a ring that popped the bubble is
                // in the blast however far out it is held.
                if (const PetalRing* ring = world.tryGet<PetalRing>(e)) {
                    const double flowerRadius = body != nullptr ? body->radius : 0.0;
                    reach = std::max(reach, ring->radius - flowerRadius + kBubblePopRingSlack);
                }
            }
            if (gap > reach) continue;
            const double shove = kBubbleMobPopDistance * knockbackTakenScale(world, e) / bodyMass(body);
            if (!(shove > 0.0)) continue;
            Knockback& kb = world.ensure<Knockback>(e);
            // Stacked from a cluster popped at once, under the ceiling that
            // keeps the shove's first and fastest tick within kMaxPopTickTravel.
            kb.impulse = (kb.impulse + offset * (shove / distance)).clampedLength(ceiling);
        }
    }
}

// Award the bounty.
// Time O(recipients + T), space O(S).
void CombatSystem::awardBounty(World& world, Entity victim) {
    if (inTrialGrounds(world, victim)) return;
    // The event has its own reward rule, including all of its helpers. It
    // cannot fall through to ordinary Apex XP or squad eligibility.
    if (world.has<UniversalEvent>(victim)) return;
    const Bounty* bounty = world.tryGet<Bounty>(victim);
    if (bounty == nullptr || bounty->xp <= 0.0) return;

    std::vector<Bounty::Share> shares;
    rankContributors(world, bounty, Credit::ActivePlayers, shares);
    Rarity rarity = Rarity::Common;
    if (const MobType* type = world.tryGet<MobType>(victim)) rarity = type->rarity;
    std::vector<Entity> recipients;
    selectMobRewardRecipients(world, victim, rarity, shares, squads, recipients);

    // Every recipient is paid the mob's full XP -- the corpse is not split
    // between them, and no account earns at a different rate than another.
    const double xp = std::round(bounty->xp);
    for (const Entity recipient : recipients) {
        if (!grantXp(world, recipient, xp)) continue;
        // The arena leaderboard counts the XP earned inside the ring
        // (src/server/playerManager.ts:929); a flower outside it has no score.
        if (ArenaScore* arena = world.tryGet<ArenaScore>(recipient)) arena->score += xp;
    }
}

// Grant the XP.
// Time O(items), space O(1).
bool CombatSystem::grantXp(World& world, Entity player, double xp) {
    PlayerProgress* progress = world.tryGet<PlayerProgress>(player);
    if (progress == nullptr) return false;
    progress->totalXp += xp;
    const int level = levelFromTotalXp(progress->totalXp).level;
    if (level == progress->level) return true;
    progress->level = level;

    // Level-up stat recalculation and full heal happen immediately in
    // addXPToPlayer(), before the death broadcast. Waiting for next tick's
    // petal pass leaves one snapshot with the new level and old health/damage.
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(player);
    const double healthScale = modifiers ? modifiers->maxHealthScale : 1.0;
    const Transform* at = world.tryGet<Transform>(player);
    const bool arena = at != nullptr && at->realm == Realm::Arena;
    // Where levels do not count (the Custom mode) a level-up changes no stat,
    // and heals as anywhere else.
    const int stat = at != nullptr ? statLevel(at->realm, level) : level;
    if (Health* health = world.tryGet<Health>(player)) {
        // The ring's pool is flat (PVP_MAX_HEALTH); a level gained in it
        // still heals, as the reference's level-up does.
        health->max = arena ? kArenaMaxHealth : std::round(maxHealthForLevel(stat) * healthScale);
        // Not an Undead flower, which nothing heals: it keeps its 1 HP.
        if (!world.has<Undead>(player)) health->current = health->max;
    }
    if (ContactDamage* contact = world.tryGet<ContactDamage>(player)) {
        // The worn cutter's bonus rides along, or the level-up would strip it
        // until the next petal pass folded it back on.
        contact->amount = bodyDamageForLevel(stat) + (modifiers ? modifiers->bodyDamageBonus : 0.0);
    }
    return true;
}

// Try to trigger a second chance.
// Time O(1), space O(1).
bool CombatSystem::trySecondChance(World& world, Entity victim, double nowMillis) {
    if (!world.has<PlayerTag>(victim)) return false;
    // Skills are disabled inside the PvP arena, and friendly fire is the only
    // thing that marks a flower as being in one.
    if (const Faction* faction = world.tryGet<Faction>(victim)) {
        if (faction->friendlyFireEnabled) return false;
    }
    const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(victim);
    if (tree == nullptr) return false;
    // {window, lockout}, and {0, 0} for a tier the talent does not define --
    // the reference's `if (!duration) return false` makes those a no-op rather
    // than an extrapolation, so a corrupt record cannot buy immortality.
    const std::array<double, 2> effect = secondChanceEffect(tree->skills.level(SkillId::SecondChance));
    if (effect[0] <= 0.0) return false;

    // ensure(), not tryGet(): a flower that has never been saved carries no
    // lockout, and the first save is exactly where one starts.
    SecondChance& lockout = world.ensure<SecondChance>(victim);
    if (nowMillis < lockout.readyAtMillis) return false;
    lockout.readyAtMillis = nowMillis + effect[1];

    Health& health = world.get<Health>(victim);
    health.current = 1.0;
    // The talent's window is real invulnerability -- the bar shows it -- and
    // runs alongside the short post-hit one (hitCooldownUntilMillis) rather
    // than adding to it; every tier is longer, so the talent's is what holds.
    health.invulnerableUntilMillis = std::max(health.invulnerableUntilMillis, nowMillis + effect[0]);
    return true;
}

// Try to trigger the undead effect.
// Time O(1), space O(1).
bool CombatSystem::tryUndead(World& world, Entity victim, Entity source, double nowMillis) {
    // Already Undead: death is put off until the bandage's time runs out, and
    // no blow brings it nearer. The clock is the first blow's.
    if (world.has<Undead>(victim)) {
        world.get<Health>(victim).current = 1.0;
        return true;
    }
    // A mob of an undead kind (the mummy beetle) stands up out of the blow
    // that empties it, for its tier's time, and goes on fighting.
    if (const RisesUndead* rises = world.tryGet<RisesUndead>(victim)) {
        const Undead undead{nowMillis + rises->millis, attributedSource(world, source), 0.0, 1.0};
        // `rises` dangles from here: adding the component relocates the row.
        world.add<Undead>(victim, undead);
        world.get<Health>(victim).current = 1.0;
        return true;
    }
    if (!world.has<PlayerTag>(victim)) return false;
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(victim);
    if (modifiers == nullptr || !(modifiers->undeadMillis > 0.0)) return false;
    const Undead undead{nowMillis + modifiers->undeadMillis, attributedSource(world, source),
                        modifiers->unrevivableMillis, modifiers->undeadBodyDamageScale};
    // `modifiers` dangles from here: adding the component relocates the row.
    world.add<Undead>(victim, undead);
    world.get<Health>(victim).current = 1.0;
    return true;
}

// Try to activate the Universal defense.
// Time O(T), space O(1) (including universalDefenses() and storeUniversalDefenses()).
bool CombatSystem::tryUniversalDefense(World& world, Entity victim, Entity root, double nowMillis) {
    if (!world.has<PlayerTag>(victim)) return false;
    UniversalDefenseCharges saved = universalDefenses(world, victim, root);
    bool survived = false;
    // The existing talent still has to be ready. Once this encounter spends
    // it, neither its cooldown nor another split body can buy a second save.
    if (!saved.secondChanceSpent && trySecondChance(world, victim, nowMillis)) {
        saved.secondChanceSpent = true;
        survived = true;
    }
    if (survived) saved.graceUntilMillis = nowMillis + kUniversalSaveGraceMillis;
    storeUniversalDefenses(world, victim, saved);
    return survived;
}

// Update the undead.
// Time O(entities + T), space O(S).
void CombatSystem::tickUndead(World& world, double nowMillis) {
    Query<Undead> walking{world};
    walking.without<Dead>();
    std::vector<Entity> expired;
    // Collect matching walking.
    // Callback time O(1), space O(1) (amortized).
    walking.each([&](Entity e, Undead& undead) {
        if (nowMillis >= undead.untilMillis) expired.push_back(e);
    });
    for (const Entity e : expired) {
        const Undead undead = world.get<Undead>(e);
        world.remove<Undead>(e);
        // The death that was put off, to the one who dealt it -- or to
        // nobody, when they have been reaped since.
        const Entity killer = world.isAlive(undead.killer) ? undead.killer : NULL_ENTITY;
        fell(world, e, killer, true);
        if (world.has<PlayerTag>(e)) {
            world.ensure<Unrevivable>(e).untilMillis = nowMillis + undead.unrevivableMillis;
        } else {
            // Everything else a mob's killing blow does (applyDamage).
            mirrorSharedChain(world, e, true, killer);
            collapseClearedNest(world, e, killer);
        }
    }
}

// ---------------------------------------------------------------------------
// Riders: knockback, poison, slow
// ---------------------------------------------------------------------------

namespace {

/// What the knockback a body takes is multiplied by: a flower's worn rubbers,
/// 1 for everything else.
/// Calculate the knockback taken scale.
/// Time O(1), space O(1).
double knockbackTakenScale(const World& world, Entity e) {
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(e);
    return modifiers != nullptr && modifiers->knockbackTakenScale > 0.0 ? modifiers->knockbackTakenScale
                                                                        : 1.0;
}

/// What a body collision costs a body, as a multiple of the hit: a flower's
/// worn discs, 1 for everything else.
/// Calculate the collision damage taken scale.
/// Time O(1), space O(1).
double collisionDamageTakenScale(const World& world, Entity e) {
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(e);
    return modifiers != nullptr && modifiers->collisionDamageTakenScale >= 0.0
               ? modifiers->collisionDamageTakenScale
               : 1.0;
}

} // namespace

// Get the bounce off body.
// Time O(1), space O(1).
Vec2 bounceOffBody(Vec2 velocity, Vec2 toBody) {
    // The surface normal points from the body back toward the shot.
    const Vec2 normal = (toBody * -1.0).normalized();
    if (normal.lengthSq() < 1e-12) return velocity * -1.0; // dead centre: straight back
    const double into = velocity.x * normal.x + velocity.y * normal.y;
    if (into >= 0.0) return velocity; // already leaving it
    return velocity - normal * (2.0 * into);
}

// Apply the knockback.
// Time O(1), space O(1).
void CombatSystem::applyKnockback(World& world, Entity victim, Vec2 offset, double strength) {
    if (!std::isfinite(strength) || strength <= 0.0) return;
    if (!world.isAlive(victim)) return;
    // Only things that move can be pushed. Testing for Motion rather than
    // adding Knockback to everything keeps a nest or a drop out of the
    // archetype churn for a push it would ignore anyway.
    if (!world.has<Motion>(victim)) return;

    const double mass = bodyMass(world.tryGet<Body>(victim));
    Vec2 direction = offset.normalized();
    if (direction.lengthSq() < 1e-12) return; // exactly co-located: no direction to push along
    strength *= knockbackTakenScale(world, victim);

    // This mirrors playerState.ts: `effectiveKnockback` is the petal stat
    // divided by mob mass, and setMobKnockback() REPLACES the old vector.
    // Movement drains it next tick: a flower's becomes momentum its friction
    // spends (shoveSpeed), a mob's is spent over about a third of a second
    // (kKnockbackSpendDecay). Worn rubbers scale it (knockbackTakenScale,
    // above), and no second mass division is involved.
    //
    // Replaced only by a STRONGER shove within the tick. Every petal carries
    // knockback 5 by default, and a lentil pulls a whole ring onto the same mob
    // at once: a plain replace let whichever petal landed last in the tick
    // overwrite a jelly's shove with its own nudge, so the jelly hit and the
    // mob did not move. Not summed either, or a ring of jellies would stack.
    Knockback& knockback = world.ensure<Knockback>(victim);
    const Vec2 impulse = direction * (strength / mass);
    if (impulse.lengthSq() >= knockback.impulse.lengthSq()) knockback.impulse = impulse;
}

namespace {

/// What a body weighs for a contact split: its Body's mass, or a flower's 1
/// for anything that has none.
/// Get the mass.
/// Time O(1), space O(1).
double massOf(World& world, Entity e) {
    return bodyMass(world.tryGet<Body>(e));
}

/// A flower bounces off a mob the way gardn's does (Collision.cc
/// _cancel_movement): the approach is cancelled and reversed -- twice the
/// closing speed, floored -- plus a constant kick, all added to the flower's
/// velocity so friction spends it over the next few ticks. On top, the
/// overlap itself is taken back in proportion to the mob's share of the
/// pair's mass, which is gardn's _deal_push.
///
/// It used to move the flower 25 units in one tick. The camera is pinned to
/// the flower, so that jump shook the whole screen on every touch, and it
/// shoved a flower brushing a mob exactly as hard as one running into it.
///
/// The flower's share is stepped THROUGH THE WALLS, containment guard
/// included, like any other flower move, and whatever of it a wall refuses
/// the mob takes back, if it walks at all. A mob meets walls as a point, so it
/// walks right up to a wall with the flower in between. Written straight into
/// the position, the share was a jump of a hundred units or more there --
/// through a sewers rail in one tick, or so deep into a dirt bank that the
/// push-out found no face in reach and the flower could not walk out -- and
/// once the mob's centre had passed the pinned flower, the same push threw it
/// out the far side of the mob. Now a flower with its back to a wall holds the
/// mob off at its skin. In the open nothing is refused and the mob is not
/// moved, exactly as before. No terrain (a focused simulation) means no walls,
/// and the share is a plain displacement.
///
/// `offset` runs from the mob to the flower. Lands before the
/// damage/invulnerability branch, so an invulnerable player still bounces. A
/// plain field write, safe inside the candidate loop.
/// Update the bounce off mob.
/// Time O(T), space O(S) (including stepCollide()).
void bounceOffMob(World& world, const Terrain* terrain, Entity player, Entity mob, bool mobGivesWay,
                  Vec2 offset, double overlap) {
    Transform* transform = world.tryGet<Transform>(player);
    if (transform == nullptr) return;
    const Vec2 direction = offset.normalized();
    if (direction.lengthSq() < 1e-12) return;

    const double mobMass = massOf(world, mob);
    const double flowerMass = massOf(world, player);
    const double mobShare = mobMass / (flowerMass + mobMass);
    if (overlap > 0.0) {
        const double share = overlap * mobShare;
        if (terrain == nullptr) {
            transform->position += direction * share;
        } else {
            const Vec2 before = transform->position;
            const Body* body = world.tryGet<Body>(player);
            const PlayerInput* input = world.tryGet<PlayerInput>(player);
            const bool collideTerrain = !(input && input->adminPhase);
            stepCollide(*terrain, transform->realm, transform->position, direction * share,
                        body != nullptr ? body->radius : kPlayerBaseRadius, 1.0, collideTerrain,
                        collideTerrain);
            const Vec2 moved = transform->position - before;
            const double refused = share - std::max(0.0, moved.x * direction.x + moved.y * direction.y);
            Transform* mobTransform = mobGivesWay ? world.tryGet<Transform>(mob) : nullptr;
            if (refused > 0.0 && mobTransform != nullptr) {
                stepCollide(*terrain, mobTransform->realm, mobTransform->position, direction * -refused,
                            kMobWallRadius, 1.0, true, true);
            }
        }
    }

    Motion* motion = world.tryGet<Motion>(player);
    if (motion == nullptr) return;
    const Motion* mobMotion = world.tryGet<Motion>(mob);
    const Vec2 mobVelocity = mobMotion != nullptr ? mobMotion->velocity : Vec2{0, 0};
    const Vec2 relative = mobVelocity - motion->velocity;
    const double closing = clamp(direction.x * relative.x + direction.y * relative.y,
                                 kGardnBounceMinClosing, kGardnBounceMaxClosing);
    motion->velocity +=
        direction * ((kGardnBounceKick + 2.0 * closing) * knockbackTakenScale(world, player));
}

/// A duellist's swing shoves the other flower kMobContactKnockback units,
/// delivered as momentum for the reason bounceOffMob is: the distance is the
/// same, it just arrives over a few ticks instead of in one.
/// Shove the flower.
/// Time O(1), space O(1).
void shoveFlower(World& world, Entity player, Vec2 offset) {
    const Vec2 direction = offset.normalized();
    if (direction.lengthSq() < 1e-12) return;
    const double speed = shoveSpeed(kMobContactKnockback, net::kTickSeconds, /*decaysFirst=*/true) *
                         knockbackTakenScale(world, player);
    if (Motion* motion = world.tryGet<Motion>(player); motion != nullptr && speed > 0.0) {
        motion->velocity += direction * speed;
    } else if (Transform* transform = world.tryGet<Transform>(player)) {
        transform->position += direction * kMobContactKnockback;
    }
}

/// The other half of that bump, for a `gardn_ai` mob: gardn knocks the mob
/// back off the flower too, which is what makes a pursuer bounce and re-close
/// instead of burrowing into the flower it caught. Added to the velocity the
/// mob carries (see gardnStep), so it decays out over the next few ticks. A
/// plain field write, safe inside the candidate loop. `offset` runs from the
/// mob to the flower, as it does for the flower's shove.
/// Update the recoil off flower.
/// Time O(1), space O(1).
void recoilOffFlower(World& world, Entity mob, Entity flower, Vec2 offset) {
    Motion* motion = world.tryGet<Motion>(mob);
    if (motion == nullptr) return;
    const Vec2 direction = offset.normalized();
    if (direction.lengthSq() < 1e-12) return;
    const double flowerMass = massOf(world, flower);
    const double flowerShare = flowerMass / (flowerMass + massOf(world, mob));
    motion->velocity -= direction * (kGardnContactRecoil * flowerShare);
}

/// The mob's half of gardn's _deal_push, for a bead of a gardn chain: the
/// flower's share of the pair's mass, times the overlap, moves the BEAD back
/// off the flower, so with the flower's own share (bounceOffMob) the two end
/// the tick just touching. Stepped through the walls as the point a mob meets
/// them as. The chain pass then pulls the bead back to its spacing from the
/// one ahead, which is what makes a flower leaning on a centipede swing its
/// body rather than stretch it. `offset` runs from the mob to the flower. A
/// plain field write, safe inside the candidate loop.
/// Yield to flower.
/// Time O(T), space O(S) (including stepCollide()).
void yieldToFlower(World& world, const Terrain* terrain, Entity mob, Entity flower, Vec2 offset,
                   double overlap) {
    if (!(overlap > 0.0)) return;
    Transform* transform = world.tryGet<Transform>(mob);
    if (transform == nullptr) return;
    const Vec2 direction = offset.normalized();
    if (direction.lengthSq() < 1e-12) return;
    const double flowerMass = massOf(world, flower);
    const double share = overlap * flowerMass / (flowerMass + massOf(world, mob));
    if (terrain == nullptr) {
        transform->position -= direction * share;
    } else {
        stepCollide(*terrain, transform->realm, transform->position, direction * -share, kMobWallRadius,
                    1.0, true, true);
    }
}

/// A glitch mob's touch -- body or shot -- leaves the flower glitched.
///
/// Infection is a property of TOUCH, not of damage: playerState.ts sets it
/// beside the contact bump and above the invulnerability branch, and
/// server.ts's projectile hook sets it before the damage it may then refuse.
/// So the callers place this outside the hit gates, and the mark lands on a
/// flower that is bouncing off the mob during respawn protection too. It is
/// never cleared here: the bit lives on PlayerVisuals until the body is
/// despawned, which is what keeps a corpse glitched, and a respawn is a fresh
/// entity. A plain field write, so it is safe inside a candidate loop that
/// must not relocate archetype rows.
/// Mark the glitched.
/// Time O(1), space O(1).
void markGlitched(World& world, Entity player) {
    if (PlayerVisuals* visuals = world.tryGet<PlayerVisuals>(player)) visuals->glitched = true;
}

} // namespace

// Apply the poison.
// Time O(items + stacks), space O(stacks) (amortized).
void CombatSystem::applyPoison(World& world, Entity victim, Entity source, double perSecond,
                               double durationMillis, double nowMillis, ElementalHit elemental) {
    if (!std::isfinite(perSecond) || perSecond <= 0.0) return;
    if (!std::isfinite(durationMillis) || durationMillis <= 0.0) return;
    // A status lands on the ANIMAL, and a shared chain is one animal: poison
    // dripped into the tail has to tick against the pool the tail draws on, or
    // it is a bite the leech never feels. See poolOwner().
    victim = poolOwner(world, victim);
    if (!world.isAlive(victim) || !world.has<Health>(victim)) return;

    // Credited to the PLAYER rather than to the petal that applied it: the
    // petal is often destroyed before the poison finishes ticking, and a kill
    // whose source has been reaped would award nobody anything.
    const Entity credited = creditedPlayer(world, source);
    const Entity attribution = credited != NULL_ENTITY ? credited : source;

    const ElementalHit periodic = elemental.forPoison();
    if (elemental.damage != Element::None && credited != NULL_ENTITY && !world.has<Dead>(victim) &&
        canDamage(world, source, victim)) {
        // Blue Iris and Iris can contribute on contact even with zero direct damage.
        double pulseBase = perSecond * periodic.scale * kReactionTickMillis / 1000.0;
        reactToHit(world, victim, credited, source, elemental.damage, true, nowMillis, pulseBase);
    }

    const double untilMillis = nowMillis + durationMillis;
    Afflictions& afflictions = world.ensure<Afflictions>(victim);

    // A flower carries exactly one bite, refreshed rather than accumulated:
    // playerState.ts overwrites poisonDamage and poisonUntil outright, so a
    // common mob's nip replaces a mythic's and may even shorten it.
    if (world.has<PlayerTag>(victim)) {
        afflictions.poisonPerSecond = perSecond;
        afflictions.poisonSource = attribution;
        afflictions.poisonUntilMillis = untilMillis;
        afflictions.poisonElement = periodic;
        return;
    }

    // Every bite is its own stack (Afflictions::poisonStacks): poison on a mob
    // adds up rather than refreshing. The cap is PER POISONER: one player's
    // bites never crowd out another's, which on a busy target dummy -- three
    // rings of irises on the one apex dummy everyone tests on -- used to evict
    // each player's stacks for the others' and read as poison doing less than
    // it does. Past a player's own cap the bite of theirs with the least
    // damage left in it -- the new one included -- is the one that goes; past
    // the whole list's bound, the weakest of anyone's.
    afflictions.pruneStacks(nowMillis);

    // Each biter holds one stack. A petal that never breaks -- a gas held
    // on a mob by a lentil -- bites on every contact, and laying a fresh
    // stack each time ran one eternal gas up to its player's 64-stack cap:
    // 30M a second from one petal, past a full row of C++ (user's report,
    // 2026-12-15). Its next bite refreshes its own stack instead, so a ring of
    // ten irises is still ten stacks and one gas is one.
    // A bite named only by its player (no petal, shot or pet behind it) has no
    // biter to key on, and stacks as every bite used to.
    const Entity biter = source != attribution ? source : NULL_ENTITY;
    if (biter != NULL_ENTITY) {
        for (PoisonStack& stack : afflictions.poisonStacks) {
            if (stack.biter != biter || stack.source != attribution ||
                stack.elemental.damage != periodic.damage) {
                continue;
            }
            stack.perSecond = std::max(stack.perSecond, perSecond);
            stack.untilMillis = std::max(stack.untilMillis, untilMillis);
            stack.elemental = periodic;
            summarisePoison(afflictions, nowMillis);
            return;
        }
    }
    const PoisonStack bite{attribution, perSecond, untilMillis, periodic, biter};
    const std::size_t mine = static_cast<std::size_t>(
        std::count_if(afflictions.poisonStacks.begin(), afflictions.poisonStacks.end(),
                      [&](const PoisonStack& stack) { return stack.source == attribution; }));
    if (mine < kMaxPoisonStacks && afflictions.poisonStacks.size() < kMaxPoisonStacksTotal) {
        afflictions.poisonStacks.push_back(bite);
    } else {
        const auto left = [nowMillis](const PoisonStack& stack) {
            return stack.perSecond * (stack.untilMillis - nowMillis);
        };
        const bool ownCap = mine >= kMaxPoisonStacks;
        auto weakest = afflictions.poisonStacks.end();
        for (auto it = afflictions.poisonStacks.begin(); it != afflictions.poisonStacks.end(); ++it) {
            if (ownCap && it->source != attribution) continue;
            if (weakest == afflictions.poisonStacks.end() || left(*it) < left(*weakest)) weakest = it;
        }
        if (weakest != afflictions.poisonStacks.end() && left(*weakest) < left(bite)) *weakest = bite;
    }
    summarisePoison(afflictions, nowMillis);
}

// Apply the extra poison.
// Time O(stacks + items + T), space O(stacks + S) (including applyDamage()).
void CombatSystem::applyExtraPoison(World& world, Entity victim, Entity source, double millis,
                                    double nowMillis) {
    if (!std::isfinite(millis) || millis <= 0.0) return;
    // On the pool owner, where applyPoison put the poison in the first place.
    victim = poolOwner(world, victim);
    if (!world.isAlive(victim) || !world.has<Health>(victim)) return;
    const Afflictions* afflictions = world.tryGet<Afflictions>(victim);
    if (afflictions == nullptr) return;

    // A privet's "Extra Poison: 0.2s" is DAMAGE, not time: the hit pays out
    // `millis` worth of the victim's live poison at once. Stretching the poison
    // instead did nothing for a petal that reloads faster than the poison ran
    // out, which is nearly every one: a petal's next bite refreshes its own
    // stack, so re-poisoning just restarted the clock. Every hit pays again,
    // so privets stack.
    //
    // Only the WEARER's own poison, found the way applyPoison filed it: by
    // the credited player's connection, else by the player. Paying every
    // stack let one flower's privets drip everybody else's poison, credited
    // to them -- so a target dummy read the privet's work as theirs.
    const Entity credited = creditedPlayer(world, source);
    const Entity attribution = credited != NULL_ENTITY ? credited : source;
    if (attribution == NULL_ENTITY) return;
    const PlayerAccount* account = world.tryGet<PlayerAccount>(attribution);
    const net::ConnectionId connection = account != nullptr ? account->connection : 0;
    const double seconds = millis / 1000.0;
    struct Payout {
        Entity source;
        double amount;
        ElementalHit elemental;
    };
    std::vector<Payout> payouts;
    if (world.has<PlayerTag>(victim)) {
        // A flower's one bite, while it is live, less its poison armour as a
        // tick of the same bite would be.
        if (!afflictions->poisoned(nowMillis)) return;
        const PlayerAccount* biter = world.tryGet<PlayerAccount>(afflictions->poisonSource);
        const bool mine = connection != 0 ? biter != nullptr && biter->connection == connection
                                          : afflictions->poisonSource == attribution;
        if (!mine) return;
        double dps = afflictions->poisonPerSecond;
        if (const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(victim)) {
            if (afflictions->poisonElement.damage == Element::None ||
                afflictions->poisonElement.damage == Element::Toxo) {
                dps = std::max(0.0, dps - modifiers->poisonArmor);
            }
        }
        if (dps > 0.0)
            payouts.push_back({afflictions->poisonSource, dps * seconds, afflictions->poisonElement});
    } else {
        // Every live stack the wearer has here, one per petal, shot or pet of
        // theirs (PoisonStack::biter), and nobody else's.
        for (const PoisonStack& stack : afflictions->poisonStacks) {
            if (stack.perSecond <= 0.0 || stack.untilMillis <= nowMillis) continue;
            bool mine = stack.source == attribution;
            if (!mine && connection != 0) {
                const PlayerAccount* layer = world.tryGet<PlayerAccount>(stack.source);
                mine = layer != nullptr && layer->connection == connection;
            }
            if (mine) payouts.push_back({stack.source, stack.perSecond * seconds, stack.elemental});
        }
    }
    const DamageKind kind = world.has<PlayerTag>(victim) ? DamageKind::Periodic : DamageKind::Poison;
    for (const Payout& payout : payouts) {
        if (!world.isAlive(victim) || world.has<Dead>(victim)) break;
        const Entity payer = world.isAlive(payout.source) ? payout.source : NULL_ENTITY;
        applyDamage(world, victim, payer, payout.amount, nowMillis, kind, payout.elemental);
    }
}

// Apply the slow.
// Time O(1), space O(1).
void CombatSystem::applySlow(World& world, Entity victim, double factor, double durationMillis,
                             Rarity sourceRarity, double nowMillis) {
    if (!std::isfinite(factor) || factor >= 1.0) return;
    if (!std::isfinite(durationMillis) || durationMillis <= 0.0) return;
    // The head is also the only body a slow could possibly mean: the segments
    // do not steer, they trace whatever is in front of them.
    victim = poolOwner(world, victim);
    if (!world.isAlive(victim) || !world.has<Health>(victim)) return;
    // A flower is never slowed by anything. applyMobSlow() is the reference's
    // one and only slow implementation -- both the petal bridge and the web
    // field resolve to it -- and it opens by refusing anything without
    // MobKind, so no web, honey petal or pincer has ever cost a player speed.
    //
    // The guard is not academic here: a thrown web outlives the flower that
    // threw it by up to ten seconds, and an orphaned one loses its side along
    // with its owner, which makes it a hazard that hurts everything. Without
    // this it would halve the speed of whoever walked through it.
    if (!world.has<MobTag>(victim)) return;

    // stallPower() is the rarity gate: out-tiering a mob buys reliability, not
    // a deeper slow, so it scales how much of the factor lands and nothing else.
    const double power = stallPower(sourceRarity, rarityOf(world, victim));
    const double landed = clamp(1.0 - (1.0 - factor) * power, 0.0, 1.0);
    if (landed >= 1.0) return;

    Afflictions& afflictions = world.ensure<Afflictions>(victim);
    if (!afflictions.slowed(nowMillis)) {
        afflictions.slowFactor = landed;
        afflictions.slowUntilMillis = nowMillis + durationMillis;
        return;
    }
    // Lower factor is a deeper slow, so min() keeps the stronger of the two.
    afflictions.slowFactor = std::min(afflictions.slowFactor, landed);
    afflictions.slowUntilMillis = std::max(afflictions.slowUntilMillis, nowMillis + durationMillis);
}

// Slow the flower.
// Time O(1), space O(1).
void CombatSystem::slowFlower(World& world, Entity victim, double factor, double durationMillis,
                              double nowMillis) {
    if (!std::isfinite(factor) || factor >= 1.0) return;
    if (!std::isfinite(durationMillis) || durationMillis <= 0.0) return;
    if (!world.isAlive(victim) || !world.has<PlayerTag>(victim)) return;
    // No rarity gate: a flower has no tier of its own and counts as common,
    // where stallPower() is 1 for every source.
    const double landed = clamp(factor, 0.0, 1.0);

    Afflictions& afflictions = world.ensure<Afflictions>(victim);
    if (!afflictions.webbed(nowMillis)) {
        afflictions.webbedFactor = landed;
        afflictions.webbedUntilMillis = nowMillis + durationMillis;
        return;
    }
    afflictions.webbedFactor = std::min(afflictions.webbedFactor, landed);
    afflictions.webbedUntilMillis = std::max(afflictions.webbedUntilMillis, nowMillis + durationMillis);
}

// Apply the armor shred.
// Time O(1), space O(1).
void CombatSystem::applyArmorShred(World& world, Entity victim, double amount, double nowMillis) {
    if (!std::isfinite(amount) || amount <= 0.0) return;
    // A status lands on the ANIMAL, and a shared chain is one animal: a bur
    // that stripped only the tail it touched would strip armour nothing reads,
    // because the damage path bills the pool's owner. See poolOwner().
    victim = poolOwner(world, victim);
    if (!world.isAlive(victim) || !world.has<Health>(victim)) return;
    // Armour is a mob stat, so a strip is a mob debuff. A petal landing on
    // another flower in the arena takes nothing off it, and an orphaned bur
    // cannot follow a slow's old bug into hurting whoever walks past. An NPC
    // wears its mob's armour, so it can be stripped of it: a dummy that a bur
    // could not touch would under-report every bur build.
    if (!world.has<MobTag>(victim) && !world.has<NpcTag>(victim)) return;

    // Deepest wins, expiry never comes closer -- applySlow's rule, for the
    // reason Afflictions::armorShred gives: a strip that ACCUMULATED across
    // every contact of a spinning ring would have no bound at all.
    Afflictions& afflictions = world.ensure<Afflictions>(victim);
    if (nowMillis >= afflictions.armorShredUntilMillis) afflictions.armorShred = 0.0;
    afflictions.armorShred = std::max(afflictions.armorShred, amount);
    afflictions.armorShredUntilMillis =
        std::max(afflictions.armorShredUntilMillis, nowMillis + kArmorShredMillis);
}

// Apply the no heal.
// Time O(1), space O(1).
void CombatSystem::applyNoHeal(World& world, Entity victim, double durationMillis, double nowMillis) {
    if (!std::isfinite(durationMillis) || durationMillis <= 0.0) return;
    // A status lands on the ANIMAL, and a shared chain is one animal: the
    // lockout is asked of whoever owns the pool, so a lock on the tail alone
    // would be a dandelion that never holds a leech down. See poolOwner().
    victim = poolOwner(world, victim);
    if (!world.isAlive(victim) || !world.has<Health>(victim)) return;

    // Longest wins and the expiry never comes closer, the rule the slow and
    // the armour strip above both run on. There is no strength to dilute --
    // healing is either locked or it is not -- so this is the whole of it.
    Afflictions& afflictions = world.ensure<Afflictions>(victim);
    afflictions.noHealUntilMillis = std::max(afflictions.noHealUntilMillis, nowMillis + durationMillis);
}

// Check whether the healing is blocked.
// Time O(1), space O(1).
bool CombatSystem::healingBlocked(const World& world, Entity entity, double nowMillis) {
    // An Undead flower is dying on a clock, and nothing mends that.
    if (world.has<Undead>(entity)) return true;
    const Afflictions* afflictions = world.tryGet<Afflictions>(entity);
    return afflictions != nullptr && afflictions->healBlocked(nowMillis);
}

// Check whether the mob is underground.
// Time O(1), space O(1).
bool CombatSystem::burrowed(const World& world, Entity player) {
    if (player == NULL_ENTITY) return false;
    const Afflictions* afflictions = world.tryGet<Afflictions>(player);
    if (afflictions == nullptr) return false;
    return afflictions->burrowed || afflictions->modInvisible;
}

// Land the heal.
// Time O(1), space O(1).
void CombatSystem::landHeal(World& world, Entity entity, Health& health, double amount) {
    if (!(amount > 0.0)) return;
    const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(entity);
    // A worn basil grows the heal before the bar sees it, so what spills past
    // max -- and what an amulet keeps of it -- is the grown heal's overflow.
    if (modifiers != nullptr) amount *= 1.0 + modifiers->healBonus;
    const double before = health.current;
    health.current = std::min(health.max, health.current + amount);
    const double spill = amount - std::max(0.0, health.current - before);
    if (!(spill > 0.0)) return;
    if (modifiers == nullptr || !(modifiers->overhealShield > 0.0)) return;
    // Looked up rather than ensured: every flower is built with one, and
    // adding a column here would move the row `health` points into.
    ShieldState* shield = world.tryGet<ShieldState>(entity);
    // Never lowers a bigger shield a shield petal put up.
    if (shield == nullptr || shield->amount >= health.max) return;
    shield->amount = std::min(health.max, shield->amount + spill * modifiers->overhealShield);
}

// Get the effective armor.
// Time O(1), space O(1).
double CombatSystem::effectiveArmor(const World& world, Entity victim, double nowMillis) {
    const Armor* armor = world.tryGet<Armor>(victim);
    if (armor == nullptr) return 0.0;
    // No mob wears armour in the Custom mode: whatever its design, its tier
    // or the realm it was spawned in says, where it stands now decides.
    double amount = armor->amount;
    if (world.has<MobTag>(victim)) {
        const Transform* transform = world.tryGet<Transform>(victim);
        if (transform != nullptr && transform->realm == kCustomRealm) amount = 0.0;
    }
    const Afflictions* afflictions = world.tryGet<Afflictions>(victim);
    const double shred = afflictions != nullptr ? afflictions->shred(nowMillis) : 0.0;
    // Not clamped at zero: past it the mob takes EXTRA, which is the whole
    // reason a bur strips 1.5x what the tier it matches is wearing.
    return amount - shred;
}

// Get the evasion.
// Time O(1), space O(1).
double CombatSystem::evasionOf(const World& world, Entity victim, DamageKind kind) {
    if (const Evasion* evasion = world.tryGet<Evasion>(victim)) {
        if (evasion->chipRules) {
            const bool eligible = kind == DamageKind::Direct || kind == DamageKind::Glitch ||
                                  kind == DamageKind::Recoil;
            return eligible ? evasion->chance : 0.0;
        }
        // A fly can dodge even reflected and periodic damage.
        if (kind == DamageKind::Poison || kind == DamageKind::Lightning) return 0.0;
        return evasion->chance;
    }
    if (!isDirectHit(kind)) return 0.0;
    if (const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(victim)) {
        return modifiers->evasion;
    }
    return 0.0;
}

// Get the reflection target.
// Time O(1), space O(1).
Entity CombatSystem::reflectionTarget(const World& world, Entity source) {
    if (source == NULL_ENTITY || !world.isAlive(source)) return NULL_ENTITY;
    Entity actor = attributedSource(world, source);
    // A seed on a mob's own ring is a piece of the mob, as a petal is of its
    // flower, but no owner link names the mob: ownerOf() never walks it.
    if (const MobRingPetal* seed = world.tryGet<MobRingPetal>(actor)) actor = seed->mob;
    if (actor == NULL_ENTITY || !world.isAlive(actor)) return NULL_ENTITY;
    // attributedSource() stops at the last LIVE link, so a shot that outlived
    // its mob names the shot itself -- and a shot is not who hit anybody.
    if (!world.has<MobTag>(actor) && !world.has<PlayerTag>(actor)) return NULL_ENTITY;
    return actor;
}

// Get the roll dice damage.
// Time O(1), space O(1).
double CombatSystem::rollDiceDamage(double amount, double chance, double multiplier) {
    if (!(chance > 0.0) || !(amount > 0.0)) return amount;
    return rng_.chance(std::min(1.0, chance)) ? amount * multiplier : amount;
}

// Get the roll glitch damage.
// Time O(1), space O(1).
double CombatSystem::rollGlitchDamage(double amount) {
    // A swing of nothing has nothing to scale, so it draws nothing.
    return amount > 0.0 ? amount * glitchDamageScale(rng_.unit()) : amount;
}

// Roll for the dodge.
// Time O(1), space O(1).
bool CombatSystem::rollDodge(World& world, Entity victim, double nowMillis, DamageKind kind) {
    const double evasion = evasionOf(world, victim, kind);
    // Nothing is drawn for a victim that cannot dodge, so the stream only
    // moves when evasion is actually in the fight.
    if (!(evasion > 0.0) || !rng_.chance(evasion)) return false;
    // A miss still spends the attack. Mob contact on a flower is paced by the
    // post-hit window and nothing else, so a miss that left it shut would be
    // retried on the very next tick and a 3% dodge would dodge nothing. The
    // flower only, for the reason the shield-absorbed branch gives: a mob's
    // window is shared by every petal and every player attacking it.
    if (world.has<PlayerTag>(victim)) {
        Health& health = world.get<Health>(victim);
        health.hitCooldownUntilMillis =
            std::max(health.hitCooldownUntilMillis, nowMillis + kPostHitInvulnerabilityMillis);
    }
    return true;
}

// Spend the ward charge.
// Time O(slots), space O(1).
double CombatSystem::spendWardCharge(World& world, Entity flower) {
    const Loadout* loadout = world.tryGet<Loadout>(flower);
    if (loadout == nullptr) return 1.0;
    // One nazar answers per hit, in ring order: a second is more charges, not
    // a deeper cut. A flat one is the petal system's to retire next tick.
    for (const Entity petal : loadout->spawned) {
        PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance == nullptr || instance->wardHitScale >= 1 || instance->charges == 0) continue;
        if (world.has<Dead>(petal)) continue;
        --instance->charges;
        return instance->wardHitScale;
    }
    return 1.0;
}

// Get the soak into cotton.
// Time O(slots + entities + T), space O(S) (including applyDamage()).
double CombatSystem::soakIntoCotton(World& world, Entity flower, Entity source, double amount,
                                    double nowMillis, DamageKind kind) {
    const Loadout* loadout = world.tryGet<Loadout>(flower);
    if (loadout == nullptr || !(amount > 0.0)) return amount;

    // Gathered before the first is struck: a cotton the hit breaks is marked
    // Dead, which relocates rows while the ring's list would still be walked.
    //
    // One per SLOT. Every instance of a shared-pool slot mirrors the whole
    // pool, so taking a share from two of them would spend it twice; the
    // fold at the top of the next tick is what tells them apart again.
    cottonScratch_.clear();
    std::array<bool, kLoadoutSlots> seen{};
    for (const Entity petal : loadout->spawned) {
        const PetalInstance* instance = world.tryGet<PetalInstance>(petal);
        if (instance == nullptr) continue;
        // Rubber catches lightning and nothing else.
        if (!instance->soaksOwnerDamage &&
            !(instance->soaksOwnerLightning && kind == DamageKind::Lightning)) {
            continue;
        }
        if (instance->slot >= kLoadoutSlots || seen[instance->slot]) continue;
        // One this tick has already broken, or one spent by being used, has
        // nothing left to catch with.
        if (world.has<Dead>(petal)) continue;
        const Health* health = world.tryGet<Health>(petal);
        if (health == nullptr || health->current <= 0.0) continue;
        seen[instance->slot] = true;
        cottonScratch_.push_back(petal);
    }

    // In ring order, each taking what it can and passing the rest on: a second
    // cotton catches what overflowed the first before any of it reaches the
    // flower.
    for (const Entity cotton : cottonScratch_) {
        if (!(amount > 0.0)) break;
        const Health* health = world.tryGet<Health>(cotton);
        if (health == nullptr || health->current <= 0.0) continue;
        const double caught = std::min(amount, health->current);
        // An ordinary hit on the petal: it flashes, it breaks, its own armour
        // applies, and the slot reloads by the one path every petal does.
        // What the FLOWER is spared is the whole of `caught` either way.
        const DamageResult hit = applyDamage(world, cotton, source, caught, nowMillis, kind);
        if (hit.refused || hit.dodged) continue;
        amount -= caught;
    }
    return amount;
}

// ---------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------

// Resolve combat for this tick.
// Time O(entities + candidates + T), space O(entities + S) (including hit checks and effects).
void CombatSystem::run(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                       double nowMillis, double dt, CommandBuffer& commands, EventQueue& events) {
    // Death and elemental applications are immediate. Later hits and the
    // loot pass read them in this tick, before the deferred command flush.
    (void)commands;

    beginTick(world, nowMillis, dt, events);
    runContactPhase(world, grid, content, nowMillis);
    runWorldPhase(world, grid, content, nowMillis, dt);
}

// Start the tick.
// Time O(n + T), space O(S).
void CombatSystem::beginTick(World& world, double nowMillis, double dt, EventQueue& events) {
    bind(world);
    events_ = &events;
    deaths_.clear();
    shotLandings_.clear();
    conversions_.clear();
    divisions_.clear();
    ++tick_;
    contactClock_.advance();
    paceClock_.advance();

    // Standing damage first, so a mob that was already dying from poison is
    // dead before the petals that poisoned it swing again -- and its bounty is
    // paid once, by the poison, rather than to whoever happened to touch it.
    // This is the reference's order too: registerAfflictionSystems lands in
    // Phase.Combat ahead of registerMobCollisionSystem, and says so
    // (src/server/ecsRuntime.ts:651-654, "legacy ticked poison before the
    // melee pass"). Do not move it behind contact.
    tickAfflictions(world, nowMillis, dt);
    tickElementalReactions(world, nowMillis);
    tickSpongeDamage(world, nowMillis, dt);
    tickRealmDamage(world, nowMillis, dt);
    tickShieldDecay(world, dt);
    tickUndead(world, nowMillis);

    // Drain one full health bar in a minute, even off screen. Subtract only
    // this tick's share so damage taken in combat shortens the remaining life.
    std::vector<Entity> expired;
    Query<WildDigger, Bounty, Health> diggers{world};
    diggers.without<Dead>();
    diggers.each([&](Entity e, WildDigger& digger, Bounty& bounty, Health& hp) {
        const double age = nowMillis - bounty.spawnedAtMillis;
        if (age <= digger.drainedMillis) return;
        hp.current -= hp.max * ((age - digger.drainedMillis) / WildDigger::lifetimeMillis);
        digger.drainedMillis = age;
        if (age >= WildDigger::lifetimeMillis || hp.current <= 0.0) expired.push_back(e);
    });
    for (Entity e : expired) fell(world, e, NULL_ENTITY);
}

// Run the contact phase.
// Time O(entities + candidates + T), space O(entities + S) (including hit checks and effects).
void CombatSystem::runContactPhase(World& world, const SpatialGrid& grid,
                                   const ContentRegistry& content, double nowMillis) {
    melee_.clear();
    auras_.clear();
    mobContactedPlayers_.clear();
    if (++movedEpoch_ == 0) {
        std::fill(movedStamp_.begin(), movedStamp_.end(), 0);
        movedEpoch_ = 1;
    }
    // The raindrop field runs in updatePlayerPreMovement, ahead of the movement
    // window and therefore ahead of the flower's own body and ring contact. It
    // matters: a mob the field finishes off is already Dead when the ring
    // swings, so the ring neither hits it again nor is credited for it.
    gatherAuras(world, content, nowMillis);
    resolveAuras(world, grid, nowMillis);
    lureToHoney(world, grid, content, nowMillis);
    gatherContact(world, content);
    gatherPetals(world, content, nowMillis);
    fileShots(world);
    resolveMelee(world, grid, content, nowMillis);
}

// Update the mob lightning.
// Time O(T), space O(S) (including gatherMobLightning() and resolveMobLightning()).
void CombatSystem::tickMobLightning(World& world, const SpatialGrid& grid,
                                    const ContentRegistry& content, double nowMillis) {
    gatherMobLightning(world, content);
    resolveMobLightning(world, grid, nowMillis);
    tickJellyfishWaves(world, grid, nowMillis);
}

// Run the world phase.
// Time O(entities + candidates + T), space O(entities + S) (including hit checks and effects).
void CombatSystem::runWorldPhase(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                                 double nowMillis, double dt) {
    // Refiled after movement for the reason the server rebuilds its main grid
    // there: the shots have flown, and the mobs' own shots were fired, since
    // the contact phase filed them.
    // Build the phase.
    // Callback time O(T), space O(S).
    const auto phase = [this](const char* name) {
        if (onPhase) onPhase(name);
    };
    fileShots(world);
    phase("combat: filing shots");

    // TypeScript advances projectiles and then world fields after mobs move.
    // Damage fields are commutative within this phase, while projectile impact
    // remains the discrete collision whose post-movement position matters.
    // Lightning at range goes here, after the mobs have moved: a jellyfish
    // shocks from where it IS rather than from where it was, and the positions
    // the client is sent to draw arms to are the ones this tick's snapshot
    // carries. The other trigger -- a firefly's touch -- fires in the contact
    // phase above, where the collision it needs is resolved.
    tickMobLightning(world, grid, content, nowMillis);
    phase("combat: mob lightning");
    tickProjectiles(world, grid, content, nowMillis);
    phase("combat: projectiles");
    tickGroundEffects(world, grid, content, nowMillis, dt);
    phase("combat: ground effects");
    // Last, so a bubble that went down to poison, a petal or a shot this tick
    // -- in any phase -- pops all the same.
    popBubbles(world, grid, content);
    phase("combat: bubbles");

    if (tick_ % kCooldownPruneTicks == 0) {
        // Kept two contact bites past ready, not dropped the moment they
        // are: a shot with no interval of its own tells a body it is passing
        // through from a fresh one by its entry (HitCooldowns::knows), and
        // that entry is ready from the tick it was written.
        // Process each cooldown.
        // Callback time O(entries), space O(entries).
        queries_->cooldowns.each([&](Entity, HitCooldowns& cooldowns) {
            cooldowns.prune(nowMillis - 2.0 * kContactBiteMillis);
        });
        // The reference drops a mob's aura timestamps the moment it leaves the
        // world (forgetEnemyFromRaindropAura) because the map is keyed by mob
        // id and would otherwise grow by one entry per mob ever seen in range.
        // A deadline sweep is the same rule: every entry is stale 500 ms after
        // it was written, whether or not the mob it names still exists.
        queries_->auraCooldowns.each(
            // Process each aura cooldown.
            // Callback time O(entries), space O(entries).
            [&](Entity, AuraCooldowns& cooldowns) { cooldowns.hits.prune(nowMillis); });
    }
    phase("combat: cooldown prune");

    // Not left dangling between ticks: a stray applyDamage() from a test or a
    // later system must not write into an EventQueue that has been cleared.
    events_ = nullptr;
}

// Update the afflictions.
// Time O(items + entities + T), space O(S).
void CombatSystem::tickAfflictions(World& world, double nowMillis, double dt) {
    poison_.clear();
    // Collect matching afflicted.
    // Callback time O(stacks), space O(stacks) (amortized).
    queries_->afflicted.each([&](Entity e, Afflictions& afflictions, Health&) {
        if (afflictions.slowFactor < 1.0 && nowMillis >= afflictions.slowUntilMillis) {
            afflictions.slowFactor = 1.0;
            afflictions.slowUntilMillis = 0;
        }
        if (afflictions.webbedFactor < 1.0 && nowMillis >= afflictions.webbedUntilMillis) {
            afflictions.webbedFactor = 1.0;
            afflictions.webbedUntilMillis = 0;
        }
        // Armour grows back. Afflictions::shred() already reads zero past the
        // expiry, so this is housekeeping rather than the rule -- it keeps a
        // mob that was stripped an hour ago from carrying the number, and keeps
        // an inspector's dump honest about what is actually on it.
        if (afflictions.armorShred != 0.0 && nowMillis >= afflictions.armorShredUntilMillis) {
            afflictions.armorShred = 0.0;
            afflictions.armorShredUntilMillis = 0;
        }
        // A mob holds one stack per bite and EVERY one of them ticks, each
        // credited to whoever laid it. One tick entry per SOURCE, not per
        // stack: a ring of irises lays dozens of stacks, and they all land on
        // the same ledger line anyway.
        if (!afflictions.poisonStacks.empty()) {
            afflictions.pruneStacks(nowMillis);
            const std::size_t first = poison_.size();
            for (const PoisonStack& stack : afflictions.poisonStacks) {
                if (stack.perSecond <= 0.0) continue;
                bool merged = false;
                for (std::size_t i = first; i < poison_.size(); ++i) {
                    // One line per source AND element: an authored element
                    // keeps its own scale and reaction, so it cannot be
                    // folded into the same player's plain poison.
                    if (poison_[i].source == stack.source &&
                        poison_[i].elemental.damage == stack.elemental.damage &&
                        poison_[i].elemental.scale == stack.elemental.scale) {
                        poison_[i].amount += stack.perSecond * dt;
                        merged = true;
                        break;
                    }
                }
                if (!merged) {
                    poison_.push_back({e, stack.source, stack.perSecond * dt, stack.elemental});
                }
            }
            summarisePoison(afflictions, nowMillis);
            return;
        }

        if (afflictions.poisonPerSecond <= 0.0) return;
        if (nowMillis < afflictions.poisonUntilMillis) {
            // Poison armor is a flower's modifier, and the scalar slot is the
            // flower's path -- a mob never reaches this branch.
            double dps = afflictions.poisonPerSecond;
            if (const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(e)) {
                if (afflictions.poisonElement.damage == Element::None ||
                    afflictions.poisonElement.damage == Element::Toxo) {
                    dps = std::max(0.0, dps - modifiers->poisonArmor);
                }
            }
            if (dps > 0.0) {
                poison_.push_back({e, afflictions.poisonSource, dps * dt, afflictions.poisonElement});
            }
        } else {
            afflictions.poisonPerSecond = 0;
            afflictions.poisonUntilMillis = 0;
            afflictions.poisonSource = NULL_ENTITY;
            afflictions.poisonElement = {};
        }
    });

    for (const PoisonTick& tick : poison_) {
        // A source that has since been reaped becomes environmental damage.
        // Passing the stale handle would be worse than useless: entity slots
        // are recycled, so it could name something on the victim's own side
        // and the poison would quietly stop working.
        const Entity source = world.isAlive(tick.source) ? tick.source : NULL_ENTITY;
        // A mob's poison is reported purple and nudged sideways so it cannot
        // land under the petal hit that arrived in the same tick. A flower's
        // is reported in the ordinary colour: playerDamaged carries one number
        // for every cause, and the reference has never tinted one of them.
        const DamageKind kind =
            world.has<PlayerTag>(tick.victim) ? DamageKind::Periodic : DamageKind::Poison;
        applyDamage(world, tick.victim, source, tick.amount, nowMillis, kind, tick.elemental);
    }
}

// Update the elemental reactions.
// Time O(ticks + targets + T), space O(S).
void CombatSystem::tickElementalReactions(World& world, double nowMillis) {
    reactionTicks_.clear();
    Query<ElementalStatus, Transform> targets{world};
    targets.without<Dead>();
    // Collect matching entities.
    // Callback time O(items), space O(1) (amortized).
    targets.each([&](Entity target, ElementalStatus& state, Transform& at) {
        // Each player's pulse on its own (ElementalStatus::dots). A pulse
        // whose flower is gone or on another map ends rather than idling out
        // its window unpaid.
        state.dots.erase(std::remove_if(state.dots.begin(), state.dots.end(),
                                        // Identify expired dots.
                                        // Callback time O(1), space O(1).
                                        [&](const ElementalStatus::Dot& dot) {
                                            if (dot.until <= nowMillis) return true;
                                            const auto* source = world.tryGet<Transform>(dot.source);
                                            return source == nullptr || source->realm != at.realm;
                                        }),
                         state.dots.end());
        for (auto& reaction : state.dots) {
            if (reaction.tickDamage <= 0.0 || reaction.nextTick > nowMillis ||
                reaction.nextTick > reaction.until)
                continue;
            reactionTicks_.push_back({target, reaction.source, reaction.tickDamage, reaction.damage});
            // Align the next pulse to the reaction's cadence without
            // delivering a burst if the simulation skipped a pulse.
            const double periods =
                1.0 + std::floor((nowMillis - reaction.nextTick) / kReactionTickMillis);
            reaction.nextTick += periods * kReactionTickMillis;
        }
    });
    for (const auto& tick : reactionTicks_) {
        applyDamage(world, tick.victim, tick.source, tick.damage, nowMillis, DamageKind::Periodic,
                    {tick.reaction});
    }
}

// Update the sponge damage.
// Time O(ticks + entities + T), space O(S).
void CombatSystem::tickSpongeDamage(World& world, double nowMillis, double dt) {
    spongeTicks_.clear();
    Query<SpongeDamageState, Health> deferred{world};
    deferred.without<Dead>();
    // Collect matching deferred.
    // Callback time O(effects), space O(effects) (amortized).
    deferred.each([&](Entity player, SpongeDamageState& state, Health& health) {
        if (state.effects.empty()) return;

        // Destroyed, not merely reloading: the sponge has left the active row
        // -- swapped to the second row or taken off -- so the whole pile it was
        // spreading out lands at once. `hasSponge` stays true for a broken body
        // (it is still worn), so a reloading sponge keeps dripping; only an
        // unequip trips this. The lump can be lethal, which is the point: with a
        // second chance on the bar a player can swap the sponge to dump a big
        // pile, die, revive, and come back with the pile reset to nothing.
        const PlayerModifiers* mods = world.tryGet<PlayerModifiers>(player);
        if (mods == nullptr || !mods->hasSponge) {
            double lump = 0.0;
            Entity source = NULL_ENTITY;
            for (const SpongeDamageEffect& effect : state.effects) {
                if (effect.remainingDamage <= 0.0) continue;
                lump += effect.remainingDamage;
                if (source == NULL_ENTITY) source = effect.source;
            }
            state.effects.clear();
            // Queued like a drip rather than applied here: applyDamage mutates
            // the world (Dead, shields), and this is still inside the query.
            if (lump > 0.0) spongeTicks_.push_back({player, source, lump});
            return;
        }

        // TypeScript pauses the repayment while any invulnerability is live;
        // it does not silently consume that portion of the stored hit.
        if (health.shielded(nowMillis)) return;

        std::size_t kept = 0;
        for (SpongeDamageEffect& effect : state.effects) {
            const double amount =
                std::min(effect.remainingDamage, effect.damagePerSecond * std::max(0.0, dt));
            if (amount > 0.0) {
                spongeTicks_.push_back({player, effect.source, amount});
                effect.remainingDamage -= amount;
            }
            if (effect.remainingDamage > 0.001) state.effects[kept++] = effect;
        }
        state.effects.resize(kept);
    });

    for (const PoisonTick& tick : spongeTicks_) {
        const Entity source = world.isAlive(tick.source) ? tick.source : NULL_ENTITY;
        applyDamage(world, tick.victim, source, tick.amount, nowMillis, DamageKind::Periodic);
    }
}

// Update the realm damage.
// Time O(ticks + flowers + T), space O(S).
void CombatSystem::tickRealmDamage(World& world, double nowMillis, double dt) {
    realmTicks_.clear();
    if (worldMaps == nullptr || dt <= 0.0) return;
    Query<PlayerTag, Transform, Health> flowers{world};
    flowers.without<Dead>();
    // Collect matching flowers.
    // Callback time O(T), space O(S).
    flowers.each([&](Entity player, PlayerTag&, Transform& transform, Health&) {
        const MapData* map = worldMaps->forRealm(transform.realm);
        if (map == nullptr) return;
        double perSecond = map->glitchDamagePerSecond();
        if (perSecond <= 0.0) return;
        // Scaled like a mob's touch by the folder the flower walked into: the
        // map's figure is the common folder's.
        Rarity rarity = Rarity::Common;
        if (realmRarity && realmRarity(transform.realm, rarity)) {
            perSecond *= mobDamageScale(rarity);
        }
        if (perSecond > 0.0) realmTicks_.push_back({player, NULL_ENTITY, perSecond * dt});
    });
    // Applied after the query, like a poison tick: applyDamage adds Dead.
    for (const PoisonTick& tick : realmTicks_) {
        applyDamage(world, tick.victim, NULL_ENTITY, tick.amount, nowMillis, DamageKind::GlitchDrip);
    }
}

// Update the shield decay.
// Time O(entities), space O(1).
void CombatSystem::tickShieldDecay(World& world, double dt) {
    // gardn's (Process/Health.cc): relative to the shield itself, so it is the
    // same ~15 s time constant on a 22-point shell as on a 500-point stack --
    // a slice of max health would wipe any shield in a second on a grown
    // flower. Continuous rather than gardn's per-tick factor so it does not
    // depend on the tick rate, and snapped to zero below half a point.
    const double keep = std::exp(-std::max(0.0, dt) / kShieldDecaySeconds);
    Query<ShieldState> shields{world};
    // Check the matching shield.
    // Callback time O(1), space O(1).
    shields.each([&](Entity, ShieldState& shield) {
        if (shield.amount <= 0.0) return;
        shield.amount *= keep;
        if (shield.amount < kShieldDropBelow) shield.amount = 0.0;
    });
}

// Apply active ground effects.
// Time O(effects + cells + candidates + T), space O(peakCandidates + S) (totals across area queries).
void CombatSystem::tickGroundEffects(World& world, const SpatialGrid& grid,
                                     const ContentRegistry& content, double nowMillis, double dt) {
    fields_.clear();
    // Collect matching fields.
    // Callback time O(1), space O(1) (amortized).
    queries_->fields.each([&](Entity e, GroundEffect& effect, Transform& transform) {
        if (effect.radius <= 0.0) return;
        // A strike's burst is a pollen puff in every respect the field pass
        // cares about -- same reach rule, same rim rule, same once-per-victim
        // chip -- and differs only in the colour of the number it reports. A
        // glitch strike's is a glitch hit: rolled per victim below, and green.
        const LightningBurst* strike = world.tryGet<LightningBurst>(e);
        const DamageKind hitKind = strike == nullptr ? DamageKind::Direct
                                   : strike->glitch  ? DamageKind::Glitch
                                                     : DamageKind::Lightning;
        fields_.push_back({e, effect.kind, hitKind, transform.position, effect.radius,
                           effect.damagePerSecond, effect.slowFactor, effect.rarity,
                           effect.damagePerHit, effect.damageIntervalMillis, transform.realm,
                           effect.slowsFlowers, effect.owner, effect.poisonDurationMillis,
                           effect.ownerPoisonPerSecond, strike != nullptr && !strike->targets.empty(),
                           effect.elemental, effect.oneShot});
    });

    for (const FieldSource& field : fields_) {
        // Dead too: a spent burst is not reaped until the tick's end.
        if (!world.isAlive(field.effect) || world.has<Dead>(field.effect)) continue;
        // An instant burst is spent on this pass however long the tick was:
        // marked Dead after it (spendOneShot), never expired ahead of it.
        // Spend one shot.
        // Callback time O(1), space O(1).
        const auto spendOneShot = [&] {
            if (field.oneShot && !world.has<Dead>(field.effect)) world.add<Dead>(field.effect);
        };
        Lifetime* lifetime = field.oneShot ? nullptr : world.tryGet<Lifetime>(field.effect);
        if (lifetime != nullptr) {
            lifetime->remainingSeconds -= dt;
            if (lifetime->remainingSeconds <= 0.0) {
                world.add<Dead>(field.effect);
                continue;
            }
        }
        if (field.ownerPoisonPerSecond > 0.0 && field.poisonDurationMillis > 0.0) {
            poisonFieldOwner(world, field, nowMillis);
        }
        // The electric web fires one real lightning strike from its centre on
        // its own cadence -- the plain lightning petal's range and target count
        // for the web's tier -- and is otherwise a web: the slow pass below
        // still catches what it hits, and its per-victim damage stays zero so
        // the strike is the only damage. No crackle entity, no extra netcode.
        // Only while the flower that laid it is still in play: after its owner
        // dies or respawns (a new entity), the old handle is gone and the web
        // stops striking instead of firing as an ownerless shock.
        if (field.kind == GroundEffectKind::ElectricWeb && world.isAlive(field.owner) &&
            world.has<PlayerTag>(field.owner)) {
            if (GroundEffect* live = world.tryGet<GroundEffect>(field.effect);
                live != nullptr && nowMillis >= live->nextStrikeMillis) {
                const double interval =
                    field.damageIntervalMillis > 0.0 ? field.damageIntervalMillis : 1000.0;
                live->nextStrikeMillis = nowMillis + interval;
                strikeLightning(world, grid, field.owner, field.position, field.realm,
                                kLightningRadius * adminReachScale(field.rarity),
                                live->lightningDamage, nowMillis,
                                lightningStrikeTargets(field.rarity));
            }
        }
        if (field.damagePerSecond <= 0.0 && field.damagePerHit <= 0.0 && field.slowFactor >= 1.0) {
            spendOneShot();
            continue;
        }
        queryBodies(grid, field.realm, field.position, field.radius + kBroadphasePad, candidates_);
        for (const Entity victim : candidates_) {
            // A field laid among its own side -- a web under a crowd, with
            // every flower's ring and shots in it -- finds that side in nearly
            // every candidate, and canHit() below turns each one away after
            // the lookups in between. Nothing this loop does to a victim comes
            // before canHit(), so a pair the phase's memo already knows
            // canDamage() refuses is skipped here instead: the same answer,
            // read off the memo rather than walked.
            if (phaseSidesRefuse(world, field.effect, victim)) continue;
            // Where the victim is and how wide: off the circle the grid filed
            // it as when nothing in this phase has moved it since -- exactly
            // its Transform and Body, in one dense load -- and off the
            // components otherwise (a shot, which the grid does not file, or a
            // body a hit has pushed).
            Vec2 victimAt;
            double victimRadius = 0.0;
            if (const SpatialGrid::FiledCircle* circle = grid.filedCircle(victim);
                circle != nullptr && !movedThisPhase(victim)) {
                victimAt = circle->position;
                victimRadius = circle->radius;
            } else {
                const Transform* transform = world.tryGet<Transform>(victim);
                if (transform == nullptr) continue;
                victimAt = transform->position;
                if (const Body* body = world.tryGet<Body>(victim)) victimRadius = body->radius;
            }
            // Circle overlap, not centre-in-radius: every one of the three
            // reference fields adds the victim's own radius to its reach, so a
            // boss whose body edge is in the cloud is irradiated even though
            // its centre is 200 units outside it. A centre test shrinks the
            // effective area against a big mob by (r/(r+R))^2, which is most of
            // a web's or a puff's job.
            const double reach =
                field.radius + fieldTargetRadius(world, content, victim, field.kind, victimRadius);
            const double gapSq = distanceSq(victimAt, field.position);
            // The uranium pulse excludes on a strict `>` (playerState.ts:2686)
            // where pollen and web exclude on `>=` (groundEffects.ts:163, :231),
            // so a victim touching at exactly the rim is irradiated but is
            // neither dusted nor webbed.
            const bool inside = field.kind == GroundEffectKind::Radiation ? gapSq <= reach * reach
                                                                          : gapSq < reach * reach;
            if (!inside) continue;
            // A capped strike picked its victims when it was thrown. Read back
            // per victim rather than held from the gather: arming a cooldown
            // below adds a component to the effect and moves it.
            if (field.listedVictims) {
                const LightningBurst* strike = world.tryGet<LightningBurst>(field.effect);
                if (strike == nullptr || std::find(strike->targets.begin(), strike->targets.end(),
                                                   victim) == strike->targets.end()) {
                    continue;
                }
            }
            if (!canHit(world, victim, field.effect, nowMillis)) continue;

            // A uranium pulse: one blow to every mob, NPC and flower canHit
            // lets through, and to no petal or shot. Its strength falls off
            // steeply from the whole pulse on the petal to nothing at the rim
            // (radiationStrength), measured to the victim's EDGE as the reach
            // is, so a boss the petal is inside takes all of it. A flower
            // takes a quarter of that -- the petal's "-75% damage versus
            // other flowers".
            if (field.kind == GroundEffectKind::Radiation && field.damagePerHit > 0.0) {
                const bool flower = world.has<PlayerTag>(victim);
                if (!flower && !world.has<MobTag>(victim) && !world.has<NpcTag>(victim)) continue;
                const double victimRadius = reach - field.radius;
                const double edgeGap = std::max(0.0, std::sqrt(gapSq) - victimRadius);
                const double strength = radiationStrength(edgeGap, field.radius);
                const double amount =
                    field.damagePerHit * strength * (flower ? kRadiationFlowerDamageScale : 1.0);
                if (amount > 0.0) {
                    applyDamage(world, victim, field.effect, amount, nowMillis, DamageKind::Direct,
                                field.elemental);
                }
                continue;
            }

            // A hostile NPC stands in a field like a mob does -- canHit above
            // has already turned away the friendly ones.
            if (field.damagePerHit > 0.0 && (world.has<MobTag>(victim) || world.has<NpcTag>(victim)) &&
                !world.has<Pet>(victim)) {
                const HitCooldowns* cooldowns = world.tryGet<HitCooldowns>(field.effect);
                if (cooldowns == nullptr || cooldowns->ready(victim, nowMillis)) {
                    // A discrete chip, not a drip: a pollen puff bites each
                    // mob once and a lightning burst exactly once. The reference
                    // reports both through markEnemyDamaged(), the ordinary
                    // hit channel, and credits them through creditDamage(),
                    // which provokes a neutral mob. Direct is how a C++ chip
                    // buys both of those -- the flash it also lights is what
                    // steerAggressive reads as "something just hurt me".
                    // One roll per victim, here at the swing rather than in
                    // applyDamage, which a colony re-enters per share.
                    const double swing = field.hitKind == DamageKind::Glitch
                                             ? rollGlitchDamage(field.damagePerHit)
                                             : field.damagePerHit;
                    const DamageResult hit = applyDamage(world, victim, field.effect, swing, nowMillis,
                                                         field.hitKind, field.elemental);
                    if (!hit.refused) {
                        world.ensure<HitCooldowns>(field.effect)
                            .arm(victim, nowMillis + field.damageIntervalMillis);
                        // A dropped pollen pays for the bite as a petal pays
                        // to land a hit: the mob's own damage. Re-read after
                        // the arm above, which can move the effect's row.
                        GroundEffect* effect = world.tryGet<GroundEffect>(field.effect);
                        if (effect != nullptr && effect->health > 0.0) {
                            effect->health -= contactDamageOf(world, victim);
                            if (effect->health <= 0.0) {
                                world.add<Dead>(field.effect);
                                break;
                            }
                        }
                    }
                }
            } else if (field.damagePerSecond > 0.0) {
                applyDamage(world, victim, field.effect, field.damagePerSecond * dt, nowMillis,
                            DamageKind::Periodic, field.elemental);
            }
            // Refreshed every tick while inside, so the linger is the tail
            // after walking out rather than the length of the debuff.
            if (field.slowsFlowers && world.has<PlayerTag>(victim)) {
                slowFlower(world, victim, field.slowFactor, kGroundEffectSlowLingerMillis, nowMillis);
            } else {
                applySlow(world, victim, field.slowFactor, kGroundEffectSlowLingerMillis, field.rarity,
                          nowMillis);
            }
        }
        // A uranium cloud spends its pulse on the tick it is laid. A mob that
        // walks in later waits for the next one, rather than being hit at the
        // rim on the way in and then left alone for the rest of the second.
        if (field.kind == GroundEffectKind::Radiation && field.damagePerHit > 0.0) {
            if (GroundEffect* effect = world.tryGet<GroundEffect>(field.effect)) {
                effect->damagePerHit = 0.0;
            }
        }
        spendOneShot();
    }
}

// Update the poison field owner.
// Time O(items + stacks), space O(stacks).
void CombatSystem::poisonFieldOwner(World& world, const FieldSource& field, double nowMillis) {
    const Entity owner = field.owner;
    if (!world.isAlive(owner) || world.has<Dead>(owner) || !world.has<PlayerTag>(owner)) return;
    // A cloud left behind in the realm the flower just walked out of is not
    // the flower's any more.
    const Transform* at = world.tryGet<Transform>(owner);
    if (at == nullptr || at->realm != field.realm) return;
    if (const Afflictions* afflictions = world.tryGet<Afflictions>(owner)) {
        if (nowMillis < afflictions->poisonUntilMillis &&
            afflictions->poisonPerSecond > field.ownerPoisonPerSecond) {
            return;
        }
    }
    applyPoison(world, owner, NULL_ENTITY, field.ownerPoisonPerSecond, field.poisonDurationMillis,
                nowMillis);
}

// Gather the auras.
// Time O(n^3), space O(bytes).
void CombatSystem::gatherAuras(World& world, const ContentRegistry& content, double nowMillis) {
    // Collect matching auras.
    // Callback time O(items * bytes), space O(bytes) (amortized).
    queries_->auras.each([&](Entity e, PlayerTag&, Loadout& loadout, Transform& transform) {
        if (loadout.disabled(nowMillis)) return;
        // Damage and radius are maximised INDEPENDENTLY, which is what the
        // reference does: two raindrops of different tiers give the better
        // number of each rather than the better petal's pair.
        double bestDamage = 0;
        double bestRadius = 0;
        double interval = 0;
        ElementalHit elemental;
        for (int i = 0; i < kLoadoutActiveSlots; ++i) {
            // Resolved, so a mimic beside a raindrop is one at the mimic's tier.
            const EquippedPetal slot = equippedPetal(content, loadout, i);
            if (slot.empty() || loadout.slots[static_cast<std::size_t>(i)].broken) continue;
            const auto& config = content.petal(slot.configIndex);
            if (config.mechanics.auraRadius <= 0) continue;
            const double damage = content.petalStats(slot.configIndex, slot.rarity, slot.scaling).damage;
            if (damage > bestDamage) {
                bestDamage = damage;
                elemental = config.elementalHit();
                interval = config.mechanics.auraIntervalMs;
            }
            bestRadius = std::max(bestRadius, config.mechanics.auraReach(slot.rarity));
        }
        if (bestRadius <= 0.0 || bestDamage <= 0.0) return;

        // The field is petal output, so it takes the petal curve -- the same
        // multiplier the ring's own contact takes, not the flower's body one.
        const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(e);
        auras_.push_back({e, transform.position, bestRadius,
                          bestDamage * (modifiers != nullptr ? modifiers->petalDamageScale : 1.0),
                          transform.realm, elemental, interval});
    });
}

// Apply auras to nearby targets.
// Time O(effects + cells + candidates + T), space O(peakCandidates + S) (totals across area queries).
void CombatSystem::resolveAuras(World& world, const SpatialGrid& grid, double nowMillis) {
    for (const AuraSource& aura : auras_) {
        if (!world.isAlive(aura.player) || world.has<Dead>(aura.player)) continue;

        grid.query(aura.realm, aura.position, aura.radius + kBroadphasePad, candidates_);
        for (const Entity victim : candidates_) {
            // Pets are not in the reference's enemy grid at all, so the field
            // sweeps wild mobs and never the flower's own summons. A hostile
            // NPC is swept like a mob; applyDamage's canHit turns away the
            // friendly ones.
            if ((!world.has<MobTag>(victim) && !world.has<NpcTag>(victim)) || world.has<Pet>(victim)) {
                continue;
            }
            if (!world.isAlive(victim) || world.has<Dead>(victim)) continue;
            const Transform* transform = world.tryGet<Transform>(victim);
            if (transform == nullptr) continue;

            // Circle overlap against the mob's LIVE radius, excluding on
            // exactly touching -- the field's own test, not the pollen puff's
            // config-radius one.
            const Body* body = world.tryGet<Body>(victim);
            const double reach = aura.radius + (body != nullptr ? body->radius : 0.0);
            if (distanceSq(transform->position, aura.position) >= reach * reach) continue;

            const AuraCooldowns* armed = world.tryGet<AuraCooldowns>(aura.player);
            if (armed != nullptr && !armed->hits.ready(victim, nowMillis)) continue;
            // Stamped before the hit and regardless of what the hit does, as
            // the reference stamps it: dwelling in the field costs a chip every
            // 500 ms rather than one on every tick of contact.
            world.ensure<AuraCooldowns>(aura.player)
                .hits.arm(victim, nowMillis + aura.intervalMs);
            applyDamage(world, victim, aura.player, aura.damage, nowMillis, DamageKind::Direct,
                        aura.elemental);
        }
    }
}

// Draw every mob near a flower with a Honey out to that flower.
// Time O(flowers * slots + cells + candidates), space O(flowers + peakCandidates).
void CombatSystem::lureToHoney(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                               double nowMillis) {
    // A clock that went back (a fresh world) sweeps at once.
    if (nowMillis < nextHoneySweepMillis_ && nextHoneySweepMillis_ - nowMillis <= kHoneySweepMillis) {
        return;
    }
    nextHoneySweepMillis_ = nowMillis + kHoneySweepMillis;

    honeys_.clear();
    // Collect the flowers with a Honey out, each at its best one's reach.
    // Callback time O(slots), space O(1) (amortized).
    queries_->auras.each([&](Entity e, PlayerTag&, Loadout& loadout, Transform& transform) {
        if (loadout.disabled(nowMillis)) return;
        double radius = 0;
        for (int i = 0; i < kLoadoutActiveSlots; ++i) {
            const EquippedPetal slot = equippedPetal(content, loadout, i);
            if (slot.empty() || loadout.slots[static_cast<std::size_t>(i)].broken) continue;
            const auto& m = content.petal(slot.configIndex).mechanics;
            if (m.lureRadius <= 0) continue;
            radius = std::max(radius, m.lureRadius + ladderIndex(slot.rarity) * m.lureRadiusPerTier);
        }
        if (radius > 0.0) honeys_.push_back({e, transform.position, radius, transform.realm});
    });

    for (const HoneySource& honeyed : honeys_) {
        if (!isStanding(world, honeyed.player)) continue;
        grid.query(honeyed.realm, honeyed.position, honeyed.radius + kBroadphasePad, candidates_);
        for (const Entity mob : candidates_) {
            if (!world.has<MobTag>(mob) || world.has<Pet>(mob)) continue;
            if (!world.isAlive(mob) || world.has<Dead>(mob)) continue;
            const Transform* at = world.tryGet<Transform>(mob);
            if (at == nullptr) continue;
            const Body* body = world.tryGet<Body>(mob);
            const double reach = honeyed.radius + (body != nullptr ? body->radius : 0.0);
            if (distanceSq(at->position, honeyed.position) >= reach * reach) continue;
            if (!canDamage(world, mob, honeyed.player)) continue;
            Afflictions& lured = world.ensure<Afflictions>(poolOwner(world, mob));
            // Two honeys do not tug one mob back and forth: the first keeps it
            // until its lure runs out or its flower is gone.
            if (lured.luredBy != honeyed.player && lured.luredBy != NULL_ENTITY &&
                nowMillis < lured.luredUntilMillis && isStanding(world, lured.luredBy)) {
                continue;
            }
            lured.luredBy = honeyed.player;
            lured.luredUntilMillis = nowMillis + kHoneyLureMillis;
        }
    }
}

// Gather the contact.
// Time O(archetypes + chunks * rows), space O(1).
void CombatSystem::gatherContact(World& world, const ContentRegistry& content) {
    // A chunk at a time: what kind of body a row is -- mob, NPC, pet, flower,
    // ring seed -- and which optional parts it can have are facts about its
    // archetype, so they are asked once per chunk instead of once per body.
    // Collect the matching entries.
    // Callback time O(rows), space O(1) (amortized).
    queries_->contact.chunks([&](std::size_t rows, const Entity* entities, ContactDamage* contacts,
                                 Transform* transforms, Body* bodies) {
        const Entity first = entities[0];
        const bool isMobBody = world.has<MobTag>(first);
        const bool isNpcBody = world.has<NpcTag>(first);
        const bool isPet = world.has<Pet>(first);
        const bool isPlayerBody = world.has<PlayerTag>(first);
        const bool hasSeed = world.has<MobRingPetal>(first);
        const bool hasType = world.has<MobType>(first);
        const bool hasNpc = world.has<Npc>(first);
        const bool hasModifiers = world.has<PlayerModifiers>(first);
        const bool hasUndead = world.has<Undead>(first);
        for (std::size_t row = 0; row < rows; ++row) {
            const Entity e = entities[row];
            const ContactDamage& contact = contacts[row];
            const Transform& transform = transforms[row];
            const Body& body = bodies[row];
            MeleeSource source;
            source.attacker = e;
            source.position = transform.position;
            source.realm = transform.realm;
            source.radius = body.radius;
            source.damage = contact.amount;
            source.hitIntervalMillis = contact.intervalMillis;
            source.isMobBody = isMobBody;
            source.isNpcBody = isNpcBody;
            source.isPet = isPet;
            source.isPlayerBody = isPlayerBody;
            source.givesWay = source.isMobBody && !anchoredAgainstKnockback(world, content, e);
            // A seed of a mob's ring is a piece of that mob's body, so it hits
            // like one: the same bounce off the flower (bounceOffMob), and the
            // one-contact-per-tick rule shared with the hull, so an animal wearing
            // ten of them still only touches a flower once a tick. It brings the
            // ring PETAL's own riders along, resolved at spawn -- a dandelion's
            // seed head locks healing exactly as its loose seeds do.
            if (const MobRingPetal* seed = hasSeed ? world.tryGet<MobRingPetal>(e) : nullptr) {
                source.isMobRing = true;
                source.noHealDurationMillis = seed->noHealDurationMillis;
            }
            // A mob's contact bounces a flower gardn's way (bounceOffMob), which
            // resolveMelee applies itself; no knockback stat rides on it.
            source.knockback = 0.0;

            // The creature this body is, and at what tier: a mob's own, or the one
            // an NPC wears -- whose touch carries everything its mob's does.
            std::uint16_t configIndex = kInvalidIndex;
            Rarity rarity = Rarity::Common;
            if (const MobType* type = hasType ? world.tryGet<MobType>(e) : nullptr) {
                configIndex = type->configIndex;
                rarity = type->rarity;
            } else if (const Npc* npc = hasNpc ? world.tryGet<Npc>(e) : nullptr) {
                configIndex = npc->configIndex;
                rarity = npc->rarity;
            }
            if (configIndex != kInvalidIndex) {
                const MobConfig& config = content.mob(configIndex);
                const MobStats stats =
                    hasType && rarity == Rarity::Universal && world.has<UniversalEvent>(e)
                        ? content.universalMobStats(configIndex)
                        : content.mobStats(configIndex, rarity, scalingIn(transform.realm));
                source.poisonPerSecond = stats.poisonPerSecond * universalBodyPhaseScale(world, e);
                source.poisonDurationMillis = stats.poisonDurationMillis;
                source.rarity = rarity;
                source.glitchInfecting = config.glitchInfecting;
                // Wild only: a pet's velocity is published raw by its own pass,
                // which would drop the recoil on the next tick anyway.
                source.gardnRecoil = source.isMobBody && !source.isPet && stats.gardnMotion;
                source.yieldsToFlower = source.givesWay && config.gardnChain;
                if (config.lightning.present && config.lightning.onContact) {
                    // Past the BODY. A flower touching this mob has its centre a
                    // whole body radius away, so a reach measured from the centre
                    // stops reaching the very thing that triggered it as soon as
                    // the mob is bigger than the reach -- which an ultra firefly
                    // is. See LightningSpec::radius.
                    source.lightningRadius = body.radius + config.lightning.radius;
                    source.lightningDamage =
                        lightningDamageOf(config, stats) *
                        universalBodyPhaseScale(world, e, config.lightning.damage <= 0.0);
                    source.lightningCooldownMillis = lightningCooldownOf(config);
                }
            }
            if (const PlayerModifiers* modifiers =
                    hasModifiers ? world.tryGet<PlayerModifiers>(e) : nullptr) {
                source.damage *= modifiers->damageScale;
            }
            // An Undead flower's body hits for what its bandage leaves of it.
            if (const Undead* undead = hasUndead ? world.tryGet<Undead>(e) : nullptr) {
                source.damage *= undead->bodyDamageScale;
            }
            // recalculatePlayerStats() stores the flower's body damage ROUNDED and
            // every contact hit deals exactly that integer, so a level-10 flower
            // with the rare Damage talent hits for 44 rather than 44.4 and a mob
            // sitting on an exact health boundary dies on the same hit it dies on
            // in the reference. Mob contact damage is unrounded on both sides.
            if (source.isPlayerBody) source.damage = std::round(source.damage);
            // A body that does nothing on contact is not gathered -- but a shock IS
            // something it does, so a mob whose whole weapon is the strike still
            // reaches resolveMelee rather than being dropped for dealing no bump.
            if (source.damage <= 0.0 && source.poisonPerSecond <= 0.0 &&
                source.lightningRadius <= 0.0) {
                continue;
            }
            melee_.push_back(source);
        }
    });
}

// Check the stands alone.
// Time O(entities + flowers), space O(1) (amortized).
bool CombatSystem::standsAlone(World& world, Entity flower) {
    for (const auto& [entity, alone] : standsAlone_) {
        if (entity == flower) return alone;
    }
    bool alone = true;
    if (const Transform* at = world.tryGet<Transform>(flower)) {
        // Half the flower's own view, per axis; the edge of it counts.
        const PlayerLocation* location = world.tryGet<PlayerLocation>(flower);
        const Vec2 view =
            location != nullptr ? location->viewport : Vec2{kViewportWidth, kViewportHeight};
        const double halfWidth = view.x * 0.5;
        const double halfHeight = view.y * 0.5;
        // Process each flower.
        // Callback time O(1), space O(1).
        queries_->flowers.each([&](Entity other, PlayerTag&, Transform& there) {
            if (!alone || other == flower || there.realm != at->realm) return;
            if (!isStanding(world, other) || oneConnection(world, flower, other)) return;
            if (std::abs(there.position.x - at->position.x) > halfWidth ||
                std::abs(there.position.y - at->position.y) > halfHeight) {
                return;
            }
            alone = false;
        });
    }
    standsAlone_.emplace_back(flower, alone);
    return alone;
}

// Gather the petals.
// Time O(entities + petals + T), space O(S).
void CombatSystem::gatherPetals(World& world, const ContentRegistry& content, double nowMillis) {
    standsAlone_.clear();
    // Collect matching petals.
    // Callback time O(entities + flowers + items * bytes), space O(bytes) (amortized).
    queries_->petals.each([&](Entity e, PetalInstance& petal, Transform& transform, Body& body) {
        // A petal swings for a flower. One whose flower is gone is debris
        // (see GameServer::destroyBody), and one at zero health has been
        // spent -- fired, or broken this tick -- and is waiting to be cleared:
        // neither touches anything. An unbreakable petal has no Health at all.
        if (!world.isAlive(petal.owner)) return;
        if (const Health* health = world.tryGet<Health>(e); health && health->current <= 0.0) return;
        const PetalConfig& config = content.petal(petal.configIndex);
        if (config.noPhysics) return; // a pure modifier has no body to hit with
        // On its flower's ladders: the Rift's in the Custom mode.
        const PetalStats& stats = content.petalStats(petal.configIndex, petal.rarity, petal.scaling);
        if (!petalCanSwing(config, stats)) return;
        // A loose petal swings at mobs only if it has DAMAGE to swing with --
        // the moon and Bramble do, wax does not. Knockback alone is not enough: wax's
        // default 5 would make it a "zero swing" against every mob pressed
        // flush against it, shoving each one on every tick of contact.
        const bool loose = world.has<LoosePetal>(e);
        if (loose && stats.damage <= 0.0 && !config.damageFromMobBody) return;

        MeleeSource source;
        source.attacker = e;
        source.position = transform.position;
        source.realm = transform.realm;
        source.radius = body.radius;
        source.damage = stats.damage * petal.gamblingDamageScale;
        source.damageFromMobBody = config.damageFromMobBody;
        source.hitIntervalMillis = stats.damageIntervalMillis;
        source.hitIntervalPerVictim = config.damageCooldownPerMob;
        source.knockback = stats.knockback;
        source.rarityShove = config.mechanics.rarityShove;
        source.poisonPerSecond = stats.poisonPerSecond;
        source.poisonDurationMillis = stats.poisonDurationMillis;
        source.slowFactor = stats.slowFactor;
        source.slowDurationMillis = stats.slowDurationMillis;
        source.noHealDurationMillis = stats.noHealDurationMillis;
        source.extraPoisonMillis = stats.extraPoisonMillis;
        source.spentOnHit = petalSpentOnHit(config);
        source.armorReduction = stats.armorReduction;
        source.critDamage = stats.critDamage;
        source.lifesteal = stats.lifesteal;
        source.owner = petal.owner;
        source.rarity = petal.rarity;
        source.isPetal = true;
        source.reflectionSpeedMultiplier = stats.reflectionSpeedMultiplier;
        source.reflectionDamageMultiplier =
            config.projectileReflection.present ? stats.reflectionDamageMultiplier : 1.0;
        source.reflectionBodyMultiplier =
            config.projectileReflection.present ? stats.reflectionBodyMultiplier : 1.0;
        source.reflectionDamageCap =
            config.projectileReflection.present ? stats.reflectionDamageCap : 0.0;
        source.isLoose = loose;
        source.hitKind = petalHitKind(content, petal.configIndex);
        source.fromJelly = config.mechanics.rarityShove;
        source.fromHoney = config.mechanics.lureRadius > 0;
        source.elemental = config.elementalHit();
        // A shooter touching with a petal it has not shot. One that deals
        // nothing that way must not set off a reaction either.
        source.damage *= config.unshotDamage;
        if (config.unshotDamage <= 0.0) source.elemental = {};
        // A tomato hits harder the longer it has been out; a reload starts it
        // over, since the reload is a new petal.
        if (petalGrowsOverTime(config)) {
            source.damage *= config.mechanics.damageGrowth(nowMillis - petal.spawnedAtMillis);
        }
        source.shotDamageScale = config.mechanics.shotDamageScale;
        if (petalRollsDice(config)) {
            const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(petal.owner);
            const double luck = modifiers != nullptr ? modifiers->luck : kNeutralSpawnLuck;
            // The Luck talent is dice-only, so it is added here rather than
            // to PlayerModifiers::luck, which spawns and drops also read.
            const PlayerSkillTree* tree = world.tryGet<PlayerSkillTree>(petal.owner);
            const double talentLuck = tree != nullptr ? tree->skills.diceLuckBonus() : 0.0;
            source.diceChance = config.mechanics.critChance + config.mechanics.critChancePerLuck *
                                    (std::max(0.0, luck - kNeutralSpawnLuck) + talentLuck);
            source.diceMultiplier = config.mechanics.critMultiplier;
        }
        if (petalHitsHarderAlone(config) && standsAlone(world, petal.owner)) {
            source.damage *= config.mechanics.aloneDamageScale;
        }
        if (petalInvertsCpp(config)) {
            source.convertsFrom = content.mobIndex(kCppMobId);
            source.convertsInto = content.mobIndex(kCMinusMobId);
        }
        if (petalDividesMobs(config)) source.dividesInto = dividerPieces(petal.rarity);
        if (!config.bonusMobGroup.empty()) {
            source.bonusGroup = content.mobGroupIndex(config.bonusMobGroup);
            source.bonusGroupScale = config.bonusMobGroupDamage;
        }
        // A triangle hits harder for every other one its flower wears.
        if (petalStacksWithCopies(config)) {
            if (const Loadout* loadout = world.tryGet<Loadout>(petal.owner)) {
                source.damage *=
                    config.mechanics.copyMultiplier(equippedCopiesOf(content, *loadout, petal.configIndex));
            }
        }
        // The flower's damage bonus is a property of the flower, not of the
        // petal entity, so it is read here rather than baked in at spawn --
        // swapping a damage petal in must affect the ring on the same tick.
        //
        // The PETAL curve, not the body one. getDamageMultiplier() puts
        // everything a petal does -- ring contact, a shot, a puff, a pulse --
        // on the steep effect table, where a body slam takes the gentle stat
        // table; sharing one factor costs a fully talented ring most of its
        // damage.
        //
        // A claw's bonus is petal damage too, and takes the same curve.
        if (const PlayerModifiers* modifiers = world.tryGet<PlayerModifiers>(petal.owner)) {
            source.damage *= modifiers->petalDamageScale;
            source.critDamage *= modifiers->petalDamageScale;
            // Poison takes the Poison talent and not the Damage one: the
            // rate is what the talent scales, the duration stays the petal's.
            source.poisonPerSecond *= modifiers->poisonScale;
        }
        melee_.push_back(source);
    });
}

// Resolve close-range hits.
// Time O(sources + cells + candidates + T), space O(peakCandidates + S) (totals across melee queries).
void CombatSystem::resolveMelee(World& world, const SpatialGrid& grid, const ContentRegistry& content,
                                double nowMillis) {
    for (const MeleeSource& source : melee_) {
        if (!world.isAlive(source.attacker) || world.has<Dead>(source.attacker)) continue;

        // The grid files each entity under every cell its own radius touches,
        // so a query at the attacker's radius already returns everything whose
        // circle could overlap; the exact test below is the one that decides.
        queryBodies(grid, source.realm, source.position, source.radius + kBroadphasePad, candidates_);
        // Resolved once per source, for the shots below: the answer canDamage()
        // would reach for every one of them. Only once a shot turns up, which
        // for most bodies is never; nothing in a combat phase destroys an
        // entity, so the answer is the same whenever it is asked.
        Entity sourcePlayer = NULL_ENTITY;
        bool sourcePlayerResolved = false;
        // Per shot group of this source's realm: 0 not yet asked, 1 none of
        // its shots can be damaged by this source, 2 some can. Cleared only
        // once a shot turns up, for the same reason.
        std::array<std::uint8_t, kMaxShotGroups> groupVerdicts{};
        bool ricochetHit = false;
        const auto* latch = source.isLoose ? world.tryGet<BrambleLatch>(source.attacker) : nullptr;
        const bool bramble = latch != nullptr;
        const Entity latchedTo = bramble ? latch->mob : NULL_ENTITY;
        for (const Entity victim : candidates_) {
            if (ricochetHit) break;
            if (victim == source.attacker) continue;
            if (bramble) {
                if (latchedTo != NULL_ENTITY && victim != latchedTo) continue;
                if (!world.has<MobTag>(victim) || world.has<Pet>(victim)) continue;
            }
            // A shot is judged off the filing table before anything is looked
            // up, because a cloud of them is most of what a body standing in
            // one finds. Both tests are the ones below, reached sooner: nothing
            // this loop does to a shot happens before canHit(), which refuses
            // a shot answerable to the attacker's own flower, and a shot's
            // reach carries none of the pet or NPC allowances.
            if (const FiledShot* shot = filedShot(victim)) {
                if (!sourcePlayerResolved) {
                    sourcePlayer = creditedPlayer(world, source.attacker);
                    sourcePlayerResolved = true;
                }
                if (sourcePlayer != NULL_ENTITY && shot->player == sourcePlayer) continue;
                const double reach = source.radius + shot->radius;
                if ((shot->position - source.position).lengthSq() > reach * reach) continue;
                // Another flower's shots on this flower's side -- a ring
                // standing in a friend's volley -- are refused by canHit()
                // every one, and nothing below acts on a shot before it: asked
                // once per group instead of once per shot. Only for a flower's
                // things, because a wild mob can damage players' shots and
                // asking would only cost the sides.
                if (sourcePlayer != NULL_ENTITY && shot->group != kNoShotGroup &&
                    !shotRealms_[shot->realm].crowded) {
                    std::uint8_t& verdict = groupVerdicts[shot->group];
                    if (verdict == 0) {
                        verdict = canDamageShotGroup(world, source.attacker, shot->realm, shot->group)
                                      ? 2
                                      : 1;
                    }
                    if (verdict == 1) continue;
                }
            }
            // The same widest-reach rejection as below, read off the circle the
            // grid filed this body as -- one dense load rather than the
            // entity's components -- for every body nothing in this phase has
            // moved since, whose filed circle is exactly its Transform and Body.
            if (const SpatialGrid::FiledCircle* filed = grid.filedCircle(victim);
                filed != nullptr && !movedThisPhase(victim)) {
                const double radii = source.radius + filed->radius;
                if (radii >= 0.0) {
                    const double widest = radii + kMobCollisionBuffer + kNpcTouchSlack;
                    if ((filed->position - source.position).lengthSq() > widest * widest) continue;
                }
            }
            // A pair canDamage() refuses on sides alone -- a petal against the
            // rest of its own ring, a wild mob against the mob it is piled on --
            // is nearly every pair that gets this far, and canHit() would only
            // turn each one away after the lookups below. Skipped here only
            // where nothing below acts before canHit(): never for a flower
            // victim (the PvP gate, the mob bump) and never for a firefly pet,
            // which discharges on contact first.
            if (!(source.isPet && source.lightningRadius > 0.0) &&
                phaseCredit(world, victim) != victim &&
                phaseSidesRefuse(world, source.attacker, victim)) {
                continue;
            }
            const auto [transform, body] = world.tryGetPair<Transform, Body>(victim);
            if (transform == nullptr || body == nullptr) continue;

            // Out of every reach this pair could be given -- the widest below
            // is the pet gap plus the NPC slack -- before anything asks what
            // kind of pair it is. Most candidates a cell hands back are
            // nowhere near the source, and each of those questions is a
            // lookup. Nothing above the exact test below acts on a victim out
            // of its reach: resolvePetalPvp measures the plain sum of the radii.
            // Only for a sum of radii that is not negative, which is where
            // squaring the widest reach keeps it the widest.
            //
            // A petal meets a mob where the grid filed it, not where this phase
            // has since put it. The ring was laid against that position -- an
            // attracted petal's centre sits right on the mob's edge -- and
            // bodies go first: a flower pinned to a wall throws the mob back
            // (bounceOffMob), which every tick took it out from under the
            // petals between the two before they swung.
            Vec2 victimAt = transform->position;
            if (source.isPetal && movedThisPhase(victim) && world.has<MobTag>(victim)) {
                if (const SpatialGrid::FiledCircle* filed = grid.filedCircle(victim)) {
                    victimAt = filed->position;
                }
            }
            const Vec2 offset = victimAt - source.position;
            const double radii = source.radius + body->radius;
            if (radii >= 0.0) {
                const double widest = radii + kMobCollisionBuffer + kNpcTouchSlack;
                if (offset.lengthSq() > widest * widest) continue;
            }

            // A petal only ever bleeds inside its OWN hit block, below. The
            // reference has no mob-vs-petal collision at all, so letting a mob
            // body melee the ring as well would charge the exchange twice.
            // A MOB's ring seed is not a PetalInstance and is deliberately
            // not covered by this: it is a body, and bodies collide.
            //
            // A LOOSE petal is the exception, because it has no hit block of
            // its own to bleed in -- wax swings at nothing, and the moon's
            // swings pay no recoil (see below): a mob's body bites it instead,
            // at the mob's contact damage and on the mob's own contact
            // interval. That is the only thing that ever wears one down.
            const bool looseVictim = world.has<LoosePetal>(victim);
            if (!source.isPetal && world.has<PetalInstance>(victim) &&
                !(looseVictim && (source.isMobBody || source.isMobRing || source.isNpcBody))) {
                continue;
            }

            // The moon is a hazard to mobs, not a duelling weapon: a flower
            // walking into one is shoved by the movement pass and nothing else.
            if (source.isLoose && world.has<PlayerTag>(victim)) continue;

            if (source.isPetal && world.has<PlayerTag>(victim)) {
                // Flower vs flower is a wholly separate collision in the
                // reference -- applyPvpDamage() has exactly one caller, and it
                // is the petal loop -- with its own gate, its own throttle and
                // its own cost to the petal.
                resolvePetalPvp(world, source, victim, transform->position, body->radius, nowMillis);
                continue;
            }
            // A flower's body never hurts another flower, whatever side the
            // two are on: resolvePlayerMobContact walks the ENEMY grid, so
            // another flower is not a candidate for it in the first place.
            if (source.isPlayerBody && world.has<PlayerTag>(victim)) continue;

            // A pet and a wild mob meet in the separation kernel's contact
            // list, which is built with the same gap the kernel keeps between
            // bodies rather than at exact circle overlap.
            //
            // A pet on a hostile NPC -- the target dummies -- counts as the
            // same pair. Without it a pet bit a dummy on the body's 500 ms
            // window instead of every tick, and the dummy read a fifteenth of
            // what the same pet deals to a mob. canHit still turns away the
            // friendly NPCs.
            // And a hostile NPC biting a pet: the movement pass holds a pet
            // off an NPC at the radii plus half the buffer, so the NPC needs
            // the same reach the pet has the other way round or a pet would
            // bite a target dummy forever and never be bitten back.
            const bool petPair = (source.isMobBody &&
                                  ((world.has<MobTag>(victim) &&
                                    (source.isPet != world.has<Pet>(victim) ||
                                     eggWarPair(world, source.attacker, victim))) ||
                                   (source.isPet && world.has<NpcTag>(victim)))) ||
                                 (source.isNpcBody && world.has<Pet>(victim));

            // A flower and an NPC meet flush, never overlapping: the flower
            // was put back out against the NPC's skin before this pass ran,
            // so touching is measured with kNpcTouchSlack on top. Either way
            // round -- the NPC's bite and the flower's body slam alike.
            // A mob and a loose petal get the slack too: the movement pass
            // eases them apart, and a pair that has stopped pressing settles
            // against each other's skin rather than inside it.
            const bool flushPair = (source.isNpcBody && world.has<PlayerTag>(victim)) ||
                                   (source.isPlayerBody && world.has<NpcTag>(victim)) ||
                                   (looseVictim && !source.isPetal) || source.isLoose;

            // An independent ally meets enemies at the same separation gap
            // as a pet, but keeps its normal contact damage interval.
            const bool buffered =
                petPair || (source.isMobBody && world.has<MobTag>(victim) &&
                            onPlayerTeam(world, source.attacker) != onPlayerTeam(world, victim));
            const double reach = source.radius + body->radius + (buffered ? kMobCollisionBuffer : 0.0) +
                                 (flushPair ? kNpcTouchSlack : 0.0);
            if (offset.lengthSq() > reach * reach) continue;

            // A summoned firefly discharges on the tick its body reaches a wild
            // mob, as a wild one does on reaching a flower -- above the body's
            // own hit, for the reason given there.
            if (petPair && source.isPet && source.lightningRadius > 0.0) {
                dischargeOnContact(world, grid, source, nowMillis);
            }

            // A TypeScript mob bump is independent of damage: it still lands
            // during respawn invulnerability, is not throttled by the damage
            // cooldown, and occurs before a lethal hit is handled. A hostile
            // NPC's body bumps exactly as its mob's does.
            const bool mobTouchesPlayer = (source.isMobBody || source.isMobRing || source.isNpcBody) &&
                                          world.has<PlayerTag>(victim) && !world.has<Dead>(victim) &&
                                          world.has<Health>(victim) &&
                                          canDamage(world, source.attacker, victim);
            if (mobTouchesPlayer) {
                // A pile of mobs can shove a flower only once per tick. Bounce
                // the flower first, while both velocities still reflect impact.
                const bool firstBump = mobContactedPlayers_.insert(victim).second;
                if (firstBump) {
                    markMoved(victim);
                    if (source.givesWay) markMoved(source.attacker);
                    bounceOffMob(world, terrain, victim, source.attacker, source.givesWay, offset,
                                 source.radius + body->radius - offset.length());
                }
                // Every mob touching the flower recoils, the one-bump rule
                // notwithstanding: that rule stops a pile stacking shoves on
                // the FLOWER, and each mob in the pile still hit it.
                // On the contact pace (kContactPacePerSecond): it is gardn's
                // kick per 20 Hz tick of contact, and a mob still overlapping
                // on the next tick of a faster server would otherwise take it
                // again.
                if (source.gardnRecoil && paceClock_.bites() > 0) {
                    recoilOffFlower(world, source.attacker, victim, offset);
                }
                if (source.yieldsToFlower) {
                    markMoved(source.attacker);
                    yieldToFlower(world, terrain, source.attacker, victim, offset,
                                  source.radius + body->radius - offset.length());
                }
                if (!firstBump) continue;
                if (source.glitchInfecting) markGlitched(world, victim);

                // A firefly discharges on the tick its body reaches a flower.
                //
                // Here, ABOVE the body's own hit, on purpose. Both land on the
                // same flower on the same tick and the first of them opens the
                // post-hit window that refuses the second, so whichever
                // goes first is the one the player feels -- and a firefly whose
                // shock is silently eaten by its own bump is a firefly that
                // never shocks anybody.
                //
                // Nothing about being HIT reaches this block: a petal landing
                // on the firefly is the other direction through resolveMelee
                // and throws nothing, which is the whole difference between a
                // firefly and a thorn.
                if (source.lightningRadius > 0.0) {
                    dischargeOnContact(world, grid, source, nowMillis);
                }
            }

            if (const auto* petal = world.tryGet<PetalInstance>(source.attacker)) {
                if (!petal->ricochet.allowsHit(victim, nowMillis)) continue;
            }
            // Contact runs before flight. An incoming shot already touching
            // the mirror must turn here, before the petal's ordinary swing
            // can destroy it or movement can carry it through the ring.
            if (source.reflectionSpeedMultiplier > 0.0 &&
                reflectProjectile(world, source.attacker, victim, source.reflectionSpeedMultiplier,
                                  source.reflectionDamageMultiplier, source.reflectionDamageCap,
                                  transform->position, false)) {
                break; // the mirror is now reloading
            }

            // Almost nothing is throttled in the reference, and the throttle
            // that survives is not keyed the way a hit ledger usually is.
            //
            // Mob body contact is paced by the victim's own post-hit
            // window and by nothing else; pet/wild contact by nothing at all;
            // a flower's body by nothing. Only a petal whose config names a
            // `damageCooldown` waits, and that wait is keyed on the petal
            // INSTANCE with no victim in the key -- one infinity lands one
            // hit per window however many mobs it is sitting on -- unless it
            // also names `damageCooldownPerMob`: glass hits each mob it
            // touches once a window, every one of a clump on the same tick.
            const double interval =
                (mobTouchesPlayer || petPair) ? 0.0 : std::max(0.0, source.hitIntervalMillis);
            // Unthrottled contact bites on the contact clock, not on every
            // tick (kContactBitesPerSecond), so neither the damage a second
            // nor what a petal pays back for it moves with the tick rate: as
            // many whole bites as the clock owes this tick, each at its own
            // time, so the victim's post-hit window judges each where it fell.
            // A throttled source is paced in milliseconds already, and swings
            // once a tick at most.
            const int bites = interval > 0.0 ? 1 : contactClock_.bites();
            bool finishAfterVictim = false;
            for (int bite = 0; bite < bites; ++bite) {
                // Where in the tick this bite fell. It times the hit itself --
                // the victim's shield, the window the hit opens, the dodge --
                // and nothing else: riders, ledgers and the ricochet keep the
                // tick's own time, which every cooldown they answer to was
                // judged at.
                const double biteMillis =
                    interval > 0.0 ? nowMillis : nowMillis - contactClock_.agoMillis(bite);
                // A petal its last bite broke bites no more.
                if (bite > 0 && (!world.isAlive(source.attacker) || world.has<Dead>(source.attacker))) {
                    break;
                }
                if (!canHit(world, victim, source.attacker, biteMillis)) continue;
                const bool perVictim = !source.isPetal || source.hitIntervalPerVictim;
                // Read, do not create: an attacker that has never landed a hit
                // should not pay an archetype move just for being near something.
                const HitCooldowns* armed =
                    interval > 0.0 ? world.tryGet<HitCooldowns>(source.attacker) : nullptr;
                if (armed != nullptr &&
                    !(perVictim ? armed->ready(victim, nowMillis) : armed->globalReady(nowMillis))) {
                    continue;
                }

                // A claw's bonus is decided here, per victim, off the health the
                // victim has BEFORE this hit.
                const bool copiesBody = source.damageFromMobBody &&
                                        (world.has<MobTag>(victim) || world.has<NpcTag>(victim));
                // Prism returns the same rarity-dependent share of a body's
                // damage as of a projectile's, before normal target defences.
                double swing =
                    copiesBody ? mirroredBodyDamage(world, victim) * source.reflectionDamageMultiplier
                               : swingDamage(world, source.damage, source.critDamage, victim);
                // ...and no more than the Prism's damage cap for its tier.
                if (copiesBody && source.reflectionDamageCap > 0.0) {
                    swing = std::min(swing, source.reflectionDamageCap);
                }
                // The first Icosahedron hit keeps its normal damage; each bounce
                // retains 75% of the previous hit, using the petal's current stats.
                if (const auto* petal = world.tryGet<PetalInstance>(source.attacker)) {
                    if (petal->ricochet.enabled && petal->ricochet.active) {
                        swing *= std::pow(0.75, petal->ricochet.hits);
                    }
                }
                // A plank's 20x, against the things that are not bodies: a shot,
                // a petal, a seat on a mob's ring.
                if (source.shotDamageScale != 1.0 &&
                    (world.has<ProjectileTag>(victim) || world.has<PetalInstance>(victim) ||
                     world.has<MobRingPetal>(victim))) {
                    // Universal encounter ammunition resists Plank's shred
                    // bonus. Apex guardians fire ordinary Apex ammunition.
                    const bool universalShot =
                        world.has<Projectile>(victim) && world.has<UniversalAttack>(victim);
                    if (!universalShot) swing *= source.shotDamageScale;
                }
                // A disc's cut, on the one kind of hit it is for: a body colliding
                // with the flower. florr's "mobs and flowers" -- but no flower's
                // body hurts another here (see above), so a mob, a seat on its
                // ring or a hostile NPC is every collision there is. A petal, a
                // shot, a field or a shock goes past it whole.
                if (mobTouchesPlayer) swing *= collisionDamageTakenScale(world, victim);
                // A paperclip's bonus, on a mob of the group it is for.
                if (source.bonusGroup != kInvalidIndex) {
                    if (const MobType* type = world.tryGet<MobType>(victim)) {
                        const auto& groups = content.mob(type->configIndex).groups;
                        // Check the entry against the requested group and bonus group.
                        // Callback time O(1), space O(1).
                        if (std::any_of(groups.begin(), groups.end(), [&](const MobGroupMember& m) {
                                return m.group == source.bonusGroup;
                            })) {
                            swing *= source.bonusGroupScale;
                        }
                    }
                }
                // Before the dice and the glitch roll, which a second exchange
                // (kPetalContactExchanges, below) rolls afresh.
                const double steadySwing = swing;
                swing = rollDiceDamage(swing, source.diceChance, source.diceMultiplier);
                if (source.hitKind == DamageKind::Glitch) swing = rollGlitchDamage(swing);
                DamageResult hit = applyDamage(world, victim, source.attacker, swing, biteMillis,
                                               source.hitKind, source.elemental);
                // A swing of NOTHING is still a swing. canHit() has already vouched
                // for this victim one line above -- alive, not a corpse, not
                // invulnerable, on the other side -- so the only refusal
                // applyDamage can add here is a damage figure of zero, and several
                // petals carry one deliberately: iris and blue_iris are pure
                // poison, bubble and bomb pure utility. The reference never looks
                // at the number; it applies every rider and charges the petal its
                // own health BELOW damageMob(), so a zero-damage petal poisons,
                // shoves and wears out exactly like any other. Read as a refusal,
                // those four petals landed nothing at all and never broke.
                //
                // It can still MISS. applyDamage refuses a zero before it rolls
                // evasion, so the roll for one is made here -- an iris is an attack
                // like any other, and a fly that could not side-step the one petal
                // that needs no damage to kill it would not be evasive at all.
                const bool zeroSwing = source.isPetal && swing == 0.0;
                if (zeroSwing && hit.refused && rollDodge(world, victim, biteMillis, source.hitKind)) {
                    hit.dodged = true;
                }
                // A miss lands nothing, costs the petal nothing -- it touched
                // nothing -- and still spends the pacing below, as a swing does.
                const bool landed = !hit.dodged && (!hit.refused || zeroSwing);
                // Petal knockback is set after the hit using its own stat and the
                // victim's mass, exactly like playerState.ts. Mob contact already
                // bounced the flower above (bounceOffMob).
                //
                // Every rider sits BELOW the reference's already-dead `continue`
                // and inside its not-invulnerable branch, so a refused hit lands
                // none of them: it credits the ledger and nothing else.
                if (landed && !hit.killed) {
                    const MobType* victimType =
                        source.fromJelly ? world.tryGet<MobType>(victim) : nullptr;
                    const bool apexIgnoresJelly =
                        victimType != nullptr && victimType->rarity == Rarity::Apex;
                    if (source.isPetal && !apexIgnoresJelly) {
                        double shove = source.knockback;
                        if (source.rarityShove && world.has<MobTag>(victim)) {
                            // A jelly moves a mob a set distance: its own tier's
                            // reach for anything at or below it, a third of that a
                            // tier up and a ninth two up. A heavier mob type than
                            // its tier's usual body goes proportionally less far.
                            // applyKnockback divides by mass, so it is put back.
                            const Rarity mobRarity = rarityOf(world, victim);
                            const double mass = bodyMass(world.tryGet<Body>(victim));
                            const double usual = bodyMassForRadius(
                                kMobBaseRadius * kMobSizeScale[static_cast<std::size_t>(
                                                     ladderIndex(mobRarity))]);
                            shove = jellyMobShove(source.rarity) *
                                    stallPower(source.rarity, mobRarity) *
                                    std::min(1.0, usual / mass) * mass;
                        }
                        applyKnockback(world, victim, offset, shove);
                    }
                    applyPoison(world, victim, source.attacker, source.poisonPerSecond,
                                source.poisonDurationMillis, nowMillis, source.elemental);
                    // After the bite above, so a petal carrying both stretches
                    // its own poison too.
                    applyExtraPoison(world, victim, source.attacker, source.extraPoisonMillis,
                                     nowMillis);
                    // Honey lures instead of slowing, and by being out, not by
                    // hitting: see lureToHoney.
                    if (!source.fromHoney) {
                        applySlow(world, victim, source.slowFactor, source.slowDurationMillis,
                                  source.rarity, nowMillis);
                    }
                    applyNoHeal(world, victim, source.noHealDurationMillis, nowMillis);
                    // A rider like the other two, and for the same reason it has to
                    // be: armour can absorb a bur's own damage whole, and a strip
                    // that only landed when the damage did would be a petal that
                    // cannot counter the one thing it exists to counter. `landed`
                    // covers that -- a swing of nothing is still a swing.
                    applyArmorShred(world, victim, source.armorReduction, nowMillis);
                }

                // A yin yang turns a C++ it lands on into a C--. Queued, never
                // done here: the swap destroys this victim and creates another
                // while this loop is still walking the broadphase's answer. Not
                // a pet, whose owner and slot the spawner knows nothing of; not
                // a killing blow, which leaves a corpse and its loot instead.
                if (landed && !hit.killed && source.convertsFrom != kInvalidIndex &&
                    source.convertsInto != kInvalidIndex && !world.has<Pet>(victim)) {
                    const MobType* type = world.tryGet<MobType>(victim);
                    const bool queued =
                        std::any_of(conversions_.begin(), conversions_.end(),
                                    // Check the entry against the requested mob.
                                    // Callback time O(1), space O(1).
                                    [&](const MobConversion& c) { return c.mob == victim; });
                    if (type != nullptr && type->configIndex == source.convertsFrom && !queued) {
                        conversions_.push_back({victim, source.convertsInto});
                    }
                }

                // A divider splits what it lands on, up to its own tier: queued for
                // the same reason, and a miss divides nothing. The spawner refuses
                // whatever cannot come apart, and the petal breaks only on what does.
                if (landed && !hit.killed && source.dividesInto > 0 && world.has<MobTag>(victim) &&
                    !world.has<Pet>(victim) && !world.has<DividedMob>(victim)) {
                    const MobType* type = world.tryGet<MobType>(victim);
                    const auto* petal = world.tryGet<PetalInstance>(source.attacker);
                    if (type != nullptr && petal != nullptr &&
                        dividerReaches(source.rarity, type->rarity)) {
                        divisions_.push_back(
                            {victim, source.dividesInto, source.attacker, source.owner, petal->slot});
                    }
                }

                // Fang: the flower drinks a fraction of what the hit actually took
                // off -- the health bar's loss, not the swing, so armour and
                // overkill cost it exactly what they cost the hit. A killing blow
                // still took something, and still feeds.
                if (source.lifesteal > 0.0 && hit.applied > 0.0) {
                    stealLife(world, source.owner, hit.applied * source.lifesteal, nowMillis);
                }

                // Keep all of this tick's bites on the first mob Bramble actually
                // hit. A dodge leaves the trap free to catch another. Damage may
                // have moved the petal's row, so fetch the latch again.
                if (bramble && landed) {
                    finishAfterVictim = true;
                    if (!hit.killed && latchedTo == NULL_ENTITY) {
                        auto& caught = world.get<BrambleLatch>(source.attacker);
                        caught.mob = victim;
                        caught.direction = offset.lengthSq() > 1e-12 ? (-offset).normalized()
                                                                     : Vec2{1.0, 0.0};
                    }
                }

                // Record the bounce only after a real hit, and re-fetch after damage
                // may have moved an ECS row. Clearing the target prevents a second
                // hit in this same candidate loop (or on a previously visited mob).
                if (landed && source.isPetal && world.has<MobTag>(victim)) {
                    if (auto* petal = world.tryGet<PetalInstance>(source.attacker)) {
                        petal->ricochet.landed(victim, nowMillis);
                        if (petal->ricochet.active && petal->ricochet.hits == 1) {
                            petal->ricochet.target = ricochetTarget(world, source.attacker, nowMillis);
                            petal->ricochet.protectSecondHit = petal->ricochet.target != NULL_ENTITY;
                        }
                        // Arming the next target now protects the first contact,
                        // but movement must get a tick before the next bounce lands.
                        ricochetHit = petal->ricochet.enabled && petal->ricochet.active;
                    }
                }

                // The petal pays for the hit out of its own health, at the mob's
                // full damage stat, in the same block and on the same tick as the
                // damage it dealt. This IS the reload cycle: a ring that hits
                // thirty times a second and never bleeds is unbreakable, and the
                // break/reload rhythm is most of what paces the fight.
                //
                // Exempt for a petal that names a `damageCooldown` -- glass and
                // infinity never break on contact. Recoil rather than Direct, but
                // a blow as far as armour goes: a bone shrugs off the part of the
                // bite its armour covers. The petal flashes for what it lost, and
                // carries no number: a petal is on neither of the reference's two
                // damage-report channels (see flashStruck).
                //
                // A hostile NPC charges it too, at its mob's damage: a dummy that
                // let a ring hit for free would flatter every build tested on it.
                // (A players'-side NPC never gets here -- canHit refused it.)
                //
                // Not a loose petal: the mobs it touches bite it already (the
                // looseVictim rule above), and charging the same contact twice
                // would halve the moon's life for nothing the player did.
                //
                // A privet pays everything it has left, so a mob with no bite --
                // or one it out-tiers -- cannot keep it out stretching the same
                // poison every tick. Its landing is the whole of its life.
                if (landed && source.isPetal && !source.isLoose && source.hitIntervalMillis <= 0.0 &&
                    (world.has<MobTag>(victim) || world.has<NpcTag>(victim))) {
                    double recoil = contactDamageOf(world, victim);
                    if (source.spentOnHit) {
                        if (const Health* own = world.tryGet<Health>(source.attacker)) {
                            recoil = std::max(recoil, own->current);
                        }
                    }
                    applyDamage(world, source.attacker, victim, recoil, biteMillis, DamageKind::Recoil);

                    // Contact runs at kPetalContactExchanges times the contact
                    // clock (kContactBitesPerSecond), not the tick: a
                    // petal that came through the exchange above trades again,
                    // straight away -- its damage for the mob's bite. One that
                    // broke on the first is untouched; one with the health for
                    // many hits lands them, and breaks, that much sooner. Damage
                    // only: the riders above (poison, slow, knockback) are
                    // refreshed by the first exchange and would only stack here.
                    // Not for a ricochet, whose bounce counts hits; a yin yang or
                    // divider, whose queued change wants the victim as it is; a
                    // claw, whose crit was decided off the health before the
                    // first; or a zero swing, which would only break sooner.
                    const bool exchangesAgain = !hit.killed && !zeroSwing && !source.spentOnHit &&
                                                !copiesBody && source.critDamage <= 0.0 &&
                                                source.convertsFrom == kInvalidIndex &&
                                                source.dividesInto <= 0;
                    const auto* ricochet = world.tryGet<PetalInstance>(source.attacker);
                    for (int exchange = 1; exchangesAgain && exchange < kPetalContactExchanges &&
                                           !(ricochet != nullptr && ricochet->ricochet.enabled);
                         ++exchange) {
                        if (!world.isAlive(source.attacker) || world.has<Dead>(source.attacker)) {
                            break;
                        }
                        if (!world.isAlive(victim) || world.has<Dead>(victim)) break;
                        if (!canHit(world, victim, source.attacker, biteMillis)) break;
                        double again = rollDiceDamage(steadySwing, source.diceChance, source.diceMultiplier);
                        if (source.hitKind == DamageKind::Glitch) again = rollGlitchDamage(again);
                        const DamageResult next =
                            applyDamage(world, victim, source.attacker, again, biteMillis,
                                        source.hitKind, source.elemental);
                        if (next.dodged || next.refused) break;
                        if (source.lifesteal > 0.0 && next.applied > 0.0) {
                            stealLife(world, source.owner, next.applied * source.lifesteal, nowMillis);
                        }
                        if (next.killed) break;
                        applyDamage(world, source.attacker, victim, contactDamageOf(world, victim),
                                    biteMillis, DamageKind::Recoil);
                    }
                }

                // Re-fetched, never cached across the calls above: adding Dead or
                // Knockback to the victim relocates archetype rows, and the
                // attacker's own row may be one of the ones that moved.
                if (interval > 0.0) {
                    HitCooldowns& cooldowns = world.ensure<HitCooldowns>(source.attacker);
                    if (!perVictim) cooldowns.armGlobal(nowMillis + interval);
                    // ready() above passed, so this only stamps -- into a spent
                    // slot where there is one, keeping a glass's list as short as
                    // the clump it is in.
                    else
                        (void)cooldowns.tryArm(victim, nowMillis, nowMillis + interval);
                }

                // The other half of the one-per-bite contact rule, for the
                // direction mobContactedPlayers_ cannot see.
                // resolvePlayerMobContact breaks out of its candidate loop on
                // the first LIVE mob it collides with, so a flower's body lands
                // one hit per bite however many mobs it is wedged between --
                // every bite of the tick on that one mob, as it would at a tick
                // a bite. A corpse it is also touching costs it nothing,
                // because that candidate is skipped rather than ending the
                // loop, which is what canHit() refusing above does.
                if (source.isPlayerBody && !hit.refused) finishAfterVictim = true;
                // A ricochet waits a tick for movement before its next bounce.
                if (ricochetHit) break;
            }
            if (finishAfterVictim) break;
        }
    }
}

// ---------------------------------------------------------------------------
// Lightning
// ---------------------------------------------------------------------------

// Strike the lightning.
// Time O(n + T), space O(items + S) (amortized).
void CombatSystem::strikeLightning(World& world, const SpatialGrid& grid, Entity source, Vec2 at,
                                   Realm realm, double radius, double damage, double nowMillis,
                                   int maxTargets) {
    if (radius <= 0.0 || !(damage > 0.0)) return;

    grid.query(realm, at, radius + kBroadphasePad, strikeCandidates_);
    strikeVictims_.clear();
    strikeArms_.clear();
    for (const Entity victim : strikeCandidates_) {
        if (victim == source) continue;
        // Stated outright rather than left to the faction rule: a wild mob's
        // shock is aimed at flowers and a pet's at wild mobs (strikesAt).
        // Washing over the mobs beside a wild one would turn a jellyfish shoal
        // into a mutual suicide pact, and canDamage() would not have stopped
        // that on its own -- it lets anything through whose side it cannot
        // resolve.
        if (!strikesAt(world, source, victim)) continue;
        const Transform* transform = world.tryGet<Transform>(victim);
        if (transform == nullptr || transform->realm != realm) continue;
        // Centres inside the disc. The stricter of the two rules a field could
        // use -- it does not add the victim's own radius -- so every arm drawn
        // ends on a flower that was certainly inside the flash.
        if (distanceSq(transform->position, at) > radius * radius) continue;
        // Asked here rather than left to applyDamage so that a teammate is not
        // given a bolt to look at. canHit() is deliberately NOT what is asked:
        // a flower inside its respawn window is still standing in the strike
        // and still gets an arm, and applyDamage refuses the damage on its own.
        if (!canDamage(world, source, victim)) continue;
        strikeVictims_.push_back(victim);
        strikeArms_.push_back(transform->position);
    }
    if (strikeVictims_.empty()) return;

    // A capped strike (the lightning petal, and the electric web) keeps only
    // the nearest maxTargets, so the bolts drawn and the flowers hit are the
    // same short list the petal's own strike would pick.
    if (maxTargets > 0 && static_cast<int>(strikeVictims_.size()) > maxTargets) {
        std::vector<int> order(strikeVictims_.size());
        for (int i = 0; i < static_cast<int>(order.size()); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](int a, int b) {
            return distanceSq(strikeArms_[a], at) < distanceSq(strikeArms_[b], at);
        });
        std::vector<Entity> keepV;
        std::vector<Vec2> keepA;
        keepV.reserve(maxTargets);
        keepA.reserve(maxTargets);
        for (int i = 0; i < maxTargets; ++i) {
            keepV.push_back(strikeVictims_[order[i]]);
            keepA.push_back(strikeArms_[order[i]]);
        }
        strikeVictims_.swap(keepV);
        strikeArms_.swap(keepA);
    }

    // Reported BEFORE the damage lands, and from positions read before it
    // lands: a strike can kill, replication drops a dead entity in the same
    // tick, and a bolt to the flower it just felled is exactly the bolt to
    // draw. This is why the arms ride the event instead of the client working
    // them out from its entity table.
    if (events_ != nullptr) {
        // The queue draws the nearest of them when there are more than fit
        // (EventQueue::lightning). The DAMAGE list is not trimmed; every
        // flower inside the radius is hit whether or not an arm was drawn.
        events_->lightning(at, radius, realm, strikeArms_);
    }

    // Entities, not pointers: applyDamage can mark a flower Dead, which
    // relocates the row every Transform* above came out of.
    for (const Entity victim : strikeVictims_) {
        applyDamage(world, victim, source, damage, nowMillis, DamageKind::Lightning);
    }
}

// Gather the mob lightning.
// Time O(items + mobs), space O(1).
void CombatSystem::gatherMobLightning(World& world, const ContentRegistry& content) {
    strikers_.clear();
    // Collect matching strikers.
    // Callback time O(1), space O(1) (amortized).
    queries_->strikers.each([&](Entity e, MobTag&, MobType& type, Transform& transform, Body& body) {
        const MobConfig& config = content.mob(type.configIndex);
        if (!config.lightning.present || config.lightning.strikeRange <= 0.0) return;
        // A pet strikes too, at the wild mobs its owner is fighting rather
        // than at flowers: strikesAt() is what keeps it off its owner.
        LightningSource striker;
        striker.mob = e;
        striker.position = transform.position;
        // Both reaches are stated against the skin -- see LightningSpec. An
        // ultra jellyfish is 315 units across; measured from its centre its
        // 300-unit shock never left its own body and it could not hurt a flower
        // standing on top of it, let alone one nearby.
        striker.radius = body.radius + config.lightning.radius;
        const MobStats stats =
            type.rarity == Rarity::Universal && world.has<UniversalEvent>(e)
                ? content.universalMobStats(type.configIndex)
                : content.mobStats(type.configIndex, type.rarity, scalingIn(transform.realm));
        striker.damage = lightningDamageOf(config, stats) *
                         universalBodyPhaseScale(world, e, config.lightning.damage <= 0.0);
        striker.strikeRange = body.radius + config.lightning.strikeRange;
        striker.cooldownMillis = lightningCooldownOf(config);
        if (isBossRarity(type.rarity) && config.id == "jellyfish" &&
            (world.has<Pet>(e) || !onPlayerTeam(world, e))) {
            striker.waveBellRadius = body.radius;
        }
        striker.realm = transform.realm;
        strikers_.push_back(striker);
    });
}

// Resolve the mob lightning.
// Time O(items + T), space O(S) (including targetWithin() and strikeLightning()).
void CombatSystem::resolveMobLightning(World& world, const SpatialGrid& grid, double nowMillis) {
    for (const LightningSource& striker : strikers_) {
        if (!world.isAlive(striker.mob) || world.has<Dead>(striker.mob)) continue;
        // The wave follows its own cadence, even if the regular bolt has no
        // target or the whole party burrows during the warning.
        if (striker.waveBellRadius > 0) {
            auto& clock = world.ensure<LightningClock>(striker.mob);
            if (clock.nextWaveMillis == 0) {
                clock.nextWaveMillis = nowMillis + kJellyfishWavePeriodMillis;
            } else if (nowMillis >= clock.nextWaveMillis) {
                clock.nextWaveMillis = nowMillis + kJellyfishWavePeriodMillis;
                // Keep the side and tier even if the pet dies while the wave travels.
                std::optional<Rarity> petRarity;
                if (world.has<Pet>(striker.mob)) petRarity = world.get<MobType>(striker.mob).rarity;
                jellyfishWaves_.push_back({striker.position, striker.realm,
                                           striker.waveBellRadius, nowMillis, petRarity, 0, {}});
                events_->jellyfishWave(striker.position, striker.waveBellRadius,
                                       striker.realm, nowMillis);
            }
        }
        // The clock first: it is the cheap half, and a mob still charging is
        // spared the broadphase query entirely. Read, not created -- a mob that
        // has never struck pays no archetype move for standing in an empty sea.
        const LightningClock* clock = world.tryGet<LightningClock>(striker.mob);
        if (clock != nullptr && nowMillis - clock->lastStrikeMillis < striker.cooldownMillis) {
            continue;
        }
        // Something has to be in reach before a strike is thrown. Without this
        // the mob would flash on its cooldown forever with nothing to hit,
        // which is a bolt on every client's screen once a second per jellyfish.
        if (!targetWithin(world, grid, striker.mob, striker.position, striker.realm,
                          striker.strikeRange, nowMillis)) {
            continue;
        }
        // Stamped before the strike and whatever the strike turns out to do,
        // exactly as every other cooldown here is stamped: a shock that lands
        // on a flower already inside its respawn window still costs the charge.
        world.ensure<LightningClock>(striker.mob).lastStrikeMillis = nowMillis;
        strikeLightning(world, grid, striker.mob, striker.position, striker.realm, striker.radius,
                        striker.damage, nowMillis);
    }
}

// Sweep the distance covered since the last tick, including the final step.
// Time O(wild waves * players + pet wave candidates), space O(bodies crossed per wave).
void CombatSystem::tickJellyfishWaves(World& world, const SpatialGrid& grid, double nowMillis) {
    for (auto& wave : jellyfishWaves_) {
        const double front = jellyfishWaveRadius(wave.bellRadius, nowMillis - wave.startedMillis);
        const auto crossed = [&](Entity entity, const Transform& at) {
            if (at.realm != wave.realm) return false;
            const Body* body = world.tryGet<Body>(entity);
            const double radius = body ? body->radius : 0.0;
            const double distance = (at.position - wave.origin).length();
            if (distance > front + radius || distance + radius < wave.previousRadius) return false;
            // Count a dodge as a crossing too. Surfacing on the trailing edge
            // or moving back through this same wave must never apply it twice.
            const Entity target = poolOwner(world, entity);
            if (!wave.crossed.insert(target).second) return false;
            const Health* hp = world.tryGet<Health>(target);
            return hp && hp->alive() && !world.has<Dead>(target) &&
                   nowMillis >= hp->invulnerableUntilMillis && !world.has<Intangible>(entity) &&
                   !burrowed(world, target);
        };
        if (wave.petRarity) {
            // Mobs have no loadout to lock. Use the same stun and tier
            // resistance as other pet attacks, once per shared health pool.
            grid.query(wave.realm, wave.origin, front, strikeCandidates_);
            for (const Entity mob : strikeCandidates_) {
                if (!isWildMob(world, mob)) continue;
                const Transform* at = world.tryGet<Transform>(mob);
                if (!at || !crossed(mob, *at)) continue;
                applySlow(world, mob, 0.0, kJellyfishDisableMillis, *wave.petRarity, nowMillis);
            }
        } else {
            queries_->auras.each([&](Entity player, PlayerTag&, Loadout& bar, Transform& at) {
                if (!crossed(player, at)) return;
                bar.disabledUntilMillis = std::max(bar.disabledUntilMillis, nowMillis + kJellyfishDisableMillis);
            });
        }
        wave.previousRadius = front;
    }
    jellyfishWaves_.erase(std::remove_if(jellyfishWaves_.begin(), jellyfishWaves_.end(),
        [&](const JellyfishWave& wave) {
            return nowMillis - wave.startedMillis >= kJellyfishWaveTravelMillis;
        }), jellyfishWaves_.end());
}

// Discharge on contact.
// Time O(T), space O(S) (including strikeLightning()).
void CombatSystem::dischargeOnContact(World& world, const SpatialGrid& grid, const MeleeSource& source,
                                      double nowMillis) {
    // Read before it is created: a mob that has never struck should not pay
    // an archetype move just for touching something while it is still
    // charging.
    const LightningClock* clock = world.tryGet<LightningClock>(source.attacker);
    if (clock != nullptr && nowMillis - clock->lastStrikeMillis < source.lightningCooldownMillis) {
        return;
    }
    world.ensure<LightningClock>(source.attacker).lastStrikeMillis = nowMillis;
    // From the MOB, not from what it touched: the bolt lands where the firefly
    // is, and everything standing around it is inside the same flash.
    strikeLightning(world, grid, source.attacker, source.position, source.realm, source.lightningRadius,
                    source.lightningDamage, nowMillis);
}

// Look up the strikes at the given position.
// Time O(1), space O(1).
bool CombatSystem::strikesAt(World& world, Entity source, Entity victim) {
    if (world.has<Pet>(source)) return world.has<MobTag>(victim) && !world.has<Pet>(victim);
    // A flower's own strike (the electric web) aims at wild mobs, like a pet's
    // -- without this a player source would fall through to the wild-mob rule
    // below and shock flowers instead.
    if (world.has<PlayerTag>(source)) return world.has<MobTag>(victim) && !world.has<Pet>(victim);
    // Only a wild mob's shock aims at flowers. A source that is neither (one
    // since destroyed, such as a respawned flower's old body) hits no one.
    if (!world.has<MobTag>(source)) return false;
    return world.has<PlayerTag>(victim);
}

// Check the target within.
// Time O(candidates + T), space O(S) (including query() and canHit()).
bool CombatSystem::targetWithin(World& world, const SpatialGrid& grid, Entity mob, Vec2 at, Realm realm,
                                double range, double nowMillis) {
    grid.query(realm, at, range + kBroadphasePad, strikeCandidates_);
    for (const Entity candidate : strikeCandidates_) {
        if (!strikesAt(world, mob, candidate)) continue;
        const Transform* transform = world.tryGet<Transform>(candidate);
        if (transform == nullptr || transform->realm != realm) continue;
        if (distanceSq(transform->position, at) > range * range) continue;
        // The full hit test, not just the faction one: a corpse and a flower
        // still inside its respawn window are both standing there, and neither
        // is a reason to spend a charge. A strike ALREADY under way still
        // washes over them -- see strikeLightning.
        if (!canHit(world, candidate, mob, nowMillis)) continue;
        return true;
    }
    return false;
}

// Resolve the petal PvP.
// Time O(petals + candidates + T), space O(peakCandidates + S) (including contact checks).
void CombatSystem::resolvePetalPvp(World& world, const MeleeSource& source, Entity victim,
                                   Vec2 victimPosition, double victimRadius, double nowMillis) {
    const PetalInstance* petal = world.tryGet<PetalInstance>(source.attacker);
    if (petal == nullptr) return;
    const Entity owner = petal->owner;
    // The reference skips its own flower by id and its splitter half by socket
    // -- one person, however many bodies -- before anything is charged. Here
    // the ring resolves back to its owner for the first, and the second is the
    // connection rule canDamage() keys off: a split flower's two halves share
    // one. Both are tested before the throttle is armed and the swing paid
    // for below. canDamage() would refuse the hit itself, but too late: a
    // corrupted half, or a duellist in the ring, would wear its own ring down
    // on the half it parked.
    if (owner == victim) return;
    if (oneConnection(world, owner, victim)) return;
    if (!canPetalsDamagePlayer(world, owner, victim)) return;

    // Exclusive, and exactly co-located misses: the reference skips on
    // `distSqP >= minDistSq || distSqP <= 0`, so two flowers standing on the
    // same pixel trade nothing until one of them moves.
    const Vec2 offset = victimPosition - source.position;
    const double reach = source.radius + victimRadius;
    const double gapSq = offset.lengthSq();
    if (gapSq >= reach * reach || gapSq <= 0.0) return;

    // Keyed on the VICTIM here, where the same petal's window against mobs is
    // keyed on the instance alone: the reference's PvP key carries the other
    // flower's id, so one petal reaches two duellists in a tick and neither of
    // them twice. A petal that declares a `damageCooldown` brings its own.
    const double interval =
        source.hitIntervalMillis > 0.0 ? source.hitIntervalMillis : kPvpPetalHitIntervalMillis;
    const HitCooldowns* armed = world.tryGet<HitCooldowns>(source.attacker);
    if (armed != nullptr && !armed->ready(victim, nowMillis)) return;
    // Stamped before the swing and whatever the swing turns out to do, which
    // is where the reference stamps it: a petal that swings at an invulnerable
    // flower still waits its 250 ms, and still pays for the swing below.
    world.ensure<HitCooldowns>(source.attacker).arm(victim, nowMillis + interval);

    // A claw opens on a fresh duellist exactly as it opens on a fresh mob.
    double swing = swingDamage(world, source.damage, source.critDamage, victim);
    swing = rollDiceDamage(swing, source.diceChance, source.diceMultiplier);
    if (source.hitKind == DamageKind::Glitch) swing = rollGlitchDamage(swing);
    const DamageResult hit =
        applyDamage(world, victim, source.attacker, swing, nowMillis, source.hitKind, source.elemental);
    // And a fang drinks from one: what the victim's bar lost, never what a
    // shield, a cotton or a sponge took instead.
    if (source.lifesteal > 0.0 && hit.applied > 0.0) {
        stealLife(world, owner, hit.applied * source.lifesteal, nowMillis);
    }
    // Away from the FLOWER rather than from the petal: applyPvpDamage measures
    // from the attacker's own centre, and a spinning ring puts its petals on
    // the far side of the victim half the time. A refused swing -- dead,
    // invulnerable, same side -- shoves nobody, because the reference returns
    // above its knockback.
    if (!hit.refused && !hit.dodged && world.isAlive(owner)) {
        if (const Transform* attacker = world.tryGet<Transform>(owner)) {
            markMoved(victim);
            shoveFlower(world, victim, victimPosition - attacker->position);
        }
    }
    // The duel is where this petal earns its place: a flower that cannot heal
    // for ten seconds has lost its rose, its passive regeneration and its
    // yggdrasil at once. Gated on the same refusal the shove is -- a swing at
    // an invulnerable flower locks nothing, and neither does one it dodged.
    if (!hit.refused && !hit.dodged) {
        applyNoHeal(world, victim, source.noHealDurationMillis, nowMillis);
    }

    // A flat point, never the victim's damage stat, and charged whatever the
    // swing did: the reference pays it outside applyPvpDamage's early returns,
    // so a swing at an invulnerable flower still wears the ring down. Skipped
    // only for a petal that declares a `damageCooldown` -- the same exemption
    // that makes glass and infinity unbreakable against mobs. The environment
    // is the source because the reference attributes this to nobody, and
    // naming the victim would let their own faction refuse the cost.
    if (source.hitIntervalMillis <= 0.0) {
        applyDamage(world, source.attacker, NULL_ENTITY, kPvpPetalSelfDamage, nowMillis,
                    DamageKind::Periodic);
    }
}

// Check the reflect projectile.
// Time O(T), space O(S) (including fileShots()).
bool CombatSystem::reflectProjectile(World& world, Entity mirror, Entity shot, double speedMultiplier,
                                     double damageMultiplier, double damageCap, Vec2 at, bool swept) {
    if (!(speedMultiplier > 0.0) || !world.isAlive(mirror) || world.has<Dead>(mirror) ||
        !world.isAlive(shot) || world.has<Dead>(shot))
        return false;
    const PetalInstance* petal = world.tryGet<PetalInstance>(mirror);
    const Projectile* incoming = world.tryGet<Projectile>(shot);
    const Motion* motion = world.tryGet<Motion>(shot);
    const Transform* transform = world.tryGet<Transform>(shot);
    if (petal == nullptr || incoming == nullptr || motion == nullptr || transform == nullptr) {
        return false;
    }
    const Entity owner = petal->owner;
    if (!world.isAlive(owner) || !world.has<PlayerTag>(owner) || world.has<Dead>(owner) ||
        teamOf(world, shot).team != Team::Hostiles || teamOf(world, owner).team != Team::Players)
        return false;

    // Copy everything needed before an archetype can move. The actual step
    // includes the sideways carry of a weaving shot; using only Motion would
    // return a wasp missile along its launch axis instead of its arrival angle.
    const Vec2 velocity = (!swept && incoming->lastStepBounced)         ? motion->velocity
                          : incoming->lastStepVelocity.lengthSq() > 0.0 ? incoming->lastStepVelocity
                                                                        : motion->velocity;
    const Vec2 reflected = velocity * -speedMultiplier;
    if (!std::isfinite(reflected.x) || !std::isfinite(reflected.y)) return false;
    const double angle =
        reflected.lengthSq() > 0.0 ? reflected.angle() : wrapAngle(transform->angle + kPi);
    const double unusedTravel = (transform->position - at).length();
    const std::uint8_t slot = petal->slot;
    const Entity credit = petal->creditTo != NULL_ENTITY ? petal->creditTo : owner;
    const Faction faction =
        world.tryGet<Faction>(owner) != nullptr ? world.get<Faction>(owner) : Faction{Team::Players};

    world.ensure<Faction>(shot) = faction;
    Projectile& returned = world.get<Projectile>(shot);
    returned.owner = owner;
    returned.creditTo = credit;
    returned.damage *= damageMultiplier;
    if (damageCap > 0.0) returned.damage = std::min(returned.damage, damageCap);
    returned.slot = slot;
    returned.lastPosition = at;
    returned.lastStepVelocity = reflected;
    returned.lastStepBounced = false;
    // The sweep may have carried the shot beyond the mirror. Return it to
    // first contact and refund that unflown distance, preserving its range.
    returned.remainingDistance += unusedTravel;
    // Complete reflection follows one exact bearing: neither a launch seek
    // nor a later weave may steer the returned projectile away from it.
    returned.seekRange = 0.0;
    returned.seekCone = 0.0;
    returned.waveAmplitude = 0.0;
    returned.waveFrequency = 0.0;
    returned.wavePhase = 0.0;
    world.get<Motion>(shot).velocity = reflected;
    Transform& moved = world.get<Transform>(shot);
    moved.position = at;
    moved.angle = angle;
    if (HitCooldowns* ledger = world.tryGet<HitCooldowns>(shot)) *ledger = HitCooldowns{};

    // Spend the petal, never the projectile. The ordinary slot lifecycle
    // applies its rarity-scaled reload and keeps the bar/respawn in sync.
    if (Health* health = world.tryGet<Health>(mirror)) health->current = 0.0;
    world.add<Dead>(mirror);

    // Shot groups cache ownership and position for the whole combat phase.
    // Both changed: rebuilding also invalidates phaseCredit's answers, so a
    // later enemy shot can hit this returned one in this very same tick.
    fileShots(world);
    return true;
}

// Advance projectiles and resolve hits.
// Time O(shots + cells + candidates log candidates + T), space O(peakCandidates + S).
// Totals across shot queries.
void CombatSystem::tickProjectiles(World& world, const SpatialGrid& grid,
                                   const ContentRegistry& content, double nowMillis) {
    shots_.clear();
    projectileCandidates_ = 0;
    queries_->projectiles.each(
        // Collect matching projectiles.
        // Callback time O(1), space O(1) (amortized).
        [&](Entity e, Projectile& projectile, Transform& transform, Body& body, Motion& motion) {
            shots_.push_back({e, transform.position, projectile.lastPosition, body.radius, body.mass,
                              motion.velocity.length(), transform.realm});
        });

    for (const ShotSource& shot : shots_) {
        if (!world.isAlive(shot.entity) || world.has<Dead>(shot.entity)) continue;
        Projectile* projectile = world.tryGet<Projectile>(shot.entity);
        if (projectile == nullptr) continue;

        // MovementSystem already spent the distance budget while flying the
        // shot. Subtracting the same travel again halves every projectile's
        // configured range.
        if (projectile->remainingDistance <= 0.0) {
            world.add<Dead>(shot.entity);
            continue;
        }
        // Copied before anything structural: the component moves the moment a
        // victim is marked Dead.
        const double damage = projectile->damage;
        const std::uint16_t petalIndex = projectile->petalConfigIndex;
        const Rarity rarity = projectile->rarity;
        const bool infecting = projectile->glitchInfecting;
        const bool reflectable = teamOf(world, shot.entity).team == Team::Hostiles;
        const Entity owner = projectile->owner;
        const std::uint8_t slot = projectile->slot;
        // A blueberry's shot lands as lightning and a glitch petal's as a
        // glitch hit, exactly as their bodies do.
        const DamageKind hitKind = petalHitKind(content, petalIndex);
        const ElementalHit elemental = petalIndex < content.petalCount()
                                           ? content.petal(petalIndex).elementalHit()
                                           : ElementalHit{};

        // Centred on the segment and as wide as half of it: every point of the
        // segment is then inside the circle, and the grid files a body under
        // every cell its own radius touches (the shot index widens itself by
        // its biggest shot instead), so the exact test below can accept
        // nothing this leaves out. It used to add the tick's travel on top, a
        // leftover from when the query was centred on the head: for a fast
        // shot that more than doubled the area searched for nothing.
        //
        // And only the bodies whose filed circle reaches that disc, not the
        // main grid's whole 600-unit cells: those handed every shot in a crowd
        // a hundred-odd petals, flowers and mobs to turn away for its one or
        // two hits, and turning them away was most of what this pass cost.
        // The disc holds every point of the segment, so a body that reaches
        // the segment reaches it; the pad covers a body combat has pushed
        // since it was filed, as it always has. The impacts are sorted below,
        // so the order the candidates come in decides nothing.
        const Vec2 flown = shot.position - shot.from;
        const double flownLength = flown.length();
        const Vec2 midpoint = shot.from + flown * 0.5;
        // Two shots answerable to the same flower never hurt each other --
        // canDamage() refuses the pair on its very first rule -- and a
        // flower's own volleys are most of what a dense cloud finds around
        // each of its shots. Nor do two flowers' shots on one side, which is
        // what a second cloud standing in the first is. Both are left out by
        // the query itself, a whole run of them at a time, which is what
        // keeps a loadout of spray or gas -- or two of them -- from making
        // this pass quadratic in the size of the cloud.
        const FiledShot* self = filedShot(shot.entity);
        const Entity shooter = self != nullptr ? self->player : NULL_ENTITY;
        const ShotSkip skip = self != nullptr ? shotSkip(world, *self) : ShotSkip{};
        queryBodies(grid, shot.realm, midpoint, shot.radius + flownLength * 0.5 + kBroadphasePad,
                    candidates_, &skip, /*overlapping=*/true);
        projectileCandidates_ += candidates_.size();

        // Gathered whole before a single hit lands. The loop below marks
        // victims Dead and that relocates their rows, so nothing here may hold
        // a pointer into the world across an applyDamage().
        impacts_.clear();
        for (const Entity victim : candidates_) {
            if (victim == shot.entity) continue;
            if (!world.isAlive(victim)) continue;
            // Another flower's shot is read off the filing table, which IS its
            // Transform and Body for the phase. Anything else answerable to
            // this shot's own flower -- its ring, mostly, which a fresh volley
            // is still flying through -- is refused by canHit() whatever the
            // distance, and nothing before canHit() acts on a victim, so it is
            // turned away here before a single component is read.
            Vec2 position;
            double radius = 0.0;
            if (const FiledShot* filed = filedShot(victim)) {
                position = filed->position;
                radius = filed->radius;
            } else {
                if (shooter != NULL_ENTITY && phaseCredit(world, victim) == shooter) continue;
                // The circle the grid filed this body as, when nothing in this
                // phase has moved it since: exactly its Transform and Body --
                // fileBodies() files every body at its own radius, right
                // before this phase -- read in one dense load instead of two
                // component lookups. resolveMelee reads it the same way.
                if (const SpatialGrid::FiledCircle* circle = grid.filedCircle(victim);
                    circle != nullptr && !movedThisPhase(victim)) {
                    position = circle->position;
                    radius = circle->radius;
                } else {
                    const Transform* transform = world.tryGet<Transform>(victim);
                    const Body* body = world.tryGet<Body>(victim);
                    if (transform == nullptr || body == nullptr) continue;
                    position = transform->position;
                    radius = body->radius;
                }
            }

            // Against the SEGMENT the shot just flew, not its endpoint. A
            // fast shot covers more ground in a tick than its own hit reach is
            // wide, and an endpoint test would let it step clean over a flower
            // -- in front of it one tick, behind it the next, never touching.
            // `offset` stays the vector from the
            // point of closest approach, which is what the shove below pushes
            // along. Impacts are ordered by the FIRST contact along the path,
            // so a mirror in front of a flower catches even a very fast shot.
            const Vec2 toVictim = position - shot.from;
            double along = 0.0;
            double projection = 0.0;
            if (flownLength > 1e-9) {
                const Vec2 axis = flown * (1.0 / flownLength);
                projection = toVictim.x * axis.x + toVictim.y * axis.y;
                along = clamp(projection, 0.0, flownLength);
            }
            const Vec2 nearest =
                shot.from + (flownLength > 1e-9 ? flown * (along / flownLength) : Vec2{});
            const Vec2 offset = position - nearest;
            const double reach = shot.radius + radius;
            const double distanceSquared = offset.lengthSq();
            if (distanceSquared > reach * reach) continue;
            // After the distance test, which turns away most candidates for the
            // two lookups this costs. Pure filters both, so the order is free.
            if (!isShootable(world, victim)) continue;
            // Infection ignores respawn protection, but must wait for impact
            // order too: a shot reflected before a flower never touched it.
            const bool canInfect = infecting && world.has<PlayerTag>(victim) &&
                                   !world.has<Dead>(victim) && canDamage(world, shot.entity, victim);
            double reflectionBoost = 0.0;
            double reflectionDamage = 1.0;
            double reflectionCap = 0.0;
            if (reflectable && !world.has<Dead>(victim)) {
                if (const auto* mirror = world.tryGet<PetalInstance>(victim)) {
                    const PetalStats mirrorStats =
                        content.petalStats(mirror->configIndex, mirror->rarity, mirror->scaling);
                    reflectionBoost = mirrorStats.reflectionSpeedMultiplier;
                    reflectionDamage = mirrorStats.reflectionDamageMultiplier;
                    reflectionCap = mirrorStats.reflectionDamageCap;
                }
            }
            if (!canInfect && !(reflectionBoost > 0.0) &&
                !canHit(world, victim, shot.entity, nowMillis))
                continue;
            const double perpendicularSq = std::max(0.0, toVictim.lengthSq() - projection * projection);
            const double entry =
                flownLength > 1e-9
                    ? clamp(projection - std::sqrt(std::max(0.0, reach * reach - perpendicularSq)), 0.0,
                            flownLength)
                    : 0.0;
            impacts_.push_back({victim, offset, distanceSquared, entry, reflectionBoost,
                                reflectionDamage, reflectionCap, nearest});
        }
        if (impacts_.empty()) continue;

        // First contact first, then nearest for a stationary overlapping shot.
        // Compare impacts by travel and distance squared.
        // Callback time O(1), space O(1).
        std::sort(impacts_.begin(), impacts_.end(), [](const ShotImpact& a, const ShotImpact& b) {
            if (a.travel != b.travel) return a.travel < b.travel;
            if (a.distanceSquared != b.distanceSquared) {
                return a.distanceSquared < b.distanceSquared;
            }
            return a.victim < b.victim;
        });

        // Only resolved once something is actually going to be hit: this is a
        // per-shot table lookup and most shots spend their life hitting
        // nothing at all.
        const bool hasStats = petalIndex != kNoPetal;
        const PetalStats stats = hasStats ? content.petalStats(petalIndex, rarity) : PetalStats{};
        const double reloadInterval = hasStats ? stats.damageIntervalMillis : kPetalHitIntervalMillis;
        const bool summons =
            hasStats && content.petal(petalIndex).projectile.summonMobIndex != kInvalidIndex;

        for (const ShotImpact& impact : impacts_) {
            if (!world.isAlive(shot.entity) || world.has<Dead>(shot.entity)) break;
            if (infecting && world.isAlive(impact.victim) && world.has<PlayerTag>(impact.victim) &&
                !world.has<Dead>(impact.victim) && canDamage(world, shot.entity, impact.victim)) {
                markGlitched(world, impact.victim);
            }
            // Reflection is contact, not damage: invulnerability must not
            // turn either the projectile or the mirror into a pass-through.
            if (impact.reflectionSpeedMultiplier > 0.0) {
                const Vec2 contact =
                    shot.from + (flownLength > 1e-9 ? flown * (impact.travel / flownLength) : Vec2{});
                if (reflectProjectile(
                        world, impact.victim, shot.entity, impact.reflectionSpeedMultiplier,
                        impact.reflectionDamageMultiplier, impact.reflectionDamageCap, contact, true)) {
                    break; // all remaining impacts belong to the incoming path
                }
            }

            // Re-tested per victim rather than trusted from the gather: an
            // earlier impact in this same pass may have killed this one, and a
            // corpse must not pay out twice.
            if (!canHit(world, impact.victim, shot.entity, nowMillis)) continue;

            // The shot's own ledger, so a body it is PASSING THROUGH is hit
            // once per damage interval and not once per tick of overlap. It is
            // added at spawn precisely so arming it here cannot relocate the
            // shot out from under this loop.
            if (const HitCooldowns* ledger = world.tryGet<HitCooldowns>(shot.entity)) {
                if (!ledger->ready(impact.victim, nowMillis)) continue;
                // A shot with no interval of its own hits a body it is still
                // passing through on the contact clock, as a petal resting on
                // it does, and not on every tick: the damage, push and poison
                // it lands a second would otherwise move with the tick rate.
                // A body it has only just reached it hits at once. Once a tick
                // at most, though the clock may owe the tick two bites: a shot
                // is through a body in a tick or two.
                if (reloadInterval <= 0.0 && contactClock_.bites() == 0 &&
                    ledger->knows(impact.victim)) {
                    continue;
                }
            }

            // Charged BEFORE the hit lands, because a victim marked Dead by it
            // no longer has the components this reads.
            const double cost = bodyDamageOf(world, content, impact.victim);
            const bool victimIsShot = world.has<Projectile>(impact.victim);
            const bool victimIsMob = world.has<MobTag>(impact.victim);
            // A body a carrot bounces off: a mob, or an NPC such as a target
            // dummy. Read now, before the hit can retire the victim.
            const bool victimIsBody = victimIsMob || world.has<NpcTag>(impact.victim);

            const double swing = hitKind == DamageKind::Glitch ? rollGlitchDamage(damage) : damage;
            DamageResult hit =
                applyDamage(world, impact.victim, shot.entity, swing, nowMillis, hitKind, elemental);
            // A shot of zero is refused before applyDamage rolls evasion, and
            // its riders below land regardless -- so it is rolled here, as a
            // zero-damage petal's swing is in resolveMelee.
            if (hit.refused && damage == 0.0 && rollDodge(world, impact.victim, nowMillis, hitKind)) {
                hit.dodged = true;
            }

            // RE-FETCHED, never carried across applyDamage(). Marking the
            // victim Dead moves it between archetypes, and an archetype
            // swap-removes -- so when the victim is ANOTHER SHOT, the row that
            // slides into its slot may be this one's. A ledger pointer taken
            // before the call is exactly the dangling write the bullet-vs-
            // bullet rule made reachable.
            //
            // Armed on a dodge too: a shot passing through a fly gets one
            // roll per damage interval, not one per tick of overlap.
            if (HitCooldowns* ledger = world.tryGet<HitCooldowns>(shot.entity)) {
                ledger->arm(impact.victim, nowMillis + reloadInterval);
            }

            // A dodged shot flew past: no riders, and none of its pool spent
            // on a body it never touched.
            if (hit.dodged) continue;

            // Recorded rather than answered: a summon is a create, and this
            // loop may not change the world's shape under the shot.
            if (summons && victimIsMob && !hit.refused) {
                shotLandings_.push_back({owner, slot, petalIndex, rarity, shot.realm, impact.at});
            }

            // Riders belong to flesh. A shot cannot be poisoned, slowed or
            // shoved -- it has no Afflictions, and nothing but its own flight
            // (MovementSystem::moveProjectiles) moves it.
            if (!hit.killed && !victimIsShot && hasStats) {
                // The petal's own `knockback` stat is the RING's, not the
                // volley's: projectileCollision.ts stamps a flat force on a
                // mob whatever fired it. What replaces the flat number here is
                // the shot's momentum, which is the same value for stock
                // ammunition and grows only when the shot itself does -- so a
                // mob takes that push ALONE. Queueing the flat force as well
                // would shove it twice for one hit.
                // A mob is not shoved by a shot at all (the user's call,
                // 2026-12-14): a high-health shot used to carry a mob along
                // and hold it off a flower that stood still. The mob pushes
                // the shot instead -- see below.
                if (!world.has<MobTag>(impact.victim)) {
                    applyKnockback(world, impact.victim, impact.offset, stats.knockback);
                }
                // The firing flower's Poison talent, read at impact as the
                // ring's is at contact.
                const PlayerModifiers* ownerModifiers = world.tryGet<PlayerModifiers>(owner);
                const double poisonScale =
                    ownerModifiers != nullptr ? ownerModifiers->poisonScale : 1.0;
                applyPoison(world, impact.victim, shot.entity, stats.poisonPerSecond * poisonScale,
                            stats.poisonDurationMillis, nowMillis, elemental);
                applyExtraPoison(world, impact.victim, shot.entity, stats.extraPoisonMillis, nowMillis);
                applySlow(world, impact.victim, stats.slowFactor, stats.slowDurationMillis, rarity,
                          nowMillis);
                applyNoHeal(world, impact.victim, stats.noHealDurationMillis, nowMillis);
            }

            // A carrot BOUNCES off a mob or a dummy, the way it comes off a
            // wall: the part of its velocity into the body is turned round,
            // the part along it kept, about the line from the body's centre to
            // the point the shot met it. Head-on, it comes straight back. A
            // bounce costs it nothing -- mob body damage would otherwise
            // out-hit its whole pool and end it on the first touch -- and gives
            // it no flight back either: it bounces on the range it has left,
            // which is what ends it, so it cannot ricochet between two mobs
            // forever. Its own ledger keeps it from hitting the same body again
            // on the way out. Only values written: the loop may not change the
            // world's shape, and this does not.
            if (victimIsBody) {
                const Projectile* flight = world.tryGet<Projectile>(shot.entity);
                if (flight != nullptr && flight->bouncesOffWalls) {
                    if (Motion* motion = world.tryGet<Motion>(shot.entity)) {
                        motion->velocity = bounceOffBody(motion->velocity, impact.offset);
                    }
                    // One bounce a tick: what it was heading for behind this
                    // body is no longer where it is heading.
                    break;
                }
            }

            // The mob pushes the shot: a shot that lives through the hit is
            // put back on the mob's edge and keeps only the part of its
            // velocity along it, so it slides off or stops against the mob
            // rather than driving through it. Values written only, as above.
            if (victimIsMob && !hit.killed) {
                Transform* shotAt = world.tryGet<Transform>(shot.entity);
                const Transform* mobAt = world.tryGet<Transform>(impact.victim);
                const Body* mobBody = world.tryGet<Body>(impact.victim);
                const Body* shotBody = world.tryGet<Body>(shot.entity);
                if (shotAt != nullptr && mobAt != nullptr && mobBody != nullptr) {
                    const Vec2 out = shotAt->position - mobAt->position;
                    const double reach = mobBody->radius + (shotBody ? shotBody->radius : 0.0);
                    const double gap = out.length();
                    const Vec2 normal = gap > 1e-9 ? out * (1.0 / gap) : (impact.offset * -1.0).normalized();
                    if (gap < reach && normal.lengthSq() > 0.0) {
                        shotAt->position = mobAt->position + normal * reach;
                        markMoved(shot.entity);
                    }
                    if (Motion* motion = world.tryGet<Motion>(shot.entity)) {
                        const double into = motion->velocity.x * normal.x + motion->velocity.y * normal.y;
                        if (into < 0.0) motion->velocity = motion->velocity - normal * into;
                    }
                }
            }

            // What the hit cost the shot. Its own health pool is the whole of
            // penetration: nothing counts victims, the pool simply runs out.
            // A shot whose ammunition declares no pool was born with one point
            // and dies here, exactly as it did before it had one.
            if (!world.isAlive(shot.entity) || world.has<Dead>(shot.entity)) break;
            if (!std::isfinite(cost) || cost <= 0.0) {
                world.add<Dead>(shot.entity);
                break;
            }
            Health* health = world.tryGet<Health>(shot.entity);
            if (health == nullptr) {
                world.add<Dead>(shot.entity);
                break;
            }
            health->current -= cost;
            if (health->current <= 0.0) {
                health->current = 0.0;
                world.add<Dead>(shot.entity);
                break;
            }
            // Through it and still flying: the hit cost it, so it flashes.
            const double share = health->max > 0.0 ? cost / health->max : 0.0;
            flashStruck(world, shot.entity, cost, share, false);
        }
    }
}

namespace {

/// Columns and rows of the shot index fit in 24 bits each. A coordinate past
/// the last one -- sixty-four units times sixteen million, far outside any
/// realm -- shares the border cell rather than wrapping into another row.
constexpr std::uint32_t kShotCellLimit = 1u << 24;

// Find the projectile's cell coordinate.
// Time O(1), space O(1).
std::uint32_t shotCellCoord(double at, double cellSize) {
    const double c = std::floor(at / cellSize);
    // Failed comparisons, so NaN lands in cell 0 rather than in a cast.
    if (!(c > 0.0)) return 0;
    if (!(c < static_cast<double>(kShotCellLimit))) return kShotCellLimit - 1;
    return static_cast<std::uint32_t>(c);
}

} // namespace

// File the shots.
// Time O(n + T), space O(items + cells + S).
void CombatSystem::fileShots(World& world) {
    // Retire last phase's slots before the list they index is dropped.
    for (const FiledShot& filed : filedShots_) {
        const std::uint32_t index = entityIndex(filed.entity);
        if (index < shotSlot_.size()) shotSlot_[index] = kNoShotSlot;
    }
    filedShots_.clear();
    shotPlaces_.clear();
    shotCells_.clear();
    shotSides_.clear();
    maxShotRadius_ = 0.0;
    // Field by field rather than refilled, so each realm keeps its vectors'
    // capacity from one phase to the next.
    for (ShotRealm& filed : shotRealms_) {
        filed.shots = 0;
        filed.shift = 0;
        filed.groupPlayers.clear();
        filed.crowded = false;
        filed.prepared = false;
        filed.sided = false;
        filed.skips.clear();
    }
    ++creditPhase_;
    // The shot before is nearly always of the same volley, so its group is
    // the first one tried.
    std::size_t lastRealm = kMaxRealms;
    std::uint32_t lastGroup = kNoShotGroup;

    // Collect matching indexed shots.
    // Callback time O(items + players), space O(items) (amortized).
    queries_->filedShots.each([&](Entity e, ProjectileTag&, Transform& transform, Body& body) {
        const std::uint32_t index = entityIndex(e);
        if (index >= shotSlot_.size()) {
            shotSlot_.resize(
                std::max<std::size_t>(static_cast<std::size_t>(index) + 1, shotSlot_.size() * 2),
                kNoShotSlot);
        }
        const std::uint32_t slot = static_cast<std::uint32_t>(filedShots_.size());
        shotSlot_[index] = slot;
        // Resolved now, once, rather than per pair: nothing in a combat phase
        // destroys an entity, so the answer cannot change before it is read.
        const Entity player = creditedPlayer(world, e);
        FiledShot& shot = filedShots_.emplace_back();
        shot.entity = e;
        shot.player = player;
        shot.position = transform.position;
        shot.radius = body.radius;
        // A wild mob's shots and a volley whose player left have no credited
        // flower. They can still be ruled out by canDamage's owner and side
        // rules. Record both independently: an opposing shot or one with
        // friendly fire can be interleaved with them in the very same cell.
        shot.owner = player == NULL_ENTITY ? combatOwner(world, e) : player;
        const TeamInfo side = teamOf(world, e);
        if (side.known && !side.friendlyFire && !isCorrupted(world, player)) {
            shot.alliedSide = side.team;
        }

        // A position no query can reach is not filed, as the main grid files
        // none: it is still a shot, it is just never a candidate.
        const Vec2 at = transform.position;
        if (!std::isfinite(at.x) || !std::isfinite(at.y)) {
            shotPlaces_.push_back(ShotPlace{});
            return;
        }
        if (body.radius > maxShotRadius_) maxShotRadius_ = body.radius;
        const std::uint32_t row = shotCellCoord(at.y, kShotCellSize);
        const std::uint32_t column = shotCellCoord(at.x, kShotCellSize);
        const std::size_t realm = realmIndex(transform.realm);
        ShotRealm& filed = shotRealms_[realm];
        if (filed.shots == 0) {
            filed.rowMin = filed.rowMax = row;
            filed.columnMin = filed.columnMax = column;
        } else {
            filed.rowMin = std::min(filed.rowMin, row);
            filed.rowMax = std::max(filed.rowMax, row);
            filed.columnMin = std::min(filed.columnMin, column);
            filed.columnMax = std::max(filed.columnMax, column);
        }
        ++filed.shots;
        shot.realm = static_cast<std::uint8_t>(realm);
        if (!filed.crowded) {
            std::uint32_t group = kNoShotGroup;
            if (realm == lastRealm && lastGroup != kNoShotGroup &&
                filed.groupPlayers[lastGroup] == player) {
                group = lastGroup;
            } else {
                const auto found =
                    std::find(filed.groupPlayers.begin(), filed.groupPlayers.end(), player);
                if (found != filed.groupPlayers.end()) {
                    group = static_cast<std::uint32_t>(found - filed.groupPlayers.begin());
                } else if (filed.groupPlayers.size() < kMaxShotGroups) {
                    group = static_cast<std::uint32_t>(filed.groupPlayers.size());
                    filed.groupPlayers.push_back(player);
                } else {
                    filed.crowded = true;
                }
            }
            shot.group = group;
            lastRealm = realm;
            lastGroup = group;
        }
        shotPlaces_.push_back(ShotPlace{true, static_cast<std::uint8_t>(realm), row, column});
    });

    // Each realm's cell size and table, laid end to end in realm order -- the
    // order the list itself is sorted in.
    std::size_t tableSize = 0;
    for (ShotRealm& filed : shotRealms_) {
        if (filed.shots == 0) continue;
        const std::uint64_t budget =
            std::max<std::uint64_t>(kShotCellFloor, kShotCellsPerShot * filed.shots);
        // Get the cells.
        // Callback time O(1), space O(1).
        const auto cells = [&](std::uint32_t shift) {
            return static_cast<std::uint64_t>((filed.rowMax >> shift) - (filed.rowMin >> shift) + 1) *
                   static_cast<std::uint64_t>((filed.columnMax >> shift) - (filed.columnMin >> shift) +
                                              1);
        };
        while (cells(filed.shift) > budget)
            ++filed.shift;
        filed.rowMin >>= filed.shift;
        filed.rowMax >>= filed.shift;
        filed.columnMin >>= filed.shift;
        filed.columnMax >>= filed.shift;
        filed.width = filed.columnMax - filed.columnMin + 1;
        filed.base = static_cast<std::uint32_t>(tableSize);
        const std::size_t height = filed.rowMax - filed.rowMin + 1;
        tableSize += height * filed.width + 1;
    }
    // Look up the cell.
    // Callback time O(1), space O(1).
    const auto cellOf = [&](const ShotPlace& place) -> std::size_t {
        const ShotRealm& filed = shotRealms_[place.realm];
        return filed.base +
               static_cast<std::size_t>((place.row >> filed.shift) - filed.rowMin) * filed.width +
               ((place.column >> filed.shift) - filed.columnMin);
    };

    // Counted one cell along, so that once summed, each entry is where its
    // own cell STARTS -- and a realm's extra last entry is where its last ends.
    shotCellStart_.assign(tableSize, 0);
    for (const ShotPlace& place : shotPlaces_) {
        if (place.filed) ++shotCellStart_[cellOf(place) + 1];
    }
    for (std::size_t i = 1; i < shotCellStart_.size(); ++i) {
        shotCellStart_[i] += shotCellStart_[i - 1];
    }
    // Placed in slot order, so shots sharing a cell come back in filing order
    // and a query's answer depends on nothing but where the shots are.
    shotCellCursor_ = shotCellStart_;
    shotCells_.resize(shotCellStart_.empty() ? 0 : shotCellStart_.back());
    for (std::size_t slot = 0; slot < shotPlaces_.size(); ++slot) {
        const ShotPlace& place = shotPlaces_[slot];
        if (!place.filed) continue;
        shotCells_[shotCellCursor_[cellOf(place)]++] = ShotCell{static_cast<std::uint32_t>(slot), 0};
    }

    // Back to front so each entry inherits the end of each matching run.
    // An owner can fire on different sides, and a side can have many owners.
    for (std::size_t i = shotCells_.size(); i-- > 0;) {
        ShotCell& cell = shotCells_[i];
        const std::uint32_t cellEnd = shotCellStart_[cellOf(shotPlaces_[cell.slot]) + 1];
        cell.runEnd = cell.alliedEnd = static_cast<std::uint32_t>(i + 1);
        if (i + 1 >= cellEnd) continue;
        const ShotCell& next = shotCells_[i + 1];
        const FiledShot& a = filedShots_[cell.slot];
        const FiledShot& b = filedShots_[next.slot];
        if (a.player == b.player && a.owner == b.owner) cell.runEnd = next.runEnd;
        if (a.alliedSide == b.alliedSide) cell.alliedEnd = next.alliedEnd;
    }
}

// Query the shots.
// Time O(rows * iterations), space O(rows * iterations) (amortized).
void CombatSystem::queryShots(Realm realm, Vec2 center, double radius, std::vector<Entity>& out,
                              const ShotSkip* skip) const {
    if (shotCells_.empty()) return;
    if (!std::isfinite(center.x) || !std::isfinite(center.y)) return;
    if (!(radius >= 0.0)) radius = 0.0; // negative, and NaN
    const ShotRealm& filed = shotRealms_[realmIndex(realm)];
    if (filed.shots == 0) return;
    if (skip != nullptr && skip->everything) return;
    const FiledShot* source = skip ? skip->source : nullptr;
    // Widened by the biggest shot, because a shot is filed only under its
    // centre: one whose edge reaches into the circle may sit a radius outside.
    const double reach = radius + maxShotRadius_;
    // Get the coord.
    // Callback time O(1), space O(1).
    const auto coord = [&](double at) { return shotCellCoord(at, kShotCellSize) >> filed.shift; };
    const std::uint32_t x0 = std::max(coord(center.x - reach), filed.columnMin);
    const std::uint32_t x1 = std::min(coord(center.x + reach), filed.columnMax);
    if (x0 > x1) return;
    const std::uint32_t y0 = std::max(coord(center.y - reach), filed.rowMin);
    const std::uint32_t y1 = std::min(coord(center.y + reach), filed.rowMax);
    for (std::uint32_t row = y0; row <= y1; ++row) {
        const std::size_t rowStart =
            filed.base + static_cast<std::size_t>(row - filed.rowMin) * filed.width;
        // The span's last cell's end is the next cell's start, which the table
        // has even for the last cell of the realm.
        std::uint32_t i = shotCellStart_[rowStart + (x0 - filed.columnMin)];
        const std::uint32_t end = shotCellStart_[rowStart + (x1 - filed.columnMin) + 1];
        while (i < end) {
            const ShotCell& cell = shotCells_[i];
            const FiledShot& shot = filedShots_[cell.slot];
            if (source) {
                if (source->alliedSide && source->alliedSide == shot.alliedSide) {
                    i = cell.alliedEnd;
                    continue;
                }
                if ((source->player == shot.player && source->owner == shot.owner) ||
                    (shot.group < skip->groupCount && skip->groups[shot.group])) {
                    i = cell.runEnd;
                    continue;
                }
            }
            out.push_back(shot.entity);
            ++i;
        }
    }
}

// Get the shot skip.
// Time O(T), space O(S) (including prepareShotTrades()).
CombatSystem::ShotSkip CombatSystem::shotSkip(World& world, const FiledShot& shot) {
    ShotSkip skip;
    skip.source = &shot;
    if (shot.group == kNoShotGroup) return skip;
    ShotRealm& filed = shotRealms_[shot.realm];
    if (filed.crowded) return skip;
    if (!filed.prepared) prepareShotTrades(world, shot.realm);
    const std::uint32_t count = static_cast<std::uint32_t>(filed.groupPlayers.size());
    const std::uint8_t* row = filed.skips.data() + static_cast<std::size_t>(shot.group) * (count + 1);
    skip.groups = row;
    skip.groupCount = count;
    skip.everything = row[count] != 0;
    return skip;
}

// Group projectiles by the sides they fight for.
// Time O(shotRefs * sides), space O(sides) (constant once prepared).
void CombatSystem::prepareShotSides(World& world, std::size_t realm) {
    ShotRealm& filed = shotRealms_[realm];
    if (filed.sided) return;
    filed.sided = true;
    // Every side present, each with one shot to stand for it. A volley is one
    // side end to end, so the side just seen is the first tried.
    const std::size_t first = shotSides_.size();
    const std::uint32_t height = filed.rowMax - filed.rowMin + 1;
    const std::uint32_t begin = shotCellStart_[filed.base];
    const std::uint32_t end =
        shotCellStart_[filed.base + static_cast<std::size_t>(height) * filed.width];
    std::size_t last = first;
    for (std::uint32_t i = begin; i < end; ++i) {
        const FiledShot& shot = filedShots_[shotCells_[i].slot];
        const TeamInfo team = teamOf(world, shot.entity);
        const ShotSide side{shot.group,
                            team.team,
                            team.friendlyFire,
                            team.known,
                            ignoresMobs(world, shot.entity),
                            mobsDoing(world, shot.entity),
                            npcsDoing(world, shot.entity),
                            shot.entity};
        // Check whether both entries match.
        // Callback time O(1), space O(1).
        const auto same = [&](const ShotSide& other) {
            return other.group == side.group && other.team == side.team &&
                   other.friendlyFire == side.friendlyFire && other.known == side.known &&
                   other.ignoresMobs == side.ignoresMobs && other.mobsDoing == side.mobsDoing &&
                   other.npcsDoing == side.npcsDoing;
        };
        if (last < shotSides_.size() && same(shotSides_[last])) continue;
        last = first;
        while (last < shotSides_.size() && !same(shotSides_[last]))
            ++last;
        if (last == shotSides_.size()) shotSides_.push_back(side);
    }
    filed.sidesBegin = static_cast<std::uint32_t>(first);
    filed.sidesEnd = static_cast<std::uint32_t>(shotSides_.size());
}

// Check whether the attacker can hit this group of projectiles.
// Time O(shotRefs * sides), space O(sides).
bool CombatSystem::canDamageShotGroup(World& world, Entity attacker, std::size_t realm,
                                      std::uint32_t group) {
    prepareShotSides(world, realm);
    const ShotRealm& filed = shotRealms_[realm];
    for (std::size_t x = filed.sidesBegin; x < filed.sidesEnd; ++x) {
        if (shotSides_[x].group == group && canDamage(world, attacker, shotSides_[x].example)) {
            return true;
        }
    }
    return false;
}

// Determine which projectile groups can hit each other.
// Time O(groups^2 * sides + groups * sides^2 + T), space O(groups^2 + sides + S).
// Including side preparation and damage checks.
void CombatSystem::prepareShotTrades(World& world, std::size_t realm) {
    ShotRealm& filed = shotRealms_[realm];
    filed.prepared = true;
    const std::uint32_t count = static_cast<std::uint32_t>(filed.groupPlayers.size());
    const std::size_t stride = static_cast<std::size_t>(count) + 1;
    filed.skips.assign(stride * count, 0);
    // Look up the entry at these coordinates.
    // Callback time O(1), space O(1).
    const auto at = [&](std::uint32_t a, std::uint32_t b) -> std::uint8_t& {
        return filed.skips[a * stride + b];
    };
    // canDamage()'s first rule: a flower's shots never land on each other.
    // Not the shots that answer to nobody -- two mobs' shots on opposite
    // sides of the ring trade like anyone's.
    for (std::uint32_t a = 0; a < count; ++a) {
        if (filed.groupPlayers[a] != NULL_ENTITY) at(a, a) = 1;
    }

    if (count >= 2) {
        prepareShotSides(world, realm);
        // Group a's shots skip group b's when no side of the one can damage
        // any side of the other. canDamage() itself decides, on the shots that
        // stand for the two sides: everything it reads off a shot is the side,
        // and the rest is the two flowers, which each group has one of.
        for (std::uint32_t a = 0; a < count; ++a) {
            for (std::uint32_t b = 0; b < count; ++b) {
                if (a == b) continue;
                bool trades = false;
                for (std::size_t x = filed.sidesBegin; x < filed.sidesEnd && !trades; ++x) {
                    if (shotSides_[x].group != a) continue;
                    for (std::size_t y = filed.sidesBegin; y < filed.sidesEnd && !trades; ++y) {
                        if (shotSides_[y].group != b) continue;
                        // Two flowers on one side, the usual pair in a crowd,
                        // are refused off the phase's memo; only the pairs it
                        // cannot settle walk canDamage()'s every rule.
                        const Entity from = shotSides_[x].example;
                        const Entity to = shotSides_[y].example;
                        trades = !phaseSidesRefuse(world, from, to) && canDamage(world, from, to);
                    }
                }
                at(a, b) = trades ? 0 : 1;
            }
        }
    }

    for (std::uint32_t a = 0; a < count; ++a) {
        bool everything = true;
        for (std::uint32_t b = 0; b < count && everything; ++b)
            everything = at(a, b) != 0;
        at(a, count) = everything ? 1 : 0;
    }
}

// Get the filed shot.
// Time O(1), space O(1).
const CombatSystem::FiledShot* CombatSystem::filedShot(Entity e) const {
    const std::uint32_t index = entityIndex(e);
    if (index >= shotSlot_.size()) return nullptr;
    const std::uint32_t slot = shotSlot_[index];
    if (slot == kNoShotSlot || filedShots_[slot].entity != e) return nullptr;
    return &filedShots_[slot];
}

// Get the filed shot player.
// Time O(1), space O(1).
Entity CombatSystem::filedShotPlayer(Entity e) const {
    const FiledShot* shot = filedShot(e);
    return shot != nullptr ? shot->player : NULL_ENTITY;
}

// Get the phase entry.
// Time O(items), space O(items).
CombatSystem::PhaseCredit& CombatSystem::phaseEntry(const World& world, Entity e) {
    const std::uint32_t index = entityIndex(e);
    if (index >= phaseCredits_.size()) {
        phaseCredits_.resize(
            std::max<std::size_t>(static_cast<std::size_t>(index) + 1, phaseCredits_.size() * 2));
    }
    PhaseCredit& credit = phaseCredits_[index];
    if (credit.entity != e || credit.phase != creditPhase_) {
        credit = PhaseCredit{e, creditedPlayer(world, e), creditPhase_};
    }
    return credit;
}

// Get the phase credit.
// Time O(items), space O(items).
Entity CombatSystem::phaseCredit(const World& world, Entity e) {
    return phaseEntry(world, e).player;
}

// Get the phase side.
// Time O(items), space O(items).
const CombatSystem::PhaseCredit& CombatSystem::phaseSide(const World& world, Entity e) {
    PhaseCredit& credit = phaseEntry(world, e);
    if (!credit.sided) {
        const TeamInfo side = teamOf(world, e);
        credit.team = side.team;
        credit.friendlyFire = side.friendlyFire;
        credit.known = side.known;
        credit.sided = true;
    }
    return credit;
}

// Check the phase sides refuse.
// Time O(items), space O(items).
bool CombatSystem::phaseSidesRefuse(const World& world, Entity source, Entity victim) {
    // Egg wars pairs share a side and still fight: canDamage() decides those.
    if (eggWarPair(world, source, victim)) return false;
    // Copied, not held: the second lookup may grow the memo under the first.
    const PhaseCredit attacker = phaseSide(world, source);
    const PhaseCredit& defender = phaseSide(world, victim);
    // canDamage()'s first rule: one flower behind both.
    if (attacker.player != NULL_ENTITY && attacker.player == defender.player) return true;
    // Its last: one side, nobody duelling. Corruption is read live, as there.
    return attacker.known && defender.known && attacker.team == defender.team &&
           !attacker.friendlyFire && !defender.friendlyFire && !isCorrupted(world, attacker.player) &&
           !isCorrupted(world, defender.player);
}

// Query the bodies.
// Time O(n^2), space O(hits + newRefs + rows * iterations).
void CombatSystem::queryBodies(const SpatialGrid& grid, Realm realm, Vec2 center, double radius,
                               std::vector<Entity>& out, const ShotSkip* skip, bool overlapping) {
    if (overlapping)
        grid.queryOverlapping(realm, center, radius, out);
    else
        grid.query(realm, center, radius, out);
    // The server's grid files no shots, but a focused simulation that builds
    // its grid from every body does -- and must not be handed a shot twice.
    if (!filedShots_.empty()) {
        // Choose which entries to remove.
        // Callback time O(1), space O(1).
        out.erase(std::remove_if(out.begin(), out.end(), [&](Entity e) { return isFiledShot(e); }),
                  out.end());
    }
    queryShots(realm, center, radius, out, skip);
}

// Push from impact.
// Time O(items), space O(items).
void CombatSystem::pushFromImpact(World& world, Entity victim, Vec2 offset, double shotMass,
                                  double shotSpeed) {
    if (!world.isAlive(victim)) return;
    // Flowers are not pushed from here. applyKnockback above already writes
    // the flower's displacement and movement drains it; doubling that up would
    // be two shoves for one hit.
    if (!world.has<MobTag>(victim)) return;

    Transform* transform = world.tryGet<Transform>(victim);
    if (transform == nullptr) return;
    const Body* body = world.tryGet<Body>(victim);
    const double push = projectilePush(shotMass, shotSpeed, body ? body->mass : 1.0);
    if (!(push > 0.0)) return;

    const Vec2 direction = offset.normalized();
    if (direction.lengthSq() < 1e-12) return; // exactly co-located: no direction to push along

    // Owed to Knockback::carry rather than to the pending impulse. The impulse
    // holds ONE pending shove and the next hit replaces it, so a petal landing
    // on the same tick would erase the shot's momentum outright; the carry
    // accumulates, and the movement pass spends it as a recoil through the
    // wall resolver. A plain field write, safe inside the impact loop. Only a
    // mob without the component -- none is spawned that way -- falls back to
    // an immediate displacement.
    if (Knockback* kb = world.tryGet<Knockback>(victim)) {
        kb->carry += direction * push;
        return;
    }
    markMoved(victim);
    transform->position += direction * push;
}

} // namespace flix
