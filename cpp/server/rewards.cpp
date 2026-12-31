// What the world hands out, banked into accounts once a tick -- pickups, kills
// and their star bounties -- and the chat lines bosses and rare finds get.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "server/farming_boost.h"
#include <unordered_set>
#include <unordered_map>
#include "server/game_server.h"
#include "shared/ecs/components/replication.h"
#include "shared/ecs/components/universal.h"
#include "shared/ecs/predicates.h"
#include "shared/net/farming_notices.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "server/game_server_internal.h"
#include "server/loot_eligibility.h"
#include "server/text.h"
#include "server/systems/combat.h"
#include "server/systems/loot.h"
#include "server/systems/spawning.h"
#include "shared/game/config.h"
#include "shared/game/generated_map.h"
#include "shared/game/map_elements.h"
#include "shared/game/kill_coins.h"
#include "shared/game/shop.h"

namespace flix {

namespace {

// Leaving stashes the Custom record immediately, but the old body can still
// collect a drop or earn a kill until the end-of-tick destroy runs.
// Check whether the reward can be saved for later.
// Time O(1), space O(1).
bool canBankReward(const Session& session, Realm source) {
    if (source != kCustomRealm) return !session.customRun;
    return session.customRun && session.arena && !session.eventKit;
}

/// "@handle [Flower]" as chat credits a player with a deed: the account's
/// handle in green, then the flower's name -- not the account's -- in yellow
/// brackets. One rendering, so a boss kill and an apex pickup name the same
/// player the same way.
/// Get the credited player markup.
/// Time O(bytes), space O(bytes).
std::string creditedPlayerMarkup(const Session& session) {
    // Escaped: a nameplate is whatever printable text its player typed, and
    // these lines go to everyone. "<!--" cut the rest of the announcement off.
    const std::string& playerName = session.nameplate();
    return "<span style=\"color: #00ff00;\">@" + escapedMarkup(session.username) +
           "</span> [<span style=\"color: yellow;\">" + escapedMarkup(playerName) + "</span>]";
}

} // namespace

// Announce the boss spawns.
// Time O(spawns * bytes + T), space O(bytes + S).
void GameServer::announceBossSpawns() {
    for (const SpawnSystem::BossSpawn& boss : spawning_->bossSpawns) {
        // Trial Grounds are private challenges. Their Super+ mobs still
        // replicate to the owner (and therefore keep their boss bars), but a
        // private chamber must never become global spawn news.
        if (inTrialGrounds(world_, boss.entity)) continue;
        // Nor the admin arena: a boss an admin puts there to test is no news
        // for the rest of the game, and no bot can walk into the arena to it.
        if (boss.realm == kAdminArenaRealm) continue;
        // The bots hear about it too, from the same event and in the same
        // breath. Every path that can put a boss in the world queues one of
        // these -- a band stocking itself in a corner nobody has visited, a
        // nest's escort, the arena, an operator's console -- so there is one
        // place a boss becomes news and no way to add a spawn path that
        // produces one the server says nothing about.
        // Not a wave's: no bot can reach the disc, and one it is told about
        // would hold a callout slot until the wave killed it.
        // Nor the Custom mode's: bots never play it.
        if (boss.realm != kWavesRealm && boss.realm != kCustomRealm) {
            noteBossSighting(boss.entity, clockMillis_);
        }
        // A sacrifice's mob was announced as summoned by the ritual that
        // brought it (announceSacrificeSummon), at any tier.
        const Replicated* replicated = world_.tryGet<Replicated>(boss.entity);
        if (replicated != nullptr && (replicated->spawnFlags & net::SpawnSacrificed) != 0) {
            continue;
        }

        // The mob's display name, never its id: ids are for commands only.
        const std::string& name = content().mob(boss.mobIndex).name;
        // Only meaningful for a boss on the overworld: `section` is that map's
        // 3x3 grid, and another map's coordinates read as a section number that
        // means nothing. See `here` below.
        const int section = sectionAt(boss.position);
        const std::string tier = rarityLabel(boss.rarity);
        // Wrapped in the tier's own colour, as the reference server wraps it.
        // The client parses the markup; sending the announcement bare left it
        // the one boss line in the game with no tier colour on it.
        const std::string opening = rarityBoldTag(boss.rarity);

        // Everyone signed in, flower or not: the title screen draws the same
        // chat box the game does, and a boss's defeat already reaches it.
        // Check for a here.
        // Callback time O(1), space O(1).
        const auto isHere = [&](const Session& session) {
            // Personalised: a player standing in the boss's own section is told
            // it spawned, everyone else that it spawned "somewhere". A band on
            // ANY staged world map can fill with supers now -- difficulty is
            // what makes bosses -- so the boss's OWN realm has to match before
            // its position means anything: two maps are two coordinate spaces,
            // and (9000, 9000) on one is not near (9000, 9000) on the other.
            const Transform* transform =
                session.playing() ? world_.tryGet<Transform>(session.entity) : nullptr;
            // The waves disc is one place: a flower on it is where the boss is.
            return transform != nullptr && transform->realm == boss.realm &&
                   (boss.realm == kWavesRealm || (transform->realm == Realm::Overworld &&
                                                  sectionAt(transform->position) == section));
        };
        const std::string line = opening + "A " + tier + " " + name + " has spawned";
        // The Custom mode's apexes are news to the mode alone: the flowers in
        // it, and whoever has it picked on the title screen.
        if (boss.realm == kCustomRealm) {
            announceToCustom(line + " in the Custom mode!</b>");
            continue;
        }
        // The Infinite has no sections to be "here" in, but every point of it
        // is in a named area: everyone is told which.
        if (const MapData* map = worldMaps_.forRealm(boss.realm);
            map != nullptr && map->endless() != nullptr) {
            const GeneratedSection area = map->endless()->sectionAt(boss.position);
            if (area.key != 0 && !area.name.empty()) {
                const std::string named = line + " in " + escapedMarkup(area.name) + "!</b>";
                announceByPlace(named, named, isHere);
                continue;
            }
        }
        announceByPlace(line + "!</b>", line + " somewhere!</b>", isHere);
    }
    spawning_->bossSpawns.clear();
}

// Bank the pickups.
// Time O(loot * items + loot * bytes + T), space O(S) (expected).
void GameServer::bankPickups() {
    const auto wallMillis = database_.nowMillis();
    for (const LootSystem::Pickup& pickup : loot_->pickups()) {
        // creditedSession, not sessionForEntity: a share paid to a looter
        // who is between lives names the body they last played
        // (LootSystem::banksDownedBody).
        Session* session = creditedSession(pickup.player);
        if (!session || session->userId.empty()) continue;
        if (!canBankReward(*session, pickup.sourceRealm)) continue;
        if (!content().petalAllowedIn(pickup.petalIndex, pickup.sourceRealm)) continue;
        // The bag is read-only on a trial run. The loot system already makes
        // no drop there and lets none be taken; this is the second lock.
        if (session->inTrial() || inTrialGrounds(world_, pickup.player)) continue;

        // The one universal a ground pickup can be (the champion's crown off
        // an Apex kill or Universal event): there is only ever one of each
        // petal at universal, so a flower already holding it takes nothing
        // more, and one that did not is now the only holder. An admin's is outside that rule, as an
        // admin's forge is (tracksUniversals): nobody's is taken for it.
        const bool universal = pickup.rarity == Rarity::Universal;
        // Read, not taken: taking the account's row mutably drops what it
        // keeps rendered for the journal, and the credit below keeps it.
        if (universal && holdsUniversal(viewRecord(*session), pickup.petalIndex)) continue;

        // Into the bag the body is playing with: an arena pickup is the run's,
        // not the account's, until the run ends. The account's goes through
        // Database::addItem, which keeps the other tiers of the row rendered.
        // Boss drops, universals, Hel's sacrifice and temporary bags never scale.
        const bool eligible = !session->eventKit && !session->arena && !universal &&
                              !pickup.fromBoss && !petalIsSacrifice(content().petal(pickup.petalIndex));
        auto* boost = eligible ? activeFarmingBoost(session->userId, wallMillis) : nullptr;
        if (session->eventKit || session->arena) {
            giveToInventory(liveRecord(*session), pickup.petalIndex, pickup.rarity, 1);
        } else if (!boost) {
            database_.addItem(session->userId, pickup.rarity, inventoryKey(pickup.petalIndex), 1);
        } else {
            // The client already counted one pickup at the original rarity.
            // Only send the difference after splitting fractional drops.
            std::string loot;
            bool tookOwn = false;
            for (const auto& [r, n] : farm_boost::boostedDrop(*boost, pickup.rarity)) {
                database_.addItem(session->userId, r, inventoryKey(pickup.petalIndex), n);
                if (r != pickup.rarity) session->stacksDue.note(pickup.petalIndex, r);
                const int extra = r == pickup.rarity ? n - 1 : n;
                if (r == pickup.rarity) tookOwn = true;
                net::appendLootAdjustment(loot, pickup.petalIndex, r, extra);
            }
            if (!tookOwn) net::appendLootAdjustment(loot, pickup.petalIndex, pickup.rarity, -1);
            if (!loot.empty()) {
                if (net::Connection* peer = listener_.find(session->connection)) {
                    sendNotice(*peer, net::NoticeSeverity::Info, loot);
                }
            }
        }
        if (session->eventKit) enforceHostedRules(*session);
        database_.markDirty();

        // Owed, not sent: see sendDueProfiles.
        session->stacksDue.note(pickup.petalIndex, pickup.rarity);
        session->profileDue = true;
        // Only the account's own bag is the one place it may be: a run's or
        // a hosted kit's is not the account, and is not the account's to lose.
        const bool tracked =
            universal && !session->arena && !session->eventKit && tracksUniversals(session->userId);
        if (tracked) claimFoundUniversal(*session, pickup.petalIndex);
        // The Custom mode keeps its own: one found there is taken from the
        // mode's other runs, and from no account.
        if (universal && session->customRun && tracksUniversals(session->userId)) {
            takeCustomUniversals(pickup.petalIndex, session->userId, UniversalTaken::Found);
        }
        if (universal && !tracked) continue;
        announceRarePickup(*session, pickup.petalIndex, pickup.rarity, pickup.caught);
    }
}

// Pay the kill coins.
// Time O(1), space O(1).
void GameServer::payKillCoins(Session& session, Rarity mobRarity) {
    const int coins = killCoinsForKill(mobRarity);
    if (coins <= 0) return;
    // progress(), not recordKill's row: the kill's journal patch carries XP,
    // stars and the kill count, and kill coins are none of those. Taking the
    // row this way writes it whole, once per eternal-or-better kill.
    PlayerRecord& record = session.eventKit                     ? *session.eventKit
                           : session.customRun && session.arena ? *session.arena
                                                                : database_.progress(session.userId);
    record.killCoins += coins;
}

// Bank the kills.
// Time O(kills + T), space O(S) (including account updates).
void GameServer::bankKills() {
    const auto wallMillis = database_.nowMillis();
    std::vector<Bounty::Share> ranked;
    std::vector<Entity> recipients;
    // Connections already credited for the corpse in hand; see the loop.
    std::unordered_set<net::ConnectionId> paidAccounts;
    for (const CombatSystem::DeathRecord& death : combat_->deaths()) {
        if (death.wasPlayer) continue;
        if (inTrialGrounds(world_, death.entity)) continue;
        // The event's root is the one boss that fell. Its segments and
        // summoned helpers never get separate announcements or rewards.
        const UniversalEvent* event = world_.tryGet<UniversalEvent>(death.entity);
        if (event != nullptr && event->root != death.entity) continue;
        const bool universal = event != nullptr;
        const MobType* type = world_.tryGet<MobType>(death.entity);
        if (type == nullptr) continue;
        const Transform* at = world_.tryGet<Transform>(death.entity);
        const Realm source = at != nullptr ? at->realm : Realm::Overworld;
        if (!content().mobAllowedIn(type->configIndex, source)) continue;

        // Gallery credit follows loot eligibility, including slots held by
        // players who have already left. Ranked before the gate below, so a
        // kill whose finisher is gone still goes to who fought it.
        rankContributors(world_, world_.tryGet<Bounty>(death.entity), Credit::IncludeDeparted, ranked);

        // A killing blow that resolves to no living flower -- poison still
        // ticking after its player died, a petal left behind by a flower that
        // is gone -- used to make the kill nobody's: the boss line went out
        // with no name ("A Apex ... has been defeated!") and nobody's gallery
        // or stars saw it, however much damage players had dealt (user's
        // report, 2026-12-15). The ledger still knows who fought it, so the
        // kill is theirs. Only a mob no player ever hurt -- one finished by
        // another mob alone -- is nobody's kill.
        const bool playerKiller = death.killer != NULL_ENTITY && world_.isAlive(death.killer) &&
                                  world_.has<PlayerTag>(death.killer);
        if (!playerKiller && ranked.empty()) {
            announceBossDefeat(death.entity, *type, {});
            reportBossDamage(death.entity, *type);
            continue;
        }
        if (universal) {
            // The usual boss kill line and top damage dealer credit. Whoever
            // qualified for the event's loot (the same per-player damage floor) gets the
            // kill in the gallery's Universal column, once per account; no stars.
            announceBossDefeat(death.entity, *type, ranked);
            const std::string universalMobId = content().mob(type->configIndex).id;
            paidAccounts.clear();
            for (const Entity body : universalRecipients(death.entity)) {
                Session* session = creditedSession(body);
                if (session == nullptr || session->userId.empty()) continue;
                if (!canBankReward(*session, source)) continue;
                if (!paidAccounts.insert(session->connection).second) continue;
                if (shard_ && session->lease == 0 && !session->customRun) {
                    shCreditKill(session->userId, universalMobId, Rarity::Universal, 0.0);
                    continue;
                }
                if (session->eventKit || session->customRun) {
                    liveRecord(*session).recordKill(universalMobId, Rarity::Universal);
                } else {
                    database_.recordKill(session->userId, universalMobId, Rarity::Universal);
                }
                payKillCoins(*session, Rarity::Universal);
                database_.markDirty();
                session->killsDue.note(type->configIndex, Rarity::Universal);
                session->profileDue = true;
            }
            continue;
        }
        selectMobRewardRecipients(world_, death.entity, type->rarity, ranked, &squadIndex_, recipients);

        const std::string mobId = content().mob(type->configIndex).id;
        const int stars = starsForKill(type->rarity);

        paidAccounts.clear();
        for (const Bounty::Share& share : ranked) {
            // Only a flower that landed damage enters the gallery: a squad's
            // passenger is paid its drops and XP, but it did not kill this.
            if (std::find(recipients.begin(), recipients.end(), share.player) == recipients.end()) {
                continue;
            }
            // A contributor who has left still holds their slot -- nobody is
            // promoted into the gap -- but there is no account left to pay.
            // One between lives, on the title screen, has not left.
            Session* session = creditedSession(share.player);
            if (session == nullptr || session->userId.empty()) continue;
            if (!canBankReward(*session, source)) continue;
            // ONE PERSON, ONE KILL. A splitter puts two of somebody's flowers
            // on the same corpse, and both of them are in this ledger; paying
            // each would enter the kill in their gallery twice for the price
            // of wearing the petal. The slot is still spent -- the half that
            // ranked into it keeps it, and nobody is promoted into the gap --
            // which is the same rule loot_eligibility.h applies to drops.
            if (!paidAccounts.insert(session->connection).second) continue;

            if (shard_ && session->lease == 0 && !session->customRun) {
                // Their row is home, or lent to another server they have
                // walked to since: the gateway puts this on it, wherever it is.
                shCreditKill(session->userId, mobId, type->rarity, stars);
                continue;
            }
            // Through the database's own recordKill for the account: it keeps
            // the rest of the row rendered, and a farming flower's row is
            // written to the journal on every kill.
            // The Custom mode's kills, like its stars, are its own record's.
            const bool scratch = session->eventKit || session->customRun;
            PlayerRecord& record = scratch ? liveRecord(*session)
                                           : database_.recordKill(session->userId, mobId, type->rarity);
            if (scratch) record.recordKill(mobId, type->rarity);
            // The weekly board counts real Apex kills only, never Custom's.
            if (!scratch && type->rarity == Rarity::Apex) creditWeeklyApexKill(record);

            // Stars are the mythic-and-above bounty. Awarded on the live entity
            // rather than the record so the HUD sees them this tick;
            // persistPlayer copies them back the same way it does XP.
            // Silently: the reference pays the bounty and updates the star
            // counter, and says nothing. A notice per mythic kill is a line
            // every few seconds in a mythic zone.
            if (stars > 0) {
                if (PlayerProgress* live = world_.tryGet<PlayerProgress>(share.player)) {
                    live->stars += stars;
                    record.stars = live->stars;
                } else {
                    record.stars += stars;
                }
            }
            payKillCoins(*session, type->rarity);
            database_.markDirty();
            if (auto* boost = activeFarmingBoost(session->userId, wallMillis)) {
                const std::string note = farm_boost::onKill(*boost, type->rarity, clockMillis_);
                if (!note.empty()) {
                    if (auto* peer = listener_.find(session->connection)) {
                        sendNotice(*peer, net::NoticeSeverity::Info, note);
                    }
                }
            }

            // Owed, not sent: see sendDueProfiles. The stars ride in every
            // delta's header.
            session->killsDue.note(type->configIndex, type->rarity);
            session->profileDue = true;
        }

        announceBossDefeat(death.entity, *type, ranked);
        reportBossDamage(death.entity, *type);
    }
}

namespace {

/// 950, 12.3k, 450k, 55m, 1.2b: whole units from ten up, one decimal below
/// that, in thousands, millions, billions or trillions. Rounded down, so a
/// figure never reads as more than was dealt.
/// Get the compact damage.
/// Time O(bytes), space O(bytes).
std::string compactDamage(double value) {
    static constexpr struct {
        double scale;
        const char* suffix;
    } kSteps[] = {
        {1e12, "t"}, {1e9, "b"}, {1e6, "m"}, {1e3, "k"}, {1.0, ""},
    };
    value = std::max(0.0, value);
    char buffer[32];
    for (const auto& step : kSteps) {
        if (value < step.scale && step.scale > 1.0) continue;
        const double scaled = value / step.scale;
        const double tenths = std::floor(scaled * 10.0) / 10.0;
        if (scaled >= 10.0 || step.scale == 1.0 || tenths == std::floor(tenths)) {
            std::snprintf(buffer, sizeof buffer, "%.0f%s", std::floor(scaled), step.suffix);
        } else {
            std::snprintf(buffer, sizeof buffer, "%.1f%s", tenths, step.suffix);
        }
        return buffer;
    }
    return "0";
}

} // namespace

// Check the died as boss.
// Time O(1), space O(1).
bool GameServer::diedAsBoss(Entity mob, const MobType& type) const {
    if (const UniversalEvent* event = world_.tryGet<UniversalEvent>(mob)) {
        if (event->root != mob) return false;
    }
    // The tiers announced on the way out are exactly the tiers announced on the
    // way in -- ONE constant, so raising kAnnouncedRarity cannot leave chat
    // mourning a boss nobody was told about. An ultra dies as quietly as it
    // spawned.
    if (rarityIndex(type.rarity) < rarityIndex(kAnnouncedRarity)) return false;
    // Nor does a prestige biome's super, whose spawn was never announced
    // either: there it is the bands' everyday stock (shared/game/prestige.h).
    // Nor a wave's, below eternal, for the same reason (announceIfNotable).
    // Nor a super born on ground that grows them as everyday stock
    // (kQuietBossChance): its spawn was silent, so its defeat is.
    if (world_.has<QuietBoss>(mob)) return false;
    if (const Transform* at = world_.tryGet<Transform>(mob)) {
        if (worldMaps_.isPrestige(at->realm)) return false;
        if (at->realm == kWavesRealm && rarityIndex(type.rarity) < rarityIndex(Rarity::Eternal)) {
            return false;
        }
    }
    // The head's death is the animal's. A centipede's beads each carry their
    // own ledger and die one by one, and a line per bead would be ten more
    // deaths than the one spawn line chat was given.
    if (content().mob(type.configIndex).chainBody) return false;
    // A flower's summon was never announced on the way in, and losing one is
    // not a boss falling -- it simply hatches again.
    if (world_.has<Pet>(mob)) return false;
    return true;
}

// Report the boss damage.
// Time O(contributors + items * bytes + T), space O(contributors + bytes + S) (expected, amortized).
void GameServer::reportBossDamage(Entity mob, const MobType& type) {
    if (type.rarity != Rarity::Super && type.rarity != Rarity::Apex) return;
    // Only a mob that died as a BOSS: the same test the defeat line makes, so
    // a prestige twin's or a wave's super, or one from ground that grows them
    // as stock, is not followed by a damage line either.
    if (!diedAsBoss(mob, type)) return;
    // The Custom mode tells nobody about a kill (see announceBossDefeat).
    if (const Transform* at = world_.tryGet<Transform>(mob); at && at->realm == kCustomRealm) {
        return;
    }
    const Bounty* bounty = world_.tryGet<Bounty>(mob);
    if (bounty == nullptr) return;

    // One line per PERSON: a splitter's two halves are two rows of the same
    // account, and what they dealt is one figure.
    std::vector<std::pair<net::ConnectionId, double>> dealt;
    std::unordered_map<net::ConnectionId, std::size_t> rowByConnection;
    for (const Bounty::Share& share : bounty->contributors()) {
        if (share.damage <= 0.0) continue;
        if (world_.isAlive(share.player) && !world_.has<PlayerTag>(share.player)) continue;
        const Session* session = creditedSession(share.player);
        if (session == nullptr || !session->authenticated()) continue;
        const auto [row, added] = rowByConnection.emplace(session->connection, dealt.size());
        if (added) dealt.emplace_back(session->connection, 0.0);
        dealt[row->second].second += share.damage;
    }
    if (dealt.empty()) return;

    const std::string target =
        std::string(rarityLabel(type.rarity)) + " " + content().mob(type.configIndex).name;
    for (const auto& [connectionId, damage] : dealt) {
        net::Connection* connection = listener_.find(connectionId);
        if (connection == nullptr) continue;
        sendChatTo(*connection, net::ChatChannel::System, "",
                   "<b style=\"color: #6666ff;\">You dealt " + compactDamage(damage) +
                       " damage to the " + target + ".</b>");
    }
}

// Announce the boss defeat.
// Time O(bytes + T), space O(bytes + S).
void GameServer::announceBossDefeat(Entity mob, const MobType& type,
                                    const std::vector<Bounty::Share>& ranked) {
    if (!diedAsBoss(mob, type)) return;
    // A boss killed in the admin arena dies as quietly as it spawned there,
    // and one in the Custom mode too: its spawn is the mode's news, never its
    // kill.
    const Transform* at = world_.tryGet<Transform>(mob);
    if (at != nullptr && (at->realm == kAdminArenaRealm || at->realm == kCustomRealm)) return;
    const std::string& name = content().mob(type.configIndex).name;
    const std::string opening = rarityBoldTag(type.rarity) + "A " + rarityLabel(type.rarity) + " " +
                                name + " has been defeated";
    // Broadcast the reward announcement.
    // Callback time O(T), space O(S) (including broadcastChat()).
    const auto announce = [&](const std::string& line) {
        broadcastChat(net::ChatChannel::System, "", line);
    };

    // Credited to the top damage dealer alone, whatever the kill was shared
    // with: `ranked` is already sorted by damage, so that is its first row.
    // No player to credit -- a mob's kill, or a top dealer who has left --
    // still gets the line, without the "by". One who died and has not spawned
    // again has not left: their rows move to their next body when it is made
    // (Session::lastBody), and until then creditedSession still finds them.
    const Session* session = ranked.empty() ? nullptr : creditedSession(ranked.front().player);
    if (session == nullptr || !session->authenticated()) {
        announce(opening + "!</b>");
        return;
    }

    announce(opening + " by " + creditedPlayerMarkup(*session) + "</b>");
}

// Announce the rare pickup.
// Time O(bytes + T), space O(bytes + S).
void GameServer::announceRarePickup(const Session& session, std::uint16_t petalIndex, Rarity rarity,
                                    bool caught) {
    if (petalIndex >= content().petalCount()) return;
    // Whatever a flower picks up in the Custom mode, nobody is told.
    if (session.customRun) return;
    // The crown has florr's own line (Chat/PetalFoundNamed/champion_crown),
    // and only at universal: that one is "The" crown, of which there is only
    // ever one. Every lower tier is picked up in silence.
    if (petalLendsBasic(content().petal(petalIndex))) {
        if (rarity != Rarity::Universal) return;
        broadcastChat(net::ChatChannel::System, "",
                      rarityBoldTag(rarity) + "The " + content().petal(petalIndex).name +
                          " has been taken by " + creditedPlayerMarkup(session) + "!</b>");
        return;
    }
    if (rarityIndex(rarity) < rarityIndex(Rarity::Apex)) return;
    // "The Universal", as the forge says it: there is only ever one of each
    // petal at universal.
    const char* article = rarity == Rarity::Universal ? "The" : "An";
    const std::string line = rarityBoldTag(rarity) + article + " " + rarityLabel(rarity) + " " +
                             content().petal(petalIndex).name +
                             (caught ? " has been caught by " : " has been collected by ") +
                             creditedPlayerMarkup(session) + "!</b>";
    broadcastChat(net::ChatChannel::System, "", line);
}

} // namespace flix
