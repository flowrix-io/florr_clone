// The loadout keys that act on the whole bar at once: R swaps the two rows,
// and K/L + a number save and load a whole loadout.
//
// End to end on a real server. The accounts are seeded through the Database
// itself, so a preset written by the seed is also a preset that made it
// through the JSON file and back -- which is the path a saved loadout takes
// across a restart.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <functional>
#include <limits>
#include <string>

#include "client/net_client.h"
#include "server/db.h"
#include "server/game_server.h"
#include "server_harness.h"
#include "shared/game/config.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

constexpr const char* kName = "keeper";
constexpr const char* kPassword = "password7";

// Look up the petal.
// Time O(bytes), space O(bytes).
StoredItem petal(const char* id, Rarity rarity) {
    StoredItem item;
    item.petalType = id;
    item.rarity = rarity;
    return item;
}

// Get the bag key.
// Time O(bytes), space O(bytes).
std::string bagKey(const char* id) { return std::string("petal_") + id; }

/// One account, whose record `fill` writes before the server ever opens it.
/// Set up the keeper.
/// Time O(bytes + slots + T), space O(bytes + slots + S).
void seedKeeper(const std::string& path, const std::function<void(PlayerRecord&)>& fill) {
    Database db;
    std::string error;
    db.load(path, error);
    db.setPasswordCost(4);
    CreateResult created = db.createUser(kName, kPassword);
    if (!created.ok()) return;
    PlayerRecord& record = db.progress(created.account->id);
    record.loadout.assign(kLoadoutSlots, std::nullopt);
    fill(record);
    db.markDirty();
    db.save();
}

// Sign in to the game.
// Time O(bytes + T), space O(bytes + S).
bool login(Harness& h, NetClient& client) {
    if (!connectClient(h, client)) return false;
    client.requestLogin(kName, kPassword);
    // Check whether the client is signed in.
    // Callback time O(1), space O(1).
    return h.stepUntil({&client}, [&] {
        return client.status() == NetClient::Status::LoggedIn &&
               client.profile().loadout.size() == static_cast<std::size_t>(kLoadoutSlots);
    });
}

// Check the contents of the slot.
// Time O(bytes), space O(bytes).
bool slotIs(const NetClient& client, int slot, const char* id, Rarity rarity) {
    const auto& loadout = client.profile().loadout;
    if (slot < 0 || static_cast<std::size_t>(slot) >= loadout.size()) return false;
    return loadout[static_cast<std::size_t>(slot)].petalIndex == content().petalIndex(id) &&
           loadout[static_cast<std::size_t>(slot)].rarity == rarity;
}

// Check whether the slot is empty.
// Time O(1), space O(1).
bool slotEmpty(const NetClient& client, int slot) {
    const auto& loadout = client.profile().loadout;
    return static_cast<std::size_t>(slot) < loadout.size() &&
           loadout[static_cast<std::size_t>(slot)].empty();
}

// Get the keeper record.
// Time O(bytes), space O(bytes).
const PlayerRecord* keeperRecord(Harness& h) {
    const Account* account = h.server.database().findUser(kName);
    return account == nullptr ? nullptr : h.server.database().findProgress(account->id);
}

} // namespace

// Check that loadout preset names follow the keys that load them.
// Time O(bytes), space O(bytes).
TEST(loadout_preset_names_follow_the_keys_that_load_them) {
    CHECK_EQ(loadoutPresetName(0), std::string("K1"));
    CHECK_EQ(loadoutPresetName(8), std::string("K9"));
    CHECK_EQ(loadoutPresetName(9), std::string("K0"));
    CHECK_EQ(loadoutPresetName(10), std::string("L1"));
    CHECK_EQ(loadoutPresetName(19), std::string("L0"));
    CHECK(loadoutPresetName(20).empty());
    CHECK(loadoutPresetName(-1).empty());
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(rot_speed_wheel_uses_the_commands_limits_and_reports_the_equipped_rate) {
    Harness h("spin-wheel", [](const std::string& path) {
        seedKeeper(path, [](PlayerRecord& record) {
            record.loadout[0] = petal("basic", Rarity::Common);
            record.loadout[10] = petal("faster", Rarity::Common);
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }
    NetClient client;
    CHECK(login(h, client));
    client.joinGame(1280, 720, {}, kName);
    CHECK(h.stepUntil({&client}, [&] { return client.selfPlaced(); }));
    const auto& self = client.view().self();
    CHECK_NEAR(self.petalSpinRate, 2.5, 1e-6);
    client.setPetalSpinFraction(0.5);
    CHECK(h.stepUntil({&client}, [&] { return self.petalSpinFraction == 0.5; }));
    CHECK_NEAR(self.petalSpinRate, 1.625, 1e-6);
    for (double setting : {-1.0, 1.1, std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity()}) {
        client.setPetalSpinFraction(setting);
        h.step(4, {&client});
        CHECK_NEAR(self.petalSpinFraction, 0.5, 1e-6);
        CHECK_NEAR(self.petalSpinRate, 1.625, 1e-6);
    }
    CHECK(slotIs(client, 0, "basic", Rarity::Common));
    CHECK(slotIs(client, 10, "faster", Rarity::Common));
    client.sendChat("/rot-speed 0");
    CHECK(h.stepUntil({&client}, [&] { return self.petalSpinFraction == 0; }));
    CHECK_NEAR(self.petalSpinRate, 0.75, 1e-6);
    client.setPetalSpinFraction(1);
    client.swapLoadoutSlots(0, 10);
    CHECK(h.stepUntil({&client}, [&] { return self.petalSpinRate == 2.75; }));
    CHECK_NEAR(self.petalSpinFraction, 1.0, 1e-6);
    client.swapLoadoutSlots(0, 10);
    CHECK(h.stepUntil({&client}, [&] { return self.petalSpinRate == 2.5; }));
}

// Check that r swaps every slot of the top row with the one below it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(r_swaps_every_slot_of_the_top_row_with_the_one_below_it) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seedKeeper()).
    Harness h("preset-row-swap", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(1), space O(1).
        seedKeeper(path, [](PlayerRecord& record) {
            record.loadout[0] = petal("rose", Rarity::Rare);
            record.loadout[3] = petal("basic", Rarity::Common);
            record.loadout[13] = petal("light", Rarity::Epic);
            record.loadout[19] = petal("stinger", Rarity::Common);
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(login(h, client));
    client.swapLoadoutRows();
    // Check whether the slot contains the requested petal.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return slotIs(client, 10, "rose", Rarity::Rare); }));

    CHECK(slotEmpty(client, 0));
    CHECK(slotIs(client, 13, "basic", Rarity::Common));
    CHECK(slotIs(client, 3, "light", Rarity::Epic));
    CHECK(slotIs(client, 9, "stinger", Rarity::Common));
    CHECK(slotEmpty(client, 19));
}

// Check that a clump swapped onto the bar reloads instead of arriving whole.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_clump_swapped_onto_the_bar_reloads_instead_of_arriving_whole) {
    // Sand is a clump: each grain runs its own reload, and the swap used to
    // hand all four back on the very tick it landed in the top row.
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seedKeeper()).
    Harness h("preset-row-swap-reload", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(1), space O(1).
        seedKeeper(path, [](PlayerRecord& record) {
            record.loadout[0] = petal("rose", Rarity::Common);
            record.loadout[10] = petal("sand", Rarity::Common);
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(login(h, client));
    client.joinGame(1280, 720, {}, kName);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.status() == NetClient::Status::Playing; }));

    World& world = h.server.world();
    Entity body = NULL_ENTITY;
    Query<PlayerTag, PlayerAccount> bodies{world};
    // Find the matching body.
    // Callback time O(1), space O(1).
    bodies.each([&](Entity e, PlayerTag&, PlayerAccount&) { body = e; });
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    // Respond to the ring event.
    // Callback time O(slots * bytes), space O(bytes).
    const auto onRing = [&](const char* id) {
        int n = 0;
        for (const Entity spawned : world.get<Loadout>(body).spawned) {
            const PetalInstance* instance = world.tryGet<PetalInstance>(spawned);
            if (instance && instance->slot == 0 && instance->configIndex == content().petalIndex(id)) ++n;
        }
        return n;
    };
    // Check the expected rose.
    // Callback time O(slots * bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return onRing("rose") == 1; }));

    client.swapLoadoutRows();
    // Check whether the slot contains the requested petal.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return slotIs(client, 0, "sand", Rarity::Common); }));
    CHECK_EQ(onRing("rose"), 0);
    CHECK_EQ(onRing("sand"), 0);
    // The bar is told, so the slot sweeps its reload rather than sitting full.
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] {
        return client.view().self().slotReloadRemainingMillis[0] > 0.0;
    }, 5));
    CHECK_EQ(onRing("sand"), 0);

    // Check the expected sand.
    // Callback time O(slots * bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return onRing("sand") == 4; }));
}

// Check that a saved loadout loads back out of the bag and the bar alike.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_saved_loadout_loads_back_out_of_the_bag_and_the_bar_alike) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seedKeeper()).
    Harness h("preset-round-trip", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(1), space O(1).
        seedKeeper(path, [](PlayerRecord& record) {
            record.loadout[0] = petal("rose", Rarity::Rare);
            record.loadout[1] = petal("basic", Rarity::Common);
            record.loadout[12] = petal("light", Rarity::Epic);
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(login(h, client));
    client.saveLoadoutPreset(0);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Saved loadout K1 with talents."); }));
    // The profile carries it back, which is what the K row is drawn from.
    const std::vector<Profile::Slot>& k1 = client.profile().presets[0];
    CHECK_EQ(k1.size(), static_cast<std::size_t>(kLoadoutSlots));
    if (k1.size() == static_cast<std::size_t>(kLoadoutSlots)) {
        CHECK_EQ(k1[0].petalIndex, content().petalIndex("rose"));
        CHECK(k1[0].rarity == Rarity::Rare);
        CHECK_EQ(k1[12].petalIndex, content().petalIndex("light"));
        CHECK(k1[5].empty());
    }
    CHECK(client.profile().presets[1].empty());

    // Scramble it: the rose moves along the bar, the basic goes back into the
    // bag, and the light comes up out of the storage row.
    client.swapLoadoutSlots(0, 5);
    client.setLoadoutSlot(1, kNoPetal, Rarity::Common);
    client.swapLoadoutSlots(12, 2);
    // Check whether the slot contains the requested petal.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] {
        return slotIs(client, 5, "rose", Rarity::Rare) && slotEmpty(client, 1) &&
               slotIs(client, 2, "light", Rarity::Epic);
    }));
    CHECK_EQ(client.profile().stackCount(content().petalIndex("basic"), Rarity::Common), 1u);

    client.loadLoadoutPreset(0);
    // Check whether the slot contains the requested petal.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return slotIs(client, 0, "rose", Rarity::Rare); }));
    CHECK(slotIs(client, 1, "basic", Rarity::Common));
    CHECK(slotIs(client, 12, "light", Rarity::Epic));
    CHECK(slotEmpty(client, 5));
    CHECK(slotEmpty(client, 2));
    // Every petal is accounted for: the basic came out of the bag, and
    // nothing the load moved was left behind in it.
    CHECK_EQ(client.profile().stackCount(content().petalIndex("basic"), Rarity::Common), 0u);
    CHECK_EQ(client.profile().stackCount(content().petalIndex("rose"), Rarity::Rare), 0u);
    CHECK(sawText(client, "Loaded loadout K1."));

    const PlayerRecord* record = keeperRecord(h);
    CHECK(record != nullptr);
    if (record != nullptr) CHECK(record->loadoutPresets.count("K1") == 1);
}

// Check that a petal the account no longer has comes back a rarity down.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_the_account_no_longer_has_comes_back_a_rarity_down) {
    // L3, saved when the account was richer than it is now. The bag holds one
    // epic and one rare rose; the bar wears a common basic.
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedKeeper()).
    Harness h("preset-step-down", [](const std::string& path) {
        // Prepare the test inventory.
        // Callback time O(n^2), space O(bytes).
        seedKeeper(path, [](PlayerRecord& record) {
            std::vector<std::optional<StoredItem>> preset(kLoadoutSlots);
            preset[0] = petal("rose", Rarity::Legendary);   // gone: steps down
            preset[1] = petal("rose", Rarity::Epic);        // still owned exactly
            preset[2] = petal("stinger", Rarity::Common);   // never owned at all
            preset[3] = petal("basic", Rarity::Mythic);     // only the bar's common
            record.loadoutPresets["L3"] = preset;
            record.addItem(Rarity::Epic, bagKey("rose"), 1);
            record.addItem(Rarity::Rare, bagKey("rose"), 1);
            record.loadout[7] = petal("basic", Rarity::Common);
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(login(h, client));
    client.joinGame(1280, 720);
    // Check the local player in the client view.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.view().self().netId != 0; }));

    client.loadLoadoutPreset(kLoadoutPresetsPerBank + 2);   // L3
    // Check whether the slot contains the requested petal.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return slotIs(client, 1, "rose", Rarity::Epic); }));
    // The exact epic went to the slot saved with an epic, even though the
    // legendary's slot comes first on the bar and had to step down past it.
    CHECK(slotIs(client, 0, "rose", Rarity::Rare));
    CHECK(slotEmpty(client, 2));
    // A petal equipped elsewhere on the bar is part of what a slot draws from.
    CHECK(slotIs(client, 3, "basic", Rarity::Common));
    CHECK(slotEmpty(client, 7));
    CHECK_EQ(client.profile().stackCount(content().petalIndex("rose"), Rarity::Epic), 0u);
    CHECK_EQ(client.profile().stackCount(content().petalIndex("rose"), Rarity::Rare), 0u);
    CHECK_EQ(client.profile().stackCount(content().petalIndex("basic"), Rarity::Common), 0u);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] {
        return sawText(client, "Loaded loadout L3 (2 petals at a lower rarity, 1 petal not found).");
    }));
}

// Check that loading a preset that was never saved empties the loadout.
// Time O(setup + ticks * tickCost), space O(state).
TEST(loading_a_preset_that_was_never_saved_empties_the_loadout) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seedKeeper()).
    Harness h("preset-empty", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(1), space O(1).
        seedKeeper(path, [](PlayerRecord& record) {
            record.loadout[0] = petal("rose", Rarity::Rare);
            record.loadout[14] = petal("basic", Rarity::Common);
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(login(h, client));
    client.loadLoadoutPreset(kLoadoutPresetsPerBank + 9);   // L0, never saved
    // Check the equipped slot.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return slotEmpty(client, 0); }));
    for (int i = 0; i < kLoadoutSlots; ++i) CHECK(slotEmpty(client, i));
    // Both petals went back into the bag rather than vanishing.
    CHECK_EQ(client.profile().stackCount(content().petalIndex("rose"), Rarity::Rare), 1u);
    CHECK_EQ(client.profile().stackCount(content().petalIndex("basic"), Rarity::Common), 1u);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Loaded loadout L0."); }));
}

// Check that an auto saving switch saves the loadout into the preset it leaves.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_auto_saving_switch_saves_the_loadout_into_the_preset_it_leaves) {
    // Prepare the test inventory.
    // Callback time O(T), space O(S) (including seedKeeper()).
    Harness h("preset-auto-save", [](const std::string& path) {
        // Prepare the test inventory.
        // Callback time O(n^2), space O(bytes).
        seedKeeper(path, [](PlayerRecord& record) {
            std::vector<std::optional<StoredItem>> k2(kLoadoutSlots);
            k2[0] = petal("light", Rarity::Epic);
            record.loadoutPresets["K2"] = k2;
            record.loadout[0] = petal("rose", Rarity::Rare);
            record.addItem(Rarity::Common, bagKey("basic"), 1);
            record.addItem(Rarity::Epic, bagKey("light"), 1);
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(login(h, client));

    // Nothing loaded or saved yet: there is no preset to save into, and the
    // switch is a plain load.
    client.loadLoadoutPreset(0, true);   // K1, never saved: empties the bar
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Loaded loadout K1."); }));
    CHECK(client.profile().presets[0].empty());

    // Edit the loadout K1 is now "on", then switch away with auto-save.
    client.setLoadoutSlot(3, content().petalIndex("basic"), Rarity::Common);
    // Check whether the slot contains the requested petal.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return slotIs(client, 3, "basic", Rarity::Common); }));
    client.loadLoadoutPreset(1, true);   // K2
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] {
        return sawText(client, "Saved loadout K1. Loaded loadout K2.");
    }));
    CHECK(slotIs(client, 0, "light", Rarity::Epic));
    const std::vector<Profile::Slot>& k1 = client.profile().presets[0];
    CHECK_EQ(k1.size(), static_cast<std::size_t>(kLoadoutSlots));
    if (k1.size() == static_cast<std::size_t>(kLoadoutSlots)) {
        CHECK_EQ(k1[3].petalIndex, content().petalIndex("basic"));
        CHECK(k1[0].empty());
    }

    // Without the flag nothing is saved: K2 keeps its light after an edit.
    client.setLoadoutSlot(0, kNoPetal, Rarity::Common);
    // Check the equipped slot.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return slotEmpty(client, 0); }));
    client.loadLoadoutPreset(0);
    // Check whether the slot contains the requested petal.
    // Callback time O(bytes), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return slotIs(client, 3, "basic", Rarity::Common); }));
    const std::vector<Profile::Slot>& k2 = client.profile().presets[1];
    CHECK(!k2.empty() && k2[0].petalIndex == content().petalIndex("light"));

    // The account remembers which preset it is on, for the next switch.
    const PlayerRecord* record = keeperRecord(h);
    CHECK(record != nullptr);
    if (record != nullptr) CHECK_EQ(record->activeLoadoutPreset, 0);
}

// Check that a saved loadout saves and loads the talent tree with it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_saved_loadout_saves_and_loads_the_talent_tree_with_it) {
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seedKeeper()).
    Harness h("preset-talents", [](const std::string& path) {
        // Prepare the test database.
        // Callback time O(log strings), space O(1).
        seedKeeper(path, [](PlayerRecord& record) {
            record.totalXp = 1e12;
            record.loadout[0] = petal("rose", Rarity::Rare);
            record.skills.set(SkillId::Damage, 3);
            record.skills.set(SkillId::Reload, 1);
            // A preset saved before talents rode along: loading it must
            // leave the tree alone.
            record.loadoutPresets["L1"] = record.loadout;
        });
    }, dataDir(), 0);
    if (!h.ready) { CHECK(false); return; }

    NetClient client;
    CHECK(login(h, client));
    client.saveLoadoutPreset(0);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Saved loadout K1 with talents."); }));

    client.requestResetSkills();
    // Check the player level in the profile.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.profile().skills.level(SkillId::Damage) < 0; }));
    client.requestUpgradeSkill(SkillId::Poison, 0);
    // Check the player level in the profile.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.profile().skills.level(SkillId::Poison) == 0; }));

    client.loadLoadoutPreset(0);
    // Check the player level in the profile.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&client}, [&] { return client.profile().skills.level(SkillId::Damage) == 3; }));
    CHECK_EQ(client.profile().skills.level(SkillId::Reload), 1);
    CHECK_EQ(client.profile().skills.level(SkillId::Poison), -1);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Loaded loadout K1. Talents loaded."); }));

    // The old-style preset: petals load, the tree stays as it is.
    client.loadLoadoutPreset(10);
    // Check for the expected chat message.
    // Callback time O(bytes * pattern), space O(bytes).
    CHECK(h.stepUntil({&client}, [&] { return sawText(client, "Loaded loadout L1."); }));
    CHECK_EQ(client.profile().skills.level(SkillId::Damage), 3);

    const PlayerRecord* record = keeperRecord(h);
    CHECK(record != nullptr);
    if (record != nullptr) {
        CHECK(record->loadoutPresetSkills.count("K1") == 1);
        CHECK(record->loadoutPresetSkills.count("L1") == 0);
    }
}
