// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include <fstream>
#include <iterator>

#include "server/systems/combat.h"
#include "server/systems/loot.h"
#include "server/systems/spawning.h"
#include "shared/game/realm.h"
#include "shared/game/trials.h"
#include "test.h"

using namespace flix;

// Check that trials have two floors for every rarity through apex.
// Time O(1), space O(1).
TEST(trials_have_two_floors_for_every_rarity_through_apex) {
    CHECK_EQ(kTrialFloorCount, 20);
    for (int floor = 1; floor <= kTrialFloorCount; ++floor) {
        CHECK_EQ(rarityIndex(trialRarity(floor)), (floor - 1) / 2);
        CHECK_EQ(trialIsWaveFloor(floor), floor % 2 == 0);
    }
    CHECK_EQ(trialRarity(1), Rarity::Common);
    CHECK_EQ(trialRarity(16), Rarity::Super);
    CHECK_EQ(trialRarity(17), Rarity::Eternal);
    CHECK_EQ(trialRarity(20), Rarity::Apex);
}

// Check that trial realms are private generated discs.
// Time O(1), space O(1).
TEST(trial_realms_are_private_generated_discs) {
    CHECK_EQ(kTrialRealmCount, 24);
    for (int i = 0; i < kTrialRealmCount; ++i) {
        const Realm realm = trialRealm(i);
        CHECK(isTrialRealm(realm));
        CHECK(isDiscRealm(realm));
        CHECK(!isWorldRealm(realm));
        CHECK_EQ(trialRealmIndex(realm), i);
        CHECK(realm != kWavesRealm);
    }
}

// Check that trial introduction floors are smaller than wave floors.
// Time O(1), space O(1).
TEST(trial_introduction_floors_are_smaller_than_wave_floors) {
    for (int chamber = 1; chamber <= kTrialChambersPerFloor; ++chamber) {
        CHECK(trialMobCount(1, chamber) < trialMobCount(2, chamber));
    }
    CHECK_EQ(trialMobCount(1, 1), 1);
    CHECK_EQ(trialMobCount(2, 3), 7);
}

// Check that trial chambers alternate death and timed rules.
// Time O(1), space O(1).
TEST(trial_chambers_alternate_death_and_timed_rules) {
    CHECK_EQ(trialChallenge(1, 1), TrialChallenge::Defeat);
    CHECK_EQ(trialChallenge(1, 2), TrialChallenge::Timed);
    CHECK_EQ(trialChallenge(1, 3), TrialChallenge::Defeat);
    for (int floor : {19, 20}) {
        for (int chamber = 1; chamber <= kTrialChambersPerFloor; ++chamber) {
            CHECK_EQ(trialChallenge(floor, chamber), TrialChallenge::Defeat);
        }
    }
    CHECK(trialFailureSeconds(20, 2) > trialThreeStarSeconds(20, 2));
}

// Check that trial chambers split their enemies into deliberate waves.
// Time O(1), space O(1).
TEST(trial_chambers_split_their_enemies_into_deliberate_waves) {
    CHECK_EQ(trialWaveCount(1, 2), 2);
    CHECK_EQ(trialMobsInWave(1, 2, 1), 1);
    CHECK_EQ(trialMobsInWave(1, 2, 2), 1);
    CHECK_EQ(trialWaveCount(2, 3), 3);
    CHECK_EQ(trialMobsInWave(2, 3, 1), 3);
    CHECK_EQ(trialMobsInWave(2, 3, 2), 2);
    CHECK_EQ(trialMobsInWave(2, 3, 3), 2);
}

// Check that trial apexes keep the health from before the balance buffs.
// Time O(1), space O(1).
TEST(trial_apexes_keep_the_health_from_before_the_balance_buffs) {
    // The Nov 23 and Nov 24 balance updates doubled wild apex health twice.
    CHECK_NEAR(trialMobHealthScale(Rarity::Apex) *
                   kMobHealthScale[static_cast<std::size_t>(rarityIndex(Rarity::Apex))],
               2e8, 1e-3);
    CHECK(trialMobHealthScale(Rarity::Apex) <= 1.0);
    for (int i = 0; i < rarityIndex(Rarity::Apex); ++i) {
        CHECK_EQ(trialMobHealthScale(static_cast<Rarity>(i)), 1.0);
    }
}

// Check that apex trial layout keeps the requested concurrency.
// Time O(items), space O(1).
TEST(apex_trial_layout_keeps_the_requested_concurrency) {
    for (int chamber = 1; chamber <= 3; ++chamber) {
        for (int wave = 1; wave <= trialWaveCount(19, chamber); ++wave) {
            CHECK_EQ(trialMobsInWave(19, chamber, wave), 1);
        }
    }
    CHECK_EQ(trialWaveCount(20, 1), 3);
    CHECK_EQ(trialMobsInWave(20, 1, 3), 1);
    CHECK_EQ(trialWaveCount(20, 2), 1);
    CHECK_EQ(trialMobsInWave(20, 2, 1), 2);
    CHECK_EQ(trialWaveCount(20, 3), 2);
    CHECK_EQ(trialMobsInWave(20, 3, 1), 2);
    CHECK_EQ(trialMobsInWave(20, 3, 2), 2);
}

// Check that timed trial limits scale with floor difficulty.
// Time O(1), space O(1).
TEST(timed_trial_limits_scale_with_floor_difficulty) {
    CHECK(trialThreeStarSeconds(8, 2) > trialThreeStarSeconds(2, 2));
    CHECK(trialThreeStarSeconds(18, 2) > trialThreeStarSeconds(8, 2));
    CHECK(trialTwoStarSeconds(18, 2) > trialThreeStarSeconds(18, 2));
    CHECK(trialOneStarSeconds(18, 2) > trialTwoStarSeconds(18, 2));
    CHECK(trialFailureSeconds(18, 2) > trialOneStarSeconds(18, 2));
}

// Check that trial chamber fits its mobs.
// Time O(1), space O(1).
TEST(trial_chamber_fits_its_mobs) {
    // A Common-sized body fights in a room about a screen across; bigger bodies and more of them
    // grow it, and the spawn ring always stays inside the disc.
    CHECK(trialChamberRadius(30.0, 1) <= 1200.0);
    CHECK(trialChamberRadius(300.0, 1) > trialChamberRadius(30.0, 1));
    CHECK(trialChamberRadius(1500.0, 2) > trialChamberRadius(300.0, 2));
    CHECK(trialChamberRadius(30.0, 12) > trialChamberRadius(30.0, 1));
    for (double r : {10.0, 100.0, 1000.0}) {
        for (int n : {1, 2, 5, 9}) {
            CHECK(trialSpawnRadius(r, n) + r < trialChamberRadius(r, n));
        }
    }
}

// Check that only eternal and apex trials refresh.
// Time O(1), space O(1).
TEST(only_eternal_and_apex_trials_refresh) {
    CHECK(!trialIsRefreshing(16));
    CHECK(trialIsRefreshing(17));
    CHECK(trialIsRefreshing(20));
}

// Check that trial reward bundles scale with floor and keep a separate full clear bonus.
// Time O(items), space O(1).
TEST(trial_reward_bundles_scale_with_floor_and_keep_a_separate_full_clear_bonus) {
    CHECK_EQ(trialBaseRewardStars(1), 25);
    CHECK_EQ(trialBaseRewardXp(1), 1500.0);
    CHECK_EQ(trialBaseRewardPetals(1), 1);
    CHECK_EQ(trialBaseRewardStars(17), 164025);
    CHECK_EQ(trialBaseRewardXp(17), 98304000.0);
    CHECK_EQ(trialBaseRewardStars(20), 615093);
    CHECK_EQ(trialBaseRewardXp(20), 491520000.0);
    CHECK_EQ(trialBaseRewardPetals(20), 100);
    CHECK_EQ(trialRewardRarity(20), Rarity::Eternal);
    CHECK_EQ(trialFullRewardStars(20), 307546);
    CHECK_EQ(trialFullRewardXp(20), 245760000.0);
    CHECK_EQ(trialFullRewardPetals(20), 20);
    CHECK_EQ(trialRewardRarity(18), Rarity::Eternal);
    CHECK_EQ(trialBaseRewardPetals(18), 4);
    CHECK(trialBaseRewardStars(18) > trialBaseRewardStars(17));
    CHECK(trialBaseRewardXp(19) > trialBaseRewardXp(18));
}

// Check that trial reward petals are an explicit safe allowlist.
// Time O(bytes), space O(bytes).
TEST(trial_reward_petals_are_an_explicit_safe_allowlist) {
    for (int floor = 1; floor <= kTrialFloorCount; ++floor) {
        const std::string_view petal = trialRewardPetal(floor);
        CHECK(petal != "c++");
        CHECK(petal != "c--");
        CHECK(petal != "test_explosive");
        CHECK(petal != "glitch");
    }
    CHECK(trialRewardPetal(17) == "bone");
    CHECK(trialRewardPetal(18) == "bone");
    CHECK(trialRewardPetal(19) == "rock");
    CHECK(trialRewardPetal(20) == "rock");
}

// ---------------------------------------------------------------------------
// Moving between chambers
// ---------------------------------------------------------------------------

#include "server_harness.h"

namespace {
std::int64_t trialWallMillis = 0;
// Get the trial test clock.
// Time O(1), space O(1).
std::int64_t trialTestClock() { return trialWallMillis; }
}

// Check that a trial update resets only refreshing progress and time alone resets nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_trial_update_resets_only_refreshing_progress_and_time_alone_resets_nothing) {
    using namespace flix::testsupport;
    trialWallMillis = 1796112000000ll; // December 1, 2026.
    Harness h("trial-refresh",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [=](const std::string& path) {
                  seedUser(path, "rotator", "password7");
                  Database db;
                  std::string error;
                  if (!db.load(path, error)) return;
                  const Account* account = db.findUser("rotator");
                  if (account == nullptr) return;
                  Json& saved = db.progress(account->id).extra["trialGrounds"];
                  saved["unlocked"] = true;
                  // Saved under the trial update before this build's.
                  saved["season"] = kTrialSeason - 1;
                  saved["cleared"] = (1 << kTrialFloorCount) - 1;
                  saved["claimedReward"] = (1 << kTrialFloorCount) - 1;
                  saved["fullReward"] = (1 << kTrialFloorCount) - 1;
                  Json rooms = Json::array();
                  for (int floor = 1; floor <= kTrialFloorCount; ++floor) {
                      Json scores = Json::array();
                      for (int room = 0; room < kTrialChambersPerFloor; ++room) scores.push(3);
                      rooms.push(std::move(scores));
                  }
                  saved["chamberStars"] = std::move(rooms);
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    const_cast<Database&>(h.server.database()).setClock(&trialTestClock);
    NetClient client;
    CHECK(loginAs(h, client, "rotator", "password7"));
    // Check whether trial progress has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialProgress().known; }));
    const auto& progress = client.trialProgress();
    CHECK_EQ(progress.season, static_cast<unsigned>(kTrialSeason));
    CHECK_EQ(progress.unlockedFloor, 17);
    CHECK(progress.discovered);
    CHECK_EQ(progress.buff, TrialBuffKind::AllDamage);
    for (int floor = 1; floor <= kTrialFloorCount; ++floor) {
        CHECK_EQ(progress.cleared[floor - 1], !trialIsRefreshing(floor));
        CHECK_EQ(progress.bestStars[floor - 1], trialIsRefreshing(floor) ? 0 : 9);
        CHECK(!progress.claimable[floor - 1]);
    }
    client.claimTrialReward(20);
    // Check whether the trial reward arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialReward().known; }));
    CHECK(!client.trialReward().ok);

    const Session* session = GameServerPeer::sessionOf(h.server, "rotator");
    if (session == nullptr) { CHECK(false); return; }
    // Enter the test world and wait for the player.
    // Callback time O(bytes + T), space O(bytes + S) (including joinGame() and stepUntil()).
    const auto play = [&](int floor) {
        client.leftWorld = false;
        client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":" + std::to_string(floor),
                        "rotator", false);
        // Check whether the trial has reached the expected state.
        // Callback time O(1), space O(1).
        return h.stepUntil({&client}, [&] {
            return client.trial().phase == TrialPhase::Preparing && client.trial().floor == floor;
        });
    };
    // Leave the game and wait for the server reply.
    // Callback time O(T), space O(S) (including leaveGame() and stepUntil()).
    const auto leave = [&] {
        client.leaveGame();
        // Check the departure from the game.
        // Callback time O(1), space O(1).
        return h.stepUntil({&client}, [&] { return client.leftWorld; });
    };
    const auto& trials = GameServerPeer::trials(h.server);
    if (!play(17)) { CHECK(false); return; }
    const auto before = trials[trialRealmIndex(session->trialRealm)];
    if (!leave()) { CHECK(false); return; }

    // Saving a chamber on Floor 17 lets its reward be earned again, while
    // the first sixteen floors still show as claimed.
    if (!play(17)) { CHECK(false); return; }
    client.startTrialChamber();
    // Check whether the trial has reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trial().phase == TrialPhase::Active; }));
    std::vector<Entity> mobs;
    Query<TrialMob>{h.server.world()}.collect(mobs);
    for (Entity mob : mobs) h.server.world().add<Dead>(mob);
    // Check whether the trial has reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.trial().phase == TrialPhase::Preparing && client.trial().chamber == 2;
    }));
    CHECK(progress.claimable[16]);
    CHECK(!progress.claimable[15]);
    CHECK_EQ(progress.bestStars[15], 9);
    const int floor17Stars = progress.bestStars[16];
    CHECK(floor17Stars > 0);

    // A year goes by with no trial update: the run carries on, and neither
    // the score nor the rotation changes.
    trialWallMillis += 365ll * 24 * 60 * 60 * 1000;
    h.step(40, {&client});
    CHECK(!client.leftWorld);
    CHECK_EQ(client.trial().phase, TrialPhase::Preparing);
    CHECK_EQ(client.trial().chamber, 2);
    if (!leave()) { CHECK(false); return; }
    CHECK_EQ(progress.season, static_cast<unsigned>(kTrialSeason));
    CHECK_EQ(progress.bestStars[16], floor17Stars);
    CHECK(progress.claimable[16]);
    CHECK_EQ(progress.bestStars[15], 9);

    if (!play(17)) { CHECK(false); return; }
    const auto& after = trials[trialRealmIndex(session->trialRealm)];
    CHECK_EQ(after.biome, before.biome);
    CHECK(after.roster == before.roster);
    if (!leave()) { CHECK(false); return; }
}

// Check that trial blessing boosts all player damage kinds only inside trials.
// Time O(T), space O(S) (including World() and applyDamage()).
TEST(trial_blessing_boosts_all_player_damage_kinds_only_inside_trials) {
    World world;
    CombatSystem combat;
    const Realm realm = trialRealm(0);
    const Entity player = world.create();
    world.add<PlayerTag>(player);
    world.add<Transform>(player, Transform{{}, 0.0, realm});
    world.add<TrialBuff>(player, TrialBuff{static_cast<std::uint8_t>(kTrialActiveBuff)});
    const Entity pet = world.create();
    world.add<Pet>(pet, Pet{player});
    const Entity shot = world.create();
    world.add<Projectile>(shot, Projectile{pet, player});
    const Entity enemy = world.create();
    world.add<Health>(enemy, Health{1000.0, 1000.0});
    world.add<Transform>(enemy, Transform{{}, 0.0, realm});
    for (const auto kind : {DamageKind::Direct, DamageKind::Periodic, DamageKind::Poison,
                            DamageKind::Lightning, DamageKind::Recoil, DamageKind::Reflect,
                            DamageKind::Glitch, DamageKind::GlitchDrip}) {
        const double before = world.get<Health>(enemy).current;
        combat.applyDamage(world, enemy, player, 10.0, 0.0, kind);
        CHECK_NEAR(before - world.get<Health>(enemy).current, 11.0, 1e-6);
    }
    for (Entity source : {pet, shot, NULL_ENTITY}) {
        const double before = world.get<Health>(enemy).current;
        combat.applyDamage(world, enemy, source, 10.0, 0.0, DamageKind::Direct);
        CHECK_NEAR(before - world.get<Health>(enemy).current,
                   source == NULL_ENTITY ? 10.0 : 11.0, 1e-6);
    }
    world.get<Transform>(enemy).realm = Realm::Overworld;
    world.get<Transform>(player).realm = Realm::Overworld;
    const double before = world.get<Health>(enemy).current;
    combat.applyDamage(world, enemy, player, 10.0, 0.0, DamageKind::Direct);
    CHECK_NEAR(before - world.get<Health>(enemy).current, 10.0, 1e-6);
}

// Check that trial chamber results save before failure or leaving.
// Time O(setup + ticks * tickCost), space O(state).
TEST(trial_chamber_results_save_before_failure_or_leaving) {
    using namespace flix::testsupport;
    Harness h("trial-teleport",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [](const std::string& path) {
                  seedUser(path, "trialist", "password7");
                  // The Trial Grounds open only once the secret room is found.
                  Database db;
                  std::string error;
                  db.load(path, error);
                  const Account* account = db.findUser("trialist");
                  if (account == nullptr) return;
                  db.progress(account->id).extra["trialGrounds"]["unlocked"] = true;
                  db.markDirty();
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "trialist", "password7"));
    client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":1", "trialist", false);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    Session* session = GameServerPeer::sessionOf(h.server, "trialist");
    if (session == nullptr) { CHECK(false); return; }
    std::remove_reference_t<decltype(GameServerPeer::trials(h.server)[0])>* run = nullptr;
    for (auto& trial : GameServerPeer::trials(h.server)) {
        if (trial.owner == session->connection) run = &trial;
    }
    if (run == nullptr) { CHECK(false); return; }
    // A chamber waits in Preparing until the player presses Start.
    CHECK(run->phase == TrialPhase::Preparing);
    client.startTrialChamber();
    // Check the expected phase.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return run->phase == TrialPhase::Active; }, 200));
    CHECK_EQ(run->chamber, 1);
    // Starting the first chamber is no teleport.
    CHECK(!client.takeTeleported());

    World& world = h.server.world();
    // Kill the wave.
    // Callback time O(entities + mobs), space O(mobs).
    const auto killWave = [&] {
        std::vector<Entity> wave;
        Query<TrialMob> mobs{world};
        mobs.collect(wave);
        for (Entity mob : wave) world.add<Dead>(mob);
    };
    // Wait the phase.
    // Callback time O(T), space O(S) (including stepUntil()).
    const auto waitPhase = [&](TrialPhase phase, int chamber) {
        // Check whether the trial has reached the expected state.
        // Callback time O(1), space O(1).
        return h.stepUntil({&client}, [&] {
            return client.trial().phase == phase && client.trial().chamber == chamber;
        }, 200);
    };
    run->deaths = 3;
    world.get<Transform>(session->entity).position = kWavesCentre + Vec2{400.0, 0.0};
    killWave();
    // A cleared room goes straight on to the next one, through the iris.
    CHECK(waitPhase(TrialPhase::Preparing, 2));
    CHECK_EQ(client.trial().stars, 0);
    CHECK(client.trialProgress().claimable[0]);
    CHECK_EQ(client.trialProgress().unlockedFloor, 1);
    CHECK_EQ(run->chamber, 2);
    CHECK(client.takeTeleported());
    CHECK(distance(world.get<Transform>(session->entity).position, kWavesCentre) < 50.0);
    client.startTrialChamber();
    CHECK(waitPhase(TrialPhase::Active, 2));
    killWave();
    // Check whether the wave has reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return run->wave == 2; }, 200));
    run->chamberStartedMillis = GameServerPeer::clockMillis(h.server) -
                                (trialThreeStarSeconds(1, 2) + 1.0) * 1000.0;
    killWave();
    CHECK(waitPhase(TrialPhase::Preparing, 3));
    CHECK_EQ(client.trial().stars, 2);
    CHECK_EQ(client.trialProgress().bestStars[0], 2);
    client.startTrialChamber();
    CHECK(waitPhase(TrialPhase::Active, 3));
    run->deaths = 3;
    world.add<Dead>(session->entity);
    // Check the departure from the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.leftWorld; }, 200));
    CHECK_EQ(client.trial().phase, TrialPhase::Failed);
    CHECK_EQ(client.trialProgress().bestStars[0], 2);
    CHECK(!client.trialProgress().cleared[0]);
    client.claimTrialReward(1);
    // Check whether the trial reward arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialReward().ok; }, 200));
    CHECK_EQ(client.trialReward().stars, 16u);
    CHECK_EQ(client.trialReward().xp, 1000.0);
    CHECK(!client.trialProgress().claimable[0]);

    client.leftWorld = false;
    client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":1", "trialist", false);
    CHECK(waitPhase(TrialPhase::Preparing, 1));
    client.startTrialChamber();
    CHECK(waitPhase(TrialPhase::Active, 1));
    run->deaths = 1;
    killWave();
    for (int chamber = 2; chamber <= 3; ++chamber) {
        CHECK(waitPhase(TrialPhase::Preparing, chamber));
        client.startTrialChamber();
        CHECK(waitPhase(TrialPhase::Active, chamber));
        killWave();
        // Check whether the wave has reached the expected state.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&client}, [&] { return run->wave == 2; }, 200));
        killWave();
    }
    // The last room ends the floor at once and goes back to the picker.
    // Check the departure from the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.leftWorld; }, 200));
    CHECK_EQ(client.trial().phase, TrialPhase::Complete);
    CHECK_EQ(client.trialProgress().bestStars[0], 8);
    CHECK_EQ(client.trialProgress().unlockedFloor, 2);

    client.leftWorld = false;
    client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":1", "trialist", false);
    CHECK(waitPhase(TrialPhase::Preparing, 1));
    client.startTrialChamber();
    CHECK(waitPhase(TrialPhase::Active, 1));
    killWave();
    CHECK(waitPhase(TrialPhase::Preparing, 2));
    CHECK_EQ(client.trial().stars, 3);
    client.leaveGame();
    // Check the departure from the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.leftWorld; }, 200));
    CHECK_EQ(client.trial().phase, TrialPhase::Failed);
    CHECK_EQ(client.trialProgress().bestStars[0], 9);
    CHECK(client.trialProgress().claimable[0]);
    client.claimTrialReward(1);
    // Check whether the trial reward arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialReward().fullBonus; }, 200));
    CHECK_EQ(client.trialReward().stars, 21u);
    CHECK_EQ(client.trialReward().xp, 1250.0);
    CHECK(!client.trialProgress().claimable[0]);
}

// Check that trial apex floor twenty spawns ocean pairs and counts each leech once.
// Time O(setup + ticks * tickCost), space O(state).
TEST(trial_apex_floor_twenty_spawns_ocean_pairs_and_counts_each_leech_once) {
    using namespace flix::testsupport;
    Harness h("trial-ocean",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [](const std::string& path) {
                  seedUser(path, "diver", "password7");
                  Database db;
                  std::string error;
                  if (!db.load(path, error)) return;
                  const Account* account = db.findUser("diver");
                  if (account == nullptr) return;
                  Json& saved = db.progress(account->id).extra["trialGrounds"];
                  saved["season"] = kTrialSeason;
                  saved["unlocked"] = true;
                  saved["cleared"] = (1 << 19) - 1;
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "diver", "password7"));
    client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":20", "diver", false);
    // Wait the phase.
    // Callback time O(T), space O(S) (including stepUntil()).
    const auto waitPhase = [&](TrialPhase phase, int chamber) {
        // Check whether the trial has reached the expected state.
        // Callback time O(1), space O(1).
        return h.stepUntil({&client}, [&] {
            return client.trial().phase == phase && client.trial().chamber == chamber;
        }, 200);
    };
    CHECK(waitPhase(TrialPhase::Preparing, 1));
    const Session* session = GameServerPeer::sessionOf(h.server, "diver");
    if (session == nullptr || !session->playing()) { CHECK(false); return; }
    const auto& run = GameServerPeer::trials(h.server)[trialRealmIndex(session->trialRealm)];
    CHECK_EQ(run.biome, WaveBiome::Ocean);
    World& world = h.server.world();
    for (int chamber = 1; chamber <= 3; ++chamber) {
        if (!waitPhase(TrialPhase::Preparing, chamber)) { CHECK(false); return; }
        client.startTrialChamber();
        CHECK(waitPhase(TrialPhase::Active, chamber));
        for (int wave = 1; wave <= trialWaveCount(20, chamber); ++wave) {
            // Check whether the wave has reached the expected state.
            // Callback time O(1), space O(1).
            CHECK(h.stepUntil({&client}, [&] { return run.wave == wave; }, 200));
            int heads = 0;
            int segments = 0;
            Entity lastHead = NULL_ENTITY;
            std::vector<Entity> defeated;
            Query<TrialMob, MobType> mobs{world};
            // Collect matching mobs.
            // Callback time O(bytes), space O(bytes) (amortized).
            mobs.each([&](Entity entity, TrialMob&, MobType& type) {
                if (world.has<Dead>(entity)) return;
                CHECK_EQ(type.rarity, Rarity::Apex);
                // Trial apexes stand at the pre-balance 2e8 scale, not the wild 8e8.
                const double expected = content().mobStats(type.configIndex, Rarity::Apex).health *
                                        trialMobHealthScale(Rarity::Apex);
                CHECK_NEAR(world.get<Health>(entity).max, expected, expected * 1e-9);
                CHECK_NEAR(world.get<Health>(entity).current, expected, expected * 1e-9);
                const std::string_view id = content().mob(type.configIndex).id;
                const auto* link = world.tryGet<BodySegment>(entity);
                if (link != nullptr && !link->head) {
                    ++segments;
                } else {
                    ++heads;
                    lastHead = entity;
                    if (chamber == 1) CHECK(id == "sponge" || id == "bubble" || id == "shell");
                    if (chamber == 2) CHECK(id == "crab");
                    if (chamber == 3) CHECK(id == (wave == 1 ? "jellyfish" : "leech"));
                }
                defeated.push_back(entity);
            });
            // On the last wave one head stays up, so the count can be read
            // before the cleared room moves on: a leech counts once, by its head.
            const bool lastWave = wave == trialWaveCount(20, chamber);
            for (Entity entity : defeated) {
                if (lastWave && entity == lastHead) continue;
                world.add<Dead>(entity);
            }
            CHECK_EQ(heads, trialMobsInWave(20, chamber, wave));
            if (chamber == 3 && wave == 2) {
                CHECK(segments > 0);
            }
            if (lastWave) {
                // Check whether the trial has reached the expected state.
                // Callback time O(1), space O(1).
                CHECK(h.stepUntil({&client}, [&] {
                    return client.trial().killed == trialMobCount(20, chamber) - 1;
                }, 200));
                world.add<Dead>(lastHead);
            }
        }
    }
    // Check the departure from the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.leftWorld; }, 200));
    CHECK_EQ(client.trial().phase, TrialPhase::Complete);
}

// Check that trial progress flags are stored as bitmasks.
// Time O(setup + ticks * tickCost), space O(state).
TEST(trial_progress_flags_are_stored_as_bitmasks) {
    using namespace flix::testsupport;
    // Floor 1 was cleared with 5 stars before the star requirement. Floors
    // 2–3 have 9. Floor 3 has its 9-star bonus still to come.
    Harness h("trial-masks",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [](const std::string& path) {
                  seedUser(path, "packer", "password7");
                  Database db;
                  std::string error;
                  db.load(path, error);
                  const Account* account = db.findUser("packer");
                  if (account == nullptr) return;
                  Json root = Json::object();
                  root["season"] = 0;
                  root["unlocked"] = true;
                  root["cleared"] = 0b111;
                  root["claimedReward"] = 0b101;
                  root["fullReward"] = 0b001;
                  Json best = Json::array();
                  for (int i = 0; i < kTrialFloorCount; ++i) {
                      best.push(i == 0 ? 5 : i < 3 ? 9 : 0);
                  }
                  root["bestStars"] = std::move(best);
                  db.progress(account->id).extra["trialGrounds"] = std::move(root);
                  db.markDirty();
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "packer", "password7"));
    // Check whether trial progress has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialProgress().known; }, 200));
    CHECK_EQ(client.trialProgress().unlockedFloor, 4);
    CHECK(!client.trialProgress().claimable[0]);
    CHECK(client.trialProgress().claimable[1]);
    CHECK(client.trialProgress().claimable[2]);

    // Claiming floor 3's bonus sets its fullReward bit and nothing else.
    client.claimTrialReward(3);
    // Check whether the trial reward arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialReward().known; }, 200));
    CHECK(client.trialReward().ok);
    CHECK(client.trialReward().fullBonus);
    Session* session = GameServerPeer::sessionOf(h.server, "packer");
    if (session == nullptr) { CHECK(false); return; }
    const PlayerRecord* record = h.server.database().findProgress(session->userId);
    if (record == nullptr) { CHECK(false); return; }
    const Json& stored = record->extra["trialGrounds"];
    CHECK_EQ(stored["cleared"].asInt(), 0b111);
    CHECK_EQ(stored["claimedReward"].asInt(), 0b101);
    CHECK_EQ(stored["fullReward"].asInt(), 0b101);
    CHECK_EQ(stored["grandfatheredUnlocks"].asInt(), 0b001);

    // And it reads back: floor 3 is now fully paid.
    client.claimTrialReward(3);
    // Check whether the trial reward arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialReward().floor == 3 &&
                                              !client.trialReward().ok; }, 200));
    CHECK_EQ(GameServerPeer::unlockedTrialFloor(h.server, *session), 4);
}

// Check that trial next floor unlocks at six stars after a full clear.
// Time O(setup + ticks * tickCost), space O(state).
TEST(trial_next_floor_unlocks_at_six_stars_after_a_full_clear) {
    using namespace flix::testsupport;
    Harness h("trial-six-stars",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [](const std::string& path) {
                  seedUser(path, "climber", "password7");
                  Database db;
                  std::string error;
                  if (!db.load(path, error)) return;
                  const Account* account = db.findUser("climber");
                  if (account == nullptr) return;
                  Json& saved = db.progress(account->id).extra["trialGrounds"];
                  saved["unlocked"] = true;
                  saved["grandfatheredUnlocks"] = 0;
                  saved["cleared"] = 1;
                  saved["claimedReward"] = 1;
                  saved["chamberStars"] = Json::parseOrNull("[[2,3,0]]");
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "climber", "password7"));
    // Check whether trial progress has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialProgress().known; }));
    const auto& progress = client.trialProgress();
    CHECK(progress.cleared[0]);
    CHECK_EQ(progress.bestStars[0], 5);
    CHECK_EQ(progress.unlockedFloor, 1);

    client.joinGame(1920, 1080, "trials:1", "climber", false);
    // Check whether the trial has reached the expected state.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] {
            return client.trial().phase == TrialPhase::Preparing;
        })) { CHECK(false); return; }
    client.startTrialChamber();
    // Check whether the trial has reached the expected state.
    // Callback time O(1), space O(1).
    if (!h.stepUntil({&client}, [&] {
            return client.trial().phase == TrialPhase::Active;
        })) { CHECK(false); return; }
    std::vector<Entity> mobs;
    Query<TrialMob>{h.server.world()}.collect(mobs);
    for (Entity mob : mobs) h.server.world().add<Dead>(mob);
    // Check the expected unlocked floor.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return progress.unlockedFloor == 2; }));
    CHECK_EQ(progress.bestStars[0], 6);
    CHECK(!progress.claimable[0]); // The already-paid clear reward is the only one earned.
    client.leaveGame();
    // Check the departure from the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.leftWorld; }));
    client.joinGame(1920, 1080, "trials:2", "climber", false);
    // Check whether the trial has reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.trial().floor == 2 && client.trial().phase == TrialPhase::Preparing;
    }));
}

// Check that trial progress reads legacy arrays and ignores scores without clears.
// Time O(setup + ticks * tickCost), space O(state).
TEST(trial_progress_reads_legacy_arrays_and_ignores_scores_without_clears) {
    using namespace flix::testsupport;
    Harness h("trial-legacy-arrays",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [](const std::string& path) {
                  seedUser(path, "legacy", "password7");
                  Database db;
                  std::string error;
                  if (!db.load(path, error)) return;
                  const Account* account = db.findUser("legacy");
                  if (account == nullptr) return;
                  Json& saved = db.progress(account->id).extra["trialGrounds"];
                  saved["unlocked"] = true;
                  saved["season"] = kTrialSeason - 1;
                  saved["cleared"] = Json::parseOrNull("[true,true,true,false]");
                  saved["claimedReward"] = Json::parseOrNull("[2,1,1,0]");
                  saved["fullReward"] = Json::parseOrNull("[false,true,false,false]");
                  saved["bestStars"] = Json::parseOrNull("[9,9,9,9]");
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "legacy", "password7"));
    // Check whether trial progress has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialProgress().known; }));
    const auto& progress = client.trialProgress();
    CHECK_EQ(progress.unlockedFloor, 4);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(progress.cleared[i]);
        CHECK_EQ(progress.bestStars[i], 9);
    }
    CHECK(!progress.claimable[0]);
    CHECK(!progress.claimable[1]);
    CHECK(progress.claimable[2]);
    CHECK(!progress.cleared[3]);
    CHECK_EQ(progress.bestStars[3], 0);
    CHECK(!progress.claimable[3]);
}

// Check that the secret passage opens the trial room only at the map edge.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_secret_passage_opens_the_trial_room_only_at_the_map_edge) {
    using namespace flix::testsupport;
    Harness h("trial-secret-passage",
              // Create the test account.
              // Callback time O(bytes * log records), space O(bytes).
              [](const std::string& path) { seedUser(path, "explorer", "password7"); },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "explorer", "password7"));
    client.joinGame(1920, 1080, {}, "explorer");
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    Session* session = GameServerPeer::sessionOf(h.server, "explorer");
    if (session == nullptr) { CHECK(false); return; }
    World& world = h.server.world();
    Transform& transform = world.get<Transform>(session->entity);
    const Realm garden = transform.realm;

    // The passage is row 3, open from the map's west edge to the ladybug
    // pocket's border; the wall above and below it still blocks.
    const Terrain& terrain = h.server.terrain();
    for (int tx = 0; tx <= 23; ++tx) {
        CHECK(terrain.atTile(tx, 3, garden) == Tile::Open);
        CHECK(terrain.atTile(tx, 2, garden) == Tile::Solid);
    }
    for (int tx = 0; tx <= 20; ++tx) CHECK(terrain.atTile(tx, 4, garden) == Tile::Solid);

    // Walk in from the pocket, through its border, and west to the edge.
    world.get<Health>(session->entity).current = 1e12;
    transform.position = {25.5 * kTileSize, 4.6 * kTileSize};
    std::uint32_t sequence = 0;
    double westmostInGarden = transform.position.x;
    bool teleported = false;
    for (int i = 0; i < 4000 && !teleported; ++i) {
        const Vec2 at = world.get<Transform>(session->entity).position;
        const Vec2 goal = at.x > 23.2 * kTileSize ? Vec2{22.5 * kTileSize, 3.5 * kTileSize}
                                                  : Vec2{-kTileSize, 3.5 * kTileSize};
        net::InputFrame input;
        input.sequence = ++sequence;
        input.moveAngle = std::atan2(goal.y - at.y, goal.x - at.x);
        input.moveStrength = 1.0;
        client.sendInput(input);
        // The ladybug pocket is stocked thick, and a mob in the passage would
        // shove the flower off the line this walk is about. Out of the way.
        Query<MobTag, Transform> mobs{world};
        // Set the position of the mob.
        // Callback time O(1), space O(1).
        mobs.each([&](Entity, MobTag&, Transform& mob) {
            if (mob.realm == garden && distance(mob.position, at) < 1500.0) {
                mob.position = {16000.0, 16000.0};
            }
        });
        h.step(1, {&client});
        const Transform& now = world.get<Transform>(session->entity);
        if (now.realm != garden) {
            teleported = true;
            CHECK(westmostInGarden < world.get<Body>(session->entity).radius + 16.0);
        } else {
            westmostInGarden = std::min(westmostInGarden, now.position.x);
            // Only the edge opens the room: the passage's last tile is not
            // enough, the flower's rim must reach x = 0.
            if (now.position.x > world.get<Body>(session->entity).radius + 16.0) {
                CHECK(!GameServerPeer::trialGroundsUnlocked(h.server, *session));
            }
        }
    }
    CHECK(teleported);
    // Within a tick's travel of the edge: the last tick still in the garden.
    CHECK(westmostInGarden <
          world.get<Body>(session->entity).radius + kPlayerMaxSpeed * net::kTickSeconds);
    CHECK(GameServerPeer::trialGroundsUnlocked(h.server, *session));
    CHECK(distance(world.get<Transform>(session->entity).position,
                   Vec2{1.5 * kTileSize, 1.5 * kTileSize}) < 50.0);
}

// Check that a trial reward claimed in the world is still on the account after the next tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_trial_reward_claimed_in_the_world_is_still_on_the_account_after_the_next_tick) {
    using namespace flix::testsupport;
    // The flower holds the live XP and stars, and the record is brought into
    // line with it every tick. A reward paid only onto the record was wiped by
    // the next sync -- or, before the sync ran every tick, by the next save.
    Harness h("trial-reward-in-world",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [](const std::string& path) {
                  seedUser(path, "claimer", "password7");
                  Database db;
                  std::string error;
                  db.load(path, error);
                  const Account* account = db.findUser("claimer");
                  if (account == nullptr) return;
                  Json root = Json::object();
                  root["season"] = 0;
                  root["unlocked"] = true;
                  root["cleared"] = 0b1;
                  root["claimedReward"] = 0;
                  root["fullReward"] = 0;
                  Json best = Json::array();
                  for (int i = 0; i < kTrialFloorCount; ++i) best.push(i < 1 ? 9 : 0);
                  root["bestStars"] = std::move(best);
                  db.progress(account->id).extra["trialGrounds"] = std::move(root);
                  db.progress(account->id).totalXp = 1000;
                  db.markDirty();
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "claimer", "password7"));
    client.joinGame(1920, 1080);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }, 200));

    Session* session = GameServerPeer::sessionOf(h.server, "claimer");
    if (session == nullptr) { CHECK(false); return; }
    const PlayerRecord* before = h.server.database().findProgress(session->userId);
    if (before == nullptr) { CHECK(false); return; }
    const double starsBefore = before->stars;  // the login's daily star included

    client.claimTrialReward(1);
    // Check whether the trial reward arrived.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialReward().known; }, 200));
    CHECK(client.trialReward().ok);
    const double xp = client.trialReward().xp;
    const double stars = client.trialReward().stars;
    CHECK(xp > 0);
    h.step(10, {&client});

    const PlayerRecord* record = h.server.database().findProgress(session->userId);
    if (record == nullptr) { CHECK(false); return; }
    CHECK_NEAR(record->totalXp, 1000.0 + xp, 1e-6);
    CHECK_NEAR(record->stars, starsBefore + stars, 1e-6);
    CHECK_NEAR(client.view().self().totalXp, 1000.0 + xp, 1e-6);
}

// Check that nothing a trial chamber makes of itself drops loot or fills the bag.
// Time O(setup + ticks * tickCost), space O(state).
TEST(nothing_a_trial_chamber_makes_of_itself_drops_loot_or_fills_the_bag) {
    using namespace flix::testsupport;
    // A pharaoh beetle's mummies and a divider's pieces never went through
    // spawnTrialWave, so they carried no TrialMob and paid drops like any wild
    // mob. Everything in a trial realm is the chamber's now: no drop is made
    // there, any lying there is destroyed, and the bag takes nothing.
    Harness h("trial-no-loot",
              // Create the test account.
              // Callback time O(log fields + T), space O(S).
              [](const std::string& path) {
                  seedUser(path, "looter", "password7");
                  Database db;
                  std::string error;
                  db.load(path, error);
                  const Account* account = db.findUser("looter");
                  if (account == nullptr) return;
                  db.progress(account->id).extra["trialGrounds"]["unlocked"] = true;
                  db.markDirty();
                  db.save();
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "looter", "password7"));
    client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":1", "looter", false);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; },
                      200));
    Session* session = GameServerPeer::sessionOf(h.server, "looter");
    if (session == nullptr) { CHECK(false); return; }
    std::remove_reference_t<decltype(GameServerPeer::trials(h.server)[0])>* run = nullptr;
    for (auto& trial : GameServerPeer::trials(h.server)) {
        if (trial.owner == session->connection) run = &trial;
    }
    if (run == nullptr) { CHECK(false); return; }
    client.startTrialChamber();
    // Check the expected phase.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return run->phase == TrialPhase::Active; }, 200));
    CHECK(session->inTrial());

    World& world = h.server.world();
    const Realm realm = run->realm;
    const Entity flower = session->entity;
    const Vec2 here = world.get<Transform>(flower).position;
    const std::uint16_t basic = content().petalIndex("basic");
    // Check whether the player received the reward.
    // Callback time O(bytes + log fields), space O(bytes).
    const auto bagged = [&] {
        const PlayerRecord* record = h.server.database().findProgress(session->userId);
        return record != nullptr ? record->itemCount(Rarity::Common, "petal_basic") : -1;
    };
    const int before = bagged();
    const double xpBefore = world.get<PlayerProgress>(flower).totalXp;

    // Nothing can be put down in a trial realm.
    LootSystem& loot = GameServerPeer::loot(h.server);
    CHECK(loot.spawnDrop(world, basic, Rarity::Common, here, realm, {flower}) == NULL_ENTITY);

    // One that got there anyway -- made elsewhere and carried in -- is gone
    // the next tick, at the flower's feet, without being picked up.
    const Entity stray =
        loot.spawnDrop(world, basic, Rarity::Common, Vec2{1000.0, 1000.0}, Realm::Overworld, {});
    CHECK(stray != NULL_ENTITY);
    if (stray != NULL_ENTITY) {
        Transform& at = world.get<Transform>(stray);
        at.realm = realm;
        at.position = here;
    }

    // A summon: a mob in the chamber that spawnTrialWave never tagged, killed
    // by the flower with every bit of damage its own.
    const Entity summon = GameServerPeer::spawning(h.server).spawnMob(
        world, h.server.terrain(), content(), content().mobIndex("mummy_beetle"), Rarity::Common,
        here + Vec2{60.0, 0.0}, realm, GameServerPeer::clockMillis(h.server), h.probeRng, false);
    CHECK(summon != NULL_ENTITY);
    CHECK(!world.has<TrialMob>(summon));
    if (summon != NULL_ENTITY) {
        world.get<Bounty>(summon).credit(flower, world.get<Health>(summon).max * 10.0);
        world.get<Health>(summon).current = 0.0;
        world.add<Dead>(summon, Dead{flower});
    }

    // A divider's pieces of a chamber mob are the chamber's too.
    Entity chamberMob = NULL_ENTITY;
    Query<TrialMob> roster{world};
    // Check the matching roster.
    // Callback time O(1), space O(1).
    roster.each([&](Entity e, TrialMob&) { if (chamberMob == NULL_ENTITY) chamberMob = e; });
    CHECK(chamberMob != NULL_ENTITY);
    if (chamberMob != NULL_ENTITY &&
        GameServerPeer::spawning(h.server).divideMob(world, h.server.terrain(), content(),
                                                     chamberMob, 2,
                                                     GameServerPeer::clockMillis(h.server),
                                                     h.probeRng)) {
        int pieces = 0;
        Query<DividedMob> divided{world};
        // Count matching divided.
        // Callback time O(1), space O(1).
        divided.each([&](Entity e, DividedMob&) {
            ++pieces;
            CHECK(world.has<TrialMob>(e));
        });
        CHECK_EQ(pieces, 2);
    }

    h.step(5, {&client});
    CHECK(!world.isAlive(stray));
    int lying = 0;
    Query<DropTag, Transform> drops{world};
    // Count matching drops.
    // Callback time O(1), space O(1).
    drops.each([&](Entity, DropTag&, Transform& at) {
        if (at.realm == realm) ++lying;
    });
    CHECK_EQ(lying, 0);
    CHECK_EQ(bagged(), before);
    CHECK_NEAR(world.get<PlayerProgress>(flower).totalXp, xpBefore, 1e-9);
    // The chamber is still on: a summon's death is not a wave cleared.
    CHECK(run->phase == TrialPhase::Active);
}

// Check that a trial in progress picks up exactly where a server restart left it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_trial_in_progress_picks_up_exactly_where_a_server_restart_left_it) {
    using namespace flix::testsupport;
    // Create the test account.
    // Callback time O(log fields + T), space O(S).
    const auto unlockedTo2 = [](const std::string& path) {
        seedUser(path, "resumer", "password7");
        Database db;
        std::string error;
        if (!db.load(path, error)) return;
        const Account* account = db.findUser("resumer");
        if (account == nullptr) return;
        Json& saved = db.progress(account->id).extra["trialGrounds"];
        saved["season"] = kTrialSeason;
        saved["unlocked"] = true;
        saved["cleared"] = 1; // Floor 1, so Floor 2 is open.
        db.save();
    };
    std::string savedDb;
    std::string savedJournal;
    int starsBefore = 0;
    Vec2 flowerBefore;
    std::vector<std::pair<Vec2, double>> mobsBefore;
    {
        Harness h("trial-resume-before", unlockedTo2, dataDir(), 0);
        if (!h.ready) { CHECK(false); return; }
        NetClient client;
        CHECK(loginAs(h, client, "resumer", "password7"));
        client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":2", "resumer", false);
        // Wait the phase.
        // Callback time O(T), space O(S) (including stepUntil()).
        const auto waitPhase = [&](TrialPhase phase, int chamber) {
            // Check whether the trial has reached the expected state.
            // Callback time O(1), space O(1).
            return h.stepUntil({&client}, [&] {
                return client.trial().phase == phase && client.trial().chamber == chamber;
            }, 200);
        };
        Session* session = GameServerPeer::sessionOf(h.server, "resumer");
        if (!waitPhase(TrialPhase::Preparing, 1) || session == nullptr) { CHECK(false); return; }
        auto& run = GameServerPeer::trials(h.server)[trialRealmIndex(session->trialRealm)];
        World& world = h.server.world();
        // Get the living.
        // Callback time O(mobs), space O(1).
        const auto living = [&] {
            std::vector<Entity> heads;
            Query<TrialMob> mobs{world};
            // Collect matching mobs.
            // Callback time O(1), space O(1) (amortized).
            mobs.each([&](Entity mob, TrialMob&) {
                const auto* link = world.tryGet<BodySegment>(mob);
                if ((link == nullptr || link->head) && !world.has<Dead>(mob)) heads.push_back(mob);
            });
            return heads;
        };
        for (int chamber = 1; chamber <= 2; ++chamber) {
            if (!waitPhase(TrialPhase::Preparing, chamber)) { CHECK(false); return; }
            client.startTrialChamber();
            CHECK(waitPhase(TrialPhase::Active, chamber));
            for (int wave = 1; wave <= trialWaveCount(2, chamber); ++wave) {
                // Check whether the wave has reached the expected state.
                // Callback time O(1), space O(1).
                CHECK(h.stepUntil({&client}, [&] { return run.wave == wave && !run.awaitingWave; },
                                  200));
                for (Entity mob : living()) world.add<Dead>(mob);
            }
        }
        if (!waitPhase(TrialPhase::Preparing, 3)) { CHECK(false); return; }
        client.startTrialChamber();
        CHECK(waitPhase(TrialPhase::Active, 3));
        // Check whether the count matches.
        // Callback time O(mobs), space O(1).
        CHECK(h.stepUntil({&client}, [&] { return living().size() == 3; }, 200));
        // Part way into the first wave of the last room: one mob down, one
        // hurt, a death taken and twenty seconds on the clock.
        std::vector<Entity> wave = living();
        world.add<Dead>(wave[0]);
        Health& hurt = world.get<Health>(wave[1]);
        hurt.current = hurt.max * 0.5;
        run.deaths = 1;
        run.chamberStartedMillis = GameServerPeer::clockMillis(h.server) - 20000.0;
        Transform& flower = world.get<Transform>(session->entity);
        flower.position = kWavesCentre + Vec2{300.0, 100.0};
        Health& life = world.get<Health>(session->entity);
        life.current = life.max * 0.4;
        flowerBefore = flower.position - kWavesCentre;
        starsBefore = run.stars;
        for (std::size_t i = 1; i < wave.size(); ++i) {
            const Health& health = world.get<Health>(wave[i]);
            mobsBefore.push_back({world.get<Transform>(wave[i]).position - kWavesCentre,
                                  health.current / health.max});
        }
        // No tick in between: the stop alone has to carry it.
        h.server.shutdown();
        std::ifstream db(h.dbPath, std::ios::binary);
        savedDb.assign(std::istreambuf_iterator<char>(db), {});
        std::ifstream journal(h.dbPath + ".journal", std::ios::binary);
        savedJournal.assign(std::istreambuf_iterator<char>(journal), {});
    }
    CHECK(!savedDb.empty());

    Harness h("trial-resume-after",
              // Prepare the test database.
              // Callback time O(bytes), space O(bytes).
              [&](const std::string& path) {
                  writeText(path, savedDb);
                  if (!savedJournal.empty()) writeText(path + ".journal", savedJournal);
              },
              dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(loginAs(h, client, "resumer", "password7"));
    // Check whether trial progress has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialProgress().known; }));
    CHECK_EQ(client.trialProgress().parkedFloor, 2);
    CHECK_EQ(client.trialProgress().parkedChamber, 3);

    client.joinGame(1920, 1080, std::string(kTrialsSpawnChoice) + ":2", "resumer", false);
    // Check whether the trial has reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.trial().phase == TrialPhase::Active && client.trial().chamber == 3;
    }, 200));
    Session* session = GameServerPeer::sessionOf(h.server, "resumer");
    if (session == nullptr) { CHECK(false); return; }
    const auto& run = GameServerPeer::trials(h.server)[trialRealmIndex(session->trialRealm)];
    CHECK_EQ(run.floor, 2);
    CHECK_EQ(run.chamber, 3);
    CHECK_EQ(run.wave, 1);
    CHECK_EQ(run.deaths, 1);
    CHECK_EQ(run.stars, starsBefore);
    CHECK(starsBefore > 0);
    CHECK(client.trial().elapsed >= 20.0 && client.trial().elapsed < 22.0);
    CHECK_EQ(client.trial().killed, 1);

    World& world = h.server.world();
    const Transform& flower = world.get<Transform>(session->entity);
    // A tick or two has run since: close, not exact.
    CHECK(distance(flower.position - kWavesCentre, flowerBefore) < 30.0);
    const Health& life = world.get<Health>(session->entity);
    CHECK_NEAR(life.current / life.max, 0.4, 0.02);

    std::vector<std::pair<Vec2, double>> mobsAfter;
    Query<TrialMob> mobs{world};
    // Collect matching mobs.
    // Callback time O(1), space O(1) (amortized).
    mobs.each([&](Entity mob, TrialMob&) {
        const auto* link = world.tryGet<BodySegment>(mob);
        if ((link != nullptr && !link->head) || world.has<Dead>(mob)) return;
        const Health& health = world.get<Health>(mob);
        mobsAfter.push_back({world.get<Transform>(mob).position - kWavesCentre,
                             health.current / health.max});
    });
    CHECK_EQ(mobsAfter.size(), mobsBefore.size());
    for (const auto& before : mobsBefore) {
        bool matched = false;
        for (const auto& after : mobsAfter) {
            matched = matched || (distance(after.first, before.first) < 60.0 &&
                                  std::abs(after.second - before.second) < 0.02);
        }
        CHECK(matched);
    }
    // Taken by the start: a second start is a fresh run.
    // Check whether trial progress has updated.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.trialProgress().parkedFloor == 0; }));
}
