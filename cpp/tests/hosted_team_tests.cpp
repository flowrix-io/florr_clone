// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "server_harness.h"
#include "render_rig.h"
#include "client/ui/menus.h"
#include "client/ui/admin_tools_ui.h"
#include "server/systems/combat.h"
#include "shared/game/admin_arena.h"
using namespace flix;
using namespace flix::testsupport;
namespace {
// Check for the expected event.
// Time O(log fields + T), space O(S).
bool event(Harness& h,NetClient& client,const char* action,Json q=Json::object()){
    const auto before=client.adminTools("event").dump();q["kind"]="event";q["action"]=action;client.requestAdminTools(q);
    // Check whether the admin tools have updated.
    // Callback time O(bytes + nodes * log fields), space O(depth + bytes).
    return h.stepUntil({&client},[&]{return client.adminTools("event").dump()!=before;});
}
// Prepare the test data.
// Time O(bytes * log records), space O(bytes).
void seed(const std::string& path){seedUser(path,"host","password7",true);seedUser(path,"alice","password7");seedUser(path,"bob","password7");}
// Join the game.
// Time O(bytes + T), space O(bytes + S).
bool join(Harness& h,NetClient& host,NetClient& alice,NetClient& bob){
    if(!loginAs(h,host,"host","password7")||!loginAs(h,alice,"alice","password7")||!loginAs(h,bob,"bob","password7"))return false;
    host.joinGame(1000,800,kAdminArenaSpawnChoice);alice.joinGame(1000,800);bob.joinGame(1000,800);
    // Check whether the client is in the game.
    // Callback time O(1), space O(1).
    if(!h.stepUntil({&host,&alice,&bob},[&]{return host.status()==NetClient::Status::Playing&&alice.status()==NetClient::Status::Playing&&bob.status()==NetClient::Status::Playing;}))return false;
    return say(h,host,"/admin arena bring all");
}
}
// Check that hosted teams block allied players pets and shots and allow opponents.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_teams_block_allied_players_pets_and_shots_and_allow_opponents){
    Harness h("hosted-teams",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;NetClient host,alice,bob;CHECK(join(h,host,alice,bob));
    Json q=Json::object();q["mode"]="solo";CHECK(event(h,alice,"team_mode",q));CHECK(!alice.adminTools("event")["ok"].asBool());
    CHECK(event(h,host,"team_mode",q));CHECK(host.adminTools("event")["ok"].asBool());
    auto* a=GameServerPeer::sessionOf(h.server,"alice");auto* b=GameServerPeer::sessionOf(h.server,"bob");auto* boss=GameServerPeer::sessionOf(h.server,"host");CHECK(a&&b&&boss);if(!a||!b||!boss)return;
    World& world=h.server.world();CHECK_EQ(world.get<Faction>(boss->entity).hostedTeam,1);CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,2);CHECK_EQ(world.get<Faction>(b->entity).hostedTeam,2);
    CHECK(!CombatSystem::canDamage(world,a->entity,b->entity));CHECK(CombatSystem::canDamage(world,boss->entity,a->entity));CHECK(CombatSystem::canDamage(world,a->entity,boss->entity));
    const Entity pet=world.create();world.add<Pet>(pet,Pet{a->entity});world.add<Faction>(pet,Faction{Team::Players,true});
    const Entity shot=world.create();Projectile projectile;projectile.owner=pet;projectile.creditTo=a->entity;world.add<Projectile>(shot,projectile);world.add<Faction>(shot,Faction{Team::Players,true});
    CHECK(!CombatSystem::canDamage(world,pet,b->entity));CHECK(!CombatSystem::canDamage(world,shot,b->entity));CHECK(!CombatSystem::canDamage(world,b->entity,pet));CHECK(CombatSystem::canDamage(world,shot,boss->entity));
    q["player"]=a->userId;q["team"]=3;CHECK(event(h,host,"team_assign",q));CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,3);CHECK_EQ(world.get<Faction>(b->entity).hostedTeam,2);CHECK_EQ(world.get<Faction>(boss->entity).hostedTeam,1);CHECK(CombatSystem::canDamage(world,a->entity,b->entity));
    q["team"]=-1;CHECK(event(h,host,"team_assign",q));CHECK(!host.adminTools("event")["ok"].asBool());CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,3);
    Json preset=Json::object();preset["name"]="team_night";CHECK(event(h,host,"save",preset));q["mode"]="ffa";CHECK(event(h,host,"team_mode",q));CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,0);CHECK(event(h,host,"load",preset));CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,3);
    CHECK(say(h,host,"/admin arena return alice"));CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,0);
    CHECK(event(h,host,"save_current"));Database reopened;std::string error;CHECK(reopened.load(h.dbPath,error));CHECK_EQ(reopened.storedTable("adminArena")["teams"]["assignments"][a->userId].asInt(),3);
}
// Check that hosted petal name bans apply only to selected rarity and preserve real bags.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_petal_name_bans_apply_only_to_selected_rarity_and_preserve_real_bags){
    Harness h("hosted-name-bans",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;NetClient host,alice,bob;CHECK(join(h,host,alice,bob));
    Json q=Json::object();q["item"]="rose";q["rarity"]=int(Rarity::Rare);q["amount"]=3;CHECK(event(h,host,"clear"));CHECK(event(h,host,"add",q));q["slot"]=0;CHECK(event(h,host,"slot",q));q["rarity"]=int(Rarity::Epic);CHECK(event(h,host,"add",q));
    const auto* user=h.server.database().findUser("alice");const auto normal=h.server.database().findProgress(user->id)->inventory.dump();
    q["item"]="Rose";q["rarity"]=int(Rarity::Rare);CHECK(event(h,host,"petal_ban",q));CHECK(host.adminTools("event")["ok"].asBool());
    auto* a=GameServerPeer::sessionOf(h.server,"alice");CHECK(a&&a->eventKit);if(!a||!a->eventKit)return;
    CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),0);CHECK_EQ(a->eventKit->itemCount(Rarity::Epic,"petal_rose"),3);CHECK(!a->eventKit->loadout[0]);
    CHECK_EQ(h.server.database().findProgress(user->id)->inventory.dump(),normal);
    q["rarity"]=-1;CHECK(event(h,host,"petal_ban",q));CHECK_EQ(a->eventKit->itemCount(Rarity::Epic,"petal_rose"),0);
    q["rarity"]=999;CHECK(event(h,host,"petal_ban",q));CHECK(!host.adminTools("event")["ok"].asBool());q["rarity"]=-1;q["item"]="does not exist";CHECK(event(h,host,"petal_ban",q));CHECK(!host.adminTools("event")["ok"].asBool());
    q["item"]="Rose";q["remove"]=true;CHECK(event(h,host,"petal_ban",q));CHECK_EQ(host.adminTools("event")["rules"]["petalBans"].size(),std::size_t(1));
    CHECK_EQ(a->eventKit->itemCount(Rarity::Epic,"petal_rose"),3);
    CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),0);CHECK(!a->eventKit->loadout[0]);
    q["rarity"]=int(Rarity::Rare);CHECK(event(h,host,"petal_ban",q));
    CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),3);CHECK(a->eventKit->loadout[0]);
    if(a->eventKit->loadout[0])CHECK_EQ(a->eventKit->loadout[0]->petalType,"rose");
    // Repeated rule enforcement must never duplicate restored gear.
    q["remove"]=false;CHECK(event(h,host,"petal_ban",q));q["remove"]=true;CHECK(event(h,host,"petal_ban",q));
    CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),3);CHECK(a->eventKit->loadout[0]);
    // Check the updated loadout.
    // Callback time O(stacks * bytes), space O(bytes).
    CHECK(h.stepUntil({&alice},[&]{
        if(alice.profile().loadout.empty()||alice.profile().loadout[0].empty())return false;
        for(const auto& stack:alice.profile().inventory)
            if(stack.petalIndex==content().petalIndex("rose")&&stack.rarity==Rarity::Rare&&stack.count==3)return true;
        return false;
    }));
    CHECK_EQ(h.server.database().findProgress(user->id)->inventory.dump(),normal);
}
// Check that hosted team and petal name panels render locally.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_team_and_petal_name_panels_render_locally){
    Harness h("hosted-team-ui",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;NetClient host,alice,bob;CHECK(join(h,host,alice,bob));Json q=Json::object();q["mode"]="solo";CHECK(event(h,host,"team_mode",q));CHECK(fontsReady());
    Window window;ClientSettings settings;DragState drag;SpriteCache sprites;WorldRenderer renderer;
    Canvas teams=Canvas::createVirtual(820,620);MenuContext ctx{teams,window,host,sprites,renderer,settings,drag};resetAdminToolsUi();renderEventTeams(ctx,{24,50,772,380});teams.savePPM("/tmp/flowrix-hosted-teams.ppm");
    q=Json::object();q["item"]="Rose";q["rarity"]=int(Rarity::Ultra);CHECK(event(h,host,"petal_ban",q));Canvas bans=Canvas::createVirtual(820,620);MenuContext banctx{bans,window,host,sprites,renderer,settings,drag};renderPetalBans(banctx,{24,50,772,380});bans.savePPM("/tmp/flowrix-petal-name-bans.ppm");
}

// Check that hosted personal gear allows saved loadouts without mutating real inventory.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_personal_gear_allows_saved_loadouts_without_mutating_real_inventory){
    // Prepare the test inventory.
    // Callback time O(bytes * log strings + T), space O(S).
    Harness h("hosted-personal-presets",[](const std::string& path){
        seed(path);seedStack(path,"alice","petal_rose",Rarity::Rare,3);
        Database db;std::string error;CHECK(db.load(path,error));auto& record=db.progress(db.findUser("alice")->id);
        std::vector<std::optional<StoredItem>> slots(kLoadoutSlots);StoredItem item;item.petalType="rose";item.rarity=Rarity::Rare;slots[0]=item;
        record.loadoutPresets[loadoutPresetName(0)]=slots;db.markDirty();CHECK(db.save());
    },dataDir(),0);CHECK(h.ready);if(!h.ready)return;NetClient host,alice,bob;CHECK(join(h,host,alice,bob));CHECK(event(h,host,"off"));
    auto* a=GameServerPeer::sessionOf(h.server,"alice");CHECK(a&&a->eventKit);if(!a||!a->eventKit)return;
    const auto& real=*h.server.database().findProgress(a->userId);const auto before=real.inventory.dump();
    // Check the expected petal type.
    // Callback time O(1), space O(1).
    alice.loadLoadoutPreset(0);CHECK(h.stepUntil({&alice},[&]{return a->eventKit->loadout[0]&&a->eventKit->loadout[0]->petalType=="rose";}));CHECK_EQ(real.inventory.dump(),before);
    // Check the expected loadout preset name.
    // Callback time O(bytes * log slots), space O(1).
    alice.saveLoadoutPreset(1);CHECK(h.stepUntil({&alice},[&]{return real.loadoutPresets.find(loadoutPresetName(1))!=real.loadoutPresets.end();}));
    Json q=Json::object();q["item"]="Rose";q["rarity"]=int(Rarity::Rare);CHECK(event(h,host,"petal_ban",q));
    alice.loadLoadoutPreset(0);h.step(10,{&alice});CHECK(!a->eventKit->loadout[0]);CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),0);CHECK_EQ(real.inventory.dump(),before);
    CHECK(event(h,host,"clear")); // Custom event kits still cannot overwrite saved presets.
    alice.saveLoadoutPreset(2);h.step(8,{&alice});CHECK(real.loadoutPresets.find(loadoutPresetName(2))==real.loadoutPresets.end());
}

// Check that hosted PvP and map updates keep the world visible without a teleport iris.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_pvp_and_map_updates_keep_the_world_visible_without_a_teleport_iris){
    Harness h("hosted-no-flash",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;NetClient host,alice,bob;CHECK(join(h,host,alice,bob));
    // Check the local player in the client view.
    // Callback time O(1), space O(1) (expected).
    CHECK(h.stepUntil({&host,&alice,&bob},[&]{return host.view().entities().count(host.view().self().netId)>0;}));
    Vec2 arrival;while(host.takeRealmChange(arrival)){}host.takeTeleported();const auto self=host.view().self().netId;
    CHECK(say(h,host,"/admin arena pvp on"));CHECK(!host.takeTeleported());CHECK(!host.takeRealmChange(arrival));CHECK(host.view().entities().count(self)>0);
    CHECK(say(h,host,"/admin arena pvp off"));CHECK(!host.takeTeleported());CHECK(!host.takeRealmChange(arrival));CHECK(host.view().entities().count(self)>0);
    Json q=Json::object();q["kind"]="arena";q["action"]="update";const auto previous=host.adminTools("arena").dump();host.requestAdminTools(q);
    // Check whether the admin tools have updated.
    // Callback time O(bytes + nodes * log fields), space O(depth + bytes).
    CHECK(h.stepUntil({&host},[&]{return host.adminTools("arena").dump()!=previous;}));CHECK(host.adminTools("arena")["ok"].asBool());CHECK(!host.takeTeleported());CHECK(host.view().entities().count(self)>0);CHECK(host.takeRealmChange(arrival));
    CHECK(say(h,host,"/admin arena wall desert"));CHECK(!host.takeTeleported());CHECK(host.view().entities().count(self)>0);
}

// Check that hosted no teams clears assignments and preserves both PvP settings.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_no_teams_clears_assignments_and_preserves_both_pvp_settings){
    Harness h("hosted-no-teams",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;NetClient host,alice,bob;CHECK(join(h,host,alice,bob));
    auto* a=GameServerPeer::sessionOf(h.server,"alice");auto* b=GameServerPeer::sessionOf(h.server,"bob");CHECK(a&&b);if(!a||!b)return;World& world=h.server.world();
    Json q=Json::object();q["mode"]="solo";CHECK(event(h,host,"team_mode",q));q["player"]=a->userId;q["team"]=3;CHECK(event(h,host,"team_assign",q));
    CHECK(say(h,host,"/admin arena pvp off"));q["mode"]="none";CHECK(event(h,host,"team_mode",q));
    CHECK(host.adminTools("event")["ok"].asBool());CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,0);CHECK_EQ(world.get<Faction>(b->entity).hostedTeam,0);CHECK(!world.get<Faction>(a->entity).friendlyFireEnabled);CHECK(!CombatSystem::canDamage(world,a->entity,b->entity));CHECK_EQ(host.adminTools("event")["teams"]["assignments"].size(),std::size_t(0));
    CHECK(event(h,host,"save_current"));Database reopened;std::string error;CHECK(reopened.load(h.dbPath,error));CHECK_EQ(reopened.storedTable("adminArena")["teams"]["mode"].asString(),"none");CHECK(!reopened.storedTable("adminArena")["pvp"].asBool());
    q["mode"]="solo";CHECK(event(h,host,"team_mode",q));q["mode"]="none";CHECK(event(h,host,"team_mode",q));CHECK_EQ(world.get<Faction>(a->entity).hostedTeam,0);CHECK(world.get<Faction>(a->entity).friendlyFireEnabled);CHECK(CombatSystem::canDamage(world,a->entity,b->entity));
}

// Check that hosted slot limits restore gear without overwriting replacements.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_slot_limits_restore_gear_without_overwriting_replacements){
    Harness h("hosted-slot-restore",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;
    NetClient host,alice,bob;CHECK(join(h,host,alice,bob));
    Json q=Json::object();q["item"]="rose";q["rarity"]=int(Rarity::Rare);q["amount"]=3;
    CHECK(event(h,host,"clear"));CHECK(event(h,host,"add",q));q["slot"]=1;CHECK(event(h,host,"slot",q));
    auto* a=GameServerPeer::sessionOf(h.server,"alice");CHECK(a&&a->eventKit);if(!a||!a->eventKit)return;
    q=Json::object();q["rules"]=host.adminTools("event")["rules"];q["rules"]["maxRarity"]=kRarityCount-1;q["rules"]["bannedPetals"]=Json::array();q["rules"]["bannedRarities"]=Json::array();q["rules"]["activeSlots"]=1;CHECK(event(h,host,"rules",q));CHECK(host.adminTools("event")["ok"].asBool());CHECK(!a->eventKit->loadout[1]);
    q["rules"]["activeSlots"]=int(kLoadoutActiveSlots);CHECK(event(h,host,"rules",q));CHECK(a->eventKit->loadout[1]);CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),3);
    q=Json::object();q["item"]="rose";q["rarity"]=int(Rarity::Rare);CHECK(event(h,host,"petal_ban",q));
    StoredItem replacement;replacement.petalType="basic";replacement.rarity=Rarity::Common;a->eventKit->loadout[1]=replacement;
    q["remove"]=true;CHECK(event(h,host,"petal_ban",q));CHECK_EQ(a->eventKit->loadout[1]->petalType,"basic");CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),4);
}
// Check that hosted stars and talents are consistent and do not change real account.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_stars_and_talents_are_consistent_and_do_not_change_real_account){
    // Prepare the test database.
    // Callback time O(T), space O(S) (including seed() and load()).
    Harness h("hosted-stars-talents",[](const std::string& path){
        seed(path);Database db;std::string error;CHECK(db.load(path,error));
        auto& r=db.progress(db.findUser("alice")->id);r.stars=1234;r.totalXp=1e9;r.skills.set(SkillId::Damage,0);db.markDirty();CHECK(db.save());
    },dataDir(),0);CHECK(h.ready);if(!h.ready)return;NetClient host,alice,bob;CHECK(join(h,host,alice,bob));
    auto* a=GameServerPeer::sessionOf(h.server,"alice");CHECK(a&&a->eventKit);if(!a||!a->eventKit)return;
    const double balance=h.server.database().findProgress(a->userId)->stars;
    // Check whether the profile reflects the change.
    // Callback time O(1), space O(1).
    CHECK(h.stepUntil({&alice},[&]{return alice.profile().stars==balance;}));CHECK_EQ(h.server.world().get<PlayerProgress>(a->entity).stars,balance);
    // Check the player level in the profile.
    // Callback time O(1), space O(1).
    alice.requestResetSkills();CHECK(h.stepUntil({&alice},[&]{return alice.profile().skills.level(SkillId::Damage)==-1;}));
    CHECK_EQ(a->eventKit->skills.level(SkillId::Damage),-1);CHECK_EQ(h.server.world().get<PlayerSkillTree>(a->entity).skills.level(SkillId::Damage),-1);
    // Check the player level in the profile.
    // Callback time O(1), space O(1).
    alice.requestUpgradeSkill(SkillId::Damage,0);CHECK(h.stepUntil({&alice},[&]{return alice.profile().skills.level(SkillId::Damage)==0;}));
    a->eventKit->stars=1240;h.server.world().get<PlayerProgress>(a->entity).stars=1240;
    CHECK(event(h,host,"clear"));CHECK_EQ(a->eventKit->stars,1240);CHECK_EQ(h.server.world().get<PlayerProgress>(a->entity).stars,1240);
    // Check the player level in the profile.
    // Callback time O(1), space O(1).
    alice.requestResetSkills();CHECK(h.stepUntil({&alice},[&]{return alice.profile().skills.level(SkillId::Damage)==-1;}));
    const auto& permanent=*h.server.database().findProgress(a->userId);CHECK_EQ(permanent.stars,balance);CHECK_EQ(permanent.skills.level(SkillId::Damage),0);
    // Check the player level in the profile.
    // Callback time O(1), space O(1).
    CHECK(say(h,host,"/admin arena return alice"));CHECK(h.stepUntil({&alice},[&]{return alice.profile().stars==balance&&alice.profile().skills.level(SkillId::Damage)==0;}));
    CHECK(!a->eventRestricted);CHECK_EQ(h.server.world().get<PlayerProgress>(a->entity).stars,balance);
}

// Check that hosted rarity unban restores multiple stacks and banned pickups once.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_rarity_unban_restores_multiple_stacks_and_banned_pickups_once){
    Harness h("hosted-rarity-restore",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;
    NetClient host,alice,bob;CHECK(join(h,host,alice,bob));CHECK(event(h,host,"clear"));
    Json q=Json::object();q["rarity"]=int(Rarity::Rare);q["amount"]=3;q["item"]="rose";CHECK(event(h,host,"add",q));q["item"]="basic";CHECK(event(h,host,"add",q));
    auto* a=GameServerPeer::sessionOf(h.server,"alice");CHECK(a&&a->eventKit);if(!a||!a->eventKit)return;
    q=Json::object();auto& rules=q["rules"];rules=Json::object();rules["maxRarity"]=kRarityCount-1;rules["activeSlots"]=int(kLoadoutActiveSlots);rules["bannedPetals"]=Json::array();rules["bannedRarities"]=Json::array();rules["bannedRarities"].push(int(Rarity::Rare));
    CHECK(event(h,host,"rules",q));CHECK(host.adminTools("event")["ok"].asBool());CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),0);CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_basic"),0);
    a->eventKit->addItem(Rarity::Rare,"petal_rose",2); // A pickup while restricted.
    alice.requestResetSkills();h.step(10,{&alice});CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),0);
    rules["bannedRarities"]=Json::array();CHECK(event(h,host,"rules",q));CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),5);CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_basic"),3);
    alice.requestResetSkills();h.step(10,{&alice});CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_rose"),5);CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_basic"),3);
}

// Check that hosted no summons blocks every hatcher and shot summoner and removes live pets.
// Time O(setup + ticks * tickCost), space O(state).
TEST(hosted_no_summons_blocks_every_hatcher_and_shot_summoner_and_removes_live_pets){
    Harness h("hosted-no-summons",seed,dataDir(),0);CHECK(h.ready);if(!h.ready)return;
    NetClient host,alice,bob;CHECK(join(h,host,alice,bob));CHECK(event(h,host,"clear"));
    auto* a=GameServerPeer::sessionOf(h.server,"alice");CHECK(a&&a->eventKit);if(!a||!a->eventKit)return;
    std::vector<std::string> summoners;
    for(std::size_t i=0;i<content().petalCount();++i){
        const auto& p=content().petal(i);
        if(p.hatchesPets()||p.projectile.summonMobIndex!=kInvalidIndex||p.id==kSacrificePetalId){
            summoners.push_back(p.id);a->eventKit->addItem(Rarity::Rare,"petal_"+p.id,2);
        }
    }
    CHECK(std::find(summoners.begin(),summoners.end(),"egg")!=summoners.end());
    CHECK(std::find(summoners.begin(),summoners.end(),"stick")!=summoners.end());
    CHECK(std::find(summoners.begin(),summoners.end(),"spaceship")!=summoners.end());
    a->eventKit->loadout.resize(kLoadoutSlots);
    for(std::size_t i=0;i<std::min(summoners.size(),std::size_t(kLoadoutSlots));++i){StoredItem item;item.petalType=summoners[i];item.rarity=Rarity::Rare;a->eventKit->loadout[i]=item;}
    World& world=h.server.world();const Entity pet=world.create();world.add<Pet>(pet,Pet{a->entity});world.add<Transform>(pet,world.get<Transform>(a->entity));
    Json q=Json::object();q["rules"]=host.adminTools("event")["rules"];q["rules"]["maxRarity"]=kRarityCount-1;q["rules"]["activeSlots"]=int(kLoadoutActiveSlots);q["rules"]["noSummons"]=true;
    CHECK(event(h,host,"rules",q));CHECK(host.adminTools("event")["ok"].asBool());CHECK(!world.isAlive(pet));
    for(const auto& id:summoners)CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_"+id),0);
    for(const auto& slot:a->eventKit->loadout)CHECK(!slot);
    const Entity ritual=world.create();SacrificeRitual pending;pending.summonAtMillis=1e12;
    world.add<SacrificeRitual>(ritual,pending);world.add<Transform>(ritual,world.get<Transform>(a->entity));
    alice.loadLoadoutPreset(0);h.step(60,{&alice});CHECK(!world.isAlive(ritual));
    // Check each pet against the expected state.
    // Callback time O(1), space O(1).
    Query<Pet> pets{world};pets.each([&](Entity,Pet& p){CHECK(p.owner!=a->entity);});
    q["rules"]["noSummons"]=false;CHECK(event(h,host,"rules",q));
    for(const auto& id:summoners)CHECK_EQ(a->eventKit->itemCount(Rarity::Rare,"petal_"+id),2);
    for(std::size_t i=0;i<std::min(summoners.size(),std::size_t(kLoadoutSlots));++i)CHECK(a->eventKit->loadout[i]);
}
