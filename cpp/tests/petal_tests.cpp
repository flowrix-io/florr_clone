// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"
#include "shared/ecs/components/lifecycle.h"
#include "shared/ecs/components/replication.h"

#include "server/cluster/link.h"
#include "server/replication.h"
#include "server/systems/combat.h"
#include "server/systems/movement.h"
#include "server/systems/petals.h"
#include "server/systems/shot_range.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include "fixture_content.h"

using namespace flix;

namespace {

// The ring is driven entirely by content, so these tests run on content of
// their own: a handful of petals chosen to isolate one rule each. Using the
// shipped data instead would tie every assertion to a balance number that is
// allowed to change.

const char* const kPetalsJson = R"JSON({
  "magic_orb": {"mechanics":{"adminInfiniteMana":true},
      "name":"Orb","damage":1,"health":5,"size":1,"cooldown":3500,"count":1,"burstMana":10,"burstManaChargeMs":1000,"color":"#42E3F5"},
  "sparkle": {"scaling":{"adminPower":18446744073709551616},
      "name":"Sparkle","damage":9999999999,"health":99999,"size":1,"cooldown":500,"count":1,"color":"#FFD700"},
  "pair":     {"name":"Pair","damage":1,"health":10,"size":1,"cooldown":500,"count":1,"maxEquipped":2,"color":"#90EE90"},
  "basic":    {"name":"Basic","damage":10,"health":10,"size":2,"cooldown":1200,"count":1,"color":"#90EE90"},
  "prism_mirror":{"name":"Prism Mirror Petal","damage":0,"damageFromMobBody":true,"health":null,"size":1.25,"cooldown":3000,"knockback":0,"damageCooldown":1000,"count":1,"projectileReflection":{"speedMultiplier":1.5,"speedMultiplierPerRarity":0.25,"damageMultiplier":0.1,"damageMultiplierPerRarity":0.1,"reloadDivisorPerRarity":1.35,"reloadReductionMillisByRarity":{"super":100,"eternal":100,"apex":100}},"color":"#B8F4FF"},
  "icosahedron":{"mechanics":{"ricochet":true},
      "name":"Icosahedron","damage":10,"health":10,"petalArmor":10,"size":2,"cooldown":2500,"count":1,"color":"#8B5CF6"},
  "sandy":    {"name":"Sandy","damage":4,"health":12,"size":1,"cooldown":800,"count":4,"clumped":true,"color":"#8B0000"},
  "spready":  {"name":"Spready","damage":4,"health":12,"size":1,"cooldown":800,"count":3,"clumped":true,"clumpSpacing":2.5,"color":"#F0BD48"},
  "hanging":  {"name":"Hanging","damage":4,"health":12,"size":1,"cooldown":800,"count":3,"clumped":true,"clumpSpacing":2.5,"clumpOutsideRing":true,"color":"#F0BD48"},
  "shards":   {"name":"Shards","damage":3,"health":6,"size":1,"cooldown":500,"count":3,"independentHealth":true,"color":"#CCCCCC"},
  "spray":    {"name":"Spray","damage":3,"health":6,"size":1,"cooldown":500,"count":3,"perPieceStats":true,"color":"#CCCCCC"},
  "rock":     {"name":"Rock","damage":1,"size":2,"cooldown":1000,"count":1,"color":"#777777"},
  "healer":   {"name":"Healer","damage":1,"health":5,"size":1,"cooldown":3500,"count":1,"burstHeal":10,"burstHealChargeMs":1000,"defendOnly":true,"color":"#FF69B4"},
  "shell":    {"name":"Shell","damage":1,"health":5,"size":1,"cooldown":3500,"count":1,"burstShield":22,"burstHealChargeMs":1000,"defendOnly":true,"color":"#FCDD86"},
  "bubble":   {"mechanics":{"popDistance":175,"armDelayMs":800,"armReductionMs":100},"scaling":{"reloadFactor":0.85,"minReloadMs":50},
      "name":"Bubble","damage":0,"health":1,"size":1,"cooldown":1000,"count":1,"color":"#FFFFFF"},
  "web":      {"name":"Web","damage":5,"health":10,"size":1.2,"cooldown":3000,"count":1,"defendOnly":true,"webRadius":90,"color":"#FFFFFF"},
  "pollen":   {"rarityCounts":{"epic":2,"legendary":3},"mechanics":{"puffRadiusPerSize":6,"puffLifetimeMs":5000},
      "name":"Pollen","damage":10,"health":10,"size":1,"cooldown":1000,"count":1,"color":"#FFE763"},
  "uranium":  {"name":"Uranium","damage":4,"health":10,"size":1,"cooldown":2500,"count":1,"radiation":{"radius":160,"intervalMs":1000,"poisonDurationMs":2000,"selfPoisonScale":1},"color":"#63bf2e"},
  "sponge":   {"name":"Sponge","damage":0,"size":1,"cooldown":2000,"count":1,"spongeDamageDuration":3000,"color":"#FF96E0"},
  "root":     {"name":"Root","damage":10,"health":10,"size":1,"cooldown":1000,"count":1,"armorPerStack":12,"defendOnly":true,"color":"#B86C32"},
  "wide_eye": {"name":"Wide Eye","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"noPhysics":true,"playerModifiers":{"attackRange":120},"color":"#000000"},
  "lentil":   {"scaling":{"adminAttractionWorldFraction":0.2},
        "rarityStats":{
          "petalAttractionRadius":[20,29,38,47,56,64,73,82,91,100],
          "attractionForce":[2000,2889,3778,4667,5556,6444,7333,8222,9111,10000]
        },
      "name":"Lentil","damage":1,"health":1,"size":1,"cooldown":1000,"count":1,"playerModifiers":{"petalAttractionRadius":20},"color":"#000000"},
  "peas":     {"name":"Peas","damage":6,"health":5,"size":1,"cooldown":1000,"count":1,"projectile":{"count":3,"spreadAngle":0.5,"speed":800,"distance":1000,"armDelay":0},"color":"#00FF00"},
  "armedpeas":{"name":"Armed Peas","damage":6,"health":5,"size":1,"cooldown":1000,"count":1,"projectile":{"count":3,"spreadAngle":0.5,"speed":800,"distance":1000},"color":"#00FF00"},
  "fan":      {"name":"Fan","damage":6,"health":5,"size":1,"cooldown":1000,"count":1,"projectile":{"count":64,"fanAngle":0.2617993877991494,"speed":800,"distance":1000},"color":"#00FF00"},
  "pod":      {"name":"Pod","damage":2.5,"health":10,"size":1,"cooldown":1000,"count":4,"clumped":true,"defendOnly":true,"projectile":{"count":1,"spreadAngle":1.5708,"speed":800,"distance":1000},"color":"#8AC255"},
  "peaclump": {"name":"Peaclump","damage":6,"health":5,"size":1,"cooldown":1000,"count":4,"clumped":true,"projectile":{"count":1,"spreadAngle":0,"speed":800,"distance":1000},"color":"#00FF00"},
  "emitter":  {"name":"Emitter","damage":2,"health":null,"size":1,"cooldown":1000,"count":1,"projectile":{"count":2,"spreadAngle":0.3,"speed":400,"distance":400},"color":"#00FF00"},
  "lucky":    {"name":"Lucky","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"luck":2,"speed":1.5,"magnetism":50},"color":"#FFD700"},
  "reacher":  {"name":"Reacher","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"attackRange":50},"color":"#00FFFF"},
  "faster": {"rarityStats":{"rotationSpeed":[1.1,1.2,1.3,1.4,1.6,1.8,2.1,2.7,3.5,4.5]},
      "name":"Faster","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"noPhysics":true,"playerModifiers":{"rotationSpeed":1.1},"color":"#FFFFFF"},
  "powder": {"rarityStats":{"speed":[1.1,1.1,1.4,1.6,1.8,2,2.2,2.4,2.6,2.8]},
      "name":"Powder","damage":10,"health":10,"size":1,"cooldown":1000,"count":1,"playerModifiers":{"speed":1.1},"color":"#000000"},
  "stardust": {"mechanics":{"additiveSpeed":true},"rarityStats":{"speed":[1.1,1.1,1.4,1.6,1.8,2,2.2,2.4,2.6,2.8]},
      "name":"Stardust","damage":25,"health":10,"size":1,"cooldown":1000,"count":1,"playerModifiers":{"speed":1.1},"color":"#000000"},
  "anchor":   {"name":"Anchor","damage":1,"health":5,"size":1,"cooldown":1000,"count":1,"playerModifiers":{"rotationSpeed":0},"color":"#888888"},
  "yin_yang": {"mechanics":{"cycleRingSpin":true,"invertCpp":true},
      "name":"Yin Yang","damage":10,"health":10,"size":1,"cooldown":1000,"count":1,"color":"#000000"},
  "inflator": {"name":"Inflator","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"playerRadius":1.5},"color":"#FF00FF"},
  "stinky":   {"name":"Stinky","damage":0,"health":1,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"aggroRange":0.75},"color":"#8B4513"},
  "glowy":    {"name":"Glowy","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"aggroRadius":150},"color":"#FFFF00"},
  "bright":   {"name":"Bright","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"aggroRange":1.33},"color":"#FFFF00"},
  "charm":    {"name":"Charm","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"evasion":0.1},"color":"#FFF824"},
  "briny":    {"name":"Briny","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"damageReflection":0.25},"color":"#FFFFFF"},
  "brinier":  {"name":"Brinier","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"playerModifiers":{"damageReflection":0.4},"color":"#FFFFFF"},
  "summoner": {"name":"Summoner","damage":1,"health":4,"size":1,"cooldown":1000,"count":1,"petMobType":"critter","petMobRarity":"common","petCount":2,"color":"#AA00AA"},
  "stormcaller":{"mechanics":{"petsFight":true},"name":"Stormcaller","damage":1,"health":10,"size":1,"cooldown":1000,"count":1,"petMobType":"critter","petCount":1,"petLifetimeMs":20000,"petManaCost":20,"color":"#42E3F5"},
  "wand":     {"name":"Wand","damage":0,"health":null,"size":1,"cooldown":1000,"count":1,"petMobRandom":true,"petCount":1,"petCountMax":3,"ignoresMobs":true,"color":"#FF00FF"},
  "manawand": {"name":"Manawand","damage":0,"health":null,"size":1,"cooldown":1000,"count":1,"petMobRandom":true,"petCount":1,"petCountMax":3,"petManaCost":20,"ignoresMobs":true,"color":"#FF00FF"},
  "stormwand":{"name":"Stormwand","damage":0,"health":null,"size":1,"cooldown":1000,"count":1,"petMobRandom":true,"petCount":1,"petCountMax":3,"petLifetimeMs":20000,"petManaCost":20,"color":"#FF00FF"},
  "toxic":    {"name":"Toxic","damage":2,"health":5,"size":1,"cooldown":1000,"count":1,"poison":0.05,"poisonDuration":3000,"color":"#00AA00"},
  "blade":    {"name":"Blade","damage":0,"health":null,"size":4,"cooldown":1,"count":0,"range":0,"bodyDamage":10,"equipFlags":"Cutter","noPhysics":true,"color":"#111111"},
  "sparkblade":{"mechanics":{"wornStrikeIntervalMs":500,"bestCopyOnly":true},
      "name":"Spark Blade","damage":1,"health":null,"size":4,"cooldown":1,"count":0,"range":0,"bodyDamage":10,"equipFlags":"Cutter","noPhysics":true,"color":"#00FFFF"},
  "gazer":    {"name":"Gazer","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"range":0,"fixedDirection":0,"equipFlags":"ThirdEye","noPhysics":true,"color":"#000000"},
  "lightning":{"effect":{"onCollision":true,"onBreak":true,"consumeOnCollision":true,"lightning":"nearest"},
      "name":"Lightning","damage":25,"health":10,"size":1,"cooldown":2500,"count":1,"color":"#FFFFFF"},
  "glitch_lightning":{"effect":{"onCollision":true,"onBreak":true,"lightning":"all"},"flatHealth":true,
      "name":"Glitch Lightning","damage":25,"health":10,"size":1,"cooldown":2500,"count":1,"color":"#00FF00"},
  "blood_stinger":{"rarityCounts":{"mythic":3,"ultra":5,"apex":7},"effect":{"onSpawn":true,"selfDamage":5},
      "name":"Blood Stinger","damage":100,"health":2,"size":1,"cooldown":1000,"count":1,"color":"#9C1010"},
  "bomb":     {"effect":{"onCollision":true,"onBreak":true,"consumeOnCollision":true,"blastDamage":30},
      "name":"Bomb","damage":0,"health":10,"size":2,"cooldown":1500,"count":1,"color":"#000000"},
  "pulse": {"name":"Pulse","damage":0,"health":10,"size":1,"cooldown":500,
      "effect":{"onSpawn":true,"requireAttackOnSpawn":true,"onBreak":true,
                "intervalMs":250,"blastDamage":13,"shield":17}},
  "test_explosive":{"effect":{"onSpawn":true,"onBreak":true,"intervalMs":3000,"blastDamage":50},
      "name":"Test Explosive","damage":15,"health":10,"size":1,"cooldown":2000,"count":1,"color":"#FF0000"},
  "battery":  {"mechanics":{"charges":3,"slamIntervalMs":500,"slamDamageScale":3},
      "name":"Battery","damage":0,"health":null,"size":1,"cooldown":2500,"count":1,"color":"#FCDD86"},
  "nazar":    {"mechanics":{"charges":3,"wardHitScale":0.02},"scaling":{"reloadFactor":0.7,"reloadCapTier":"eternal"},
      "name":"Nazar","damage":0,"health":null,"size":1,"cooldown":60000,"count":1,"defendOnly":true,"color":"#1213BD"},
  "capacitor":{"mechanics":{"chargePerMs":1,"maxCharge":90,"chargeWindowMs":1000},
      "name":"Capacitor","damage":0,"health":null,"size":1.25,"cooldown":2500,"count":1,"color":"#000000"},
  "wing":     {"mechanics":{"lungeReach":120,"lungeRate":2.5},
      "name":"Wing","damage":15,"health":10,"size":1,"cooldown":2500,"count":1,"color":"#FFFFFF"},
  "pearl":    {"mechanics":{"throwSpeed":900,"throwFriction":5,"throwDistance":1000,"recallGlideMs":300},
      "name":"Pearl","damage":20,"health":50,"size":1.25,"cooldown":4000,"count":1,"color":"#FFFFFF"},
  "bramble":  {"mechanics":{"latchOntoMobs":true},
      "name":"Bramble","damage":5,"health":250,"size":1,"cooldown":3000,"knockback":0,"slowFactor":0.5,"slowDuration":250,"color":"#90EE90"},
  "wax":      {"mechanics":{"looseBody":true},"scaling":{"radiusPerTier":30},
      "name":"Wax","damage":0,"health":1000,"size":1,"cooldown":30000,"count":1,"color":"#FFFF00"},
  "moon":     {"mechanics":{"anchorRing":true,"ignoreGoldenLeaf":true,"ignorePetalHealth":true},"scaling":{"radiusPerTier":30},
      "name":"Moon","damage":1,"health":1000,"size":2.6,"cooldown":10000,"count":1,"color":"#878787"},
  "heaviest": {"mechanics":{"shoveMobs":true},
      "name":"Heaviest","damage":10,"health":600,"size":1.3,"cooldown":1000,"count":1,"color":"#333333"},
  "cotton":   {"mechanics":{"soakOwnerDamage":true},
      "name":"Cotton","damage":0,"health":2,"size":1,"cooldown":1500,"count":1,"defendOnly":true,"color":"#FFFFFF"},
  "bone":     {"name":"Bone","damage":14,"health":10,"size":1,"cooldown":1500,"count":1,"petalArmor":10,"color":"#FFFFFF"},
  "vessel":   {"name":"Vessel","damage":1,"health":5,"size":1,"cooldown":1000,"count":1,"baseMaxMana":100,"color":"#42E3F5"},
  "orb":      {"name":"Orb","damage":1,"health":5,"size":1,"cooldown":3500,"count":1,"burstMana":10,"burstManaChargeMs":1000,"color":"#42E3F5"},
  "magicleaf":{"name":"Magic Leaf","damage":1,"health":5,"size":1,"cooldown":1000,"count":1,"passiveMana":5,"color":"#42E3F5"},
  "leafy":    {"name":"Leafy","damage":1,"health":5,"size":1,"cooldown":1000,"count":1,"passiveHeal":1,"color":"#39B54A"},
  "monstera": {"name":"Monstera","damage":0,"health":5,"size":1,"cooldown":1000,"count":1,"passiveHeal":4,"passiveHealRadius":200,"defendOnly":true,"color":"#319E40"},
  "yuccaish": {"name":"Yuccaish","damage":1,"health":5,"size":1,"cooldown":1000,"count":1,"passiveHeal":1,"passiveHealDefendOnly":true,"color":"#74B53F"},
  "totem":    {"name":"Totem","damage":10,"health":10,"size":1.3,"cooldown":2500,"count":1,"killHeal":1,"killHealDuration":10000,"color":"#A88642"},
  "magicmissile":{"name":"Magic Missile","damage":6,"health":5,"size":1,"cooldown":1000,"count":1,"requiredMana":30,"projectile":{"count":1,"spreadAngle":0,"speed":800,"distance":1000},"color":"#42E3F5"},
  "spade":    {"scaling":{"reloadBaseMs":15000,"reloadStepMs":-1625,"reloadCapTier":"eternal","surfaceMs":1000},
      "name":"Spade","damage":10,"health":10,"size":1,"cooldown":1000,"count":1,"burrowDuration":2000,"color":"#7D5B1F"},
  "magic_bubble":{"mechanics":{"popDistance":175,"aimPop":true},"scaling":{"reloadFactor":0.75,"minReloadMs":50},
      "name":"Magic Bubble","damage":0,"health":1,"size":1,"cooldown":1000,"count":1,"requiredMana":40,"color":"#42E3F5"},
  "mimic":    {"mechanics":{"mimicLeft":true},
      "name":"Mimic","damage":0,"health":0,"size":1,"cooldown":10000,"count":1,"color":"#FFA500"},
  "terminal": {"mechanics":{"randomForm":true},
      "name":"Terminal","damage":0,"health":null,"size":1,"cooldown":0,"count":0,"noPhysics":true,"minRarity":"universal","ownSource":true,"color":"#FFD700"},
  "berries":  {"name":"Berries","damage":8,"health":10,"size":1,"cooldown":50,"count":4,"clumped":true,"defendOnly":true,"requiredMana":10,"lightningDamage":true,"projectile":{"count":1,"spreadAngle":1.5708,"speed":800,"distance":1000},"color":"#42E3F5"},
  "compass":  {"mechanics":{"compass":true},
      "name":"Compass","damage":1,"health":40,"size":1.4,"cooldown":2500,"count":1,"color":"#3498DB"},
  "glitch_compass":{"mechanics":{"glitchCompass":true},
      "name":"Glitch Compass","damage":1,"health":40,"size":1.4,"cooldown":2500,"count":1,"color":"#3498DB"},
  "magnet":   {"name":"Magnet","damage":1,"health":5,"size":1,"cooldown":2000,"count":1,"color":"#000000"},
  "relic":    {"mechanics":{"shareFlowerDamage":true},"scaling":{"maxHealthPerTier":0.1},
      "name":"Relic","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"range":0,"fixedDirection":0,"noPhysics":true,"playerModifiers":{"maxHealth":1.1},"color":"#C7A138"},
  "champion_crown":{"mechanics":{"lendBasic":true},
      "name":"Champion's Crown","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"range":0,"equipFlags":"Crown","noPhysics":true,"color":"#FFDC06"},
  "rubber":   {"mechanics":{"soakLightning":true},"scaling":{"flowerKnockbackPerTier":0.3},
      "name":"Rubber","damage":1,"health":30,"size":1.2,"cooldown":2500,"count":1,"color":"#EEEEEE"},
  "amulet":   {"scaling":{"overhealShieldPerTier":0.05},
      "name":"Amulet","damage":0,"health":10,"size":1,"cooldown":2000,"count":1,"defendOnly":true,"color":"#FF94C9"},
  "basil":    {"scaling":{"healBonus":0.2,"healBonusPerTier":0.05},
      "name":"Basil","damage":5,"health":15,"size":1.3,"cooldown":2500,"count":1,"defendOnly":true,"ignoresMobs":true,"color":"#319E40"},
  "magic_basil":{"scaling":{"manaRestoreBonus":0.2,"manaRestoreBonusPerTier":0.05},
      "name":"Magic Basil","damage":5,"health":15,"size":1.3,"cooldown":2500,"count":1,"defendOnly":true,"ignoresMobs":true,"color":"#42E3F5"},
  "disc":     {"scaling":{"collisionResistPerTier":0.09},
      "name":"Disc","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"range":0,"equipFlags":"Disc","noPhysics":true,"color":"#111111"},
  "bandage":  {"scaling":{"undeadMs":1500,"undeadGrowth":1.4,"unrevivableMs":30000,"undeadBodyDamageCut":0.75},
      "name":"Bandage","damage":0,"health":null,"size":1,"cooldown":1,"count":0,"range":0,"noPhysics":true,"color":"#E5DAA1"},
  "golden_leaf":{"scaling":{"reloadCutPerTier":0.025},
      "name":"Golden Leaf","damage":1,"health":100,"size":1.2,"cooldown":200,"count":1,"color":"#EBEB34"},
  "cursor":   {"mechanics":{"controlPets":true},
      "name":"Cursor","damage":0,"health":null,"size":1,"cooldown":1,"count":1,"color":"#EEEEEE"},
  "ram":      {"mechanics":{"mimickedAs":"sawblade"},
      "name":"RAM","damage":10,"health":2,"size":1,"cooldown":3000,"count":1,"color":"#3498DB"},
  "sawblade": {"name":"Sawblade","damage":20,"health":10,"size":1,"cooldown":2500,"count":1,"defendOnly":true,"color":"#AAAAAA"},
  "carrot":   {"mechanics":{"bounceShots":true},
      "name":"Carrot","damage":18,"health":18,"size":1.4,"cooldown":1000,"count":1,"projectile":{"count":1,"distance":500,"speed":300,"spreadAngle":0},"color":"#F09148"},
  "starfish": {"name":"Starfish","damage":10,"health":10,"size":1,"cooldown":2000,"count":1,"passiveHeal":2.25,"passiveHealBelow":0.75,"color":"#A9403E"},
  "saucer":   {"name":"Saucer","damage":15,"health":5,"size":1,"cooldown":1000,"count":1,"projectile":{"count":1,"distance":700,"speed":350,"spreadAngle":0,"summonMobType":"critter","summonMax":3},"color":"#7C7C7C"},
  "stacked":  {"name":"Stacked","damage":10,"health":10,"size":1,"cooldown":3000,"count":1,"color":"#123456","rarityBuffs":{"apex":{"damage":3},"eternal":{"damage":2,"health":1.5,"reloadMs":1500}}},
  "brood":    {"name":"Brood","damage":1,"health":4,"size":1,"cooldown":1000,"count":1,"petMobType":"critter","petCount":1,"color":"#AA00AB","rarityBuffs":{"apex":{"extraPets":2}}},
  "mender":   {"name":"Mender","damage":-1,"health":128,"size":1,"cooldown":2000,"count":1,"defendOnly":true,"color":"#00FF00","rarityBuffs":{"eternal":{"healsOwnPets":true}}}
})JSON";

const char* const kMobsJson = R"JSON({
  "critter": {"name":"Critter","health":10,"damage":1,"size":1,"speed":0.2,"range":300,"cooldown":500,"color":"#FF0000","section":[0],"ai_type":"hostile"},
  "square":  {"name":"Square","health":20,"damage":1,"size":1,"speed":0,"range":100,"cooldown":500,"color":"#FFE869","section":[0],"ai_type":"passive"},
  "brute":   {"name":"Brute","health":500,"damage":5,"size":6,"speed":0.2,"range":300,"cooldown":500,"color":"#AA3300","section":[0],"ai_type":"hostile"},
  "puffball": {"name":"Puffball","health":10,"damage":1,"size":1,"speed":0,"range":300,"cooldown":500,"color":"#FFFFFF","section":[0],"ai_type":"passive","petal_ring":{"petalType":"pearl","count":4,"spin":false,"shootOnHit":true}},
  "centipede": {"name":"Centipede","health":10,"damage":1,"size":1,"speed":0.2,"range":300,"cooldown":500,"color":"#88AA00","section":[0],"ai_type":"passive"},
  "centipede_body": {"name":"Centipede Body","health":10,"damage":1,"size":1,"speed":0.2,"range":300,"cooldown":500,"color":"#88AA00","section":[0],"ai_type":"passive"},
  "unegged": {"name":"Unegged","health":10,"damage":1,"size":1,"speed":0.2,"range":300,"cooldown":500,"color":"#333333","section":[0],"ai_type":"hostile","noEggDrop":true},
  "matriarch": {"name":"Matriarch","health":10,"damage":1,"size":1,"speed":0.2,"range":300,"cooldown":500,"color":"#AA00AA","section":[0],"ai_type":"hostile","periodic_spawn":{"mobType":"critter","intervalMs":1000,"lifetimeMs":5000,"maxAlive":3,"spawnRarityOffset":-1}}
})JSON";

struct Fixture {
    ContentRegistry registry;
    bool ok = false;
    std::string error;
};

// Get the fixture.
// Time O(T), space O(S).
const Fixture& fixture() {
    // Read the current state.
    // Callback time O(bytes + T), space O(bytes + S) (including loadFixtureContent() and tempDir()).
    static const Fixture state = [] {
        Fixture f;
        f.ok = test::loadFixtureContent(f.registry, testsupport::tempDir("flix_petal_tests"),
                                        kMobsJson, kPetalsJson, f.error);
        return f;
    }();
    return state;
}

// Check whether the content is loaded.
// Time O(bytes + T), space O(bytes + S) (including fixture()).
bool contentLoaded() {
    if (!fixture().ok) {
        ::testing::reportFailure(__FILE__, __LINE__,
                                 "fixture content failed to load: " + fixture().error);
    }
    return fixture().ok;
}

double bubbleArmMillis(Rarity rarity) {
    const auto& registry = fixture().registry;
    return registry.petal(registry.petalIndex("bubble")).mechanics.popDelay(rarity);
}

// Get the petal ID.
// Time O(bytes + T), space O(bytes + S) (including petalIndex() and fixture()).
std::uint16_t petalId(const char* id) { return fixture().registry.petalIndex(id); }

/// A world with one player, and the system driven at the real tick rate.
struct Rig {
    World world;
    CommandBuffer commands{world};
    PetalSystem system;
    /// Where the tick's one-shot visuals land: a lightning strike's bolts and
    /// a blast's explosion. They are the only way to see either at all: the
    /// damage is a field combat resolves later, and leaves nothing on this
    /// system.
    EventQueue events;
    Entity player = NULL_ENTITY;
    // Deliberately not zero: a timer that was never set reads as 0, and a
    // clock starting there would make that bug look like a working one.
    double now = 1000.0;

    /// Optional, and empty: a map with no walls, so a flower under movement
    /// travels exactly as far as its velocity says.
    Terrain terrain;
    MovementSystem movement;
    bool stepMovement = false;
    /// Hands the empty terrain to the petal pass too (a Heaviest's shove
    /// needs one to keep the mob out of walls).
    bool passTerrain = false;

    // Initialize the test rig.
    // Time O(1), space O(1).
    Rig() {
        player = world.create();
        world.add<PlayerTag>(player);
        world.add<Transform>(player, Transform{{1000.0, 1000.0}, 0.0});
        world.add<Motion>(player);
        world.add<Knockback>(player);
        world.add<Body>(player, Body{kPlayerBaseRadius, 1.0});
        world.add<Health>(player, Health{maxHealthForLevel(1), maxHealthForLevel(1), 0.0, 0.0});
        world.add<Faction>(player, Faction{Team::Players, false});
        world.add<PlayerProgress>(player, PlayerProgress{});
        world.add<PlayerInput>(player);
        world.add<PlayerModifiers>(player);
        world.add<PlayerLocation>(player);
        world.add<Loadout>(player);
        world.add<PetalRing>(player);
        world.add<Afflictions>(player);
        world.add<HitCooldowns>(player);
    }

    // Equip the selected petal.
    // Time O(T), space O(S) (including petalId()).
    void equip(int slot, const char* id, Rarity rarity = Rarity::Common) {
        LoadoutSlot& s = world.get<Loadout>(player).slots[static_cast<std::size_t>(slot)];
        s.configIndex = petalId(id);
        s.rarity = rarity;
    }

    // Build the unequip.
    // Time O(1), space O(1).
    void unequip(int slot) {
        LoadoutSlot& s = world.get<Loadout>(player).slots[static_cast<std::size_t>(slot)];
        s.configIndex = kNoPetal;
    }

    // Set the flags.
    // Time O(1), space O(1).
    void setFlags(std::uint8_t flags) { world.get<PlayerInput>(player).current.flags = flags; }

    /// The direction the player is asking to travel in, as an input frame
    /// carries it. Strength 0 is a player asking for nothing.
    /// Set the move.
    /// Time O(1), space O(1).
    void setMove(double angle, double strength = 1.0) {
        net::InputFrame& frame = world.get<PlayerInput>(player).current;
        frame.moveAngle = angle;
        frame.moveStrength = strength;
    }

    /// Stops the ring turning, by equipping a petal whose rotationSpeed
    /// modifier is zero -- the reference sums those as `+= modifier - 1`, so
    /// one of them cancels the base rate exactly.
    ///
    /// A petal is not welded to its place on the ring: gardn's step carries it
    /// there (kPetalFriction), so on a turning ring it settles into a small
    /// fixed lag and a slightly wider orbit and never sits on its target point.
    /// A test about WHERE the ring puts a petal freezes the ring first and then
    /// lets the step arrive; a test about the turning itself does not, and
    /// asserts against the steady state instead.
    ///
    /// It costs the LAST active slot, and one place on the ring with it.
    static constexpr int kAnchorSlot = kLoadoutActiveSlots - 1;
    // Set up the freeze ring.
    // Time O(T), space O(S) (including equip()).
    void freezeRing() { equip(kAnchorSlot, "anchor"); }

    /// Steps until the ring step has carried every petal onto its target. With
    /// a frozen ring the target does not move, so this converges to the point
    /// itself rather than to an orbit around it. Eight seconds: gardn's swing
    /// keeps 0.794 of itself a tick, which this leaves far below a trillionth.
    /// Settle the ring.
    /// Time O(T), space O(S) (including tick()).
    void settleRing(int ticks = ticksFor(8.0)) { tick(ticks); }

    // Advance the test rig by one tick.
    // Time O(items + T), space O(S).
    void tick(int count = 1) {
        for (int i = 0; i < count; ++i) {
            now += net::kTickMillis;
            // The server's order, for the tests that ask for it: the flower is
            // moved, then its ring is stepped. A petal that hands the flower
            // momentum -- the bubble -- is only observable through the
            // movement that spends it.
            if (stepMovement) movement.runPlayerPhase(world, terrain, now, net::kTickSeconds);
            system.run(world, fixture().registry, now, net::kTickSeconds, commands,
                       passTerrain ? &terrain : nullptr, &events);
            commands.flush();
        }
    }

    /// Runs player movement alongside the ring. Off by default: a test about
    /// where the ring puts a petal wants a flower that holds still.
    /// Build a version with movement.
    /// Time O(1), space O(1).
    void withMovement() { stepMovement = true; }

    /// The server's end-of-tick reaper: everything marked Dead is destroyed
    /// before the next tick's ring pass runs. tick() leaves it out, so a
    /// petal killed there is still around to be seen next tick -- which is
    /// never true in production, where combat marks the kill and the reaper
    /// takes it the same tick.
    /// Remove the test rig.
    /// Time O(entities), space O(entities).
    void reap() {
        Query<Dead> dead{world};
        std::vector<Entity> doomed;
        dead.collect(doomed);
        for (const Entity e : doomed) world.destroy(e);
    }

    /// Steps until `done` holds, so a test can wait on a reload without
    /// hard-coding how many ticks that is.
    /// Advance the simulation until the condition is met.
    /// Time O(ticks + T), space O(S) (including tick()).
    template <class F>
    bool tickUntil(F done, int maxTicks = 2000) {
        for (int i = 0; i < maxTicks; ++i) {
            tick();
            if (done()) return true;
        }
        return false;
    }

    /// Equipping a petal puts its slot on a full reload before the petal ever
    /// appears -- the reference's `updateLoadout` stamps `onCooldown` and a
    /// `cooldownEndTime` on every newly equipped slot, and the spawn loadout is
    /// built the same way. A test whose subject is something else waits that
    /// out here instead of restating each petal's cooldown in ticks.
    /// Settle the equips.
    /// Time O(T), space O(S) (including tick() and tickUntil()).
    void settleEquips(int maxTicks = 400) {
        // One tick first: `broken` reads false until the system has actually
        // seen the edit and stamped the slot's reload, so testing it before
        // that would call an unserved cooldown "ready".
        tick();
        // Check whether the operation can proceed.
        // Callback time O(1), space O(1).
        const auto ready = [&] {
            for (int i = 0; i < kLoadoutActiveSlots; ++i) {
                if (slot(i).empty()) continue;
                if (slot(i).broken) return false;
            }
            return true;
        };
        if (ready()) return;
        if (!tickUntil(ready, maxTicks)) {
            ::testing::reportFailure(__FILE__, __LINE__,
                                     "the equip reload never finished");
        }
    }

    // Look up the slot.
    // Time O(1), space O(1).
    const LoadoutSlot& slot(int index) const {
        return const_cast<World&>(world).get<Loadout>(player).slots[static_cast<std::size_t>(index)];
    }

    /// What the loadout bar drains its tile by: how much of the slot is still
    /// standing, whichever of the two health models it runs on.
    /// Get the slot health.
    /// Time O(1), space O(1).
    double slotHealth(int index) const {
        return const_cast<World&>(world)
            .get<PetalSlotState>(player)
            .slots[static_cast<std::size_t>(index)]
            .healthFraction;
    }

    /// The number the loadout bar prints inside the slot's top border, and -1
    /// for a petal that has none.
    /// Get the slot counter.
    /// Time O(1), space O(1).
    double slotCounter(int index) const {
        return const_cast<World&>(world)
            .get<PetalSlotState>(player)
            .slots[static_cast<std::size_t>(index)]
            .counter;
    }

    // Get the ring.
    // Time O(1), space O(1).
    const PetalRing& ring() const { return const_cast<World&>(world).get<PetalRing>(player); }
    // Get the modifiers.
    // Time O(1), space O(1).
    const PlayerModifiers& modifiers() const {
        return const_cast<World&>(world).get<PlayerModifiers>(player);
    }

    // Get the petals.
    // Time O(petals + items log items), space O(log items).
    std::vector<Entity> petals(int slotIndex = -1) {
        std::vector<Entity> out;
        Query<PetalTag, PetalInstance> query{world};
        // Collect matching petals.
        // Callback time O(1), space O(1) (amortized).
        query.each([&](Entity e, PetalTag&, PetalInstance& instance) {
            if (instance.owner != player) return;
            if (slotIndex >= 0 && instance.slot != slotIndex) return;
            out.push_back(e);
        });
        // Compare entries for sorting.
        // Callback time O(1), space O(1).
        std::sort(out.begin(), out.end(), [&](Entity a, Entity b) {
            return world.get<PetalInstance>(a).subIndex < world.get<PetalInstance>(b).subIndex;
        });
        return out;
    }

    // Get the petal with sub.
    // Time O(petals + items log items), space O(log items).
    Entity petalWithSub(int slotIndex, int subIndex) {
        for (const Entity e : petals(slotIndex)) {
            if (world.get<PetalInstance>(e).subIndex == subIndex) return e;
        }
        return NULL_ENTITY;
    }

    // Count the matching entries.
    // Time O(entities), space O(1).
    std::size_t countOf(net::EntityKind kind) {
        std::size_t n = 0;
        Query<Replicated> query{world};
        // Count matching entities.
        // Callback time O(1), space O(1).
        query.each([&](Entity, Replicated& replicated) {
            if (replicated.kind == kind) ++n;
        });
        return n;
    }

    // Get the pet count.
    // Time O(archetypes), space O(1).
    std::size_t petCount() {
        Query<Pet> query{world};
        return query.count();
    }

    // Get the current position.
    // Time O(1), space O(1).
    Vec2 position(Entity e) { return world.get<Transform>(e).position; }
    // Get the velocity.
    // Time O(1), space O(1).
    Vec2 velocity(Entity e) { return world.get<Motion>(e).velocity; }
    // Get the radius.
    // Time O(1), space O(1).
    double radiusOf(Entity petal) { return (position(petal) - position(player)).length(); }
    // Get the angle.
    // Time O(1), space O(1).
    double angleOf(Entity petal) { return (position(petal) - position(player)).angle(); }
    // Get the health.
    // Time O(1), space O(1).
    double healthOf(Entity e) { return world.get<Health>(e).current; }
    // Damage the test rig.
    // Time O(1), space O(1).
    void damage(Entity e, double amount) { world.get<Health>(e).current -= amount; }
};

/// Angular distance, so a comparison across the -pi/+pi seam is not a failure.
/// Get the angular gap.
/// Time O(1), space O(1).
double angularGap(double a, double b) { return std::fabs(wrapAngle(a - b)); }

/// gardn's three orbits for a new flower: its radius plus each state's gap.
constexpr double kRestOrbit = kPlayerBaseRadius + kPetalOrbitRestGap;
constexpr double kAttackOrbit = kPlayerBaseRadius + kPetalOrbitAttackGap;
constexpr double kDefendOrbit = kPlayerBaseRadius + kPetalOrbitDefendGap;

} // namespace

// ---------------------------------------------------------------------------
// Ring placement
// ---------------------------------------------------------------------------

// Check that petal ring places one petal per slot evenly.
// Time O(petals + T), space O(S).
TEST(petal_ring_places_one_petal_per_slot_evenly) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(3, "basic");
    rig.equip(7, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    const std::vector<Entity> petals = rig.petals();
    CHECK_EQ(petals.size(), std::size_t(4));   // three basics and the anchor

    // Slots 0, 3, 7 and 9 are the first, second, third and fourth occupied
    // slots, so they take quarters of the ring regardless of the empty slots
    // between them.
    const double wedge = kTau / 4.0;
    const double spin = rig.ring().spin;
    for (const Entity petal : petals) {
        const int slot = rig.world.get<PetalInstance>(petal).slot;
        const int ordinal = slot == 0 ? 0 : (slot == 3 ? 1 : (slot == 7 ? 2 : 3));
        CHECK_NEAR(angularGap(rig.angleOf(petal), spin + wedge * ordinal), 0.0, 1e-6);
        CHECK_NEAR(rig.radiusOf(petal), rig.ring().radius, 1e-6);
    }
}

// Check that petal ring rotates at the spin rate.
// Time O(setup + ticks * tickCost), space O(state).
TEST(petal_ring_rotates_at_the_spin_rate) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(1, "basic");
    rig.settleEquips();
    // No freeze here -- the turning IS the subject. The spring settles into a
    // steady state on the moving ring: a fixed lead angle and a fixed slightly
    // wider orbit, both constant from then on. What must hold in that state is
    // that the petal keeps station with the ring rather than drifting round it.
    rig.settleRing();

    const Entity first = rig.petals(0).front();
    const double before = rig.angleOf(first);
    const double radiusBefore = rig.radiusOf(first);
    const double spinBefore = rig.ring().spin;

    rig.tick(5);
    const double expected = kPetalSpinRate * net::kTickSeconds * 5.0;
    CHECK_NEAR(angularGap(rig.ring().spin, spinBefore + expected), 0.0, 1e-9);
    CHECK_NEAR(angularGap(rig.angleOf(rig.petals(0).front()), before + expected), 0.0, 1e-9);
    CHECK_NEAR(rig.radiusOf(rig.petals(0).front()), radiusBefore, 1e-6);

    // The gap between the two petals is fixed by the layout: rotation must
    // carry the whole ring, not slide one petal along it.
    CHECK_NEAR(angularGap(rig.angleOf(rig.petals(0).front()), rig.angleOf(rig.petals(1).front())),
               kPi, 1e-9);
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(rot_speed_bounds_the_base_orbit_before_applying_server_equipment) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    const auto rate = [&](double setting) {
        rig.world.get<PlayerInput>(rig.player).petalSpinFraction = setting;
        const double before = rig.ring().spin;
        rig.tick();
        return wrapAngle(rig.ring().spin - before) / net::kTickSeconds;
    };
    CHECK_NEAR(rate(-1.0), 0.75, 1e-9);
    CHECK_NEAR(rate(std::numeric_limits<double>::quiet_NaN()), 0.75, 1e-9);
    CHECK_NEAR(rate(std::numeric_limits<double>::infinity()), 2.5, 1e-9);
    CHECK_NEAR(rate(2.0), 2.5, 1e-9);
    rig.equip(1, "faster");
    CHECK_NEAR(rate(2.0), 2.75, 1e-9);
    rig.unequip(1);
    CHECK_NEAR(rate(2.0), 2.5, 1e-9);
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(rot_speed_scales_the_modified_ring_and_clumps_without_resetting_their_angles) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "yin_yang");
    rig.equip(1, "faster");
    rig.equip(2, "sandy");
    rig.settleEquips();
    for (const auto& [fraction, rate] : {std::pair{0.25, 1.1875}, {0.0, 0.75}, {1.0, 2.5}}) {
        rig.world.get<PlayerInput>(rig.player).petalSpinFraction = fraction;
        const PetalRing before = rig.ring();
        rig.tick(5);
        const double turn = -1.1 * rate * net::kTickSeconds * 5;
        CHECK_NEAR(wrapAngle(rig.ring().spin - before.spin), turn, 1e-9);
        CHECK_NEAR(wrapAngle(rig.ring().clumpSpin - before.clumpSpin),
                   turn * kPetalClumpSpinShare, 1e-9);
    }
}

// Time O(setup + ticks * tickCost), space O(state).
TEST(petal_rotation_scales_the_equipped_ring_once_and_preserves_yin_yang) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(1, "faster");
    rig.world.add<PlayerSkillTree>(rig.player).skills.set(SkillId::PetalRotation,
                                                         rarityIndex(Rarity::Mythic));
    rig.settleEquips();
    rig.settleRing();
    const double rate = kPetalSpinRate * 1.1 * 3.0;
    const double before = rig.angleOf(rig.petals(0).front());
    rig.tick(5);
    CHECK_NEAR(wrapAngle(rig.angleOf(rig.petals(0).front()) - before),
               rate * net::kTickSeconds * 5, 1e-9);

    rig.equip(2, "yin_yang");
    rig.tick();
    CHECK_NEAR(rig.ring().spinRate, -rate, 1e-9);
    rig.equip(3, "yin_yang");
    rig.tick();
    CHECK_NEAR(rig.ring().spinRate, 0.0, 1e-9);

    // The talent cannot push an Admin Faster past the ring's speed limit.
    rig.unequip(3);
    rig.equip(1, "faster", Rarity::Admin);
    rig.tick();
    CHECK_NEAR(rig.ring().spinRate, -6.0 * kPetalSpinRate, 1e-9);
}

/// gardn's yin yang (Server/Process/Flower.cc): the number worn, mod 3, turns
/// the ring with its spin, against it, or not at all, and a bar of nothing
/// else spins it five times as fast.
/// Check that yin yangs turn the ring by how many are worn.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(yin_yangs_turn_the_ring_by_how_many_are_worn) {
    if (!contentLoaded()) return;
    // Turn with the selected input.
    // Callback time O(items + T), space O(S) (including equip() and tick()).
    const auto turnWith = [](int yinYangs) {
        Rig rig;
        for (int i = 0; i < yinYangs; ++i) rig.equip(i, "yin_yang");
        rig.tick();
        const double before = rig.ring().spin;
        rig.tick(5);
        return wrapAngle(rig.ring().spin - before);
    };
    const double turn = kPetalSpinRate * net::kTickSeconds * 5.0;
    CHECK_NEAR(turnWith(0), turn, 1e-9);
    CHECK_NEAR(turnWith(1), -turn, 1e-9);
    CHECK_NEAR(turnWith(2), 0.0, 1e-9);
    CHECK_NEAR(turnWith(3), turn, 1e-9);
    CHECK_NEAR(turnWith(4), -turn, 1e-9);
    CHECK_NEAR(turnWith(kLoadoutActiveSlots - 1), turn, 1e-9);
    CHECK_NEAR(turnWith(kLoadoutActiveSlots), 5.0 * turn, 1e-9);
}

/// The ring step is gardn's, restated for our tick rate: a petal knocked off
/// its point travels back the way gardn's would, second for second. gardn's
/// own step is run beside it at its own 20 Hz, and the two are compared at
/// every instant both clocks share (every tenth of a second).
/// Check that the ring step moves a petal as gardns does.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(the_ring_step_moves_a_petal_on_its_own_bouncier_swing) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 point = rig.position(petal);
    const Vec2 out = (point - rig.position(rig.player)).normalized();
    const double knock = 100.0;
    rig.world.get<Transform>(petal).position = point + out * knock;

    // gardn's form (Server/Process/Flower.cc and Motion.cc), per 20 Hz tick,
    // at our own bouncier figures: keep kRingPetalKeep, add kRingPetalPull of
    // the gap.
    double gardnGap = knock;
    double gardnVelocity = 0.0;
    double deepest = 0.0;
    double worst = 0.0;
    const int perTenth = net::kTicksPerSecond / 10;
    for (int tick = 1; tick <= net::kTicksPerSecond; ++tick) {
        rig.tick();
        if (tick % perTenth != 0) continue;
        for (int step = 0; step < 2; ++step) {
            gardnVelocity *= kRingPetalKeep;
            gardnVelocity += kRingPetalPull * (0.0 - gardnGap);
            gardnGap += gardnVelocity;
        }
        const Vec2 off = rig.position(petal) - point;
        const double ours = off.x * out.x + off.y * out.y;
        deepest = std::min(deepest, ours);
        // The first tenth of a second is left out: the two clocks start the
        // swing on different phases of a tick, which is all that separates
        // them, and by the fifth of a second they have met.
        if (tick >= 2 * perTenth) worst = std::max(worst, std::fabs(ours - gardnGap));
    }
    CHECK(worst < knock * 0.025);
    // And it is a swing, not a settle: it goes well past the point -- more
    // than gardn's quarter.
    CHECK(deepest < -knock * 0.3);
}

/// The buttons set the ring at once to one of gardn's three states, and the
/// petals travel to it on the ring step: out past the extended ring and back,
/// rather than gliding up to it.
/// Check that attacking and defending set the ring and the petals travel to it.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(attacking_and_defending_set_the_ring_and_the_petals_travel_to_it) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();

    // gardn: `player.radius + 40`, `+ 100` attacking, `+ 15` defending.
    const double rest = kRestOrbit;
    CHECK_NEAR(rest, 65.0, 1e-9);
    CHECK_NEAR(rig.ring().radius, rest, 1e-9);

    rig.settleRing();
    // On a turning ring the step holds the petal a fixed fraction outside its
    // point, chasing it round; under three hundredths at the base spin rate
    // on our bouncier step (gardn's was about one).
    const double restOrbitRatio = rig.radiusOf(rig.petals(0).front()) / rig.ring().radius;
    CHECK_NEAR(restOrbitRatio, 1.0, 0.035);

    rig.setFlags(net::InputAttack);
    rig.tick();
    const double attackTarget = kAttackOrbit;
    CHECK_NEAR(attackTarget, 125.0, 1e-9);
    CHECK_NEAR(rig.ring().radius, attackTarget, 1e-9);
    // The ring is there; the petal is on its way, not teleported.
    const double afterOne = rig.radiusOf(rig.petals(0).front());
    CHECK(afterOne > rest * restOrbitRatio);
    CHECK(afterOne < attackTarget);
    double furthest = afterOne;
    for (int i = 0; i < 30; ++i) {
        rig.tick();
        furthest = std::max(furthest, rig.radiusOf(rig.petals(0).front()));
    }
    CHECK(furthest > attackTarget * 1.05);

    rig.tick(200);
    // It followed the ring out: it orbits at the same proportion of the
    // extended radius that it did of the resting one.
    CHECK_NEAR(rig.radiusOf(rig.petals(0).front()) / rig.ring().radius, restOrbitRatio, 1e-6);

    rig.setFlags(net::InputDefend);
    rig.tick();
    const double defendTarget = kDefendOrbit;
    CHECK_NEAR(defendTarget, 40.0, 1e-9);
    CHECK_NEAR(rig.ring().radius, defendTarget, 1e-9);
    const double afterDefend = rig.radiusOf(rig.petals(0).front());
    CHECK(afterDefend < attackTarget * restOrbitRatio);
    CHECK(afterDefend > defendTarget);
    rig.tick(200);
    CHECK_NEAR(rig.radiusOf(rig.petals(0).front()) / rig.ring().radius, restOrbitRatio, 1e-6);

    // Both buttons at once is a lunge, not a block. The reference tests the
    // extend button FIRST -- `if (extendPressed) ... else if (retractPressed)`
    // -- and only reaches the retract branch when extend is up, so a player
    // holding both throws the ring out rather than pulling it in.
    rig.setFlags(net::InputAttack | net::InputDefend);
    rig.tick();
    CHECK_NEAR(rig.ring().radius, attackTarget, 1e-9);
}

/// gardn's third eye: extra reach on the ATTACKING ring and nowhere else, and
/// a second one on the bar adds nothing, since gardn sets the figure.
/// Check that an attack range modifier reaches further only while attacking.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(an_attack_range_modifier_reaches_further_only_while_attacking) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "reacher");
    rig.tick();
    CHECK_NEAR(rig.ring().radius, kRestOrbit, 1e-9);
    rig.setFlags(net::InputDefend);
    rig.tick();
    CHECK_NEAR(rig.ring().radius, kDefendOrbit, 1e-9);
    rig.setFlags(net::InputAttack);
    rig.tick();
    CHECK_NEAR(rig.ring().radius, kAttackOrbit + 50.0, 1e-9);

    rig.equip(1, "reacher");
    rig.tick();
    CHECK_NEAR(rig.ring().radius, kAttackOrbit + 50.0, 1e-9);
}

// Check that a player radius modifier scales the body and preserves petal clearance.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_player_radius_modifier_scales_the_body_and_preserves_petal_clearance) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "inflator");
    rig.tick();

    const double playerRadius = rig.world.get<Body>(rig.player).radius;
    CHECK_NEAR(playerRadius, kPlayerBaseRadius * 1.5, 1e-9);
    // TypeScript grows the neutral ring from 60 to 70, not to 90: the extra
    // body radius is added once, preserving the gap from the flower's edge.
    CHECK_NEAR(rig.ring().radius,
               playerRadius + kPetalOrbitRestGap, 1e-9);
}

// Check that a clumped slot spawns a cluster around one ring position.
// Time O(entities + items log items + T), space O(entities + log items + S) (amortized).
TEST(a_clumped_slot_spawns_a_cluster_around_one_ring_position) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sandy");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    const std::vector<Entity> grains = rig.petals(0);
    CHECK_EQ(grains.size(), std::size_t(4));

    // All four hang off the SAME ring position -- that is what clumped means.
    const double reach = rig.ring().radius;
    const Vec2 slotPoint = rig.position(rig.player) + Vec2::fromAngle(rig.ring().spin, reach);
    // `effectiveSize * 40 * 0.5` in the reference, which is exactly the
    // petal's own hit radius -- the grains sit one radius out from the shared
    // centre, not one diameter.
    const double spacing = fixture().registry.petalStats(petalId("sandy"), Rarity::Common).radius;

    std::vector<double> subAngles;
    for (const Entity grain : grains) {
        CHECK_NEAR((rig.position(grain) - slotPoint).length(), spacing, 1e-6);
        CHECK_EQ(int(rig.world.get<PetalInstance>(grain).subCount), 4);
        subAngles.push_back((rig.position(grain) - slotPoint).angle());
    }
    // Four distinct directions out of the cluster centre, not four petals piled
    // on the same point.
    std::sort(subAngles.begin(), subAngles.end());
    for (std::size_t i = 1; i < subAngles.size(); ++i) {
        CHECK_NEAR(subAngles[i] - subAngles[i - 1], kTau / 4.0, 1e-6);
    }
}

/// gardn's clumps: every clump on the ring points its grains the same way in
/// the world, whatever its place on the ring, and that bearing turns at a
/// fifth of the ring's own rate.
/// Check that clumps point their grains one way and turn at a fifth of the ring.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(clumps_point_their_grains_one_way_and_turn_at_a_fifth_of_the_ring) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sandy");
    rig.equip(1, "sandy");
    rig.settleEquips();
    rig.settleRing();

    // The same grain on two clumps half a ring apart faces the same way.
    for (int sub = 0; sub < 4; ++sub) {
        const double a = rig.world.get<PetalInstance>(rig.petalWithSub(0, sub)).facingAngle;
        const double b = rig.world.get<PetalInstance>(rig.petalWithSub(1, sub)).facingAngle;
        CHECK_NEAR(angularGap(a, b), 0.0, 1e-9);
        CHECK_NEAR(angularGap(a, rig.ring().clumpSpin + kTau * sub / 4.0), 0.0, 1e-9);
    }

    const double spin = rig.ring().spin;
    const double clump = rig.ring().clumpSpin;
    rig.tick(6);
    const double ringTurn = wrapAngle(rig.ring().spin - spin);
    CHECK(ringTurn > 0.0);
    CHECK_NEAR(wrapAngle(rig.ring().clumpSpin - clump), ringTurn * kPetalClumpSpinShare, 1e-9);
}

// Check that a clump spacing moves the grains that many radii out.
// Time O(entities + T), space O(S).
TEST(a_clump_spacing_moves_the_grains_that_many_radii_out) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "spready");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    const std::vector<Entity> grains = rig.petals(0);
    CHECK_EQ(grains.size(), std::size_t(3));

    const Vec2 slotPoint =
        rig.position(rig.player) + Vec2::fromAngle(rig.ring().spin, rig.ring().radius);
    const double radius = fixture().registry.petalStats(petalId("spready"), Rarity::Common).radius;
    for (const Entity grain : grains) {
        CHECK_NEAR((rig.position(grain) - slotPoint).length(), radius * 2.5, 1e-6);
    }
}

// Check that a clump outside the ring puts one grain on the orbit and the rest beyond.
// Time O(entities + T), space O(S).
TEST(a_clump_outside_the_ring_puts_one_grain_on_the_orbit_and_the_rest_beyond) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "hanging");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    const std::vector<Entity> grains = rig.petals(0);
    CHECK_EQ(grains.size(), std::size_t(3));

    const Vec2 flower = rig.position(rig.player);
    const double orbit = rig.ring().radius;
    const double spacing =
        fixture().registry.petalStats(petalId("hanging"), Rarity::Common).radius * 2.5;
    // The clump's centre is one spacing outside the orbit, on the slot's bearing.
    const Vec2 hub = flower + Vec2::fromAngle(rig.ring().spin, orbit + spacing);

    int onOrbit = 0;
    for (const Entity grain : grains) {
        CHECK_NEAR((rig.position(grain) - hub).length(), spacing, 1e-6);
        const double out = (rig.position(grain) - flower).length();
        if (std::fabs(out - orbit) < 1e-6) {
            ++onOrbit;
        } else {
            CHECK(out > orbit + spacing);
        }
    }
    CHECK_EQ(onOrbit, 1);
}

// Check that an empty loadout places nothing and leaves modifiers neutral.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_empty_loadout_places_nothing_and_leaves_modifiers_neutral) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.tick(5);
    CHECK_EQ(rig.petals().size(), std::size_t(0));
    CHECK_NEAR(rig.modifiers().speedScale, 1.0, 1e-12);
    CHECK_NEAR(rig.modifiers().luck, 1.0, 1e-12);
    CHECK_NEAR(rig.ring().radius, kRestOrbit, 1e-9);
}

// Check that a worn cutter adds body damage and takes no ring place.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_worn_cutter_adds_body_damage_and_takes_no_ring_place) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.world.add<ContactDamage>(rig.player, ContactDamage{0.0, 0.0});
    rig.equip(0, "blade", Rarity::Epic);
    rig.equip(1, "basic");
    rig.settleEquips();

    const int level = rig.world.get<PlayerProgress>(rig.player).level;
    // Get the granted.
    // Callback time O(T), space O(S) (including fixture() and petalId()).
    const auto granted = [&](Rarity rarity) {
        return fixture().registry.petalStats(petalId("blade"), rarity).bodyDamage;
    };

    // A cutter is carried, not swung: it spawns nothing, so the basic petal is
    // the ring's only occupant and gets the whole circle to itself.
    CHECK_EQ(rig.petals().size(), std::size_t(1));
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    // The petal damage ladder: 3x a tier from the authored 10, so an epic
    // blade grants 270. gardn's flat +20 does not survive a ten-tier game.
    CHECK_NEAR(granted(Rarity::Epic), 270.0, 1e-9);
    CHECK_NEAR(rig.modifiers().bodyDamageBonus, granted(Rarity::Epic), 1e-12);
    CHECK_NEAR(rig.world.get<ContactDamage>(rig.player).amount,
               bodyDamageForLevel(level) + granted(Rarity::Epic), 1e-9);

    // Rarity moves it, on the same 3x ladder a petal's damage climbs.
    CHECK(granted(Rarity::Common) < granted(Rarity::Epic));
    CHECK(granted(Rarity::Epic) < granted(Rarity::Eternal));
    CHECK_NEAR(granted(Rarity::Epic), 27.0 * granted(Rarity::Common), 1e-9);
    CHECK_NEAR(granted(Rarity::Eternal), 6561.0 * granted(Rarity::Common), 1e-9);
    // Exactly a basic petal's hit at the same tier: the anchor the authored
    // value is chosen for.
    CHECK_NEAR(granted(Rarity::Epic),
               fixture().registry.petalStats(petalId("basic"), Rarity::Epic).damage, 1e-9);

    // Maximised, never summed: a second blade cannot double the bonus, and the
    // better of the two is the one that counts.
    rig.equip(2, "sparkblade", Rarity::Common);
    rig.tick(5);
    CHECK_NEAR(rig.modifiers().bodyDamageBonus, granted(Rarity::Epic), 1e-12);
    rig.equip(2, "sparkblade", Rarity::Eternal);
    rig.tick(5);
    CHECK_NEAR(rig.modifiers().bodyDamageBonus, granted(Rarity::Eternal), 1e-12);

    rig.unequip(0);
    rig.unequip(2);
    rig.tick(5);
    CHECK_NEAR(rig.modifiers().bodyDamageBonus, 0.0, 1e-12);
    CHECK_NEAR(rig.world.get<ContactDamage>(rig.player).amount, bodyDamageForLevel(level), 1e-9);
}

// Check that petals worn on the flower leave no gap in the ring.
// Time O(petals + T), space O(S).
TEST(petals_worn_on_the_flower_leave_no_gap_in_the_ring) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "blade");
    rig.equip(2, "basic");
    rig.equip(4, "gazer");
    rig.equip(5, "sparkblade");
    rig.equip(7, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    // The two blades and the eye sit on the flower, so the two basics and the
    // anchor are the whole ring and split it in thirds -- not sixths with
    // three empty places where the worn petals were counted.
    const std::vector<Entity> petals = rig.petals();
    CHECK_EQ(petals.size(), std::size_t(3));
    const double wedge = kTau / 3.0;
    const double spin = rig.ring().spin;
    for (const Entity petal : petals) {
        const int slot = rig.world.get<PetalInstance>(petal).slot;
        const int ordinal = slot == 2 ? 0 : (slot == 7 ? 1 : 2);
        CHECK_NEAR(angularGap(rig.angleOf(petal), spin + wedge * ordinal), 0.0, 1e-6);
        CHECK_NEAR(rig.radiusOf(petal), rig.ring().radius, 1e-6);
    }
}

// ---------------------------------------------------------------------------
// Attraction
// ---------------------------------------------------------------------------

namespace {

/// A still, hard-to-kill mob of body radius `radius` at `at`, of the kind the
/// attraction tests pull petals toward.
/// Add the attractor.
/// Time O(T), space O(S) (including mobIndex() and fixture()).
Entity addAttractor(Rig& rig, Vec2 at, double radius, double jitter = 1.0) {
    const Entity mob = rig.world.create();
    rig.world.add<MobTag>(mob);
    rig.world.add<MobType>(mob, MobType{fixture().registry.mobIndex("brute"), Rarity::Common, jitter});
    rig.world.add<Transform>(mob, Transform{at, 0.0});
    rig.world.add<Body>(mob, Body{radius, 1.0});
    rig.world.add<Health>(mob, Health{1e9, 1e9, 0.0, 0.0});
    rig.world.add<Faction>(mob, Faction{Team::Hostiles, false});
    return mob;
}

} // namespace

// Check that a heaviest holds its place and moves the mob out of itself.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_heaviest_holds_its_place_and_moves_the_mob_out_of_itself) {
    // Every other petal is drawn onto a mob near its place and rides its edge
    // (attraction), which reads as mobs pushing petals around. A Heaviest is
    // the other way round: it stays on its place on the ring, and a mob over
    // it is moved out to its edge -- just touching, so it is still hit.
    if (!contentLoaded()) return;
    Rig rig;
    rig.passTerrain = true;
    rig.equip(0, "heaviest");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const std::vector<Entity> heavy = rig.petals(0);
    CHECK_EQ(heavy.size(), std::size_t{1});
    if (heavy.empty()) return;
    const Vec2 place = rig.position(heavy.front());
    const double heavyRadius =
        fixture().registry.petalStats(petalId("heaviest"), Rarity::Common).radius;
    // A mob sitting a little off-centre over the Heaviest.
    const Vec2 off = (place - rig.position(rig.player)).normalized();
    const Entity mob = addAttractor(rig, place + off * 5.0, 30.0);
    rig.world.add<Motion>(mob);
    rig.tick(3);
    CHECK_NEAR(rig.position(heavy.front()).x, place.x, 1e-6);
    CHECK_NEAR(rig.position(heavy.front()).y, place.y, 1e-6);
    const double gap = (rig.position(mob) - place).length();
    CHECK(gap >= heavyRadius + 30.0 - 1.0 - 1e-6);
    CHECK(gap <= heavyRadius + 30.0);
}

/// Settles a frozen ring's one basic petal, puts a mob `clear` units off its
/// ring point along the way out (negative: the point is inside the mob), lets
/// the petal go where the mob takes it, and reports where it came to rest. A
/// frozen ring does not turn, so neither does the petal's point on the mob.
struct AttractionRest {
    Vec2 orbit;
    Vec2 rest;
    Vec2 mob;
    double petalRadius = 0;
    Entity attractedTo = NULL_ENTITY;
    Entity mobEntity = NULL_ENTITY;
};
// Get the rest beside.
// Time O(T), space O(S) (including equip() and freezeRing()).
AttractionRest restBeside(double clear, double mobRadius, double jitter = 1.0) {
    Rig rig;
    rig.equip(0, "basic");
    rig.freezeRing();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    AttractionRest out;
    out.orbit = rig.position(petal);
    out.petalRadius = rig.world.get<Body>(petal).radius;
    const Vec2 away = (out.orbit - rig.position(rig.player)).normalized();
    out.mob = out.orbit + away * (clear + mobRadius);
    out.mobEntity = addAttractor(rig, out.mob, mobRadius, jitter);
    rig.tick(240);
    out.rest = rig.position(petal);
    out.attractedTo = rig.world.get<PetalInstance>(petal).attractedTo;
    return out;
}

/// A mob whose edge is in reach of a petal's ring point takes the petal onto
/// that edge -- the edge of the BODY the hit test uses, so a mob that rolled
/// small is grazed too -- at the petal's own bearing from it.
/// Check that a mob in reach draws a petal onto its edge.
/// Time O(T), space O(S) (including contentLoaded() and mobIndex()).
TEST(a_mob_in_reach_draws_a_petal_onto_its_edge) {
    if (!contentLoaded()) return;
    const std::uint16_t brute = fixture().registry.mobIndex("brute");
    const double jitter = 0.55;
    const double small = fixture().registry.mobStats(brute, Rarity::Common).radius * jitter;
    for (const double clear : {10.0, 25.0}) {
        const AttractionRest r = restBeside(clear, small, jitter);
        CHECK(r.attractedTo == r.mobEntity);
        CHECK_NEAR((r.rest - r.mob).length(), small, 1e-6);
        // On the near side, where it came from.
        CHECK(angularGap((r.rest - r.mob).angle(), (r.orbit - r.mob).angle()) < 1e-6);
    }
}

/// Lentil extends attraction range. It makes no difference to either the
/// first pull at close range or the speed limit when a petal trails its orbit.
TEST(petal_attraction_is_equally_fast_with_and_without_lentil) {
    if (!contentLoaded()) return;
    const double clear = 25.0;
    for (const bool withLentil : {false, true}) {
        Rig rig;
        rig.equip(0, "basic");
        if (withLentil) rig.equip(1, "lentil");
        rig.freezeRing();
        rig.settleRing();
        const Entity petal = rig.petals(0).front();
        const Vec2 orbit = rig.position(petal);
        const Vec2 away = (orbit - rig.position(rig.player)).normalized();
        const double radius = 20.0;
        addAttractor(rig, orbit + away * (clear + radius), radius);
        rig.tick();
        const double moved = (rig.position(petal) - orbit).length();
        CHECK_NEAR(moved, clear * kPetalPull * 1.5, 1e-6);

        // The mob is in range of the ring point even if the petal falls behind.
        const Vec2 behind = orbit - away * 175.0;
        rig.world.get<Transform>(petal).position = behind;
        rig.tick();
        CHECK_NEAR((rig.position(petal) - behind).length() / net::kTickSeconds, 1200.0, 1e-6);
    }
}

/// A long flight with stacked Lentils still uses the same speed limit.
TEST(an_attracted_petal_flies_to_a_far_mob_no_faster_than_the_cap) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    for (int slot = 1; slot <= 4; ++slot) rig.equip(slot, "lentil", Rarity::Mythic);
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 orbit = rig.position(petal);
    const Vec2 away = (orbit - rig.position(rig.player)).normalized();
    const double radius = 20.0;
    const double clear = 200.0;   // inside four mythic lentils' 256
    const Vec2 at = orbit + away * (clear + radius);
    addAttractor(rig, at, radius);

    double fastest = 0.0;
    Vec2 last = rig.position(petal);
    int ticks = 0;
    for (; ticks < ticksFor(2.0); ++ticks) {
        rig.tick();
        fastest = std::max(fastest, (rig.position(petal) - last).length() / net::kTickSeconds);
        last = rig.position(petal);
        if ((rig.position(petal) - at).length() <= radius + 1.0) break;
    }
    CHECK(rig.world.get<PetalInstance>(petal).attractedTo != NULL_ENTITY);
    CHECK_NEAR(fastest, kAttractedPetalMaxSpeed, 1e-6);
    CHECK((rig.position(petal) - at).length() <= radius + 1.0);
    const double flight = (ticks + 1) * net::kTickSeconds;
    CHECK(flight >= (clear - 1.0) / kAttractedPetalMaxSpeed);
    CHECK(flight <= clear / kAttractedPetalMaxSpeed + net::kTickSeconds);
}

/// A petal whose ring point is buried in a mob is put on its edge too.
/// Check that a petal inside a mob is put on its edge.
/// Time O(T), space O(S) (including contentLoaded() and restBeside()).
TEST(a_petal_inside_a_mob_is_put_on_its_edge) {
    if (!contentLoaded()) return;
    // The ring point ten units inside a mob of radius 20.
    const AttractionRest r = restBeside(-10.0, 20.0);
    CHECK_NEAR((r.rest - r.mob).length(), 20.0, 1e-6);
}

/// A ring point already on a mob's edge stays where it is, and a mob whose
/// edge is out of reach of it takes nothing.
/// Check that a mob moves nothing on its edge or beyond its reach.
/// Time O(T), space O(S) (including contentLoaded() and restBeside()).
TEST(a_mob_moves_nothing_on_its_edge_or_beyond_its_reach) {
    if (!contentLoaded()) return;
    const AttractionRest atEdge = restBeside(0.0, 20.0);
    CHECK_NEAR((atEdge.rest - atEdge.orbit).length(), 0.0, 1e-6);
    const double reach = PlayerModifiers{}.petalAttractionRadius;
    const AttractionRest outOfReach = restBeside(reach + 5.0, 20.0);
    CHECK_NEAR((outOfReach.rest - outOfReach.orbit).length(), 0.0, 1e-6);
    CHECK(outOfReach.attractedTo == NULL_ENTITY);
}

/// The whole pass on a turning ring, for a small, a middling and a big mob:
/// the petal leaves the ring for the mob, circles its edge against the ring's
/// turn -- all the way round a small one -- for as long as its ring point is
/// in reach, and goes back onto the ring once it has turned on. It is the
/// ring's own step aimed at the mob, and the circle runs with the ring where
/// the two meet, so nothing in it jolts.
/// Check that a petal orbits a mob its ring passes and goes back after.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_drags_along_a_mob_its_ring_passes_and_goes_back_after) {
    if (!contentLoaded()) return;
    for (const double radius : {10.0, 30.0, 100.0}) {
        Rig rig;
        rig.equip(0, "basic");
        rig.settleEquips();
        rig.settleRing();
        const Entity petal = rig.petals(0).front();
        const double petalRadius = rig.world.get<Body>(petal).radius;
        const Vec2 centre = rig.position(rig.player);
        // Half a turn ahead of the petal, five units outside its ring.
        const double ahead = rig.angleOf(petal) + kPi;
        const Vec2 at = centre + Vec2::fromAngle(ahead, kRestOrbit + 5.0 + radius);
        addAttractor(rig, at, radius);

        Vec2 last = rig.position(petal);
        Vec2 lastVelocity{};
        double worst = 0.0;
        double around = 0.0;
        double lastBearing = (rig.position(petal) - at).angle();
        int touching = 0;
        for (int i = 0; i < ticksFor(2.0); ++i) {
            rig.tick();
            const Vec2 velocity = (rig.position(petal) - last) / net::kTickSeconds;
            if (i > 0) worst = std::max(worst, (velocity - lastVelocity).length() / net::kTickSeconds);
            last = rig.position(petal);
            lastVelocity = velocity;
            const double bearing = (rig.position(petal) - at).angle();
            // Not over the middle of a small mob, where the bearing means
            // nothing: the petal arrives carrying a little past its spot.
            if (rig.world.get<PetalInstance>(petal).attractedTo != NULL_ENTITY &&
                (rig.position(petal) - at).length() > radius * 0.5) {
                around += wrapAngle(bearing - lastBearing);
            }
            lastBearing = bearing;
            if ((rig.position(petal) - at).length() < radius + petalRadius) ++touching;
        }
        CHECK(touching * net::kTickSeconds > 0.4);
        // Dragged after the ring's place -- the ring turns the positive way,
        // round the mob that is the other -- but held back by friction,
        // nowhere near the turn a frictionless petal makes round a small mob.
        // A mob no bigger than the petal is too small to read a bearing off.
        if (radius > petalRadius * 2.0) CHECK(around < 0.0);
        CHECK(std::fabs(around) < kPi);
        CHECK(worst < 20000.0);
        // Gone on round the ring, and not yet back to the mob: on the ring --
        // the steady orbit a turning ring's spring settles into, about 1.03
        // out on our bouncier step (gardn's was 1.02).
        rig.tick(ticksFor(1.0));
        CHECK_NEAR(rig.radiusOf(petal), kRestOrbit, 2.2);
    }
}

/// A third eye's wide ring against a big mob close by: the petals' places run
/// deep inside it, and the petals keep sliding round its edge after them
/// instead of sitting where they landed (kPetalMobFriction).
TEST(a_wide_ring_against_a_big_mob_does_not_leave_its_petal_stuck) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(1, "wide_eye");
    rig.settleEquips();
    rig.setFlags(net::InputAttack);
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const double ring = rig.radiusOf(petal);
    // What the ring carries a petal in one tick. Under a seventh of it is a
    // petal sitting still while its place turns away.
    const double carried = kPetalSpinRate * ring * net::kTickSeconds;
    for (const double radius : {ring * 0.6, ring * 1.6}) {
        const Vec2 at = rig.position(rig.player) + Vec2{radius + 45.0, 0.0};
        const Entity mob = addAttractor(rig, at, radius);
        int held = 0;
        int stuck = 0;
        Vec2 last = rig.position(petal);
        for (int i = 0; i < ticksFor(10.0); ++i) {
            rig.tick();
            const Vec2 now = rig.position(petal);
            if (rig.world.get<PetalInstance>(petal).attractedTo == mob) {
                ++held;
                if (distance(now, last) < carried / 7.0) ++stuck;
            }
            last = now;
        }
        std::printf("  ring %.0f, mob %.0f: held %d, stuck %d\n", ring, radius, held, stuck);
        CHECK(held > 20);
        CHECK(stuck * 3 < held);
        rig.world.destroy(mob);
        rig.settleRing();
    }
}

/// A pile of mobs on one spot takes a petal as one: it holds onto one of them and
/// is not thrown about by the rest.
/// Check that a pile of mobs holds a petal without flinging it.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pile_of_mobs_holds_a_petal_without_flinging_it) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 centre = rig.position(rig.player);
    const double radius = 20.0;
    const Vec2 at = centre + Vec2::fromAngle(rig.angleOf(petal) + 0.5, kRestOrbit + 5.0 + radius);
    for (int i = 0; i < 5; ++i) addAttractor(rig, at, radius);

    Vec2 last = rig.position(petal);
    Vec2 lastVelocity{};
    double worst = 0.0;
    double farthest = 0.0;
    for (int i = 0; i < 90; ++i) {
        rig.tick();
        const Vec2 velocity = (rig.position(petal) - last) / net::kTickSeconds;
        if (i > 0) worst = std::max(worst, (velocity - lastVelocity).length() / net::kTickSeconds);
        last = rig.position(petal);
        lastVelocity = velocity;
        farthest = std::max(farthest, rig.radiusOf(petal));
    }
    CHECK(worst < 20000.0);
    CHECK(farthest < kRestOrbit + 5.0 + radius * 2.0 + 20.0);
}

// Check that a defend only petal is never attracted.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_defend_only_petal_is_never_attracted) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "cotton");
    rig.freezeRing();
    rig.settleRing();

    const Entity petal = rig.petals(0).front();
    // The test means nothing for a petal that skips the spring step entirely.
    const PetalConfig& config = fixture().registry.petal(petalId("cotton"));
    CHECK(config.defendOnly);
    CHECK(!config.noPhysics && !config.hasFixedDirection);

    // A mob whose edge is 10 units off the orbit point, which draws a basic
    // petal onto it (the tests above): well inside the base attraction radius.
    const Vec2 orbit = rig.world.get<Transform>(petal).position;
    const Entity mob = rig.world.create();
    rig.world.add<MobTag>(mob);
    rig.world.add<MobType>(mob, MobType{fixture().registry.mobIndex("brute"), Rarity::Common, 1.0});
    rig.world.add<Transform>(mob, Transform{orbit + Vec2{20.0, 0.0}, 0.0});
    rig.world.add<Body>(mob, Body{10.0, 1.0});
    rig.world.add<Health>(mob, Health{500.0, 500.0, 0.0, 0.0});
    rig.world.add<Faction>(mob, Faction{Team::Hostiles, false});

    rig.tick(60);

    CHECK(rig.world.get<PetalInstance>(petal).attractedTo == NULL_ENTITY);
    CHECK_NEAR((rig.world.get<Transform>(petal).position - orbit).length(), 0.0, 1e-3);
}

// ---------------------------------------------------------------------------
// Lightning
// ---------------------------------------------------------------------------

/// PetalSystem's own kLightningRadius, which is private to it. Spelling the
/// number out here is deliberate: a test that hard-codes it is what notices the
/// reach changing under a strike that is supposed to cover a screen.
constexpr double kStrikeRadius = 1000.0;

/// Puts a mob on the field with enough health to survive the strike, so what is
/// being measured is the report and not the corpse.
/// Add the mob.
/// Time O(bytes + T), space O(bytes + S) (including mobIndex() and fixture()).
Entity addMob(Rig& rig, Vec2 at, const char* type = "critter") {
    const std::uint16_t index = fixture().registry.mobIndex(type);
    const Entity mob = rig.world.create();
    rig.world.add<MobTag>(mob);
    rig.world.add<MobType>(mob, MobType{index, Rarity::Common, 1.0});
    rig.world.add<Transform>(mob, Transform{at, 0.0});
    rig.world.add<Body>(mob, Body{10.0, 1.0});
    rig.world.add<Health>(mob, Health{10000.0, 10000.0, 0.0, 0.0});
    rig.world.add<Faction>(mob, Faction{Team::Hostiles, false});
    return mob;
}

// Set up the ricochet combat tick.
// Time O(bodies + T), space O(S).
void ricochetCombatTick(Rig& rig, CombatSystem& combat) {
    SpatialGrid grid;
    Query<Transform, Body> bodies{rig.world};
    // Add the body to the spatial grid.
    // Callback time O(cells + newSlots), space O(S) (including insert()).
    bodies.each([&](Entity e, Transform& at, Body& body) {
        grid.insert(e, at.realm, at.position, body.radius);
    });
    combat.run(rig.world, grid, fixture().registry, rig.now, net::kTickSeconds,
               rig.commands, rig.events);
    rig.commands.flush();
}

// Check that the icosahedron ricochet hits at most four distinct mobs once then returns.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_ricochet_hits_at_most_four_distinct_mobs_once_then_returns) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 start = rig.position(petal);
    const Entity first = addMob(rig, start);
    const Entity second = addMob(rig, start + Vec2{80, 0});
    const Entity third = addMob(rig, start + Vec2{160, 0});
    const Entity fourth = addMob(rig, start + Vec2{240, 0});
    const Entity fifth = addMob(rig, start + Vec2{320, 0});
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK(rig.world.get<PetalInstance>(petal).ricochet.active);
    double furthestTravel = 0.0;
    // Check whether the effect is active.
    // Callback time O(T), space O(S) (including ricochetCombatTick()).
    CHECK(rig.tickUntil([&] {
        furthestTravel = std::max(furthestTravel, distance(rig.position(petal), start));
        ricochetCombatTick(rig, combat);
        return !rig.world.get<PetalInstance>(petal).ricochet.active;
    }, 120));
    CHECK_NEAR(rig.world.get<Health>(first).current, 9990.0, 1e-9);
    CHECK_NEAR(rig.world.get<Health>(second).current, 9992.5, 1e-9);
    CHECK_NEAR(rig.world.get<Health>(third).current, 9994.375, 1e-9);
    CHECK_NEAR(rig.world.get<Health>(fourth).current, 9995.78125, 1e-9);
    CHECK_NEAR(rig.world.get<Health>(fifth).current, 10000.0, 1e-9);
    CHECK(furthestTravel >= 200.0);
    CHECK(distanceSq(rig.position(petal), start) < 1.0);
    CHECK(rig.world.get<PetalInstance>(petal).ricochet.readyAtMillis > rig.now);
    // Its armor absorbs the four small recoil chips from the chain.
    CHECK_NEAR(rig.world.get<Health>(petal).current, 10.0, 1e-9);
    // Back on the ring, ordinary hits still work while the next chain charges.
    // First remove its old target so it cannot wear the petal down to a break.
    rig.world.destroy(first);
    const Entity solo = addMob(rig, rig.position(petal));
    for (int i = 0; i < 2; ++i) {
        rig.tick();
        ricochetCombatTick(rig, combat);
    }
    CHECK(rig.world.get<Health>(solo).current < 10000.0);
    CHECK(!rig.world.get<PetalInstance>(petal).ricochet.active);
}

// Check that the icosahedron ricochet skips invalid targets and recovers when target dies.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_ricochet_skips_invalid_targets_and_recovers_when_target_dies) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 start = rig.position(petal);
    const Entity first = addMob(rig, start);
    const Entity friendly = addMob(rig, start + Vec2{30, 0});
    rig.world.get<Faction>(friendly).team = Team::Players;
    const Entity dead = addMob(rig, start + Vec2{40, 0});
    rig.world.get<Health>(dead).current = 0;
    const Entity elsewhere = addMob(rig, start + Vec2{50, 0});
    rig.world.get<Transform>(elsewhere).realm = Realm::Arena;
    const Entity invulnerable = addMob(rig, start + Vec2{60, 0});
    rig.world.get<Health>(invulnerable).invulnerableUntilMillis = rig.now + 10000;
    const Entity tooFar = addMob(rig, start + Vec2{800, 0});
    const Entity target = addMob(rig, start + Vec2{150, 0});
    // Start from a confirmed first hit; placement should pick only the valid mob.
    rig.world.get<PetalInstance>(petal).ricochet.landed(first, rig.now);
    rig.tick();
    CHECK_EQ(rig.world.get<PetalInstance>(petal).ricochet.target, target);
    rig.world.destroy(target);
    rig.tick();
    // The second hit now searches the entire realm when the nearer mob dies.
    CHECK_EQ(rig.world.get<PetalInstance>(petal).ricochet.target, tooFar);
    CHECK_NEAR(rig.world.get<Health>(tooFar).current, 10000.0, 1e-9);
    rig.world.destroy(tooFar);
    rig.tick();
    if (rig.world.get<PetalInstance>(petal).ricochet.active) {
        CHECK(rig.world.get<PetalInstance>(petal).ricochet.returning);
        // Check whether the effect is active.
        // Callback time O(1), space O(1).
        CHECK(rig.tickUntil([&] {
            return !rig.world.get<PetalInstance>(petal).ricochet.active;
        }, 120));
    }
    CHECK(distanceSq(rig.position(petal), start) < 1.0);
}

// Check that the icosahedron ricochet only hits one overlapping mob per tick.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(icosahedron_ricochet_only_hits_one_overlapping_mob_per_tick) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 start = rig.position(petal);
    const Entity a = addMob(rig, start);
    const Entity b = addMob(rig, start);
    const Entity c = addMob(rig, start);
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK_EQ(rig.world.get<PetalInstance>(petal).ricochet.hits, 1);
    CHECK_NEAR(rig.world.get<Health>(a).current + rig.world.get<Health>(b).current +
                   rig.world.get<Health>(c).current, 29990.0, 1e-9);
    // Check whether the effect is active.
    // Callback time O(T), space O(S) (including ricochetCombatTick()).
    CHECK(rig.tickUntil([&] {
        ricochetCombatTick(rig, combat);
        return !rig.world.get<PetalInstance>(petal).ricochet.active;
    }, 120));
    CHECK_NEAR(rig.world.get<Health>(a).current + rig.world.get<Health>(b).current +
                   rig.world.get<Health>(c).current, 29976.875, 1e-9);
}

// Check that the icosahedron guarantees a second hit against lethal contact then can break.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(icosahedron_guarantees_a_second_hit_against_lethal_contact_then_can_break) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 start = rig.position(petal);
    const Entity first = addMob(rig, start);
    const Entity second = addMob(rig, start + Vec2{100, 0});
    const Entity third = addMob(rig, start + Vec2{200, 0});
    rig.world.add<ContactDamage>(first, ContactDamage{10000});
    rig.world.add<ContactDamage>(second, ContactDamage{10000});
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK(!rig.world.has<Dead>(petal));
    CHECK_NEAR(rig.world.get<Health>(petal).current, 1.0, 1e-9);
    CHECK(rig.world.get<PetalInstance>(petal).ricochet.protectSecondHit);
    // Incoming damage during the short flight cannot steal the promised hit.
    combat.applyDamage(rig.world, petal, first, 10000, rig.now, DamageKind::Poison);
    CHECK(!rig.world.has<Dead>(petal));
    // Check whether the simulation reached the expected state.
    // Callback time O(T), space O(S) (including ricochetCombatTick()).
    CHECK(rig.tickUntil([&] {
        ricochetCombatTick(rig, combat);
        return rig.world.has<Dead>(petal);
    }, 60));
    CHECK_NEAR(rig.world.get<Health>(second).current, 9992.5, 1e-9);
    CHECK_NEAR(rig.world.get<Health>(third).current, 10000.0, 1e-9);
    CHECK(!rig.world.get<PetalInstance>(petal).ricochet.protectSecondHit);
}

// Check that the icosahedron does not gain protection when only one enemy is in range.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(icosahedron_does_not_gain_protection_when_only_one_enemy_is_in_range) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();
    const Entity first = addMob(rig, rig.position(petal));
    rig.world.add<ContactDamage>(first, ContactDamage{10000});
    // A friendly mob nearby must not grant a free survival window.
    const Entity friendly = addMob(rig, rig.position(petal) + Vec2{100, 0});
    rig.world.get<Faction>(friendly).team = Team::Players;
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK(rig.world.has<Dead>(petal));
    CHECK(!rig.world.get<PetalInstance>(petal).ricochet.protectSecondHit);
}

// Check that the icosahedron second hit protection ends if its only next target disappears.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_second_hit_protection_ends_if_its_only_next_target_disappears) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Entity first = addMob(rig, rig.position(petal));
    const Entity second = addMob(rig, rig.position(petal) + Vec2{100, 0});
    rig.world.add<ContactDamage>(first, ContactDamage{10000});
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK(rig.world.get<PetalInstance>(petal).ricochet.protectSecondHit);
    rig.world.destroy(second);
    rig.tick();
    CHECK(!rig.world.get<PetalInstance>(petal).ricochet.protectSecondHit);
    combat.applyDamage(rig.world, petal, first, 10000, rig.now);
    CHECK(rig.world.has<Dead>(petal));
}

// Check that the icosahedron ricochet breaks and reloads with fresh flight state.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_ricochet_breaks_and_reloads_with_fresh_flight_state) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();
    rig.world.get<Health>(petal).current = 1.0;
    const Entity mob = addMob(rig, rig.position(petal));
    // Force a lethal bite through its ten points of armor.
    rig.world.add<ContactDamage>(mob, ContactDamage{11.0});
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK(rig.world.has<Dead>(petal));
    rig.reap();
    rig.tick();
    CHECK(rig.petals(0).empty());
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return !rig.petals(0).empty(); }, 120));
    const auto& flight = rig.world.get<PetalInstance>(rig.petals(0).front()).ricochet;
    CHECK(flight.enabled);
    CHECK(!flight.active);
    CHECK_EQ(flight.hits, 0);
}

// Check that the icosahedron ricochet times out against an unconfirmed target.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(icosahedron_ricochet_times_out_against_an_unconfirmed_target) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();
    const Entity first = addMob(rig, rig.position(petal));
    addMob(rig, rig.position(petal) + Vec2{100, 0});
    rig.world.get<PetalInstance>(petal).ricochet.landed(first, rig.now);
    // No combat tick ever confirms arrival: even an un-hittable chase must end.
    // Check whether the effect is active.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] {
        return !rig.world.get<PetalInstance>(petal).ricochet.active;
    }, 120));
}

// Check that the icosahedron bounces continue when each hit kills its stationary target.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(icosahedron_bounces_continue_when_each_hit_kills_its_stationary_target) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 start = rig.position(petal);
    const Entity a = addMob(rig, start);
    const Entity b = addMob(rig, start + Vec2{100, 0});
    const Entity c = addMob(rig, start + Vec2{200, 0});
    for (const Entity mob : {a, b, c}) rig.world.get<Health>(mob).current = 5.0;
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    rig.reap();
    CHECK(!rig.world.isAlive(a));
    // Check whether the effect is active.
    // Callback time O(T), space O(S) (including ricochetCombatTick() and reap()).
    CHECK(rig.tickUntil([&] {
        ricochetCombatTick(rig, combat);
        rig.reap();
        return !rig.world.get<PetalInstance>(petal).ricochet.active;
    }, 120));
    CHECK(!rig.world.isAlive(b));
    CHECK(!rig.world.isAlive(c));
    CHECK(distanceSq(rig.position(petal), start) < 1.0);
}

// Check that the icosahedron ricochet rearms after cooldown and unequips cleanly in flight.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_ricochet_rearms_after_cooldown_and_unequips_cleanly_in_flight) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Entity first = addMob(rig, rig.position(petal));
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK(rig.world.get<PetalInstance>(petal).ricochet.active);
    // Check whether the effect is active.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] {
        return !rig.world.get<PetalInstance>(petal).ricochet.active;
    }, 120));
    const double ready = rig.world.get<PetalInstance>(petal).ricochet.readyAtMillis;
    rig.world.destroy(first);
    // Check whether the client is ready.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return rig.now >= ready; }, 120));
    const Entity next = addMob(rig, rig.position(petal));
    addMob(rig, rig.position(petal) + Vec2{100, 0});
    ricochetCombatTick(rig, combat);
    const auto& flight = rig.world.get<PetalInstance>(petal).ricochet;
    CHECK(flight.active);
    CHECK_EQ(flight.hits, 1);
    CHECK(flight.visitedMob(next));
    rig.tick();
    rig.unequip(0);
    rig.tick();
    CHECK(!rig.world.isAlive(petal));
    CHECK(rig.petals(0).empty());
}

// Get the first strike.
// Time O(events), space O(1).
const WireEvent* firstStrike(const Rig& rig) {
    for (const WireEvent& e : rig.events.events()) {
        if (e.kind == net::EventKind::Lightning) return &e;
    }
    return nullptr;
}

TEST(lightning_cutter_only_strikes_while_the_flower_moves) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sparkblade");
    addMob(rig, {1400.0, 1000.0});
    Query<LightningBurst> bursts{rig.world};

    rig.tick(ticksFor(1.0));
    CHECK(firstStrike(rig) == nullptr);
    CHECK_EQ(bursts.count(), std::size_t(0));
    CHECK_NEAR(rig.modifiers().bodyDamageBonus, 10.0, 1e-9);

    rig.withMovement();
    rig.setMove(0.0);
    rig.tick();
    CHECK(firstStrike(rig) != nullptr);
    rig.tick(ticksFor(0.5) - 1);
    CHECK_EQ(bursts.count(), std::size_t(1));
    rig.tick();
    CHECK_EQ(bursts.count(), std::size_t(2));

    // Like pressing into a wall, keep the input and velocity but hold position.
    rig.events.clear();
    rig.stepMovement = false;
    rig.tick(ticksFor(1.0));
    CHECK(firstStrike(rig) == nullptr);
    CHECK_EQ(bursts.count(), std::size_t(2));

    rig.withMovement();
    rig.tick();
    CHECK(firstStrike(rig) != nullptr);
    CHECK_EQ(bursts.count(), std::size_t(3));

    // Releasing the controls stops strikes even while the flower coasts.
    rig.events.clear();
    rig.setMove(0.0, 0.0);
    rig.tick(ticksFor(1.0));
    CHECK(firstStrike(rig) == nullptr);
    CHECK_EQ(bursts.count(), std::size_t(3));
}

TEST(lightning_cutter_ignores_knockback_and_small_cursor_movements) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sparkblade");
    rig.withMovement();
    addMob(rig, {1400.0, 1000.0});
    rig.settleEquips();
    Query<LightningBurst> bursts{rig.world};

    const Vec2 start = rig.position(rig.player);
    rig.world.get<Knockback>(rig.player).impulse = {50.0, 0.0};
    rig.tick(ticksFor(1.0));
    CHECK(rig.position(rig.player).x > start.x);
    CHECK_EQ(bursts.count(), std::size_t(0));

    const Vec2 pushed = rig.position(rig.player);
    rig.setMove(0.0, 0.10);
    rig.tick(ticksFor(1.0));
    CHECK(rig.position(rig.player).x > pushed.x);
    CHECK_EQ(bursts.count(), std::size_t(0));

    // Even a deliberate input cannot fire while a shove carries us backwards.
    rig.setMove(0.0, 0.25);
    rig.world.get<Knockback>(rig.player).impulse = {-50.0, 0.0};
    rig.tick();
    CHECK(rig.velocity(rig.player).x < 0.0);
    CHECK(firstStrike(rig) == nullptr);
    CHECK_EQ(bursts.count(), std::size_t(0));
    CHECK(rig.tickUntil([&] { return firstStrike(rig) != nullptr; }, ticksFor(0.5)));
    CHECK(rig.velocity(rig.player).x > 0.0);
    CHECK_EQ(bursts.count(), std::size_t(1));
}

// Check that a strike reports a bolt to every mob it hit.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_strike_reports_a_bolt_to_every_mob_it_hit) {
    if (!contentLoaded()) return;
    Rig rig;
    // Rare: four targets (lightningStrikeTargets), so the cap is not what
    // decides how many of the three below are struck.
    rig.equip(0, "lightning", Rarity::Rare);
    rig.settleEquips();
    rig.settleRing();

    // One mob against the ring, which is what arms the petal, and two more well
    // inside the strike's thousand-unit reach but nowhere near the petal. All
    // three are struck, so all three must be drawn.
    const Vec2 orbit = rig.world.get<Transform>(rig.petals(0).front()).position;
    addMob(rig, orbit);
    addMob(rig, {1400.0, 1000.0});
    addMob(rig, {1000.0, 1300.0});

    // Check whether the first strike has landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return firstStrike(rig) != nullptr; }, 120));
    const WireEvent* strike = firstStrike(rig);
    CHECK(strike != nullptr);
    if (strike == nullptr) return;
    CHECK_EQ(strike->points.size(), std::size_t(3));
    CHECK(strike->positional);

    // A mob outside the reach is not drawn a bolt, because it was not hit.
    Rig far;
    far.equip(0, "lightning");
    far.settleEquips();
    far.settleRing();
    addMob(far, far.world.get<Transform>(far.petals(0).front()).position);
    addMob(far, {1000.0 + kStrikeRadius + 200.0, 1000.0});
    // Check whether the first strike has landed.
    // Callback time O(events), space O(1).
    CHECK(far.tickUntil([&] { return firstStrike(far) != nullptr; }, 120));
    const WireEvent* nearOnly = firstStrike(far);
    CHECK(nearOnly != nullptr);
    if (nearOnly != nullptr) CHECK_EQ(nearOnly->points.size(), std::size_t(1));
}

/// Whether the one-tick burst `rig`'s strike left behind is a glitch strike's.
/// -1 when there is no burst at all.
/// Strike the burst is glitch.
/// Time O(entities), space O(1).
int strikeBurstIsGlitch(Rig& rig) {
    int glitch = -1;
    Query<LightningBurst> bursts{rig.world};
    // Inspect each burst.
    // Callback time O(1), space O(1).
    bursts.each([&](Entity, LightningBurst& burst) { glitch = burst.glitch ? 1 : 0; });
    return glitch;
}

// Check that a glitch lightning strikes like lightning and its strike is marked glitch.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_glitch_lightning_strikes_like_lightning_and_its_strike_is_marked_glitch) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "glitch_lightning");
    rig.settleEquips();
    rig.settleRing();

    // The same arming and the same reach as the lightning's own strike: the
    // mob on the ring arms it, the ones well away from the petal are struck
    // too -- all of them, three where a common plain lightning lands on two.
    const Entity glitchPetal = rig.petals(0).front();
    const Vec2 orbit = rig.world.get<Transform>(glitchPetal).position;
    addMob(rig, orbit);
    addMob(rig, {1400.0, 1000.0});
    addMob(rig, {1000.0, 1300.0});

    // Check whether the first strike has landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return firstStrike(rig) != nullptr; }, 120));
    const WireEvent* strike = firstStrike(rig);
    CHECK(strike != nullptr);
    if (strike == nullptr) return;
    CHECK_EQ(strike->points.size(), std::size_t(3));
    // And it is not used up by it, as the plain one is.
    CHECK(!rig.world.has<Dead>(glitchPetal));
    // Green bolts on the client, and rolled, green hits in combat.
    CHECK((strike->flag & net::DamageGlitch) != 0);
    CHECK_EQ(strikeBurstIsGlitch(rig), 1);

    // The lightning it is a form of stays white and unrolled.
    Rig plain;
    plain.equip(0, "lightning");
    plain.settleEquips();
    plain.settleRing();
    addMob(plain, plain.world.get<Transform>(plain.petals(0).front()).position);
    // Check whether the first strike has landed.
    // Callback time O(events), space O(1).
    CHECK(plain.tickUntil([&] { return firstStrike(plain) != nullptr; }, 120));
    const WireEvent* white = firstStrike(plain);
    CHECK(white != nullptr);
    if (white != nullptr) CHECK_EQ(static_cast<int>(white->flag), 0);
    CHECK_EQ(strikeBurstIsGlitch(plain), 0);
}

// Check that a strike into a pile keeps the nearest bolts.
// Time O(points + T), space O(S).
TEST(a_strike_into_a_pile_keeps_the_nearest_bolts) {
    if (!contentLoaded()) return;
    Rig rig;
    // The glitch form: an uncapped strike, so it is the event queue's trim
    // under test here and not the plain petal's tier + 2.
    rig.equip(0, "glitch_lightning");
    rig.settleEquips();

    const Vec2 orbit = rig.world.get<Transform>(rig.petals(0).front()).position;
    addMob(rig, orbit);
    // Further than the cap can carry, laid out so that "nearest" and "whatever
    // order the archetype happens to hold" cannot be confused: the far half is
    // created FIRST, so a plain truncation would keep exactly the wrong ones.
    for (std::size_t i = 0; i < net::kMaxLightningTargets; ++i) {
        addMob(rig, {orbit.x + 600.0 + 5.0 * static_cast<double>(i), orbit.y});
    }
    for (std::size_t i = 0; i < net::kMaxLightningTargets; ++i) {
        addMob(rig, {orbit.x + 5.0 * static_cast<double>(i), orbit.y + 20.0});
    }

    // Check whether the first strike has landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return firstStrike(rig) != nullptr; }, 120));
    const WireEvent* strike = firstStrike(rig);
    CHECK(strike != nullptr);
    if (strike == nullptr) return;
    CHECK_EQ(strike->points.size(), net::kMaxLightningTargets);
    for (const Vec2& point : strike->points) {
        CHECK((point - strike->position).length() < 600.0);
    }
}

// Check that a lightning strikes tier plus two mobs.
// Time O(1), space O(1).
TEST(a_lightning_strikes_tier_plus_two_mobs) {
    CHECK_EQ(lightningStrikeTargets(Rarity::Common), 2);
    CHECK_EQ(lightningStrikeTargets(Rarity::Uncommon), 3);
    CHECK_EQ(lightningStrikeTargets(Rarity::Ultra), 8);
    CHECK_EQ(lightningStrikeTargets(Rarity::Apex), 11);
    // Above the ladder it reads apex's, as every non-strength figure does.
    CHECK_EQ(lightningStrikeTargets(Rarity::Universal), 11);
    CHECK_EQ(lightningStrikeTargets(Rarity::Admin), 11);
}

// Check that a lightning lands only on its nearest targets.
// Time O(entities + T), space O(S).
TEST(a_lightning_lands_only_on_its_nearest_targets) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "lightning");
    rig.settleEquips();
    rig.settleRing();

    // All four inside the reach. A common lightning lands on two: the mob it
    // touched and the nearest of the rest. Made far-first, so a strike that
    // took whatever order the archetype holds would pick exactly the wrong ones.
    const Vec2 orbit = rig.world.get<Transform>(rig.petals(0).front()).position;
    const Entity farthest = addMob(rig, orbit + Vec2{700.0, 0.0});
    const Entity further = addMob(rig, orbit + Vec2{0.0, 500.0});
    const Entity near = addMob(rig, orbit + Vec2{-200.0, 0.0});
    const Entity touched = addMob(rig, orbit);

    // Check whether the first strike has landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return firstStrike(rig) != nullptr; }, 120));
    const WireEvent* strike = firstStrike(rig);
    CHECK(strike != nullptr);
    if (strike == nullptr) return;
    CHECK_EQ(strike->points.size(), std::size_t(2));

    std::vector<Entity> named;
    Query<LightningBurst> bursts{rig.world};
    // Inspect each burst.
    // Callback time O(1), space O(1).
    bursts.each([&](Entity, LightningBurst& burst) { named = burst.targets; });
    // Match the petal name.
    // Callback time O(items), space O(1).
    const auto names = [&](Entity mob) {
        return std::find(named.begin(), named.end(), mob) != named.end();
    };
    CHECK_EQ(named.size(), std::size_t(2));
    CHECK(names(touched));
    CHECK(names(near));

    // And combat holds the burst to that list: the two further mobs are well
    // inside its reach and keep every point of health.
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    // Check whether the mob took damage.
    // Callback time O(1), space O(1).
    const auto hurt = [&](Entity mob) {
        return rig.world.get<Health>(mob).current < rig.world.get<Health>(mob).max;
    };
    CHECK(hurt(touched));
    CHECK(hurt(near));
    CHECK(!hurt(further));
    CHECK(!hurt(farthest));
}

// Check that a lightning is spent by its one strike.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_lightning_is_spent_by_its_one_strike) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "lightning");
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    addMob(rig, rig.world.get<Transform>(petal).position);
    // Get the strikes.
    // Callback time O(events), space O(1).
    const auto strikes = [&] {
        std::size_t count = 0;
        for (const WireEvent& e : rig.events.events()) {
            if (e.kind == net::EventKind::Lightning) ++count;
        }
        return count;
    };

    // Check whether the simulation reached the expected state.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return strikes() > 0; }, 120));
    // Used up by the strike, so its body lands nothing on top of it...
    CHECK(rig.world.has<Dead>(petal));
    // ...and its death is not a second strike. A second of ticks, well inside
    // the fixture's 2.5 s reload, with the mob still in reach.
    rig.tick(30);
    CHECK_EQ(strikes(), std::size_t(1));
}

// ---------------------------------------------------------------------------
// Explosions: the bomb and the test explosive
// ---------------------------------------------------------------------------

/// PetalSystem's kExplosionRadiusPerSize, private to it, spelt out for the
/// reason kStrikeRadius is.
constexpr double kBlastRadiusPerSize = 120.0;

// Get the explosions.
// Time O(events), space O(events) (amortized).
std::vector<const WireEvent*> explosions(const Rig& rig) {
    std::vector<const WireEvent*> out;
    for (const WireEvent& e : rig.events.events()) {
        if (e.kind == net::EventKind::Explosion) out.push_back(&e);
    }
    return out;
}

/// What the one-tick burst a blast left behind deals each victim, or -1 when
/// there is none.
/// Get the blast burst damage.
/// Time O(entities), space O(1).
double blastBurstDamage(Rig& rig) {
    double damage = -1.0;
    Query<GroundEffect> bursts{rig.world};
    // Inspect each burst.
    // Callback time O(1), space O(1).
    bursts.each([&](Entity, GroundEffect& effect) { damage = effect.damagePerHit; });
    return damage;
}

// Check that a bomb goes off on contact and the client is told.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bomb_goes_off_on_contact_and_the_client_is_told) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "bomb");
    // Held still, so the bomb is where the mobs below are put.
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 at = rig.position(petal);
    const double reach =
        fixture().registry.petalStats(petalId("bomb"), Rarity::Common).size * kBlastRadiusPerSize;

    // Nothing in reach yet: a parked bomb does not go off on its own.
    rig.tick(30);
    CHECK(explosions(rig).empty());

    const Entity touched = addMob(rig, at);
    const Entity inside = addMob(rig, at + Vec2{reach * 0.5, 0});
    const Entity outside = addMob(rig, at + Vec2{reach + 300.0, 0});

    // Check whether the collection is empty.
    // Callback time O(events), space O(events).
    CHECK(rig.tickUntil([&] { return !explosions(rig).empty(); }, 30));
    const auto blasts = explosions(rig);
    CHECK_EQ(blasts.size(), std::size_t(1));
    if (blasts.empty()) return;
    // Drawn where the bomb was, out to the reach it actually hits.
    CHECK(blasts.front()->positional);
    CHECK((blasts.front()->position - at).length() < 20.0);
    CHECK_NEAR(blasts.front()->radius, reach, 1e-3);
    // Used up by it, and its death is not a second blast.
    CHECK(rig.world.has<Dead>(petal));

    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    // Check whether the mob took damage.
    // Callback time O(1), space O(1).
    const auto hurt = [&](Entity mob) {
        return rig.world.get<Health>(mob).current < rig.world.get<Health>(mob).max;
    };
    CHECK(hurt(touched));
    CHECK(hurt(inside));
    CHECK(!hurt(outside));

    rig.tick(30);
    CHECK_EQ(explosions(rig).size(), std::size_t(1));
}

// Check that a blast climbs the rarity ladder and takes the damage talent.
// Time O(T), space O(S) (including contentLoaded()).
TEST(a_blast_climbs_the_rarity_ladder_and_takes_the_damage_talent) {
    if (!contentLoaded()) return;
    double talentScale = 0.0;
    // Look up the blast.
    // Callback time O(T), space O(S) (including equip() and freezeRing()).
    const auto blastAt = [&](Rarity rarity, bool talented) {
        Rig rig;
        if (talented) {
            rig.world.add<PlayerSkillTree>(rig.player);
            rig.world.get<PlayerSkillTree>(rig.player)
                .skills.set(SkillId::Damage, rarityIndex(Rarity::Legendary));
        }
        rig.equip(0, "bomb", rarity);
        rig.freezeRing();
        rig.settleEquips();
        rig.settleRing();
        addMob(rig, rig.position(rig.petals(0).front()));
        // Check whether the collection is empty.
        // Callback time O(events), space O(events).
        rig.tickUntil([&] { return !explosions(rig).empty(); }, 30);
        if (talented) talentScale = rig.modifiers().petalDamageScale;
        return blastBurstDamage(rig);
    };
    const double common = blastAt(Rarity::Common, false);
    CHECK(common > 0.0);
    CHECK_NEAR(blastAt(Rarity::Mythic, false), common * petalStrengthScale(Rarity::Mythic), 1e-6);
    const double talented = blastAt(Rarity::Common, true);
    CHECK(talentScale > 1.0);
    CHECK_NEAR(talented, common * talentScale, 1e-6);
}

TEST(configured_petal_combines_actions_and_only_guards_its_spawn) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "pulse");
    rig.settleEquips();
    CHECK(explosions(rig).empty());
    CHECK_NEAR(rig.world.get<ShieldState>(rig.player).amount, 0.0, 1e-9);
    const double spawned = rig.now;
    CHECK(rig.tickUntil([&] { return !explosions(rig).empty(); }, 20));
    CHECK_NEAR(rig.now - spawned, 250.0, net::kTickMillis);
    CHECK_NEAR(blastBurstDamage(rig), 13.0, 1e-9);
    CHECK_NEAR(rig.world.get<ShieldState>(rig.player).amount, 17.0, 1e-9);

    // A break bypasses the spawn guard and preserves an existing larger shield.
    rig.world.get<ShieldState>(rig.player).amount = 27;
    rig.world.get<Health>(rig.petals(0).front()).current = 0;
    rig.tick();
    CHECK_EQ(explosions(rig).size(), std::size_t(2));
    CHECK_NEAR(rig.world.get<ShieldState>(rig.player).amount, 27.0, 1e-9);

    Rig attacking;
    attacking.setFlags(net::InputAttack);
    attacking.equip(0, "pulse");
    attacking.settleEquips();
    CHECK_EQ(explosions(attacking).size(), std::size_t(1));
    CHECK_NEAR(attacking.world.get<ShieldState>(attacking.player).amount, 17.0, 1e-9);
}

// Check that a test explosive goes off by itself and the client is told.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_test_explosive_goes_off_by_itself_and_the_client_is_told) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "test_explosive");
    rig.settleEquips();
    // No mob anywhere: it needs none.
    // Check whether the collection is empty.
    // Callback time O(events), space O(events).
    CHECK(rig.tickUntil([&] { return !explosions(rig).empty(); }, 300));
    const auto blasts = explosions(rig);
    if (blasts.empty()) return;
    const double reach = fixture().registry.petalStats(petalId("test_explosive"), Rarity::Common)
                             .size * kBlastRadiusPerSize;
    CHECK_NEAR(blasts.front()->radius, reach, 1e-3);
    // And again on its interval, without breaking.
    const std::size_t first = explosions(rig).size();
    // Check whether the count matches.
    // Callback time O(events), space O(events).
    CHECK(rig.tickUntil([&] { return explosions(rig).size() > first; }, 300));
}

// ---------------------------------------------------------------------------
// The battery
// ---------------------------------------------------------------------------

/// The fixture's charge count and strike interval, which
/// are private to it. Spelt out here for the reason kStrikeRadius is: a test
/// that hard-codes them is what notices a battery quietly growing a fourth
/// charge or losing its pacing.
constexpr int kBatteryCharges = 3;
constexpr int kNazarCharges = 3;
constexpr double kBatteryIntervalMillis = 500.0;

// Count the strikes.
// Time O(events), space O(1).
std::size_t countStrikes(const Rig& rig) {
    std::size_t count = 0;
    for (const WireEvent& e : rig.events.events()) {
        if (e.kind == net::EventKind::Lightning) ++count;
    }
    return count;
}

/// A mob overlapping the FLOWER's body without sitting on its centre, which
/// touchesMob reads as a degenerate overlap rather than a hit.
/// Get the ram mob.
/// Time O(T), space O(S) (including addMob()).
Entity ramMob(Rig& rig) {
    const Vec2 at = rig.world.get<Transform>(rig.player).position;
    return addMob(rig, {at.x + kPlayerBaseRadius + 5.0, at.y});
}

/// The battery still ON the ring. Nothing in this rig reaps a Dead entity, so
/// a spent one is still a live handle the world query returns: what has left
/// the ring is what the slot pass has dropped from the loadout, which is
/// exactly the petals carrying Dead.
/// Get the live battery.
/// Time O(petals + items log items), space O(log items).
Entity liveBattery(Rig& rig, int slotIndex = 0) {
    for (const Entity petal : rig.petals(slotIndex)) {
        if (!rig.world.has<Dead>(petal)) return petal;
    }
    return NULL_ENTITY;
}

// Get the battery charges.
// Time O(petals + items log items), space O(log items).
int batteryCharges(Rig& rig, int slotIndex = 0) {
    const Entity petal = liveBattery(rig, slotIndex);
    if (petal == NULL_ENTITY) return -1;
    return rig.world.get<PetalInstance>(petal).charges;
}

// Check that a battery arrives with three charges and spends one per slam.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_battery_arrives_with_three_charges_and_spends_one_per_slam) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "battery");
    rig.settleEquips();
    CHECK_EQ(batteryCharges(rig), kBatteryCharges);

    // Nothing to ram: the charges are not a timer and must not tick away on
    // an empty field.
    rig.tick(40);
    CHECK_EQ(countStrikes(rig), std::size_t(0));
    CHECK_EQ(batteryCharges(rig), kBatteryCharges);

    ramMob(rig);
    rig.tick();
    CHECK_EQ(countStrikes(rig), std::size_t(1));
    CHECK_EQ(batteryCharges(rig), kBatteryCharges - 1);
}

// Check that a battery paces its strikes half a second apart.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_battery_paces_its_strikes_half_a_second_apart) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "battery");
    rig.settleEquips();
    ramMob(rig);

    rig.tick();
    CHECK_EQ(countStrikes(rig), std::size_t(1));
    const double first = rig.now;

    // Held against the mob the whole time: without the limiter this is one
    // strike per tick and the battery is flat in three of them.
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return countStrikes(rig) > 1; }, 60));
    CHECK(rig.now - first >= kBatteryIntervalMillis);
    CHECK(rig.now - first < kBatteryIntervalMillis + 2.0 * net::kTickMillis);
}

// Check that a battery reloads once its third charge is gone.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_battery_reloads_once_its_third_charge_is_gone) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "battery");
    rig.settleEquips();
    const Entity mob = ramMob(rig);

    // Three strikes, and the petal is off the ring: it has no health pool, so
    // spending the last charge is the only thing that can ever retire it.
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return countStrikes(rig) >= std::size_t(kBatteryCharges); }, 120));
    // Check whether the simulation reached the expected state.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return liveBattery(rig) == NULL_ENTITY; }, 5));
    CHECK(rig.slot(0).broken);

    // Still against the mob, and still silent: a flat battery is a reload, not
    // a petal that keeps firing for free.
    const std::size_t spent = countStrikes(rig);
    rig.tick(40);
    CHECK_EQ(countStrikes(rig), spent);

    // Stepped off the mob before the reload lands, so what is measured is the
    // battery that arrives rather than the charge it would spend on the tick
    // it arrived.
    rig.world.destroy(mob);
    // Check whether the slot has the expected contents.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken && liveBattery(rig) != NULL_ENTITY; },
                        200));
    CHECK_EQ(batteryCharges(rig), kBatteryCharges);

    // And it is a working one.
    ramMob(rig);
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return countStrikes(rig) > spent; }, 60));
}

// The nazar. Spent by combat, retired here, and shaped like a battery: the
// helpers above read its instance as well as one.

// Check that a nazar arrives with its charges and its last one sends it to reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_nazar_arrives_with_its_charges_and_its_last_one_sends_it_to_reload) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "nazar", Rarity::Ultra);
    rig.settleEquips();
    CHECK_EQ(batteryCharges(rig), int(kNazarCharges));

    const Vec2 at = rig.world.get<Transform>(rig.player).position;
    const Entity mob = addMob(rig, {at.x + 5000.0, at.y});
    CombatSystem combat;
    for (int spent = 1; spent < kNazarCharges; ++spent) {
        combat.applyDamage(rig.world, rig.player, mob, 1.0, rig.now);
        rig.tick(10);
        CHECK_EQ(batteryCharges(rig), kNazarCharges - spent);
        CHECK(!rig.slot(0).broken);
    }

    // The last charge takes it off the ring, on the slot's own cooldown.
    combat.applyDamage(rig.world, rig.player, mob, 1.0, rig.now);
    // Check whether the simulation reached the expected state.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return liveBattery(rig) == NULL_ENTITY; }, 5));
    CHECK(rig.slot(0).broken);

    // And the reload hands back a full one.
    // Check whether the slot has the expected contents.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken && liveBattery(rig) != NULL_ENTITY; }));
    CHECK_EQ(batteryCharges(rig), int(kNazarCharges));
}

// Check that a nazars reload loses thirty percent a tier up to florrs ceiling.
// Time O(T), space O(S) (including contentLoaded() and fixture()).
TEST(a_nazars_reload_loses_thirty_percent_a_tier_up_to_florrs_ceiling) {
    if (!contentLoaded()) return;
    const ContentRegistry& registry = fixture().registry;
    const std::uint16_t nazar = registry.petalIndex("nazar");
    // Get the reload time for the chosen Nazar tier.
    // Callback time O(1), space O(1).
    const auto reload = [&](Rarity tier) { return registry.petalStats(nazar, tier).reloadMillis; };
    const double common = reload(Rarity::Common);
    CHECK_NEAR(reload(Rarity::Epic), common * 0.343, 1e-6);
    CHECK_NEAR(reload(Rarity::Ultra), common * 0.117649, 1e-6);
    // florr's curve stops at tier 8.
    CHECK_NEAR(reload(Rarity::Apex), reload(Rarity::Eternal), 1e-6);
}

/// What the last strike left on the field. A strike's damage is not a number
/// on the wire: it is a one-tick damage field, and this is the only place it
/// can be read before combat resolves and destroys it.
/// Get last strike damage.
/// Time O(entities), space O(1).
double lastStrikeDamage(Rig& rig) {
    double damage = -1.0;
    Query<GroundEffectTag, GroundEffect> query{rig.world};
    // Check the matching entity.
    // Callback time O(1), space O(1).
    query.each([&](Entity, GroundEffectTag&, GroundEffect& effect) {
        if (effect.owner == rig.player) damage = effect.damagePerHit;
    });
    return damage;
}

/// PetalSystem's own kLightningFallbackDamage, which is private to it, times
/// the battery's kBatteryStrikeScale (3). The battery declares `damage: 0` --
/// it does not hit anything with its body -- so this is what its shock is
/// worth at common.
constexpr double kFallbackStrike = 25.0 * 3.0;

// Check that a strike is paid at the petal damage rate.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_strike_is_paid_at_the_petal_damage_rate) {
    if (!contentLoaded()) return;
    Rig plain;
    plain.equip(0, "battery");
    plain.settleEquips();
    ramMob(plain);
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(plain.tickUntil([&] { return countStrikes(plain) > 0; }, 60));
    // An untalented common flower is the baseline the multiplier below is
    // measured against.
    CHECK_NEAR(lastStrikeDamage(plain), kFallbackStrike, 1e-9);

    // The same slam under the Damage talent. A strike is something a PETAL
    // does, so it rides the steep effect curve every other petal effect does
    // rather than arriving as the raw stat.
    Rig talented;
    talented.world.add<PlayerSkillTree>(talented.player);
    talented.world.get<PlayerSkillTree>(talented.player)
        .skills.set(SkillId::Damage, rarityIndex(Rarity::Legendary));
    talented.equip(0, "battery");
    talented.settleEquips();
    ramMob(talented);
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(talented.tickUntil([&] { return countStrikes(talented) > 0; }, 60));

    const double scale = talented.modifiers().petalDamageScale;
    CHECK(scale > 1.0);
    CHECK_NEAR(lastStrikeDamage(talented), kFallbackStrike * scale, 1e-9);
}

// Check that the poison talent is published on the flower and leaves damage alone.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(the_poison_talent_is_published_on_the_flower_and_leaves_damage_alone) {
    if (!contentLoaded()) return;
    Rig plain;
    plain.equip(0, "grapes");
    plain.settleEquips();
    CHECK_NEAR(plain.modifiers().poisonScale, 1.0, 1e-12);

    Rig talented;
    talented.world.add<PlayerSkillTree>(talented.player);
    talented.world.get<PlayerSkillTree>(talented.player)
        .skills.set(SkillId::Poison, rarityIndex(Rarity::Legendary));
    talented.equip(0, "grapes");
    talented.settleEquips();
    CHECK_NEAR(talented.modifiers().poisonScale,
               kPoisonSkillScale[static_cast<std::size_t>(rarityIndex(Rarity::Legendary))], 1e-12);
    CHECK_NEAR(talented.modifiers().petalDamageScale, plain.modifiers().petalDamageScale, 1e-12);
}

// Check that a strike climbs the rarity ladder with the petal.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_strike_climbs_the_rarity_ladder_with_the_petal) {
    if (!contentLoaded()) return;
    // A petal whose own damage stat carries the tier: petalStats has already
    // put it up the 3x ladder, and the strike spends exactly that.
    Rig bolt;
    bolt.equip(0, "lightning", Rarity::Apex);
    bolt.settleEquips();
    bolt.settleRing();
    addMob(bolt, bolt.world.get<Transform>(bolt.petals(0).front()).position);
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(bolt.tickUntil([&] { return countStrikes(bolt) > 0; }, 120));
    CHECK_NEAR(lastStrikeDamage(bolt), 25.0 * petalStatScale(Rarity::Apex), 1e-6);

    // And a petal with NO damage stat climbs the same ladder. A flat fallback
    // is what made an apex battery shock for a common battery's number.
    Rig cell;
    cell.equip(0, "battery", Rarity::Apex);
    cell.settleEquips();
    ramMob(cell);
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(cell.tickUntil([&] { return countStrikes(cell) > 0; }, 60));
    CHECK_NEAR(lastStrikeDamage(cell), kFallbackStrike * petalStatScale(Rarity::Apex), 1e-6);

    // Which is the whole point: the tier has to change the number.
    Rig common;
    common.equip(0, "battery");
    common.settleEquips();
    ramMob(common);
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(common.tickUntil([&] { return countStrikes(common) > 0; }, 60));
    CHECK(lastStrikeDamage(cell) > lastStrikeDamage(common) * 1000.0);
}

// Check that a battery ignores a mob that only touches the ring.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_battery_ignores_a_mob_that_only_touches_the_ring) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "battery");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    // On the petal, well clear of the flower. The battery discharges on what
    // the FLOWER rams; a mob the ring sweeps across is not that.
    const Vec2 orbit = rig.world.get<Transform>(rig.petals(0).front()).position;
    CHECK((orbit - rig.world.get<Transform>(rig.player).position).length() >
          kPlayerBaseRadius + 20.0);
    addMob(rig, orbit);
    rig.tick(40);
    CHECK_EQ(countStrikes(rig), std::size_t(0));
    CHECK_EQ(batteryCharges(rig), kBatteryCharges);
}

// ---------------------------------------------------------------------------
// The capacitor
// ---------------------------------------------------------------------------

/// PetalSystem's own capacitor figures, private to it and spelt out here for
/// the reason the battery's are.
constexpr double kCapacitorMaxCharge = 90.0;
constexpr double kCapacitorChargePerMillis = 1.0;
constexpr double kCapacitorWindowMillis = 1000.0;

/// A capacitor on a frozen ring, with a mob sitting on it. Off its centre by a
/// few units, which touchesMob would otherwise read as a degenerate overlap.
/// Touch the capacitor.
/// Time O(T), space O(S) (including equip() and freezeRing()).
Entity touchCapacitor(Rig& rig, Rarity rarity = Rarity::Common) {
    rig.equip(0, "capacitor", rarity);
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Vec2 at = rig.position(rig.petals(0).front());
    return addMob(rig, {at.x + 5.0, at.y});
}

/// Take the mob off the capacitor without taking it out of the strike's reach,
/// so the discharge still has a bolt to report.
/// Pull the away.
/// Time O(petals + items log items), space O(log items).
void pullAway(Rig& rig, Entity mob) {
    const Vec2 petal = rig.position(rig.petals(0).front());
    rig.world.get<Transform>(mob).position = {petal.x + 300.0, petal.y};
}

// Check that a capacitor discharges what it banked when contact ends.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_capacitor_discharges_what_it_banked_when_contact_ends) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "capacitor");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    // Nothing to touch: no charge, no strike.
    rig.tick(40);
    CHECK_EQ(countStrikes(rig), std::size_t(0));

    const Vec2 at = rig.position(rig.petals(0).front());
    const Entity mob = addMob(rig, {at.x + 5.0, at.y});
    // Charging, silently, for as long as the contact lasts.
    rig.tick();
    CHECK_EQ(countStrikes(rig), std::size_t(0));

    pullAway(rig, mob);
    rig.tick();
    CHECK_EQ(countStrikes(rig), std::size_t(1));
    // One point a millisecond: one tick against the mob banks 50, under the
    // 90 a capacitor holds.
    CHECK_NEAR(lastStrikeDamage(rig),
               std::min(net::kTickMillis * kCapacitorChargePerMillis, kCapacitorMaxCharge), 1e-6);

    // Spent: stepping clear again throws nothing more.
    rig.tick(40);
    CHECK_EQ(countStrikes(rig), std::size_t(1));
}

// Check that a capacitor holds no more than its cap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_capacitor_holds_no_more_than_its_cap) {
    if (!contentLoaded()) return;
    Rig rig;
    const Entity mob = touchCapacitor(rig);
    // A third of a second against the mob, well past what the cap takes.
    rig.tick(10);
    CHECK_EQ(countStrikes(rig), std::size_t(0));
    pullAway(rig, mob);
    rig.tick();
    CHECK_EQ(countStrikes(rig), std::size_t(1));
    CHECK_NEAR(lastStrikeDamage(rig), kCapacitorMaxCharge, 1e-6);
}

// Check that a capacitor that never leaves discharges every second.
// Time O(T), space O(S) (including contentLoaded() and touchCapacitor()).
TEST(a_capacitor_that_never_leaves_discharges_every_second) {
    if (!contentLoaded()) return;
    Rig rig;
    touchCapacitor(rig);
    const double start = rig.now;

    // Held against the mob throughout. A capacitor that only fired on leaving
    // would bank forever here.
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return countStrikes(rig) > 0; }, 60));
    CHECK_NEAR(rig.now - start, kCapacitorWindowMillis, 1e-6);
    CHECK_NEAR(lastStrikeDamage(rig), kCapacitorMaxCharge, 1e-6);

    // And starts over rather than firing every tick from then on.
    const double first = rig.now;
    // Check whether the expected number of strikes landed.
    // Callback time O(events), space O(1).
    CHECK(rig.tickUntil([&] { return countStrikes(rig) > 1; }, 60));
    CHECK_NEAR(rig.now - first, kCapacitorWindowMillis, 1e-6);
}

// Check that a capacitor climbs the rarity ladder like lightning.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_capacitor_climbs_the_rarity_ladder_like_lightning) {
    if (!contentLoaded()) return;
    Rig rig;
    const Entity mob = touchCapacitor(rig, Rarity::Legendary);
    rig.tick(10);
    pullAway(rig, mob);
    rig.tick();
    CHECK_EQ(countStrikes(rig), std::size_t(1));
    CHECK_NEAR(lastStrikeDamage(rig), kCapacitorMaxCharge * petalStatScale(Rarity::Legendary),
               1e-6);
}

// ---------------------------------------------------------------------------
// Breaking and reloading
// ---------------------------------------------------------------------------

// Check that a petal at zero health breaks and returns on its cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_at_zero_health_breaks_and_returns_on_its_cooldown) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    CHECK_NEAR(rig.healthOf(rig.petals(0).front()), 10.0, 1e-9);

    rig.damage(rig.petals(0).front(), 10.0);
    const double brokenAt = rig.now + net::kTickMillis;
    rig.tick();

    CHECK(rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    CHECK_NEAR(rig.slot(0).reloadReadyAtMillis, brokenAt + 1200.0, 1e-9);

    // Not a tick early: the cooldown is the whole cost of losing a petal.
    while (rig.now + net::kTickMillis < rig.slot(0).reloadReadyAtMillis) {
        rig.tick();
        CHECK(rig.slot(0).broken);
        CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    }
    const double readyAt = rig.slot(0).reloadReadyAtMillis;
    rig.tick();
    CHECK(rig.now >= readyAt);
    CHECK(rig.now < readyAt + net::kTickMillis + 1e-9);
    CHECK(!rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    // It comes back whole, not at whatever health it died with.
    CHECK_NEAR(rig.healthOf(rig.petals(0).front()), 10.0, 1e-9);
}

// Check that a spent prism mirror returns only after its rarity scaled reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_spent_prism_mirror_returns_only_after_its_rarity_scaled_reload) {
    if (!contentLoaded()) return;
    double commonReload = 0.0;
    for (const Rarity rarity : {Rarity::Common, Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
        for (const bool reaped : {false, true}) {
            Rig rig;
            rig.equip(0, "prism_mirror", rarity);
            rig.settleEquips();
            CHECK_EQ(rig.petals(0).size(), std::size_t(1));
            const Entity spent = rig.petals(0).front();

            // Glass-like contact has no health pool. Reflection must still pay
            // its reload, whether the spent entity is Dead or already reaped.
            CHECK(!rig.world.has<Health>(spent));
            rig.world.add<Dead>(spent);
            if (reaped) rig.reap();
            const double brokenAt = rig.now + net::kTickMillis;
            rig.tick();

            const double expectedReload = 3000.0 / std::pow(1.35, rarityIndex(rarity)) -
                (rarity == Rarity::Common ? 0.0 : 100.0);
            CHECK(rig.slot(0).broken);
            CHECK_EQ(rig.petals(0).size(), std::size_t(0));
            CHECK_NEAR(rig.slot(0).reloadReadyAtMillis, brokenAt + expectedReload, 1e-9);
            if (rarity == Rarity::Common) commonReload = expectedReload;
            else CHECK(expectedReload < commonReload);

            const double readyAt = rig.slot(0).reloadReadyAtMillis;
            while (rig.now + net::kTickMillis < readyAt) {
                rig.tick();
                CHECK(rig.slot(0).broken);
                CHECK_EQ(rig.petals(0).size(), std::size_t(0));
            }
            rig.tick();
            CHECK(rig.now >= readyAt);
            CHECK(rig.now < readyAt + net::kTickMillis + 1e-9);
            CHECK(!rig.slot(0).broken);
            CHECK_EQ(rig.petals(0).size(), std::size_t(1));
            CHECK(!rig.world.has<Health>(rig.petals(0).front()));
            CHECK(!rig.world.has<Dead>(rig.petals(0).front()));
        }
    }
}

// Check that the reload talent shortens a broken petals cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_reload_talent_shortens_a_broken_petals_cooldown) {
    if (!contentLoaded()) return;

    // The same break on two flowers, one of them at the top of the Reload
    // branch. Basic's own cooldown is 1200ms, which eternal cuts to 29.2%.
    // Get the break basic.
    // Callback time O(T), space O(S) (including equip() and settleEquips()).
    const auto breakBasic = [](Rig& rig) {
        rig.equip(0, "basic");
        rig.settleEquips();
        rig.damage(rig.petals(0).front(), 10.0);
        const double brokenAt = rig.now + net::kTickMillis;
        rig.tick();
        CHECK(rig.slot(0).broken);
        return rig.slot(0).reloadReadyAtMillis - brokenAt;
    };

    Rig plain;
    CHECK_NEAR(breakBasic(plain), 1200.0, 1e-9);

    Rig eternal;
    eternal.world.add<PlayerSkillTree>(eternal.player);
    eternal.world.get<PlayerSkillTree>(eternal.player)
        .skills.set(SkillId::Reload, rarityIndex(Rarity::Eternal));
    CHECK_NEAR(breakBasic(eternal), 350.4, 1e-9);

    // And it is a real wait, not just a shorter number on the slot. Twelve
    // ticks is 400ms: enough for eternal to have its petal back, and far short
    // of the full cooldown the plain flower is still serving.
    plain.tick(12);
    eternal.tick(12);
    CHECK(!eternal.slot(0).broken);
    CHECK_EQ(eternal.petals(0).size(), std::size_t(1));
    CHECK(plain.slot(0).broken);
}

// Check that a shooter orbits its arm delay before it fires.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_shooter_orbits_its_arm_delay_before_it_fires) {
    // The second timer: a projectile petal back on the ring waits out its
    // armDelay (0.5 s unless petals.json says otherwise) before it may shoot,
    // however hard the flower attacks -- and then fires straight away.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "armedpeas");
    rig.settleEquips();
    CHECK_NEAR(fixture().registry.petal(petalId("armedpeas")).projectile.armMillis,
               kDefaultProjectileArmMillis, 1e-9);
    const double back = rig.now;
    rig.setFlags(net::InputAttack);
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) > 0; }, 100));
    CHECK(rig.now - back >= kDefaultProjectileArmMillis - net::kTickMillis);
    CHECK(rig.now - back <= kDefaultProjectileArmMillis + 2 * net::kTickMillis);
}

// Check that the reload talent paces a projectile petals volleys.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_reload_talent_paces_a_projectile_petals_volleys) {
    if (!contentLoaded()) return;

    // A missile petal's reload is its rate of fire: it is spent by the shot and
    // the slot pays the cooldown. Counting volleys over a fixed window is what
    // tells the two halves of that apart from a slot that merely LOOKS ready.
    // Get the volleys.
    // Callback time O(ticks + T), space O(S).
    const auto volleys = [](Rig& rig, int ticks) {
        rig.equip(0, "peas");
        rig.settleEquips();
        rig.setFlags(net::InputAttack);
        int fired = 0;
        bool wasBroken = rig.slot(0).broken;
        for (int i = 0; i < ticks; ++i) {
            rig.tick();
            if (rig.slot(0).broken && !wasBroken) ++fired;
            wasBroken = rig.slot(0).broken;
        }
        return fired;
    };

    Rig plain;
    const int slow = volleys(plain, ticksFor(10.0));

    Rig eternal;
    eternal.world.add<PlayerSkillTree>(eternal.player);
    eternal.world.get<PlayerSkillTree>(eternal.player)
        .skills.set(SkillId::Reload, rarityIndex(Rarity::Eternal));
    const int fast = volleys(eternal, ticksFor(10.0));

    CHECK(slow > 0);
    // Not an exact ratio: the first volley of each run is paced by the equip
    // reload rather than by the shot timer, so eternal lands near, not exactly
    // on, 1/0.292 times the count -- and every volley also spends the tick
    // its petal respawns on, which at 20 Hz is a sixth of an eternal cycle.
    CHECK(fast >= slow * 2.8);
}

// Check that a golden leaf cuts the reload of the rest of its bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_golden_leaf_cuts_the_reload_of_the_rest_of_its_bar) {
    if (!contentLoaded()) return;
    // florr's figure, read off its tooltip builder: 2.5% a tier.
    const ContentRegistry& registry = fixture().registry;
    CHECK_NEAR(registry.petalStats(petalId("golden_leaf"), Rarity::Common).reloadCut, 0.025, 1e-9);
    CHECK_NEAR(registry.petalStats(petalId("golden_leaf"), Rarity::Ultra).reloadCut, 0.175, 1e-9);
    CHECK_NEAR(registry.petalStats(petalId("basic"), Rarity::Ultra).reloadCut, 0.0, 1e-9);

    // Get the break slot.
    // Callback time O(T), space O(S) (including petals() and tick()).
    const auto breakSlot = [](Rig& rig, int slot) {
        const auto out = rig.petals(slot);
        CHECK_EQ(out.size(), std::size_t(1));
        if (out.empty()) return -1.0;
        const Entity petal = out.front();
        rig.damage(petal, rig.healthOf(petal));
        const double brokenAt = rig.now + net::kTickMillis;
        rig.tick();
        CHECK(rig.slot(slot).broken);
        return rig.slot(slot).reloadReadyAtMillis - brokenAt;
    };

    // Basic's 1200ms, less an ultra leaf's 17.5%.
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(1, "golden_leaf", Rarity::Ultra);
    rig.settleEquips();
    CHECK_NEAR(breakSlot(rig, 0), 1200.0 * 0.825, 1e-9);

    // Its own reload too.
    const double leafReload =
        registry.petalStats(petalId("golden_leaf"), Rarity::Ultra).reloadMillis;
    CHECK_NEAR(breakSlot(rig, 1), std::max(leafReload * 0.825, net::kTickMillis), 1e-9);

    // Leaves stack, each on what the others left: an ultra and a common keep
    // 82.5% of 97.5%. And they stack with the Reload talent, multiplied.
    Rig both;
    both.world.add<PlayerSkillTree>(both.player);
    both.world.get<PlayerSkillTree>(both.player)
        .skills.set(SkillId::Reload, rarityIndex(Rarity::Eternal));
    both.equip(0, "basic");
    both.equip(1, "golden_leaf", Rarity::Ultra);
    both.equip(2, "golden_leaf", Rarity::Common);
    both.settleEquips();
    CHECK_NEAR(breakSlot(both, 0), 350.4 * 0.825 * 0.975, 1e-9);
    // And a leaf's reload is cut by the other leaf as well as by itself.
    const double commonLeafReload =
        registry.petalStats(petalId("golden_leaf"), Rarity::Common).reloadMillis;
    CHECK_NEAR(breakSlot(both, 2),
               std::max(commonLeafReload * 0.292 * 0.825 * 0.975, net::kTickMillis), 1e-9);
}

// Check that partial damage does not break a petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(partial_damage_does_not_break_a_petal) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    rig.damage(rig.petals(0).front(), 9.5);
    rig.tick(20);
    CHECK(!rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    // Damage is kept, not silently healed by the mirror that keeps a cluster
    // in step.
    CHECK_NEAR(rig.healthOf(rig.petals(0).front()), 0.5, 1e-9);
}

// Check that a clumped slot gives every grain its own health.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_clumped_slot_gives_every_grain_its_own_health) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sandy");
    rig.settleEquips();
    for (const Entity grain : rig.petals(0)) CHECK_NEAR(rig.healthOf(grain), 12.0, 1e-9);

    // `clumped` is the second, and by far the commoner, way the reference
    // declares independent instances: `(clumped || independentHealth) &&
    // count > 1`. A four-grain clump of sand is four petals that share one
    // place on the ring, NOT one health bar shared four ways -- so a hit on
    // one grain stays on that grain.
    rig.damage(rig.petalWithSub(0, 0), 5.0);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(4));
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 0)), 7.0, 1e-9);
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 1)), 12.0, 1e-9);

    // Two grains hit in the same tick take their own damage and nobody else's.
    rig.damage(rig.petalWithSub(0, 0), 3.0);
    rig.damage(rig.petalWithSub(0, 1), 4.0);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(4));
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 0)), 4.0, 1e-9);
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 1)), 8.0, 1e-9);
    CHECK(!rig.slot(0).broken);

    // And one grain breaking leaves the other three on the field, which is
    // what a shared pool could never do.
    rig.damage(rig.petalWithSub(0, 0), 4.0);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(3));
    CHECK(!rig.slot(0).broken);

    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(0).size() == 4; }));
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 0)), 12.0, 1e-9);
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 1)), 8.0, 1e-9);
}

// Check that a per piece petal gives every piece the authored health and damage.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_per_piece_petal_gives_every_piece_the_authored_health_and_damage) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "spray");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(3));
    // `perPieceStats`: the authored 3 damage and 6 health are each piece's,
    // not the cluster's split three ways.
    const PetalStats stats =
        fixture().registry.petalStats(fixture().registry.petalIndex("spray"), Rarity::Common);
    CHECK_NEAR(stats.damage, 3.0, 1e-9);
    for (const Entity piece : rig.petals(0)) CHECK_NEAR(rig.healthOf(piece), 6.0, 1e-9);

    // And each piece owns that health: a hit on one stays on it, and breaking
    // it leaves the other two out.
    rig.damage(rig.petalWithSub(0, 0), 4.0);
    rig.tick();
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 0)), 2.0, 1e-9);
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 1)), 6.0, 1e-9);
    rig.damage(rig.petalWithSub(0, 0), 2.0);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(2));
    CHECK(!rig.slot(0).broken);
}

// Check that independent health petals break one at a time.
// Time O(setup + ticks * tickCost), space O(state).
TEST(independent_health_petals_break_one_at_a_time) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "shards");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(3));

    // Damage on one shard stays on that shard.
    rig.damage(rig.petalWithSub(0, 0), 4.0);
    rig.tick();
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 0)), 2.0, 1e-9);
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 1)), 6.0, 1e-9);

    rig.damage(rig.petalWithSub(0, 1), 6.0);
    const double brokenAt = rig.now + net::kTickMillis;
    rig.tick();
    // One down, two still out: the slot is not on cooldown.
    CHECK_EQ(rig.petals(0).size(), std::size_t(2));
    CHECK(!rig.slot(0).broken);
    CHECK(rig.petalWithSub(0, 1) == NULL_ENTITY);
    const PetalSlotState& state = rig.world.get<PetalSlotState>(rig.player);
    CHECK_NEAR(state.slots[0].instanceReadyAtMillis[1], brokenAt + 500.0, 1e-9);

    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(0).size() == 3; }));
    CHECK(!rig.slot(0).broken);
    // The one that came back is whole; the one that was only grazed is not
    // healed by its neighbour's return.
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 1)), 6.0, 1e-9);
    CHECK_NEAR(rig.healthOf(rig.petalWithSub(0, 0)), 2.0, 1e-9);
}

// Check that a combat killed independent petal still pays its reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_combat_killed_independent_petal_still_pays_its_reload) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "shards");
    rig.settleEquips();

    // As the server does it: combat marks the kill, and the reaper destroys
    // the petal at the end of that same tick. The ring pass never sees the
    // corpse -- only a grain that is missing.
    const Entity shard = rig.petalWithSub(0, 1);
    const double brokenAt = rig.now + net::kTickMillis;
    rig.world.add<Dead>(shard);
    rig.reap();
    rig.tick();

    CHECK_EQ(rig.petals(0).size(), std::size_t(2));
    const PetalSlotState& state = rig.world.get<PetalSlotState>(rig.player);
    CHECK_NEAR(state.slots[0].instanceReadyAtMillis[1], brokenAt + 500.0, 1e-9);
    // Stays down for the whole reload, as a single petal would, and not a
    // tick longer.
    while (rig.now + net::kTickMillis < brokenAt + 500.0) {
        rig.tick();
        CHECK_EQ(rig.petals(0).size(), std::size_t(2));
    }
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(3));
}

// Check that a clumped grain killed and reaped pays the same reload as a single petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_clumped_grain_killed_and_reaped_pays_the_same_reload_as_a_single_petal) {
    if (!contentLoaded()) return;
    // The two health models side by side, both killed the way combat kills:
    // marked Dead, reaped before the ring pass. A clump must not reload any
    // faster than a single petal does.
    Rig single;
    single.equip(0, "basic");
    single.settleEquips();
    single.world.add<Dead>(single.petals(0).front());
    single.reap();
    const double singleBrokenAt = single.now + net::kTickMillis;
    single.tick();
    CHECK(single.slot(0).broken);
    CHECK_NEAR(single.slot(0).reloadReadyAtMillis, singleBrokenAt + 1200.0, 1e-9);

    Rig clump;
    clump.equip(0, "sandy");
    clump.settleEquips();
    CHECK_EQ(clump.petals(0).size(), std::size_t(4));
    for (const Entity grain : clump.petals(0)) clump.world.add<Dead>(grain);
    clump.reap();
    const double clumpBrokenAt = clump.now + net::kTickMillis;
    clump.tick();
    CHECK_EQ(clump.petals(0).size(), std::size_t(0));
    CHECK(clump.slot(0).broken);
    CHECK_NEAR(clump.slot(0).reloadReadyAtMillis, clumpBrokenAt + 800.0, 1e-9);
    clump.tick(5);
    CHECK_EQ(clump.petals(0).size(), std::size_t(0));
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(clump.tickUntil([&] { return clump.petals(0).size() == 4; }));
    CHECK(clump.now >= clumpBrokenAt + 800.0);
}

// Check that an independent slot reads as broken only when all of it is down.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_independent_slot_reads_as_broken_only_when_all_of_it_is_down) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "shards");
    rig.settleEquips();
    for (const Entity shard : rig.petals(0)) rig.damage(shard, 6.0);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    CHECK(rig.slot(0).broken);
    CHECK(rig.slot(0).reloadReadyAtMillis > rig.now);

    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));
    CHECK_EQ(rig.petals(0).size(), std::size_t(3));
}

// Check that a petal with no health pool can never break.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_with_no_health_pool_can_never_break) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "rock");
    rig.settleEquips();
    const std::vector<Entity> petals = rig.petals(0);
    CHECK_EQ(petals.size(), std::size_t(1));
    // No Health component at all: an unbreakable petal is not one with zero
    // hit points, which would break on its first tick.
    CHECK(!rig.world.has<Health>(petals.front()));

    rig.tick(200);
    CHECK(!rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
}

// Check that a broken petal leaves its gap open.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_broken_petal_leaves_its_gap_open) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(1, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    CHECK_EQ(rig.petals().size(), std::size_t(3));   // two basics and the anchor

    rig.damage(rig.petals(0).front(), 10.0);
    rig.tick();
    CHECK_EQ(rig.petals().size(), std::size_t(2));

    // The survivor keeps the third of the ring it already had. Re-spacing the
    // remaining petals would make every break a visible lurch.
    const Entity survivor = rig.petals(1).front();
    rig.settleRing();
    CHECK_NEAR(angularGap(rig.angleOf(survivor), rig.ring().spin + kTau / 3.0), 0.0, 1e-6);
}

// Check that swapping a petal rebuilds the slot from scratch.
// Time O(setup + ticks * tickCost), space O(state).
TEST(swapping_a_petal_rebuilds_the_slot_from_scratch) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    rig.damage(rig.petals(0).front(), 8.0);
    rig.tick();
    CHECK_NEAR(rig.healthOf(rig.petals(0).front()), 2.0, 1e-9);

    rig.equip(0, "sandy");
    rig.tick();
    CHECK(rig.petals(0).empty());
    CHECK(rig.slot(0).broken);

    rig.settleEquips();
    const std::vector<Entity> grains = rig.petals(0);
    CHECK_EQ(grains.size(), std::size_t(4));
    for (const Entity grain : grains) CHECK_NEAR(rig.healthOf(grain), 12.0, 1e-9);
    CHECK(!rig.slot(0).broken);
}

// Check that re equipping over a broken slot serves the new petals reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(re_equipping_over_a_broken_slot_serves_the_new_petals_reload) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    rig.damage(rig.petals(0).front(), 10.0);
    rig.tick();
    CHECK(rig.slot(0).broken);

    // Not the old petal's remaining cooldown, and not none: the shards' own
    // reload, from the tick the slot saw the edit.
    rig.equip(0, "shards");
    const double equippedAt = rig.now + net::kTickMillis;
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.slot(0).reloadReadyAtMillis, equippedAt + 500.0, 1e-9);
    CHECK(rig.petals(0).empty());

    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(3));
}

// Check that swapping two slots reloads both clump and single alike.
// Time O(setup + ticks * tickCost), space O(state).
TEST(swapping_two_slots_reloads_both_clump_and_single_alike) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sandy");
    rig.equip(1, "basic");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(4));
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));

    // As the server applies a bar swap: only the contents trade places. The
    // ring's own bookkeeping (`broken`, the ready time) is left for the pass.
    LoadoutSlot& a = rig.world.get<Loadout>(rig.player).slots[0];
    LoadoutSlot& b = rig.world.get<Loadout>(rig.player).slots[1];
    std::swap(a.configIndex, b.configIndex);
    std::swap(a.rarity, b.rarity);
    const double swappedAt = rig.now + net::kTickMillis;
    rig.tick();

    // Nothing comes straight back, the clump included: every grain owes the
    // full reload, as the single petal does.
    CHECK(rig.petals(0).empty());
    CHECK(rig.petals(1).empty());
    CHECK(rig.slot(0).broken);
    CHECK(rig.slot(1).broken);
    CHECK_NEAR(rig.slot(0).reloadReadyAtMillis, swappedAt + 1200.0, 1e-9);
    CHECK_NEAR(rig.slot(1).reloadReadyAtMillis, swappedAt + 800.0, 1e-9);
    for (const double ready : rig.world.get<PetalSlotState>(rig.player).slots[1].instanceReadyAtMillis) {
        CHECK_NEAR(ready, swappedAt + 800.0, 1e-9);
    }

    // And the sand is back once that reload is served, not a tick sooner.
    while (rig.now + net::kTickMillis < swappedAt + 800.0) {
        rig.tick();
        CHECK(rig.petals(1).empty());
    }
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(1).size() == 4; }, 3));
    CHECK(!rig.slot(1).broken);
}

// Check that unequipping removes the petals immediately.
// Time O(setup + ticks * tickCost), space O(state).
TEST(unequipping_removes_the_petals_immediately) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sandy");
    rig.settleEquips();
    CHECK_EQ(rig.petals().size(), std::size_t(4));
    rig.unequip(0);
    rig.tick();
    CHECK_EQ(rig.petals().size(), std::size_t(0));
    CHECK(rig.world.get<Loadout>(rig.player).spawned.empty());
}

// Check that death clears the ring and respawning rebuilds it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(death_clears_the_ring_and_respawning_rebuilds_it) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(1, "sandy");
    rig.settleEquips();
    CHECK_EQ(rig.petals().size(), std::size_t(5));

    rig.world.get<Health>(rig.player).current = 0.0;
    rig.tick();
    CHECK_EQ(rig.petals().size(), std::size_t(0));
    CHECK(rig.world.get<Loadout>(rig.player).spawned.empty());
    // The reload debt dies with the body: coming back mid-cooldown on every
    // slot would be a harsher punishment than losing the petals was.
    CHECK(!rig.slot(0).broken);

    rig.world.get<Health>(rig.player).current = 100.0;
    rig.tick();
    CHECK_EQ(rig.petals().size(), std::size_t(5));
}

// ---------------------------------------------------------------------------
// Modifiers
// ---------------------------------------------------------------------------

// Check that modifiers are summed from scratch and vanish when unequipped.
// Time O(setup + ticks * tickCost), space O(state).
TEST(modifiers_are_summed_from_scratch_and_vanish_when_unequipped) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "lucky");
    rig.tick();
    CHECK_NEAR(rig.modifiers().luck, 3.0, 1e-9);
    CHECK_NEAR(rig.modifiers().speedScale, 1.5, 1e-9);
    CHECK_NEAR(rig.modifiers().magnetism, 50.0, 1e-9);

    // A hundred ticks must not accumulate a hundred bonuses.
    rig.tick(100);
    CHECK_NEAR(rig.modifiers().luck, 3.0, 1e-9);
    CHECK_NEAR(rig.modifiers().speedScale, 1.5, 1e-9);

    rig.equip(1, "lucky");
    rig.tick();
    CHECK_NEAR(rig.modifiers().luck, 5.0, 1e-9);
    // Only Stardust stacks its speed boost.
    CHECK_NEAR(rig.modifiers().speedScale, 1.5, 1e-9);
    CHECK_NEAR(rig.modifiers().magnetism, 100.0, 1e-9);

    rig.unequip(0);
    rig.unequip(1);
    rig.tick();
    CHECK_NEAR(rig.modifiers().luck, 1.0, 1e-12);
    CHECK_NEAR(rig.modifiers().speedScale, 1.0, 1e-12);
    CHECK_NEAR(rig.modifiers().magnetism, kBaseMagnetism, 1e-12);
}

// Check that magnetism talent adds reach on top of worn magnetism.
// Time O(setup + ticks * tickCost), space O(state).
TEST(magnetism_talent_adds_reach_on_top_of_worn_magnetism) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.world.ensure<PlayerSkillTree>(rig.player);
    rig.equip(0, "lucky");
    // Looked up each time, not held: equipping moves the player's components.
    // Get the skills.
    // Callback time O(1), space O(1).
    const auto skills = [&]() -> SkillSet& { return rig.world.get<PlayerSkillTree>(rig.player).skills; };
    skills().set(kMagnetismParent, rarityIndex(kMagnetismRequirement));
    for (int tier = 0; tier < skillTierCount(SkillId::Magnetism); ++tier) {
        skills().set(SkillId::Magnetism, tier);
        rig.tick();
        CHECK_NEAR(rig.modifiers().magnetism,
                   50.0 + kMagnetismBonus[static_cast<std::size_t>(tier)], 1e-9);
    }

    // Held without legendary Absorption under it, the branch grants nothing.
    skills().set(kMagnetismParent, rarityIndex(kMagnetismRequirement) - 1);
    rig.tick();
    CHECK_NEAR(rig.modifiers().magnetism, 50.0, 1e-9);
}

// Check that worn evasion grows a step a tier and copies are independent rolls.
// Time O(setup + ticks * tickCost), space O(state).
TEST(worn_evasion_grows_a_step_a_tier_and_copies_are_independent_rolls) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.tick();
    CHECK_NEAR(rig.modifiers().evasion, 0.0, 1e-12);

    rig.equip(0, "charm");
    rig.tick();
    CHECK_NEAR(rig.modifiers().evasion, 0.1, 1e-12);

    // Rare is the third tier: three steps of the authored 0.1.
    rig.equip(0, "charm", Rarity::Rare);
    rig.tick();
    CHECK_NEAR(rig.modifiers().evasion, 0.3, 1e-12);

    // Two of them do not make 60%: a hit has to get past both rolls.
    rig.equip(1, "charm", Rarity::Rare);
    rig.tick();
    CHECK_NEAR(rig.modifiers().evasion, 1.0 - 0.7 * 0.7, 1e-12);

    rig.unequip(0);
    rig.unequip(1);
    rig.tick();
    CHECK_NEAR(rig.modifiers().evasion, 0.0, 1e-12);
}

// Check that the strongest worn aggro range cut wins and copies do not multiply.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_strongest_worn_aggro_range_cut_wins_and_copies_do_not_multiply) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.tick();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 1.0, 1e-12);

    rig.equip(0, "stinky");
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 0.75, 1e-12);

    // A second common is still -25%, not the -43.75% that is an uncommon's;
    // a better tier beside it takes over.
    rig.equip(1, "stinky");
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 0.75, 1e-12);
    rig.equip(2, "stinky", Rarity::Epic);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, std::pow(0.75, 4), 1e-12);

    rig.unequip(0);
    rig.unequip(1);
    rig.unequip(2);
    rig.tick();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 1.0, 1e-12);
}

// Check that the strongest worn aggro range boost wins and multiplies the strongest cut.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_strongest_worn_aggro_range_boost_wins_and_multiplies_the_strongest_cut) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "bright");
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 1.33, 1e-12);

    // Boosts are held to the cut's rule from the other side: a second common
    // is still 1.33, and a better tier takes over rather than stacking.
    rig.equip(1, "bright");
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 1.33, 1e-12);
    rig.equip(2, "bright", Rarity::Rare);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, std::pow(1.33, 3), 1e-12);

    // A poo beside them neither loses to the boost nor hides it: one cut and
    // one boost, multiplied.
    rig.equip(3, "stinky");
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, std::pow(1.33, 3) * 0.75, 1e-12);

    rig.unequip(0);
    rig.unequip(1);
    rig.unequip(2);
    rig.tick();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 0.75, 1e-12);
}

// Check that aggro modifiers work only while the petal is on the ring.
// Time O(setup + ticks * tickCost), space O(state).
TEST(aggro_modifiers_work_only_while_the_petal_is_on_the_ring) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "stinky");
    rig.equip(1, "glowy");

    // Equipped but still serving the equip reload: nothing yet.
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK(rig.slot(1).broken);
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 1.0, 1e-12);
    CHECK_NEAR(rig.modifiers().aggroRadiusBonus, 0.0, 1e-12);

    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 0.75, 1e-12);
    CHECK_NEAR(rig.modifiers().aggroRadiusBonus, 150.0, 1e-9);

    // Each one lapses on its own when it breaks, and only for its reload.
    rig.damage(rig.petals(0).front(), 5.0);
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 1.0, 1e-12);
    CHECK_NEAR(rig.modifiers().aggroRadiusBonus, 150.0, 1e-9);

    rig.damage(rig.petals(1).front(), 10.0);
    rig.tick();
    CHECK(rig.slot(1).broken);
    CHECK_NEAR(rig.modifiers().aggroRadiusBonus, 0.0, 1e-12);

    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken && !rig.slot(1).broken; }));
    CHECK_NEAR(rig.modifiers().aggroRangeScale, 0.75, 1e-12);
    CHECK_NEAR(rig.modifiers().aggroRadiusBonus, 150.0, 1e-9);
}

// Check that a broken petal keeps its equipment modifier while reloading.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_broken_petal_keeps_its_equipment_modifier_while_reloading) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "lucky");
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().luck, 3.0, 1e-9);

    rig.damage(rig.petals(0).front(), 5.0);
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.modifiers().luck, 3.0, 1e-12);
    CHECK_NEAR(rig.modifiers().speedScale, 1.5, 1e-12);

    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));
    CHECK_NEAR(rig.modifiers().luck, 3.0, 1e-9);
}

// Check that a sponge is unbreakable and keeps its deferral.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sponge_is_unbreakable_and_keeps_its_deferral) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sponge", Rarity::Rare);
    rig.settleEquips();
    // 3 s base, +3 s per rarity step: Rare (index 2) spreads over 9 s.
    CHECK_NEAR(rig.modifiers().spongeDamageDurationMillis, 9000.0, 1e-9);

    // No health pool, so there is no body for a mob to break: the slot stays
    // out and the deferral holds for as long as the petal is on the bar. The
    // only way to end it is to take the sponge off (see the dump on unequip).
    CHECK(!rig.slot(0).broken);
    rig.tick(20);
    CHECK(!rig.slot(0).broken);
    CHECK_NEAR(rig.modifiers().spongeDamageDurationMillis, 9000.0, 1e-9);
}

// Check that salt reflects only while out and a second one never adds.
// Time O(setup + ticks * tickCost), space O(state).
TEST(salt_reflects_only_while_out_and_a_second_one_never_adds) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "briny");

    // Equipped but still serving the equip reload: gardn only reflects for a
    // salt that has actually spawned.
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.modifiers().damageReflection, 0.0, 1e-12);

    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().damageReflection, 0.25, 1e-12);
    CHECK(rig.modifiers().damageReflectionRarity == Rarity::Common);

    // "Does not stack with itself": the better salt wins, the two never sum.
    rig.equip(1, "brinier");
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().damageReflection, 0.4, 1e-12);

    // Better means against the same attacker, so the tier counts: a rare
    // briny repays nine times its 0.25 from a common mob, which beats 0.4.
    rig.equip(1, "briny", Rarity::Rare);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().damageReflection, 0.25, 1e-12);
    CHECK(rig.modifiers().damageReflectionRarity == Rarity::Rare);

    rig.unequip(1);
    rig.damage(rig.petals(0).front(), 5.0);
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.modifiers().damageReflection, 0.0, 1e-12);

    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));
    CHECK_NEAR(rig.modifiers().damageReflection, 0.25, 1e-12);
    CHECK(rig.modifiers().damageReflectionRarity == Rarity::Common);
}

// Check that a yucca heals only while the flower is blocking.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_yucca_heals_only_while_the_flower_is_blocking) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "yuccaish");
    rig.settleEquips();
    const double yucca =
        fixture().registry.petalStats(petalId("yuccaish"), Rarity::Common).passiveHealPerSecond;
    CHECK(yucca > 0.0);

    // Worn but not blocking: the base regeneration and nothing more.
    rig.tick();
    CHECK_NEAR(rig.modifiers().passiveHealPerSecond, 1.0, 1e-12);

    rig.setFlags(net::InputDefend);
    rig.tick();
    CHECK_NEAR(rig.modifiers().passiveHealPerSecond, 1.0 + yucca, 1e-12);

    rig.setFlags(net::InputAttack);
    rig.tick();
    CHECK_NEAR(rig.modifiers().passiveHealPerSecond, 1.0, 1e-12);

    // Both keys is a lunge, not a block (see the ring test above), so the
    // ring is out and the yucca pays nothing.
    rig.setFlags(net::InputAttack | net::InputDefend);
    rig.tick();
    CHECK_NEAR(rig.modifiers().passiveHealPerSecond, 1.0, 1e-12);

    // The health itself follows the stance, not just the published rate.
    Health& health = rig.world.get<Health>(rig.player);
    health.current = health.max * 0.5;
    const double before = health.current;
    rig.setFlags(0);
    rig.tick(30);
    const double idleGain = health.current - before;
    const double mid = health.current;
    rig.setFlags(net::InputDefend);
    rig.tick(30);
    const double blockGain = health.current - mid;
    CHECK(blockGain > idleGain);
}

/// Ticks `rig` with the server's self-damage pass after each ring step, and
/// returns every drop in the flower's health, one entry per tick that lost any.
/// Get the self damage drops.
/// Time O(ticks + T), space O(ticks + S) (including tick() and applySelfDamage()).
std::vector<double> selfDamageDrops(Rig& rig, CombatSystem& combat, int ticks) {
    std::vector<double> drops;
    for (int i = 0; i < ticks; ++i) {
        rig.tick();
        const double before = rig.world.get<Health>(rig.player).current;
        rig.system.applySelfDamage(rig.world, combat, rig.now);
        const double after = rig.world.get<Health>(rig.player).current;
        if (after < before) drops.push_back(before - after);
    }
    return drops;
}

// Check that a blood stinger costs its flower five health each time it grows back.
// Time O(petals + T), space O(S).
TEST(a_blood_stinger_costs_its_flower_five_health_each_time_it_grows_back) {
    if (!contentLoaded()) return;
    Rig rig;
    CombatSystem combat;
    rig.equip(0, "blood_stinger");
    // Two spawns: the first, then one more after it is broken.
    std::vector<double> drops = selfDamageDrops(rig, combat, 100);
    CHECK_EQ(drops.size(), std::size_t{1});
    if (!drops.empty()) CHECK_NEAR(drops[0], 5.0, 1e-9);
    // Standing on the ring costs nothing more.
    CHECK(selfDamageDrops(rig, combat, 60).empty());

    for (const Entity petal : rig.petals(0)) rig.world.get<Health>(petal).current = 0.0;
    drops = selfDamageDrops(rig, combat, 100);
    CHECK_EQ(drops.size(), std::size_t{1});
    if (!drops.empty()) CHECK_NEAR(drops[0], 5.0, 1e-9);
}

// Check that a blood stinger costs more at a higher tier.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_blood_stinger_costs_more_at_a_higher_tier) {
    if (!contentLoaded()) return;
    Rig rig;
    CombatSystem combat;
    rig.equip(0, "blood_stinger", Rarity::Rare);
    const std::vector<double> drops = selfDamageDrops(rig, combat, 100);
    CHECK_EQ(drops.size(), std::size_t{1});
    if (!drops.empty()) CHECK_NEAR(drops[0], 5.0 * petalStrengthScale(Rarity::Rare), 1e-9);
}

// Check that a blood stinger lands through the post hit window and leaves it as it was.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_blood_stinger_lands_through_the_post_hit_window_and_leaves_it_as_it_was) {
    if (!contentLoaded()) return;
    Rig rig;
    CombatSystem combat;
    rig.equip(0, "blood_stinger");
    bool paid = false;
    double window = 0.0;
    for (int i = 0; i < 100 && !paid; ++i) {
        rig.tick();
        // As if a mob had just landed and its window were still running.
        window = rig.now + 40.0;
        Health& health = rig.world.get<Health>(rig.player);
        health.hitCooldownUntilMillis = window;
        const double before = health.current;
        rig.system.applySelfDamage(rig.world, combat, rig.now);
        paid = rig.world.get<Health>(rig.player).current < before;
    }
    CHECK(paid);
    CHECK_EQ(rig.world.get<Health>(rig.player).hitCooldownUntilMillis, window);
}

// Check that a blood stinger does not open a post hit window.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_blood_stinger_does_not_open_a_post_hit_window) {
    if (!contentLoaded()) return;
    Rig rig;
    CombatSystem combat;
    rig.equip(0, "blood_stinger");
    CHECK_EQ(selfDamageDrops(rig, combat, 100).size(), std::size_t{1});
    CHECK(rig.world.get<Health>(rig.player).hitCooldownUntilMillis <= rig.now);
}

// Check that a blood stinger never kills its flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_blood_stinger_never_kills_its_flower) {
    if (!contentLoaded()) return;
    Rig rig;
    CombatSystem combat;
    rig.equip(0, "blood_stinger");
    bool paid = false;
    for (int i = 0; i < 100 && !paid; ++i) {
        rig.tick();
        // Held at 3 up to the payment, whatever the flower regenerates.
        rig.world.get<Health>(rig.player).current = 3.0;
        rig.system.applySelfDamage(rig.world, combat, rig.now);
        paid = rig.world.get<Health>(rig.player).current < 3.0;
    }
    CHECK(paid);
    CHECK_NEAR(rig.world.get<Health>(rig.player).current, 1.0, 1e-9);
    CHECK(!rig.world.has<Dead>(rig.player));
}

// Check that a leaf heals whatever the stance.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_leaf_heals_whatever_the_stance) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "leafy");
    rig.settleEquips();
    const double leaf =
        fixture().registry.petalStats(petalId("leafy"), Rarity::Common).passiveHealPerSecond;
    for (const std::uint8_t flags :
         {std::uint8_t{0}, std::uint8_t{net::InputDefend}, std::uint8_t{net::InputAttack},
          std::uint8_t{net::InputAttack | net::InputDefend}}) {
        rig.setFlags(flags);
        rig.tick();
        CHECK_NEAR(rig.modifiers().passiveHealPerSecond, 1.0 + leaf, 1e-12);
    }
}

/// What a flower held at half health gains over `ticks`, so no heal is lost
/// to the cap. Health is looked up again on every use: the ring pass may add
/// components to the flower, which moves its row.
/// Get the gain.
/// Time O(T), space O(S) (including tick()).
double gainOver(Rig& rig, int ticks) {
    const double half = rig.world.get<Health>(rig.player).max * 0.5;
    rig.world.get<Health>(rig.player).current = half;
    rig.tick(ticks);
    return rig.world.get<Health>(rig.player).current - half;
}

// Check that a totem heals for ten seconds after each kill and kills stack.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_totem_heals_for_ten_seconds_after_each_kill_and_kills_stack) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "totem", Rarity::Rare);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().killHealPerSecond, 9.0, 1e-12);
    CHECK_NEAR(rig.modifiers().killHealDurationMillis, 10000.0, 1e-12);

    // Worn is not enough: with no kill, the flower's own 1/s and no more.
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 1.0, 1e-9);

    const double first = rig.now;
    rig.system.creditKill(rig.world, rig.player, rig.now);
    // One stack: the base 1/s plus the rare totem's 9.
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 10.0, 1e-9);
    // A second kill six seconds later is a second stack beside the first
    // (user's rule), not a restart of it...
    rig.tick(ticksFor(150 / 30.0));
    rig.system.creditKill(rig.world, rig.player, rig.now);
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 19.0, 1e-9);
    // ...and each runs out ten seconds after its own kill.
    rig.tick(ticksFor(120 / 30.0));
    CHECK(rig.now > first + 10000.0);
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 10.0, 1e-9);
    rig.tick(ticksFor(150 / 30.0));
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 1.0, 1e-9);
    CHECK(rig.world.get<PetalSlotState>(rig.player).killHealStacks.empty());
}

// Check that a totem prints its active heals on the bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_totem_prints_its_active_heals_on_the_bar) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "totem", Rarity::Rare);
    rig.equip(1, "totem", Rarity::Common);
    rig.equip(2, "basic");
    rig.settleEquips();
    // A gauge, so it reads 0 with nothing to heal for rather than vanishing.
    CHECK_NEAR(rig.slotCounter(0), 0.0, 1e-12);
    CHECK_NEAR(rig.slotCounter(2), -1.0, 1e-12);

    rig.system.creditKill(rig.world, rig.player, rig.now);
    rig.tick(150);
    rig.system.creditKill(rig.world, rig.player, rig.now);
    rig.tick();
    // The stacks are the flower's, so both totems print the same figure.
    CHECK_NEAR(rig.slotCounter(0), 2.0, 1e-12);
    CHECK_NEAR(rig.slotCounter(1), 2.0, 1e-12);
    // Down to the second kill's once the first has run out, then none.
    rig.tick(150);
    CHECK_NEAR(rig.slotCounter(0), 1.0, 1e-12);
    rig.tick(150);
    CHECK_NEAR(rig.slotCounter(0), 0.0, 1e-12);
}

// Check that totems sum their heal per stack and take the healing talent.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(totems_sum_their_heal_per_stack_and_take_the_healing_talent) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "totem", Rarity::Rare);
    rig.equip(1, "totem", Rarity::Common);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().killHealPerSecond, 10.0, 1e-12);
    // One kill is one stack, however many totems are worn.
    rig.system.creditKill(rig.world, rig.player, rig.now);
    CHECK_EQ(rig.world.get<PetalSlotState>(rig.player).killHealStacks.size(), std::size_t(1));
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 11.0, 1e-9);

    Rig talented;
    talented.world.add<PlayerSkillTree>(talented.player);
    talented.world.get<PlayerSkillTree>(talented.player)
        .skills.set(SkillId::Healing, rarityIndex(Rarity::Legendary));
    talented.equip(0, "totem", Rarity::Rare);
    talented.settleEquips();
    const double scale = talented.world.get<PlayerSkillTree>(talented.player)
                             .skills.effectScale(SkillId::Healing);
    CHECK(scale > 1.0);
    CHECK_NEAR(talented.modifiers().killHealPerSecond, 9.0 * scale, 1e-9);
}

// Check that a totem stack is earned only wearing one and dies with the flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_totem_stack_is_earned_only_wearing_one_and_dies_with_the_flower) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    // Get the stacks.
    // Callback time O(1), space O(1).
    const auto stacks = [&] {
        return rig.world.get<PetalSlotState>(rig.player).killHealStacks.size();
    };
    rig.system.creditKill(rig.world, rig.player, rig.now);
    CHECK_EQ(stacks(), std::size_t(0));
    // Put on after the kill: there is no stack for it to pay into.
    rig.equip(1, "totem", Rarity::Rare);
    rig.settleEquips();
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 1.0, 1e-9);

    // Earned, then taken off: the heal goes with the petal.
    rig.system.creditKill(rig.world, rig.player, rig.now);
    CHECK_EQ(stacks(), std::size_t(1));
    rig.unequip(1);
    rig.tick();
    CHECK_NEAR(gainOver(rig, ticksFor(1.0)), 1.0, 1e-9);

    // Earned, then the flower dies: a respawn has killed nothing yet.
    rig.equip(1, "totem", Rarity::Rare);
    rig.settleEquips();
    rig.system.creditKill(rig.world, rig.player, rig.now);
    rig.system.creditKill(rig.world, rig.player, rig.now);
    CHECK(stacks() >= std::size_t(2));
    rig.world.get<Health>(rig.player).current = 0.0;
    rig.tick();
    CHECK_EQ(stacks(), std::size_t(0));
}

// Check that a totem stacks for its flowers and its pets kills but not a squadmates.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_totem_stacks_for_its_flowers_and_its_pets_kills_but_not_a_squadmates) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "totem", Rarity::Rare);
    rig.settleEquips();
    CombatSystem combat;
    // Get the stacks.
    // Callback time O(1), space O(1).
    const auto stacks = [&] {
        return rig.world.get<PetalSlotState>(rig.player).killHealStacks.size();
    };
    // Each kill is its own tick, so creditKills reads only that one death.
    // Defeat the target using the selected attack.
    // Callback time O(T), space O(S) (including beginTick() and addMob()).
    const auto killWith = [&](Entity source) {
        combat.beginTick(rig.world, rig.now, net::kTickSeconds, rig.events);
        const Entity mob = addMob(rig, {1200.0, 1000.0});
        CHECK(combat.applyDamage(rig.world, mob, source, 1e9, rig.now).killed);
        rig.system.creditKills(rig.world, combat, rig.now);
    };

    // A squadmate standing beside it: its kill is its own, and squads are
    // nothing combat resolves a kill through.
    const Entity mate = rig.world.create();
    rig.world.add<PlayerTag>(mate);
    rig.world.add<Transform>(mate, Transform{{1100.0, 1000.0}, 0.0});
    rig.world.add<Faction>(mate, Faction{Team::Players, false});
    killWith(mate);
    CHECK_EQ(stacks(), std::size_t(0));

    // Its own blow, and its pet's.
    killWith(rig.player);
    CHECK_EQ(stacks(), std::size_t(1));
    const Entity pet = rig.world.create();
    rig.world.add<MobTag>(pet);
    rig.world.add<Pet>(pet, Pet{rig.player, 0});
    rig.world.add<Transform>(pet, Transform{{1100.0, 1000.0}, 0.0});
    rig.world.add<Faction>(pet, Faction{Team::Players, false});
    killWith(pet);
    CHECK_EQ(stacks(), std::size_t(2));

    // A mob felled with no blow -- a dungeon's nest, handed to its top
    // damager -- is nobody's kill.
    combat.beginTick(rig.world, rig.now, net::kTickSeconds, rig.events);
    combat.fell(rig.world, addMob(rig, {1200.0, 1000.0}), rig.player);
    rig.system.creditKills(rig.world, combat, rig.now);
    CHECK_EQ(stacks(), std::size_t(2));
}

// Check that a sponge publishes the damage it is holding for the bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sponge_publishes_the_damage_it_is_holding_for_the_bar) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sponge");
    rig.equip(1, "basic");
    rig.settleEquips();

    // Two deferred hits: the bar prints what the FLOWER is still holding, not
    // a share per hit -- combat defers a hit against the player.
    SpongeDamageState& stored = rig.world.ensure<SpongeDamageState>(rig.player);
    stored.effects.push_back(SpongeDamageEffect{9.0, 9.0, NULL_ENTITY});
    stored.effects.push_back(SpongeDamageEffect{5.0, 5.0, NULL_ENTITY});
    rig.tick();
    CHECK_NEAR(rig.slotCounter(0), 14.0, 1e-9);
    // A petal with no number of its own says so, rather than printing a zero.
    CHECK(rig.slotCounter(1) < 0.0);

    // Paid back: the number goes with the damage.
    rig.world.get<SpongeDamageState>(rig.player).effects.clear();
    rig.tick();
    CHECK_NEAR(rig.slotCounter(0), 0.0, 1e-9);

    // And a slot that stops being a sponge stops having a number at all, even
    // while the flower is still paying the old hits back.
    rig.world.get<SpongeDamageState>(rig.player)
        .effects.push_back(SpongeDamageEffect{4.0, 4.0, NULL_ENTITY});
    rig.equip(0, "basic");
    rig.tick();
    CHECK(rig.slotCounter(0) < 0.0);
}

// Check that a sponge prints what it is holding and cannot be broken.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sponge_prints_what_it_is_holding_and_cannot_be_broken) {
    // The slot's number tracks the stored hits. The sponge is unbreakable, so
    // nothing cuts the number short: it stays out and goes on printing.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sponge");
    rig.settleEquips();

    rig.world.ensure<SpongeDamageState>(rig.player)
        .effects.push_back(SpongeDamageEffect{11.0, 11.0, NULL_ENTITY});
    rig.tick();

    CHECK(!rig.slot(0).broken);
    CHECK_NEAR(rig.slotCounter(0), 11.0, 1e-9);
}

// Check that a downed flower prints no stored damage on its death card.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_downed_flower_prints_no_stored_damage_on_its_death_card) {
    // reconcileSlots steps over a corpse, so a number left standing would
    // freeze there for as long as the death card is up -- which is how this
    // read as a feature that only worked when you were dead. The ring pass
    // drops it with the ring.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sponge");
    rig.settleEquips();

    rig.world.ensure<SpongeDamageState>(rig.player)
        .effects.push_back(SpongeDamageEffect{18.0, 0.0, NULL_ENTITY});
    rig.tick();
    CHECK_NEAR(rig.slotCounter(0), 18.0, 1e-9);

    rig.world.add<Dead>(rig.player);
    rig.tick();
    CHECK(rig.slotCounter(0) < 0.0);

    // And a revive republishes it: the corpse kept what it was holding.
    rig.world.remove<Dead>(rig.player);
    rig.tick();
    CHECK_NEAR(rig.slotCounter(0), 18.0, 1e-9);
}

// ---------------------------------------------------------------------------
// Root: banking the armour combat spends
// ---------------------------------------------------------------------------

namespace {
/// The stacks a flower is holding, and 0 for one that has never had a root on.
/// Get the banked stacks.
/// Time O(1), space O(1).
int bankedStacks(Rig& rig) {
    const ArmorStackState* state = rig.world.tryGet<ArmorStackState>(rig.player);
    return state != nullptr ? state->stacks : 0;
}

/// Ticks between two stacks. ROUNDED, not truncated: a tick is 33.333... ms
/// and sixty of them sum to a hair under two seconds, so the honest answer is
/// sixty and the truncating one is fifty-nine.
const int kTicksPerStack =
    static_cast<int>(std::lround(kArmorStackIntervalMillis / net::kTickMillis));
}  // namespace

// Check that a root banks one stack every two seconds and stops at ten.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_root_banks_one_stack_every_two_seconds_and_stops_at_ten) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "root");
    rig.tick();

    // Nothing at first: the bank starts empty and the interval has to pass
    // before it pays out. A stack on the equipping tick would hand a flower
    // one for free every time it swapped the petal in.
    CHECK_EQ(bankedStacks(rig), 0);

    rig.tick(kTicksPerStack);
    CHECK_EQ(bankedStacks(rig), 1);
    rig.tick(kTicksPerStack);
    CHECK_EQ(bankedStacks(rig), 2);

    // Capped. Twenty seconds fills it; another twenty adds nothing.
    rig.tick(kTicksPerStack * (kMaxArmorStacks + 4));
    CHECK_EQ(bankedStacks(rig), kMaxArmorStacks);

    // And the petal publishes what a stack is worth, which is what combat
    // subtracts. Common tier: the authored figure, unscaled.
    CHECK_NEAR(rig.world.get<ArmorStackState>(rig.player).perStack, 12.0, 1e-9);
    CHECK_NEAR(rig.modifiers().armorPerStack, 12.0, 1e-9);
}

// Check that a stack spent at the cap comes back on the timers own cadence.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_stack_spent_at_the_cap_comes_back_on_the_timers_own_cadence) {
    // gardn cycles the counter whether or not a stack is owed, so a flower
    // that spends one while full is not made to wait a fresh full interval.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "root");
    rig.tick(kTicksPerStack * (kMaxArmorStacks + 1));
    CHECK_EQ(bankedStacks(rig), kMaxArmorStacks);

    // Spend one just before the next crossing, as combat would.
    rig.tick(kTicksPerStack - 2);
    --rig.world.get<ArmorStackState>(rig.player).stacks;
    rig.tick(2);
    CHECK_EQ(bankedStacks(rig), kMaxArmorStacks);
}

// Check that taking the root off empties the bank.
// Time O(setup + ticks * tickCost), space O(state).
TEST(taking_the_root_off_empties_the_bank) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "root");
    rig.tick(kTicksPerStack * 3);
    CHECK_EQ(bankedStacks(rig), 3);

    // Banked stacks are not a possession. Carrying them over would let a
    // player bank ten and then fight on a loadout with no root in it.
    rig.unequip(0);
    rig.tick();
    CHECK_EQ(bankedStacks(rig), 0);
    CHECK_NEAR(rig.world.get<ArmorStackState>(rig.player).perStack, 0.0, 1e-12);
}

// Check that a broken root goes on banking.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_broken_root_goes_on_banking) {
    // Root banks on a timer the FLOWER runs, and a petal that stopped earning
    // the moment it broke would stop exactly while the flower is being hit.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "root");
    rig.settleEquips();
    rig.damage(rig.petals(0).front(), 100.0);
    rig.tick();
    CHECK(rig.slot(0).broken);

    const int before = bankedStacks(rig);
    rig.tick(kTicksPerStack);
    CHECK_EQ(bankedStacks(rig), before + 1);
}

// Check that a downed flower loses the armour it banked.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_downed_flower_loses_the_armour_it_banked) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "root");
    rig.tick(kTicksPerStack * 4);
    CHECK_EQ(bankedStacks(rig), 4);

    rig.world.add<Dead>(rig.player);
    rig.tick();
    CHECK_EQ(bankedStacks(rig), 0);

    // A revive starts the bank over rather than handing back what the corpse
    // was holding.
    rig.world.remove<Dead>(rig.player);
    rig.tick();
    CHECK_EQ(bankedStacks(rig), 0);
}

// Check that two roots are one bank at the better petals strength.
// Time O(setup + ticks * tickCost), space O(state).
TEST(two_roots_are_one_bank_at_the_better_petals_strength) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "root");
    rig.equip(1, "root", Rarity::Rare);
    rig.tick(kTicksPerStack);

    // One stack for the pair, not one each -- and worth the rare petal's
    // figure, which is the common one up two tiers of the 3x ladder.
    CHECK_EQ(bankedStacks(rig), 1);
    CHECK_NEAR(rig.modifiers().armorPerStack, 12.0 * 9.0, 1e-9);
}

// Check that a root prints the stacks it is holding on the bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_root_prints_the_stacks_it_is_holding_on_the_bar) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "root");
    rig.equip(1, "basic");
    rig.settleEquips();

    // A root always prints, zero included: the gauge is the petal saying how
    // much it has ready, and one that disappeared while empty could not be
    // told from a petal that never had one.
    CHECK_NEAR(rig.slotCounter(0), static_cast<double>(bankedStacks(rig)), 1e-9);
    CHECK(rig.slotCounter(1) < 0.0);

    rig.tick(kTicksPerStack * 2);
    const double printed = rig.slotCounter(0);
    CHECK_NEAR(printed, static_cast<double>(bankedStacks(rig)), 1e-9);
    CHECK(printed >= 2.0);

    // And a slot that stops being a root stops having a number at all.
    rig.equip(0, "basic");
    rig.tick();
    CHECK(rig.slotCounter(0) < 0.0);
}

// Check that a clump pays its modifier once not once per grain.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_clump_pays_its_modifier_once_not_once_per_grain) {
    if (!contentLoaded()) return;
    Rig rig;
    // sandy carries no modifiers, so this checks the slot-vs-instance rule
    // through the one number a four-count petal would inflate: the count of
    // contributions, seen here as the reach staying the reacher's own.
    rig.equip(0, "sandy");
    rig.equip(1, "reacher");
    rig.settleEquips();
    CHECK_EQ(rig.petals().size(), std::size_t(5));
    CHECK_NEAR(rig.modifiers().attackRange, 50.0, 1e-9);
}

// Check that rarity scales a petal's published numbers.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(rarity_scales_a_petals_published_numbers) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "toxic", Rarity::Rare);
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();

    // Rare is two tiers up: a flat 3x per tier on damage and poison.
    const double scale = petalStatScale(Rarity::Rare);
    CHECK_NEAR(rig.world.get<ContactDamage>(petal).amount, 2.0 * scale, 1e-9);
    // The riders are not published on the petal: combat reads them off the
    // content by the petal's own index and tier (gatherPetals), so that is
    // where they are checked.
    const PetalInstance& instance = rig.world.get<PetalInstance>(petal);
    const PetalStats effect = fixture().registry.petalStats(instance.configIndex, instance.rarity);
    CHECK_NEAR(effect.poisonPerSecond, 50.0 * scale, 1e-6);
    // Duration is flat: rarity buys damage, not a longer debuff.
    CHECK_NEAR(effect.poisonDurationMillis, 3000.0, 1e-9);
    CHECK_NEAR(rig.healthOf(petal), 5.0 * scale, 1e-9);
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

// Check that a burst heal charges homes consumes and reloads.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_burst_heal_charges_homes_consumes_and_reloads) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "healer");
    rig.settleEquips();
    rig.world.get<Health>(rig.player).current = 50.0;
    rig.setFlags(net::InputAttack);
    rig.tick(ticksFor(60 / 30.0));   // well past the petal's 1000ms charge

    // Input does not gate a rose: after charging it flies home because health
    // is missing, delivers one burst, and enters its normal break cooldown.
    CHECK_NEAR(rig.world.get<Health>(rig.player).current, 62.0, 1e-9);
    CHECK(rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));

    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return rig.world.get<Health>(rig.player).current > 70.0; }, 50));
}

/// The same burst, on a flower running flat out.
///
/// A homing petal closes on the flower with a first-order glide, and a glide
/// toward a MOVING target settles at a standing lag rather than arriving: at
/// top speed that gap is some 28 units. The flower's body is ~25 and the
/// petal's another ~10, so body meets body at ~35 and the lagging petal is
/// still touching -- it lands on contact here, promptly, rather than chasing
/// the player until the timeout gives up and pays the burst out anyway.
/// Check that a burst heal lands on a flower running at top speed.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_burst_heal_lands_on_a_flower_running_at_top_speed) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "healer");
    rig.settleEquips();
    rig.world.get<Health>(rig.player).current = 50.0;

    // Movement is off in this rig unless withMovement() turns it on, and this
    // test leaves it off, so the sprint is applied by hand: one tick of top
    // speed, written where movement would have written it.
    const Vec2 stride{kPlayerMaxSpeed * net::kTickSeconds, 0.0};
    bool delivered = false;
    for (int i = 0; i < 200 && !delivered; ++i) {
        rig.world.get<Transform>(rig.player).position += stride;
        rig.tick();
        delivered = rig.slot(0).broken;
    }

    CHECK(delivered);
    CHECK(rig.world.get<Health>(rig.player).current >= 60.0);
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
}

/// And the dive that never lands pays out regardless.
///
/// Contact is how a burst is normally spent, but it is not guaranteed -- a
/// wall the petal is pushed back out of can hold it off the flower for as long
/// as the flower stands behind it. Stranded mid-dive the petal heals nothing
/// and never dies, so the slot never reloads and the rose simply stops being a
/// petal. Here the gap is held open by hand, which is that case in the small.
/// Check that a burst heal that cannot reach the flower is absorbed anyway.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_burst_heal_that_cannot_reach_the_flower_is_absorbed_anyway) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "healer");
    rig.settleEquips();
    rig.world.get<Health>(rig.player).current = 50.0;

    bool delivered = false;
    int ticks = 0;
    for (; ticks < 200 && !delivered; ++ticks) {
        // Whatever the dive managed last tick, drag the petal back out of
        // reach: the gap never closes, however long it chases.
        const std::vector<Entity> out = rig.petals(0);
        if (!out.empty()) {
            rig.world.get<Transform>(out.front()).position =
                rig.position(rig.player) + Vec2{400.0, 0.0};
        }
        rig.tick();
        delivered = rig.slot(0).broken;
    }

    CHECK(delivered);
    CHECK(rig.world.get<Health>(rig.player).current >= 60.0);
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    // Waited out rather than paid early: the burst is only given up on once
    // the dive has had its window, which is well past the third of a second a
    // landing dive takes.
    CHECK(ticks * net::kTickMillis >= kPetalHomingTimeoutMillis);
}

// Check that a dandelions lockout stops the ring healing at all.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_dandelions_lockout_stops_the_ring_healing_at_all) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "healer");
    rig.settleEquips();
    rig.world.get<Health>(rig.player).current = 50.0;
    // Well past the burst's own charge and past a second of passive
    // regeneration, so a lockout that leaked anywhere would show.
    rig.world.ensure<Afflictions>(rig.player).noHealUntilMillis = rig.now + 10000.0;
    rig.setFlags(net::InputAttack);
    rig.tick(60);

    CHECK_NEAR(rig.world.get<Health>(rig.player).current, 50.0, 1e-9);
    // The rose is still in orbit: gardn refuses the CHARGE, so the petal is
    // not spent on a heal that would land nothing and is still there when the
    // lockout lapses.
    CHECK(!rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));

    // And once it lapses, both come back.
    rig.world.get<Afflictions>(rig.player).noHealUntilMillis = 0.0;
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return rig.world.get<Health>(rig.player).current > 55.0; }, 200));
}

// Check that a rose stays in orbit at full health unless an amulet can use the overheal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_rose_stays_in_orbit_at_full_health_unless_an_amulet_can_use_the_overheal) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "healer");
    rig.settleEquips();
    rig.world.get<ShieldState>(rig.player).amount = 0.0;
    rig.tick(60);
    // Nothing to mend and nothing to keep the spill: the burst is not spent.
    CHECK(!rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    CHECK_NEAR(rig.world.get<ShieldState>(rig.player).amount, 0.0, 1e-12);

    // With an amulet the whole burst is overheal, and the amulet's share of it
    // is worth the dive.
    rig.equip(1, "amulet", Rarity::Epic);
    rig.settleEquips();
    // Watched as the biggest one-tick rise until the slot reads broken: the
    // flower's own regeneration spills too and trickles into the same shield.
    double before = rig.world.get<ShieldState>(rig.player).amount;
    double jump = 0.0;
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] {
        const double now = rig.world.get<ShieldState>(rig.player).amount;
        jump = std::max(jump, now - before);
        before = now;
        return rig.slot(0).broken;
    }, 120));
    // Ten spilled, a fifth kept (give or take a tick's regen and decay).
    CHECK(jump > 1.9 && jump < 2.1);
}

// Check that a shell homes grants one temporary shield and is consumed.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shell_homes_grants_one_temporary_shield_and_is_consumed) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "shell");
    rig.settleEquips();
    rig.tick(40);

    const ShieldState& shield = rig.world.get<ShieldState>(rig.player);
    CHECK_NEAR(shield.amount, 22.0, 1e-9);
    CHECK(shield.active());
    CHECK(rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
}

// Check that a shell stacks its shield like a rose heals up to max health.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_shell_stacks_its_shield_like_a_rose_heals_up_to_max_health) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "shell");
    rig.settleEquips();
    rig.tick(40);
    ShieldState* shield = &rig.world.get<ShieldState>(rig.player);
    // Delivered a few ticks back, and shrinking since.
    CHECK(shield->amount > 21.0 && shield->amount <= 22.0);

    // Still up and below max health: the reloaded shell flies home again and
    // ADDS its figure, as a rose adds to health.
    double before = shield->amount;
    double grownFrom = 0.0;
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] {
        const double now = rig.world.get<ShieldState>(rig.player).amount;
        if (now > before) {
            grownFrom = before;
            return true;
        }
        before = now;
        return false;
    }, 300));
    shield = &rig.world.get<ShieldState>(rig.player);
    CHECK(grownFrom > 0.0);
    CHECK(shield->amount > grownFrom + 21.0 && shield->amount <= grownFrom + 22.0);

    // ...but never past the flower's max health. Held just under it until the
    // next shell lands.
    const double max = rig.world.get<Health>(rig.player).max;
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] {
        ShieldState& s = rig.world.get<ShieldState>(rig.player);
        if (s.amount > max - 5.0) return true;
        s.amount = max - 5.0;
        return false;
    }, 300));
    CHECK_NEAR(rig.world.get<ShieldState>(rig.player).amount, max, 1e-9);
}

// ---------------------------------------------------------------------------
// Mana
// ---------------------------------------------------------------------------

// Check that a bar with no magic petal has no mana pool at all.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bar_with_no_magic_petal_has_no_mana_pool_at_all) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    rig.tick(20);
    // Not a pool reading zero -- no pool. Every flower in the world would
    // otherwise carry a component that only magic builds ever look at.
    CHECK(rig.world.tryGet<ManaPool>(rig.player) == nullptr);
}

// Check that a worn vessel grants a pool that arrives full and doubles per tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_worn_vessel_grants_a_pool_that_arrives_full_and_doubles_per_tier) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.settleEquips();
    rig.tick();
    const ManaPool& pool = rig.world.get<ManaPool>(rig.player);
    CHECK_NEAR(pool.max, 100.0, 1e-9);
    CHECK_NEAR(pool.current, 100.0, 1e-9);

    // Two vessels are two grants: the pool is summed over the bar, unlike the
    // lotus threshold beside it.
    rig.equip(1, "vessel");
    rig.settleEquips();
    rig.tick();
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).max, 200.0, 1e-9);

    // Doubling per tier, all the way up: rare is four times common.
    Rig rare;
    rare.equip(0, "vessel", Rarity::Rare);
    rare.settleEquips();
    rare.tick();
    CHECK_NEAR(rare.world.get<ManaPool>(rare.player).max, 400.0, 1e-9);
    Rig apex;
    apex.equip(0, "vessel", Rarity::Apex);
    apex.settleEquips();
    apex.tick();
    CHECK_NEAR(apex.world.get<ManaPool>(apex.player).max, 100.0 * 512.0, 1e-9);
}

// Check that taking the pool off spills the mana rather than banking it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(taking_the_pool_off_spills_the_mana_rather_than_banking_it) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.settleEquips();
    rig.tick();
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 100.0, 1e-9);

    rig.world.get<Loadout>(rig.player).slots[0] = LoadoutSlot{};
    rig.settleEquips();
    rig.tick();
    const ManaPool& empty = rig.world.get<ManaPool>(rig.player);
    CHECK_NEAR(empty.max, 0.0, 1e-9);
    CHECK_NEAR(empty.current, 0.0, 1e-9);

    // And putting it back on is not a refill: the once-ever seeding is what
    // keeps unequip/re-equip from being a free potion.
    rig.equip(0, "vessel");
    rig.settleEquips();
    rig.tick();
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).max, 100.0, 1e-9);
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 0.0, 1e-9);
}

// Check that a magic leaf refills the pool per second and stops at the ceiling.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_magic_leaf_refills_the_pool_per_second_and_stops_at_the_ceiling) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "magicleaf");
    rig.settleEquips();
    rig.tick();
    ManaPool& pool = rig.world.get<ManaPool>(rig.player);
    pool.current = 0.0;

    // Five a second at common, and no faster: the regen is summed per SLOT.
    rig.tick(static_cast<int>(1000.0 / net::kTickMillis));
    CHECK_NEAR(pool.current, 5.0, 0.2);

    // Doubled one tier up, like every other mana figure.
    rig.equip(1, "magicleaf", Rarity::Uncommon);
    rig.settleEquips();
    rig.world.get<ManaPool>(rig.player).current = 0.0;
    rig.tick(static_cast<int>(1000.0 / net::kTickMillis));
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 10.0, 0.4);

    // And it stops at the ceiling rather than banking past it.
    rig.tick(600);
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 100.0, 1e-9);
}

// Check that magic basil boosts passive and burst mana without boosting health.
// Time O(setup + ticks * tickCost), space O(state).
TEST(magic_basil_boosts_passive_and_burst_mana_without_boosting_health) {
    if (!contentLoaded()) return;
    Rig passive;
    passive.equip(0, "vessel");
    passive.equip(1, "magicleaf");
    passive.equip(2, "magic_basil", Rarity::Mythic);
    passive.equip(3, "magic_basil", Rarity::Ultra);
    passive.settleEquips();
    const double bonus = 0.5 + 0.45 / 2.0;
    CHECK_NEAR(passive.modifiers().manaRestoreBonus, bonus, 1e-9);
    CHECK_NEAR(passive.modifiers().healBonus, 0.0, 1e-9);
    passive.world.get<ManaPool>(passive.player).current = 0.0;
    constexpr int ticks = 20;
    passive.tick(ticks);
    const auto& pool = passive.world.get<ManaPool>(passive.player);
    CHECK_NEAR(pool.current, ticks * net::kTickSeconds * 5.0 * (1.0 + bonus), 1e-9);
    CHECK_NEAR(pool.max, 100.0, 1e-9);

    Rig burst;
    burst.equip(0, "vessel");
    burst.equip(1, "orb");
    burst.equip(2, "magic_basil", Rarity::Ultra);
    burst.settleEquips();
    burst.world.get<ManaPool>(burst.player).current = 50.0;
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(burst.tickUntil([&] { return burst.slot(1).broken; }, 100));
    CHECK_NEAR(burst.world.get<ManaPool>(burst.player).current, 65.0, 1e-9);
}

// Check that an orb charges homes and restores mana only while the pool is short.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_orb_charges_homes_and_restores_mana_only_while_the_pool_is_short) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "orb");
    rig.settleEquips();
    rig.tick();
    ManaPool& pool = rig.world.get<ManaPool>(rig.player);
    pool.current = 50.0;

    // Past the orb's 1000ms charge: it flies home on its own, delivers one
    // burst, and enters the normal break cooldown -- the rose's path exactly.
    rig.tick(60);
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 60.0, 1e-9);
    CHECK(rig.slot(1).broken);

    // A full pool never calls it home: an orb that spent itself for nothing
    // would be a petal missing from the ring for no gain.
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(1).broken; }));
    rig.world.get<ManaPool>(rig.player).current = 100.0;
    rig.tick(80);
    CHECK(!rig.slot(1).broken);
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));
}

// Check that a magic missile is paid for when it spawns and fires for free.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_magic_missile_is_paid_for_when_it_spawns_and_fires_for_free) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "magicmissile");
    // Get the mana.
    // Callback time O(1), space O(1).
    const auto mana = [&] { return rig.world.get<ManaPool>(rig.player).current; };
    rig.settleEquips();
    // The equip reload is a spawn like any other, and was paid for.
    CHECK_NEAR(mana(), 70.0, 1e-9);

    // The shot itself takes nothing.
    rig.setFlags(net::InputAttack);
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) >= 1; }));
    CHECK_NEAR(mana(), 70.0, 1e-9);

    // Each reload is paid as the petal comes back: 70 -> 40 -> 10, and 10
    // cannot buy a fourth. That one waits off the ring, broken, and waits
    // WITHOUT taking what is left: a partial payment would drain the pool for
    // a petal that never came back.
    // Held until the last one paid for has armed (its 1 s on the ring) and
    // gone, so the slot is left broken with too little to buy it back.
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return mana() <= 10.0 && rig.slot(1).broken; }, 4000));
    rig.setFlags(0);
    rig.tick(400);
    CHECK_NEAR(mana(), 10.0, 1e-9);
    CHECK(rig.slot(1).broken);
    CHECK(rig.petals(1).empty());

    // Funded, it is back on the very next tick, and paid for.
    rig.world.get<ManaPool>(rig.player).current = 100.0;
    rig.tick();
    CHECK(!rig.slot(1).broken);
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));
    CHECK_NEAR(mana(), 70.0, 1e-9);
}

// Check that a berry comes back only once its reload is paid for.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_berry_comes_back_only_once_its_reload_is_paid_for) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "berries");
    rig.settleEquips();
    ManaPool& pool = rig.world.get<ManaPool>(rig.player);
    pool.current = 100.0;
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(1).size() == 4; }));

    // One volley spends all four berries.
    pool.current = 15.0;
    rig.setFlags(net::InputAttack);
    rig.tick();
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(4));
    rig.setFlags(0);

    // Their 50 ms reload is long over, but 15 mana pays for one berry and
    // not two: the rest wait, and nothing is taken for them.
    rig.tick(30);
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 5.0, 1e-9);

    // Funded, the three that were waiting are back on the very next tick,
    // each one paid for.
    rig.world.get<ManaPool>(rig.player).current = 100.0;
    rig.tick();
    CHECK_EQ(rig.petals(1).size(), std::size_t(4));
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 70.0, 1e-9);
}

// Check that a berry reloads on its own short cooldown when the pool can pay.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_berry_reloads_on_its_own_short_cooldown_when_the_pool_can_pay) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "berries");
    rig.settleEquips();
    rig.world.get<ManaPool>(rig.player).current = 100.0;
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(1).size() == 4; }));

    // Held attack with a full pool: the ring keeps firing, each berry back
    // on its own short cooldown and out again once it has armed (its 1 s on
    // the ring), for 10 mana a berry.
    rig.setFlags(net::InputAttack);
    rig.tick(ticksFor(1.5));
    CHECK(rig.countOf(net::EntityKind::Projectile) >= 4);
    // Two rounds of four paid for: the berries came straight back after the
    // first volley and again after the second (less what the pool regrew).
    CHECK(rig.world.get<ManaPool>(rig.player).current <= 100.0 - 70.0 + 1e-9);
}

TEST(jellyfish_lock_suppresses_the_ring_and_passives_without_resetting_cooldowns) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "spade");
    rig.equip(1, "lucky");
    rig.equip(2, "pod");
    rig.equip(3, "wax");
    rig.equip(kLoadoutActiveSlots - 1, "bone");
    rig.settleEquips(2000);
    CHECK_EQ(rig.petals(2).size(), std::size_t(4));
    CHECK(rig.modifiers().speedScale > 1.0);
    const auto& registry = fixture().registry;
    CHECK(rig.system.spendSlot(rig.world, registry, rig.player, 3, rig.now));
    const double waxReady = rig.slot(3).reloadReadyAtMillis;
    const double expiry = rig.now + 5000;
    rig.world.get<Loadout>(rig.player).disabledUntilMillis = expiry;
    rig.setFlags(net::InputDefend);
    rig.tick(ticksFor(4.9));
    CHECK(rig.petals().empty());
    CHECK_EQ(rig.modifiers().speedScale, 1.0);
    CHECK(!CombatSystem::burrowed(rig.world, rig.player));
    CHECK(!rig.system.spendSlot(rig.world, registry, rig.player, 0, rig.now));
    rig.setFlags(0);
    CHECK(rig.tickUntil([&] { return rig.now >= expiry; }));
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    CHECK_EQ(rig.petals(2).size(), std::size_t(4));
    CHECK_EQ(rig.petals(kLoadoutActiveSlots - 1).size(), std::size_t(1));
    CHECK(rig.modifiers().speedScale > 1.0);
    CHECK(rig.slot(3).broken);
    CHECK_EQ(rig.slot(3).reloadReadyAtMillis, waxReady);
}

// Check that a popped shovel takes the flower underground for its flat time.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_popped_shovel_takes_the_flower_underground_for_its_flat_time) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.world.add<PlayerVisuals>(rig.player);
    rig.equip(0, "spade");
    rig.equip(1, "bone");
    rig.settleEquips(2000);
    rig.tick();
    // Get the under.
    // Callback time O(1), space O(1).
    const auto under = [&] { return rig.world.get<Afflictions>(rig.player).burrowed; };
    CHECK(!under());
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));

    rig.setFlags(net::InputDefend);
    rig.tick();
    CHECK(under());
    rig.reap();
    rig.tick();
    // The whole ring is gone and every slot on the bar is spent: the shovel
    // and the bone alike are on their reloads.
    CHECK(rig.petals().empty());
    CHECK(rig.slot(0).broken);
    CHECK(rig.slot(1).broken);
    const double boneLeft = rig.slot(1).reloadReadyAtMillis - rig.now;
    CHECK(boneLeft > 0.0);
    CHECK((rig.world.get<PlayerVisuals>(rig.player).equipFlags & EquipUnderground) != 0);
    // Held underground: nothing comes back while it lasts.
    rig.tick(10);
    CHECK(rig.petals().empty());

    const double until = rig.world.get<Afflictions>(rig.player).burrowedUntilMillis;
    const PetalStats stats = fixture().registry.petalStats(petalId("spade"), Rarity::Common);
    CHECK(until > rig.now && until <= rig.now + stats.burrowMillis);
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !under(); }));
    CHECK(rig.now >= until);
    // Surfaced: nothing is straight back out. The bone returns once its
    // reload -- held the whole time underground -- has run above ground.
    rig.tick();
    CHECK(rig.petals().empty());
    CHECK((rig.world.get<PlayerVisuals>(rig.player).equipFlags & EquipUnderground) == 0);
    const double surfacedAt = rig.now;
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(1).size() == 1; }));
    CHECK(rig.now - surfacedAt >= boneLeft - 3.0 * net::kTickMillis);
    CHECK(rig.petals(0).empty());
}

// Check that nothing reloads while its flower is underground not even the shovel.
// Time O(setup + ticks * tickCost), space O(state).
TEST(nothing_reloads_while_its_flower_is_underground_not_even_the_shovel) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "spade");
    rig.equip(1, "bone");
    rig.settleEquips(2000);
    rig.tick();
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));
    // The bone breaks, and is on its reload when the shovel goes off.
    rig.world.add<Dead>(rig.petals(1).front(), Dead{});
    rig.reap();
    rig.tick();
    CHECK(rig.slot(1).broken);
    const double left = rig.slot(1).reloadReadyAtMillis - rig.now;
    CHECK(left > 0.0);

    // Get the under.
    // Callback time O(1), space O(1).
    const auto under = [&] { return rig.world.get<Afflictions>(rig.player).burrowed; };
    rig.setFlags(net::InputDefend);
    rig.tick();
    CHECK(under());
    rig.setFlags(0);
    rig.reap();
    rig.tick();
    CHECK(rig.slot(0).broken);
    const double shovelLeft = rig.slot(0).reloadReadyAtMillis - rig.now;
    // Burrowed for longer than the bone's reload, which never runs out.
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !under(); }));
    CHECK(rig.slot(1).broken);
    // Surfaced with what it had left, give or take the two ticks either side.
    const double after = rig.slot(1).reloadReadyAtMillis - rig.now;
    CHECK(after <= left + 1e-9);
    CHECK(after >= left - 2.0 * net::kTickMillis - 1e-9);
    // Nor did the shovel's own: it starts reloading once the flower is up.
    const double shovelAfter = rig.slot(0).reloadReadyAtMillis - rig.now;
    CHECK(shovelAfter <= shovelLeft + 1e-9);
    CHECK(shovelAfter >= shovelLeft - 2.0 * net::kTickMillis - 1e-9);
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(1).broken; }));
}

// Check that popping a shovel spends the whole bar and nothing reloads underground.
// Time O(setup + ticks * tickCost), space O(state).
TEST(popping_a_shovel_spends_the_whole_bar_and_nothing_reloads_underground) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "spade");
    rig.equip(1, "spade");
    rig.equip(2, "bone");
    rig.settleEquips(2000);
    rig.tick();
    // Get the under.
    // Callback time O(1), space O(1).
    const auto under = [&] { return rig.world.get<Afflictions>(rig.player).burrowed; };
    // Find the left edge.
    // Callback time O(1), space O(1).
    const auto left = [&](int i) {
        return rig.slot(i).broken ? rig.slot(i).reloadReadyAtMillis - rig.now : 0.0;
    };
    // One shovel goes off and the whole bar is spent with it: nothing is left
    // loaded, the other shovel and the bone included.
    rig.setFlags(net::InputDefend);
    rig.tick();
    CHECK(under());
    rig.setFlags(0);
    rig.reap();
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK(rig.slot(1).broken);
    CHECK(rig.slot(2).broken);
    const double shovel0 = left(0);
    const double shovel1 = left(1);
    const double bone = left(2);
    CHECK(shovel0 > 0.0 && shovel1 > 0.0 && bone > 0.0);

    // No reload runs for the whole burrow.
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !under(); }));
    CHECK(rig.slot(0).broken && rig.slot(1).broken && rig.slot(2).broken);
    CHECK(left(0) >= shovel0 - 2.0 * net::kTickMillis - 1e-9);
    CHECK(left(1) >= shovel1 - 2.0 * net::kTickMillis - 1e-9);
    CHECK(left(2) >= bone - 2.0 * net::kTickMillis - 1e-9);
    // Up: every petal comes back once its reload has run above ground, the
    // bone first and the shovels after.
    rig.tick();
    CHECK(rig.petals().empty());
    const double surfacedAt = rig.now;
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(2).size() == 1; }));
    CHECK(rig.now - surfacedAt >= bone - 3.0 * net::kTickMillis);
    CHECK(rig.petals(0).empty() && rig.petals(1).empty());
    rig.setFlags(net::InputDefend);
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return under(); }, 2000));
    CHECK(rig.now - surfacedAt >= std::min(shovel0, shovel1) - 3.0 * net::kTickMillis);
}

// Check that a corruption is harmless for its first five seconds only.
// Time O(T), space O(S) (including contentLoaded() and tickUntil()).
TEST(a_corruption_is_harmless_for_its_first_five_seconds_only) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.world.add<PlayerVisuals>(rig.player);
    // Get the visuals.
    // Callback time O(1), space O(1).
    const auto visuals = [&]() -> PlayerVisuals& {
        return rig.world.get<PlayerVisuals>(rig.player);
    };
    const double start = rig.now;
    PetalSystem::corruptFlower(rig.world, rig.player, start);
    CHECK(visuals().corrupted && visuals().corruptionHarmless);
    // Check whether the simulation reached the expected state.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !visuals().corruptionHarmless; }));
    CHECK(rig.now - start >= 5000.0);
    CHECK(rig.now - start < 5000.0 + 2.0 * net::kTickMillis);
    CHECK(visuals().corrupted);

    // Cracking again while corrupted is not a second opening.
    PetalSystem::corruptFlower(rig.world, rig.player, rig.now);
    CHECK(!visuals().corruptionHarmless);
}

// Check that a shovels time is flat and its reload runs florrs line.
// Time O(T), space O(S) (including contentLoaded() and petalId()).
TEST(a_shovels_time_is_flat_and_its_reload_runs_florrs_line) {
    if (!contentLoaded()) return;
    const std::uint16_t spade = petalId("spade");
    const PetalConfig& config = fixture().registry.petal(spade);
    for (int t = 0; t < kLadderRarityCount; ++t) {
        const PetalStats s = fixture().registry.petalStats(spade, clampRarity(t));
        CHECK_NEAR(s.burrowMillis, config.burrowMillis, 1e-9);
        CHECK_NEAR(s.reloadMillis,
                   15000.0 - 1625.0 * std::min(t, 8), 1e-6);
    }
}

// Check that a magic bubble is paid for when it spawns not when it pops.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_magic_bubble_is_paid_for_when_it_spawns_not_when_it_pops) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "magic_bubble");
    // Get the mana.
    // Callback time O(1), space O(1).
    const auto mana = [&] { return rig.world.get<ManaPool>(rig.player).current; };
    rig.settleEquips();
    rig.tick();
    // The equip reload was a spawn, and was paid for.
    CHECK_NEAR(mana(), 60.0, 1e-9);

    // An empty pool does not hold the pop back: its mana is already spent.
    // The pop is momentum handed to the flower, and this rig steps no
    // movement, so the velocity it is left holding IS the burst.
    rig.world.get<ManaPool>(rig.player).current = 0.0;
    rig.setFlags(net::InputDefend);
    rig.setMove(0.0);
    rig.tick();
    CHECK(rig.velocity(rig.player).length() > 1.0);
    CHECK_NEAR(mana(), 0.0, 1e-9);

    // The next one is what cannot be paid for. Its reload runs out and the
    // slot waits broken, taking nothing from a pool that cannot cover it.
    rig.setFlags(0);
    rig.world.get<ManaPool>(rig.player).current = 10.0;
    rig.tick(100);
    CHECK(rig.slot(1).broken);
    CHECK(rig.petals(1).empty());
    CHECK_NEAR(mana(), 10.0, 1e-9);

    // Funded, it is back at once.
    rig.world.get<ManaPool>(rig.player).current = 100.0;
    rig.tick();
    CHECK(!rig.slot(1).broken);
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));
    CHECK_NEAR(mana(), 60.0, 1e-9);
}

// Check that a magic bubble throws the flower the way it is asking to go.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_magic_bubble_throws_the_flower_the_way_it_is_asking_to_go) {
    if (!contentLoaded()) return;
    // North, whichever side of the ring the petal happens to be orbiting on.
    // A plain bubble's bearing is the ring's; this one's is the player's.
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "magic_bubble");
    rig.settleEquips();
    rig.tick();
    const double heading = -kPi * 0.5;
    rig.setFlags(net::InputDefend);
    rig.setMove(heading);
    rig.tick();

    // Measured as the impulse the burst handed the flower, not as ground
    // covered: the pop is spent over the following half second by the movement
    // this rig deliberately does not run.
    const Vec2 thrown = rig.velocity(rig.player);
    CHECK(thrown.lengthSq() > 0.0);
    CHECK_NEAR(angularGap(thrown.angle(), heading), 0.0, 1e-9);

    // An analogue stick barely pushed dashes just as far, and in the same
    // direction: the bearing is read, the strength is not. On a rig of its own
    // so the measurement is not taken off a flower still gliding from the
    // first dash.
    Rig nudged;
    nudged.equip(0, "vessel");
    nudged.equip(1, "magic_bubble");
    nudged.settleEquips();
    nudged.tick();
    nudged.setFlags(net::InputDefend);
    nudged.setMove(heading, 0.05);
    nudged.tick();
    const Vec2 nudge = nudged.velocity(nudged.player);
    CHECK_NEAR(nudge.length(), thrown.length(), 1e-9);
    CHECK_NEAR(angularGap(nudge.angle(), heading), 0.0, 1e-9);
}

// Check that a magic bubble with no direction asked for is held not spent.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_magic_bubble_with_no_direction_asked_for_is_held_not_spent) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "magic_bubble");
    rig.settleEquips();
    rig.tick();

    // Defend held, nothing asked for: the petal stays in the ring at full
    // charge. Only its spawn was paid for.
    rig.setFlags(net::InputDefend);
    rig.setMove(0.0, 0.0);
    rig.tick(20);
    CHECK_NEAR(rig.velocity(rig.player).length(), 0.0, 1e-9);
    CHECK(!rig.slot(1).broken);
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 60.0, 1e-9);

    // And it goes the instant a key is pressed, for nothing more.
    rig.setMove(kPi);
    rig.tick();
    CHECK(rig.velocity(rig.player).length() > 1.0);
    CHECK_NEAR(rig.world.get<ManaPool>(rig.player).current, 60.0, 1e-9);
}


// Check that a ring of bubbles stacks into one pop instead of cancelling.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_ring_of_bubbles_stacks_into_one_pop_instead_of_cancelling) {
    if (!contentLoaded()) return;
    // Every bubble shoves the flower clear of ITSELF, so bearings read off one
    // standing centre cancel on a symmetric ring and a ring of bubbles would
    // do nothing at all. They chain instead: each pop is aimed from where the
    // ones before it have already thrown the flower.
    //
    // Popped from their places on a settled ring, as in play. Two opposite
    // bubbles line up exactly; four come out a little short of four pops,
    // because the side bubbles sit off the line the first one threw the
    // flower along and push partly across it.
    // Calculate the attack range.
    // Callback time O(items + T), space O(S).
    const auto reachOf = [](int bubbles) {
        Rig rig;
        rig.withMovement();
        for (int i = 0; i < bubbles; ++i) rig.equip(i, "bubble");
        rig.settleEquips();
        rig.settleRing();
        const Vec2 before = rig.position(rig.player);
        rig.setFlags(net::InputDefend);
        rig.tick();
        rig.setFlags(0);
        rig.tick(90);
        return distance(before, rig.position(rig.player));
    };
    const double one = reachOf(1);
    CHECK_NEAR(one, kBubblePopDistance, 1.0);
    CHECK_NEAR(reachOf(2), one * 2.0, 2.0);
    const double four = reachOf(4);
    CHECK(four > one * 3.5);
    CHECK(four <= one * 4.0 + 1.0);
}

// Check that a stacked bubble pop never outruns what a tick can carry.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_stacked_bubble_pop_never_outruns_what_a_tick_can_carry) {
    if (!contentLoaded()) return;
    // A whole ring of the best bubbles asks for more ground in a tick than
    // stepCollide will carry -- it truncates the rest, and the client snaps
    // rather than eases a flower that jumped that far. The cap is what keeps
    // the stack a launch instead of a jump cut.
    Rig rig;
    rig.withMovement();
    for (int i = 0; i < kLoadoutActiveSlots; ++i) rig.equip(i, "bubble", Rarity::Apex);
    rig.settleEquips();
    rig.tick(3);   // the best bubbles arm in a tick (bubbleArmMillis)
    rig.setFlags(net::InputDefend);
    rig.tick();
    // The petal's cap, written from the same movement constants it is written
    // from: the floor of the per-tick substep budget.
    const double budget = kMinSubstepLength * kMaxSubstepCount;
    CHECK(rig.velocity(rig.player).length() <= budget / net::kTickSeconds + 1e-6);

    rig.setFlags(0);
    Vec2 at = rig.position(rig.player);
    double moved = 0.0;
    for (int t = 0; t < 90; ++t) {
        rig.tick();
        const Vec2 now = rig.position(rig.player);
        const double step = distance(at, now);
        CHECK(step <= budget + 1e-6);
        moved += step;
        at = now;
    }
    // And it is a real launch, not a cap that swallowed the pop.
    CHECK(moved > 500.0);
}

// Check that defending pops a bubble and pushes the flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(defending_pops_a_bubble_and_pushes_the_flower) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.withMovement();
    rig.equip(0, "bubble");
    rig.settleEquips();
    rig.tick(ticksFor(bubbleArmMillis(Rarity::Common) / 1000.0) + 1);   // until it is armed
    const Vec2 before = rig.position(rig.player);
    rig.setFlags(net::InputDefend);
    // The pop is MOMENTUM, not a jump. The ring is stepped after movement, so
    // the tick it goes off hands the flower a velocity and moves it nowhere;
    // the reach is spent over the half second friction takes to eat that.
    rig.tick();
    CHECK(rig.velocity(rig.player).length() > 0.0);

    rig.setFlags(0);
    rig.tick();
    const double firstStep = distance(before, rig.position(rig.player));
    CHECK(firstStep > 0.0);
    CHECK(firstStep < kBubblePopDistance * 0.4);
    // Spent, and off the ring, the same tick the reference spends it.
    CHECK(rig.slot(0).broken);
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));

    // The whole pop arrives, and the flower comes to rest rather than coasting.
    rig.tick(60);
    CHECK_NEAR(distance(before, rig.position(rig.player)), kBubblePopDistance, 1.0);
    CHECK_NEAR(rig.velocity(rig.player).length(), 0.0, 0.01);
}

// Check that every bubble throws the flower gardns distance at every tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(every_bubble_throws_the_flower_gardns_distance_at_every_tier) {
    if (!contentLoaded()) return;
    // gardn's reach, not a ladder: a better bubble reloads faster and throws
    // no further, and the magic one dashes as far as the plain one pops.
    // Measured as the impulse the pop hands a standing flower, which is what
    // the reach is spent from.
    // Look up the impulse.
    // Callback time O(T), space O(S) (including equip() and settleEquips()).
    const auto impulseOf = [](const char* id, Rarity tier) {
        Rig rig;
        rig.equip(0, "vessel");
        rig.equip(1, id, tier);
        rig.settleEquips();
        rig.tick(ticksFor(bubbleArmMillis(tier) / 1000.0) + 1);   // until it is armed
        rig.setFlags(net::InputDefend);
        rig.setMove(0.0);
        rig.tick();
        return rig.velocity(rig.player).length();
    };
    const double common = impulseOf("bubble", Rarity::Common);
    CHECK(common > 0.0);
    CHECK_NEAR(impulseOf("bubble", Rarity::Legendary), common, 1e-9);
    CHECK_NEAR(impulseOf("bubble", Rarity::Apex), common, 1e-9);
    CHECK_NEAR(impulseOf("magic_bubble", Rarity::Common), common, 1e-9);
}

// Check that a bubble pop never covers its reach in one tick.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_better_bubble_waits_less_before_it_may_pop) {
    // The secondary reload: a tenth of a second less each tier, 0.1 s at super
    // (the user's number), and never longer further up.
    CHECK_NEAR(bubbleArmMillis(Rarity::Common), 800.0, 1e-9);
    CHECK_NEAR(bubbleArmMillis(Rarity::Ultra), 200.0, 1e-9);
    CHECK_NEAR(bubbleArmMillis(Rarity::Super), 100.0, 1e-9);
    for (int r = 1; r < kRarityCount; ++r) {
        const Rarity rarity = static_cast<Rarity>(r);
        CHECK(bubbleArmMillis(rarity) > 0.0);
        CHECK(bubbleArmMillis(rarity) <= bubbleArmMillis(static_cast<Rarity>(r - 1)));
    }

    // And the ring keeps to it: defending from the first tick, the pop comes
    // once the wait is over and not before.
    if (!contentLoaded()) return;
    const auto waitOf = [](Rarity rarity) {
        Rig rig;
        rig.withMovement();
        rig.equip(0, "bubble", rarity);
        rig.setFlags(net::InputDefend);
        int waited = 0;
        for (int t = 0; t < ticksFor(20.0); ++t) {
            rig.tick();
            if (rig.velocity(rig.player).length() > 0.0) return waited * net::kTickMillis;
            if (!rig.petals(0).empty()) ++waited;
        }
        return -1.0;
    };
    for (const Rarity rarity : {Rarity::Common, Rarity::Legendary, Rarity::Super}) {
        CHECK_NEAR(waitOf(rarity), bubbleArmMillis(rarity), net::kTickMillis + 1e-6);
    }
}

TEST(a_bubble_pop_never_covers_its_reach_in_one_tick) {
    if (!contentLoaded()) return;
    // The glide is the point, so it is asserted as a shape and not just as a
    // total: every tick moves the flower less than the one before it, and no
    // single tick is the whole pop.
    Rig rig;
    rig.withMovement();
    rig.equip(0, "bubble");
    rig.settleEquips();
    rig.tick(ticksFor(bubbleArmMillis(Rarity::Common) / 1000.0) + 1);   // until it is armed
    rig.setFlags(net::InputDefend);
    rig.tick();
    rig.setFlags(0);

    double previous = std::numeric_limits<double>::infinity();
    int moving = 0;
    Vec2 at = rig.position(rig.player);
    for (int i = 0; i < 20; ++i) {
        rig.tick();
        const Vec2 now = rig.position(rig.player);
        const double step = distance(at, now);
        at = now;
        if (step < 0.05) break;
        CHECK(step < previous);
        previous = step;
        ++moving;
    }
    // Half a second of travel at 30 Hz, give or take: a handful of ticks is a
    // teleport with a tail, not a launch.
    CHECK(moving >= 8);
}

// Check that attacking throws one web and consumes its petal.
// Time O(setup + ticks * tickCost), space O(state).
TEST(attacking_throws_one_web_and_consumes_its_petal) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "web");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    rig.setFlags(net::InputAttack);
    rig.tick();
    const Entity spentWeb = rig.petals(0).front();
    const double bearing = rig.angleOf(spentWeb);

    Query<GroundEffect, Transform, Lifetime> fields{rig.world};
    CHECK_EQ(fields.count(), std::size_t(1));
    // Check each field against the expected state.
    // Callback time O(1), space O(1).
    fields.each([&](Entity, GroundEffect& field, Transform& transform, Lifetime& lifetime) {
        CHECK_EQ(field.kind, GroundEffectKind::Web);
        CHECK_NEAR(field.radius, 90.0, 1e-9);
        CHECK_NEAR(field.slowFactor, 0.5, 1e-12);
        CHECK_NEAR(lifetime.remainingSeconds, 10.0, 1e-12);
        CHECK_NEAR(angularGap((transform.position - rig.position(rig.player)).angle(), bearing),
                   0.0, 1e-6);
        CHECK_NEAR(distance(transform.position, rig.position(rig.player)),
                   rig.radiusOf(spentWeb) + 620.0, 1e-6);
    });
    CHECK(rig.world.has<Dead>(spentWeb));
    rig.tick();
    CHECK(rig.slot(0).broken);
}

// Check that defending drops pollen with discrete damage and consumes it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(defending_drops_pollen_with_discrete_damage_and_consumes_it) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "pollen", Rarity::Epic);
    rig.settleEquips();
    rig.setFlags(net::InputDefend);
    rig.tick();

    Query<GroundEffect, Lifetime> fields{rig.world};
    // Epic pollen has two independently-consumed instances, which split the
    // slot's damage between them.
    CHECK_EQ(fields.count(), std::size_t(2));
    // Check each field against the expected state.
    // Callback time O(1), space O(1).
    fields.each([&](Entity, GroundEffect& field, Lifetime& lifetime) {
        CHECK_EQ(field.kind, GroundEffectKind::Poison);
        CHECK_NEAR(field.damagePerHit, 10.0 * petalStatScale(Rarity::Epic) / 2.0, 1e-9);
        // Once per mob: the re-bite never comes round before the puff is gone.
        CHECK(field.damageIntervalMillis >= lifetime.remainingSeconds * 1000.0);
        CHECK_NEAR(lifetime.remainingSeconds, 5.0, 1e-12);
    });
    CHECK(rig.world.has<Dead>(rig.petals(0).front()));
}

// Check that uranium lays a cloud that pulses mobs and poisons its wearer.
// Time O(archetypes + fields + T), space O(S).
TEST(uranium_lays_a_cloud_that_pulses_mobs_and_poisons_its_wearer) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "uranium", Rarity::Rare);
    rig.settleEquips();

    Query<GroundEffect, Lifetime> fields{rig.world};
    // Check whether the simulation reached the expected state.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return fields.count() > 0; }, 60));
    CHECK_EQ(fields.count(), std::size_t(1));
    // Check each field against the expected state.
    // Callback time O(1), space O(1).
    fields.each([&](Entity, GroundEffect& field, Lifetime& lifetime) {
        CHECK_EQ(field.kind, GroundEffectKind::Radiation);
        CHECK_EQ(field.owner, rig.player);
        CHECK_NEAR(field.radius, 160.0, 1e-9);
        // One blow a pulse, and no drip.
        CHECK_NEAR(field.damagePerHit, 4.0 * petalStatScale(Rarity::Rare), 1e-9);
        CHECK_NEAR(field.damagePerSecond, 0.0, 1e-12);
        CHECK_NEAR(field.poisonDurationMillis, 2000.0, 1e-9);
        // The wearer is bitten at the pulse per second.
        CHECK_NEAR(field.ownerPoisonPerSecond, field.damagePerHit, 1e-9);
        CHECK_NEAR(lifetime.remainingSeconds, 1.0, 1e-12);
    });
}

// Check that a burst heal never overshoots the health bar.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_burst_heal_never_overshoots_the_health_bar) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "healer");
    rig.settleEquips();
    rig.world.get<Health>(rig.player).current = 105.0;
    rig.setFlags(net::InputDefend);
    rig.tick(60);
    CHECK_NEAR(rig.world.get<Health>(rig.player).current, 110.0, 1e-9);
}

// Check that a projectile petal fires its fan and respects its cooldown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_petal_fires_its_fan_and_respects_its_cooldown) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "peas");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    rig.tick(40);
    // Projectile timers do not advance while the ring is not attacking.
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(0));

    rig.setFlags(net::InputAttack);
    rig.tick();
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(3));
    const double nextShotAt =
        rig.world.get<PetalInstance>(rig.petals(0).front()).nextProjectileMillis;
    CHECK_NEAR(nextShotAt, rig.now + 1000.0, 1e-9);

    const double petalHeading = rig.angleOf(rig.petals(0).front());
    std::vector<double> offsets;
    Query<ProjectileTag, Motion, Projectile> shots{rig.world};
    // Collect matching shots.
    // Callback time O(1), space O(1) (amortized).
    shots.each([&](Entity, ProjectileTag&, Motion& motion, Projectile& projectile) {
        offsets.push_back(wrapAngle(motion.velocity.angle() - petalHeading));
        CHECK_NEAR(motion.velocity.length(), 800.0, 1e-6);
        CHECK_NEAR(projectile.damage, 6.0, 1e-9);
        // The petal's authored 1000, flown kPlayerShotRangeScale times as far.
        CHECK_NEAR(projectile.remainingDistance, 1000.0 * kPlayerShotRangeScale, 1e-9);
        CHECK(projectile.creditTo == rig.player);
        CHECK(projectile.owner == rig.player);
    });
    CHECK_EQ(offsets.size(), std::size_t(3));
    std::sort(offsets.begin(), offsets.end());
    // spreadAngle is the STEP between adjacent shots, and the fan is centred
    // on the petal's outward heading.
    CHECK_NEAR(offsets[0], -0.5, 1e-6);
    CHECK_NEAR(offsets[1], 0.0, 1e-6);
    CHECK_NEAR(offsets[2], 0.5, 1e-6);

    // No second volley until the cooldown is up, then exactly three more.
    rig.tick(20);
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(3));
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) > 3; }));
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(6));
}

// Check that a projectile petal keeps its full fan width when shot count changes.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_petal_keeps_its_full_fan_width_when_shot_count_changes) {
    if (!contentLoaded()) return;
    for (Rarity rarity : {Rarity::Common, Rarity::Admin}) {
        Rig rig;
        rig.equip(0, "fan", rarity);
        rig.freezeRing();
        rig.settleEquips();
        rig.settleRing();
        rig.setFlags(net::InputAttack);
        rig.tick();
        const auto petals = rig.petals(0);
        CHECK_EQ(petals.size(), std::size_t(1));
        if (petals.empty()) return;
        const double heading = rig.angleOf(petals.front());
        std::vector<double> offsets;
        Query<ProjectileTag, Motion> shots{rig.world};
        // Collect matching shots.
        // Callback time O(1), space O(1) (amortized).
        shots.each([&](Entity, ProjectileTag&, Motion& motion) {
            offsets.push_back(wrapAngle(motion.velocity.angle() - heading));
        });
        CHECK_EQ(offsets.size(), rarity == Rarity::Admin ? std::size_t(32) : std::size_t(64));
        if (offsets.empty()) return;
        const auto [first, last] = std::minmax_element(offsets.begin(), offsets.end());
        CHECK_NEAR(*first, -kPi / 24.0, 1e-6);
        CHECK_NEAR(*last, kPi / 24.0, 1e-6);
    }
}

// Check that a defend only projectile petal fires on attack and on defend.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_defend_only_projectile_petal_fires_on_attack_and_on_defend) {
    // The shipped peas and grapes: defend-only keeps them in on attack, and
    // either input fires them. Behind the defend-only action gate they once
    // needed defend AND attack at once, which the input cannot say.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "pod");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    CHECK_EQ(rig.petals(0).size(), std::size_t(4));

    rig.setFlags(net::InputAttack);
    rig.tick();
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(4));

    // Defending alone fires them too.
    Rig held;
    held.equip(0, "pod");
    held.freezeRing();
    held.settleEquips();
    held.settleRing();
    held.setFlags(net::InputDefend);
    held.tick();
    CHECK_EQ(held.countOf(net::EntityKind::Projectile), std::size_t(4));

    // Idle fires nothing.
    Rig idle;
    idle.equip(0, "pod");
    idle.freezeRing();
    idle.settleEquips();
    idle.settleRing();
    idle.tick(40);
    CHECK_EQ(idle.countOf(net::EntityKind::Projectile), std::size_t(0));
}

// Check that an ordinary projectile petal does not fire on defend.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_ordinary_projectile_petal_does_not_fire_on_defend) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "peas");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    rig.setFlags(net::InputDefend);
    rig.tick(40);
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(0));
}

// Check that each grain of a clump fires along its own facing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(each_grain_of_a_clump_fires_along_its_own_facing) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "peaclump");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    rig.setFlags(net::InputAttack);
    rig.tick();

    // Four grains on one ring place, so the volley is four shots -- and the
    // point of the test is that they leave in four DIFFERENT directions,
    // spaced a quarter turn apart around the clump, rather than stacking on
    // the slot's shared bearing.
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(4));
    const double slotBearing = rig.world.get<Transform>(rig.petals(0).front()).angle;
    std::vector<double> offsets;
    Query<ProjectileTag, Motion> shots{rig.world};
    // Collect matching shots.
    // Callback time O(1), space O(1) (amortized).
    shots.each([&](Entity, ProjectileTag&, Motion& motion) {
        offsets.push_back(wrapAngle(motion.velocity.angle() - slotBearing));
    });
    CHECK_EQ(offsets.size(), std::size_t(4));
    std::sort(offsets.begin(), offsets.end());
    CHECK_NEAR(offsets[0], -kTau * 0.25, 1e-6);
    CHECK_NEAR(offsets[1], 0.0, 1e-6);
    CHECK_NEAR(offsets[2], kTau * 0.25, 1e-6);
    CHECK_NEAR(std::abs(offsets[3]), kTau * 0.5, 1e-6);
}

// Check that firing a volley spends the petal and pays its reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(firing_a_volley_spends_the_petal_and_pays_its_reload) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "peas");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));

    rig.setFlags(net::InputAttack);
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) == 3; }));

    // The shot IS the petal leaving the ring: the instance that fired is spent,
    // and the slot serves the reload a mob-killed petal would have served.
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    CHECK(rig.slot(0).broken);

    // Attack is still held, so the reload -- not the shot timer -- is what
    // paces the volleys: the slot comes back and spends itself again.
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }, 400));
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return rig.slot(0).broken; }, 400));
}

// Check that each grain of a clump is spent by its own shot.
// Time O(setup + ticks * tickCost), space O(state).
TEST(each_grain_of_a_clump_is_spent_by_its_own_shot) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "peaclump");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(4));

    rig.setFlags(net::InputAttack);
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) == 4; }));
    rig.tick();
    // Four grains, four shots, four spent grains -- each on its own per-instance
    // timer rather than on a slot-wide one.
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    // They serve that timer: a grain does not come straight back into another
    // volley the tick after it fired.
    rig.tick(10);
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(4));
    // Check whether the expected petals are present.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petals(0).size() == 4; }, 400));
}

// Check that a projectile petal with no health pool still pays its reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_petal_with_no_health_pool_still_pays_its_reload) {
    if (!contentLoaded()) return;
    Rig rig;
    // An unbreakable emitter has no break path to fall through, so its reload
    // is stamped by the shot itself. Without that it would be respawned into
    // another volley on the very next tick.
    rig.equip(0, "emitter");
    rig.settleEquips();
    rig.setFlags(net::InputAttack);
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) == 2; }));

    // Nothing else would take an unbreakable petal off the ring, so the shot
    // marks it Dead -- which the server reaps at the end of this tick, as it
    // does the spent web above -- and stamps the slot itself.
    const std::vector<Entity> spent = rig.petals(0);
    CHECK_EQ(spent.size(), std::size_t(1));
    CHECK(rig.world.has<Dead>(spent.front()));
    CHECK(rig.slot(0).broken);

    // Ten more ticks of held attack, and still exactly the one volley: without
    // the stamp the slot would respawn straight into the next one.
    rig.tick(10);
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(2));
}

// Check that a projectile petal that breaks stops firing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_projectile_petal_that_breaks_stops_firing) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "peas");
    rig.setFlags(net::InputAttack);
    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) == 3; }));
    rig.damage(rig.petals(0).front(), 5.0);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(0));
    rig.tick(ticksFor(20 / 30.0));
    CHECK_EQ(rig.countOf(net::EntityKind::Projectile), std::size_t(3));
}

// Check that summons outlive the egg that broke under them.
// Time O(setup + ticks * tickCost), space O(state).
TEST(summons_outlive_the_egg_that_broke_under_them) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));

    Query<Pet> pets{rig.world};
    std::vector<Entity> summoned = pets.collect();
    CHECK_EQ(summoned.size(), std::size_t(2));
    for (const Entity pet : summoned) {
        CHECK(rig.world.get<Pet>(pet).owner == rig.player);
        CHECK_EQ(int(rig.world.get<Pet>(pet).slot), 0);
        CHECK(rig.world.has<MobTag>(pet));
        // Fights for the player, and is worth nothing to whoever kills it.
        CHECK(rig.world.get<Faction>(pet).team == Team::Players);
        CHECK(!rig.world.has<Bounty>(pet));
    }

    // No runaway summoning: the cap holds tick after tick.
    rig.tick(100);
    CHECK_EQ(rig.petCount(), std::size_t(2));

    // The hatch broke the egg (eggBreaksOnHatch); back on the ring it finds
    // its squad out and hatches nothing.
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken && !rig.petals(0).empty(); }));
    CHECK_EQ(rig.petCount(), std::size_t(2));
    rig.damage(rig.petals(0).front(), 4.0);
    rig.tick();
    CHECK(rig.slot(0).broken);
    // The squad STAYS. A pet is despawned only when the slot's petal actually
    // changes, when a duplicate replaces it, or when it gets lost (too far or
    // trapped) -- never by the egg breaking in combat -- and the
    // reload then finds the pets still out and hatches nothing.
    CHECK_EQ(rig.petCount(), std::size_t(2));
    // Not killed either: no corpse is left for the reaper to award.
    Query<Dead> dead{rig.world};
    CHECK_EQ(dead.count(), std::size_t(0));

    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));
    rig.tick(5);
    CHECK_EQ(rig.petCount(), std::size_t(2));
}

// Check that a pet killed in the field is resummoned.
// Time O(pets + T), space O(pets + S).
TEST(an_egg_breaks_into_its_reload_when_it_hatches) {
    if (!contentLoaded()) return;
    // User's rule, 2026-12-15: the hatch uses the egg up. It reloads while the
    // pets are out, and the pets stay.
    Rig rig;
    rig.equip(0, "summoner");
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK(rig.petals(0).empty());
    CHECK_EQ(rig.petCount(), std::size_t(2));
    // Back on the ring with its squad still out: nothing more hatches, and it
    // stays whole.
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken && !rig.petals(0).empty(); }));
    rig.tick(10);
    CHECK(!rig.slot(0).broken);
    CHECK_EQ(rig.petCount(), std::size_t(2));
}

TEST(only_the_strongest_powder_counts) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(1, "powder", Rarity::Rare);
    rig.tick();
    const double one = rig.modifiers().speedScale;
    CHECK(one > 1.0);
    rig.equip(0, "powder");
    rig.equip(2, "powder");
    rig.tick();
    CHECK_NEAR(rig.modifiers().speedScale, one, 1e-12);
}

TEST(stardust_adds_its_bonus_to_other_stardust_and_the_strongest_powder) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "stardust");
    rig.tick();
    const double bonus = rig.modifiers().speedScale - 1.0;
    CHECK(bonus > 0.0);
    rig.equip(2, "stardust");
    rig.tick();
    CHECK_NEAR(rig.modifiers().speedScale, 1.0 + 2 * bonus, 1e-12);

    rig.equip(1, "powder", Rarity::Rare);
    rig.equip(3, "powder");
    rig.tick();
    const double powder =
        fixture().registry.petalStats(petalId("powder"), Rarity::Rare).modifiers.speed;
    CHECK_NEAR(rig.modifiers().speedScale, powder + 2 * bonus, 1e-12);
    rig.unequip(0);
    rig.tick();
    CHECK_NEAR(rig.modifiers().speedScale, powder + bonus, 1e-12);
}

TEST(every_apex_stardust_adds_the_same_distance_per_tick) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.withMovement();
    rig.setMove(0);
    const double stride = kPlayerMaxSpeed * net::kTickSeconds;
    const double apex =
        fixture().registry.petalStats(petalId("stardust"), Rarity::Apex).modifiers.speed;
    for (int slot = 0; slot < kLoadoutActiveSlots; ++slot) {
        rig.equip(slot, "stardust", Rarity::Apex);
        // Start each run away from the map edge and let the velocity settle.
        rig.world.get<Transform>(rig.player).position = {1000.0, 1000.0};
        rig.tick(60);
        const double start = rig.position(rig.player).x;
        rig.tick();
        const double travel = rig.position(rig.player).x - start;
        const double expected = 1.0 + (slot + 1) * (apex - 1.0);
        CHECK_NEAR(rig.modifiers().speedScale, expected, 1e-12);
        CHECK_NEAR(travel, stride * expected, 1e-6);
        CHECK(travel <= kMinSubstepLength * kMaxSubstepCount);
    }
    for (int slot = 0; slot < kLoadoutActiveSlots; ++slot) rig.unequip(slot);
    rig.tick(60);
    CHECK(!rig.modifiers().hasStardust);
    CHECK_NEAR(rig.world.get<Motion>(rig.player).velocity.length(), kPlayerMaxSpeed, 1e-5);
}

TEST(admin_stardust_bonuses_add_even_above_the_admin_speed_limit) {
    if (!contentLoaded()) return;
    Rig rig;
    const double bonus =
        fixture().registry.petalStats(petalId("stardust"), Rarity::Admin).modifiers.speed - 1.0;
    double previous = 1.0;
    for (int slot = 0; slot < kLoadoutActiveSlots; ++slot) {
        rig.equip(slot, "stardust", Rarity::Admin);
        rig.tick();
        CHECK_NEAR(rig.modifiers().speedScale, 1.0 + (slot + 1) * bonus, 1e-10);
        const double speed = playerSpeedScale(rig.modifiers());
        CHECK(speed > previous);
        CHECK(speed * kPlayerMaxSpeed * net::kTickSeconds <= kMinSubstepLength * kMaxSubstepCount);
        previous = speed;
    }
}

TEST(a_pet_killed_in_the_field_is_resummoned) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));

    Query<Pet> pets{rig.world};
    const Entity victim = pets.collect().front();
    rig.world.destroy(victim);
    CHECK_EQ(rig.petCount(), std::size_t(1));

    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));
}

// Check that a sandstorm pet is never retired for distance.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_sandstorm_pet_is_never_retired_for_distance) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));

    // The retire pass reads the pet's brain, not its config, so the fixture's
    // critters can stand in for a stick's storms.
    Query<Pet> pets{rig.world};
    const Vec2 far = rig.position(rig.player) + Vec2{kViewportWidth * 4.0, 0.0};
    for (const Entity pet : pets.collect()) {
        rig.world.get<MobAi>(pet).kind = AiKind::Sandstorm;
        rig.world.get<Transform>(pet).position = far;
    }

    rig.tick(100);
    // Kept, and the egg was not charged a reload for them: the leash in the
    // mob AI is what brings a storm back now.
    CHECK_EQ(rig.petCount(), std::size_t(2));
    CHECK(!rig.slot(0).broken);
}

// Check that a pet way too far from its owner is retired and its egg reloads.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_way_too_far_from_its_owner_is_retired_and_its_egg_reloads) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));

    Query<Pet> pets{rig.world};
    const Entity lost = pets.collect().front();
    rig.world.get<Transform>(lost).position =
        rig.position(rig.player) + Vec2{kPetRecallDistance + 10.0, 0.0};
    rig.tick();
    CHECK_EQ(rig.petCount(), std::size_t(1));
    CHECK(rig.slot(0).broken);
    // Destroyed, not killed: nothing for the reaper to award.
    Query<Dead> dead{rig.world};
    CHECK_EQ(dead.count(), std::size_t(0));
    // The reload hatches a whole fresh squad.
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2 && !rig.slot(0).broken; }));
}

// Check that a pet just inside the recall distance is kept.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pet_just_inside_the_recall_distance_is_kept) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));
    // The hatch broke the egg; it is back before the pets are moved.
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));

    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        rig.world.get<Transform>(pet).position =
            rig.position(rig.player) + Vec2{kPetRecallDistance - 10.0, 0.0};
    }
    rig.tick(10);
    CHECK_EQ(rig.petCount(), std::size_t(2));
    CHECK(!rig.slot(0).broken);
}

// Check that a trapped pet is retired and its egg reloads.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_trapped_pet_is_retired_and_its_egg_reloads) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));

    Query<Pet> pets{rig.world};
    rig.world.get<MobAi>(pets.collect().front()).petRecall = true;
    rig.tick();
    CHECK_EQ(rig.petCount(), std::size_t(1));
    CHECK(rig.slot(0).broken);
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2 && !rig.slot(0).broken; }));
}

// Check that a summoned ring mob wears its seeds on its owners side.
// Time O(slots + pets + T), space O(pets + S).
TEST(a_summoned_ring_mob_wears_its_seeds_on_its_owners_side) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "puffball_egg");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 1; }));

    Query<Pet> pets{rig.world};
    const Entity pet = pets.collect().front();
    CHECK(rig.world.has<MobPetalRing>(pet));
    const MobPetalRing& ring = rig.world.get<MobPetalRing>(pet);
    CHECK_EQ(ring.seats.size(), std::size_t(4));
    for (const Entity seed : ring.seats) {
        CHECK(rig.world.isAlive(seed));
        CHECK(rig.world.has<MobRingPetal>(seed));
        CHECK(rig.world.get<MobRingPetal>(seed).mob == pet);
        // Its owner's side, so the seeds cut wild mobs and never the flower.
        CHECK(rig.world.get<Faction>(seed).team == Team::Players);
    }
}

// Check that a summoned centipede arrives whole and leaves whole.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_summoned_centipede_arrives_whole_and_leaves_whole) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "centipede_egg");
    const std::size_t whole = 1 + static_cast<std::size_t>(kCentipedeSegmentCount);
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == whole; }));

    const std::uint16_t head = fixture().registry.mobIndex("centipede");
    const std::uint16_t body = fixture().registry.mobIndex("centipede_body");
    Entity headEntity = NULL_ENTITY;
    int segments = 0;
    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        CHECK(rig.world.get<Pet>(pet).owner == rig.player);
        CHECK(rig.world.has<BodySegment>(pet));
        const std::uint16_t type = rig.world.get<MobType>(pet).configIndex;
        if (type == head) {
            headEntity = pet;
        } else {
            CHECK_EQ(type, body);
            ++segments;
        }
    }
    CHECK(headEntity != NULL_ENTITY);
    CHECK_EQ(segments, kCentipedeSegmentCount);
    // One linked animal: walking back from the head reaches every segment.
    int walked = 0;
    for (Entity at = rig.world.get<BodySegment>(headEntity).behind; at != NULL_ENTITY;
         at = rig.world.get<BodySegment>(at).behind) {
        CHECK(rig.world.get<BodySegment>(at).chainHead == headEntity);
        ++walked;
    }
    CHECK_EQ(walked, kCentipedeSegmentCount);
    // And a body counts toward nothing: the egg's squad is one centipede.
    rig.tick(30);
    CHECK_EQ(rig.petCount(), whole);

    rig.unequip(0);
    rig.tick();
    CHECK_EQ(rig.petCount(), std::size_t(0));
}

// Check that a summoned queen hatches her minions as her owners timed pets.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_summoned_queen_hatches_her_minions_as_her_owners_timed_pets) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "matriarch_egg");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() >= 2; }));

    const std::uint16_t critter = fixture().registry.mobIndex("critter");
    std::size_t minions = 0;
    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        if (rig.world.get<MobType>(pet).configIndex != critter) continue;
        ++minions;
        CHECK(rig.world.get<Pet>(pet).owner == rig.player);
        CHECK(rig.world.get<Pet>(pet).expiresAtMillis > 0.0);
        CHECK(rig.world.get<Faction>(pet).team == Team::Players);
        CHECK(!rig.world.has<Bounty>(pet));
    }
    CHECK(minions >= 1);

    // Up to her maxAlive and no further, however long she stands there.
    std::size_t most = 0;
    for (int i = 0; i < 300; ++i) {
        rig.tick();
        std::size_t live = 0;
        for (const Entity pet : pets.collect()) {
            if (rig.world.get<MobType>(pet).configIndex == critter) ++live;
        }
        most = std::max(most, live);
    }
    CHECK_EQ(most, std::size_t(3));
}

// Get the number of timed pets.
// Time O(entities), space O(1).
std::size_t timedPetCount(World& world) {
    std::size_t n = 0;
    Query<Pet> query{world};
    // Count matching entities.
    // Callback time O(1), space O(1).
    query.each([&](Entity, Pet& pet) {
        if (pet.expiresAtMillis > 0.0) ++n;
    });
    return n;
}

// Check that a timed summoner hatches one per reload until the mana runs out.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_timed_summoner_hatches_one_per_reload_until_the_mana_runs_out) {
    if (!contentLoaded()) return;
    Rig rig;
    // 100 mana and nothing refilling it: five storms' worth, and no sixth.
    rig.equip(0, "vessel");
    rig.equip(1, "stormcaller");
    rig.settleEquips();
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 1; }));
    // No squad cap: the next reload hatches another beside the first.
    const double first = rig.now;
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }, 40));
    CHECK_NEAR(rig.now - first, 1000.0, net::kTickMillis * 1.5);
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 5; }));
    CHECK(rig.world.get<ManaPool>(rig.player).current < 20.0);
    rig.tick(90);
    CHECK_EQ(rig.petCount(), std::size_t(5));
    CHECK_EQ(timedPetCount(rig.world), std::size_t(5));

    // Each runs out twenty seconds after it was hatched, uncharged to the
    // petal, and is not killed doing so.
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() < 5; }, 30 * 20));
    CHECK_NEAR(rig.now - first, 20000.0, net::kTickMillis * 1.5);
    CHECK(!rig.slot(1).broken);
    Query<Dead> dead{rig.world};
    CHECK_EQ(dead.count(), std::size_t(0));
    // Check whether all pets are gone.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 0; }, 30 * 10));
}

// Check that every copy of a timed summoner summons.
// Time O(setup + ticks * tickCost), space O(state).
TEST(every_copy_of_a_timed_summoner_summons) {
    if (!contentLoaded()) return;
    Rig rig;
    // Three stormcallers on the bar, one storm from each a second.
    rig.equip(0, "vessel");
    rig.equip(1, "stormcaller");
    rig.equip(2, "stormcaller");
    rig.equip(3, "stormcaller");
    rig.settleEquips();
    // Mana is not what this is about.
    const auto topUp = [&] {
        if (ManaPool* pool = rig.world.tryGet<ManaPool>(rig.player)) pool->current = pool->max;
    };
    CHECK(rig.tickUntil([&] { topUp(); return rig.petCount() >= 3; }, 40));
    std::array<int, 4> from{};
    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        const Pet& tag = rig.world.get<Pet>(pet);
        if (tag.slot < from.size()) ++from[tag.slot];
        // petsFight: marked for pet fights as an egg's are.
        CHECK(tag.fromEgg);
    }
    CHECK_EQ(from[1], 1);
    CHECK_EQ(from[2], 1);
    CHECK_EQ(from[3], 1);
    // And never past the pet cap, however long they are left to it.
    for (int i = 0; i < 15 * net::kTicksPerSecond; ++i) {
        topUp();
        rig.tick();
    }
    CHECK_EQ(rig.petCount(), std::size_t(30));
}

// Check that a timed summons price doubles per tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_timed_summons_price_doubles_per_tier) {
    if (!contentLoaded()) return;
    Rig rig;
    // A rare stormcaller costs 80 a storm: one from a 100-mana pool.
    rig.equip(0, "vessel");
    rig.equip(1, "stormcaller", Rarity::Rare);
    rig.settleEquips();
    CHECK_NEAR(fixture().registry.petalStats(petalId("stormcaller"), Rarity::Rare).petManaCost,
               80.0, 1e-9);
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 1; }));
    rig.tick(150);
    CHECK_EQ(rig.petCount(), std::size_t(1));
}

// Check that a squad of the same mob neither counts nor recalls timed summons.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_squad_of_the_same_mob_neither_counts_nor_recalls_timed_summons) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "vessel");
    rig.equip(1, "stormcaller");
    rig.settleEquips();
    // Check the expected world.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return timedPetCount(rig.world) == 3; }));
    // The summoner hatches critters too. Its squad of two comes out whole
    // beside the storms, and replacing it does not take them back.
    rig.equip(2, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes + entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() - timedPetCount(rig.world) == 2; }));
    CHECK(timedPetCount(rig.world) >= 3);
    rig.unequip(2);
    rig.tick();
    CHECK_EQ(rig.petCount(), timedPetCount(rig.world));
    CHECK(timedPetCount(rig.world) >= 3);
}

/// What a rolled petal has out, leaving out what a summoned queen has brought.
/// Get the rolled squad.
/// Time O(pets), space O(pets) (amortized).
std::vector<Entity> rolledSquad(Rig& rig) {
    std::vector<Entity> squad;
    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        if (!(rig.world.get<Pet>(pet).expiresAtMillis > 0.0)) squad.push_back(pet);
    }
    return squad;
}

// Check that a rolled summon hatches one to three fighters of their own mobs.
// Time O(entities + items log items + T), space O(entities + log items + S) (amortized).
TEST(a_rolled_summon_hatches_one_to_three_fighters_of_their_own_mobs) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wand");
    int smallest = 64;
    int largest = 0;
    std::vector<std::uint16_t> seen;
    for (int roll = 0; roll < 60; ++roll) {
        // Check whether the expected squad has formed.
        // Callback time O(pets), space O(pets).
        CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }));
        const std::vector<Entity> squad = rolledSquad(rig);
        smallest = std::min(smallest, static_cast<int>(squad.size()));
        largest = std::max(largest, static_cast<int>(squad.size()));
        for (const Entity pet : squad) {
            CHECK(rig.world.get<Pet>(pet).owner == rig.player);
            CHECK_EQ(int(rig.world.get<Pet>(pet).slot), 0);
            CHECK(rig.world.get<Faction>(pet).team == Team::Players);
            const std::uint16_t mob = rig.world.get<MobType>(pet).configIndex;
            // Nothing that would stand there, and nothing with no egg to drop.
            CHECK(fixture().registry.mobStats(mob, Rarity::Common).ai != AiKind::Passive);
            CHECK(fixture().registry.mob(mob).id != "unegged");
            seen.push_back(mob);
            rig.world.destroy(pet);
        }
    }
    CHECK_EQ(smallest, 1);
    CHECK_EQ(largest, 3);
    std::sort(seen.begin(), seen.end());
    seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
    CHECK(seen.size() > 1);
}

// Check that a rolled squad is held until the last of it is gone.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_rolled_squad_is_held_until_the_last_of_it_is_gone) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wand");
    // Rolled over until a squad of more than one comes up.
    std::vector<Entity> squad;
    for (int roll = 0; roll < 60 && squad.size() < 2; ++roll) {
        // Check whether the expected squad has formed.
        // Callback time O(pets), space O(pets).
        CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }));
        squad = rolledSquad(rig);
        if (squad.size() < 2) rig.world.destroy(squad.front());
    }
    CHECK(squad.size() >= 2);

    const Entity survivor = squad.front();
    for (std::size_t i = 1; i < squad.size(); ++i) rig.world.destroy(squad[i]);
    // Three reloads go by and nothing is topped up or swapped out.
    rig.tick(90);
    CHECK_EQ(rolledSquad(rig).size(), std::size_t(1));
    CHECK(rolledSquad(rig).front() == survivor);

    rig.world.destroy(survivor);
    // Check whether the expected squad has formed.
    // Callback time O(pets), space O(pets).
    CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }, 40));
}

// Check that a rolled squad goes when its petal comes off.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_rolled_squad_goes_when_its_petal_comes_off) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wand");
    // Check whether the expected squad has formed.
    // Callback time O(pets), space O(pets).
    CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }));
    rig.unequip(0);
    rig.tick();
    CHECK_EQ(rig.petCount(), std::size_t(0));
    Query<Dead> dead{rig.world};
    CHECK_EQ(dead.count(), std::size_t(0));
}

// Check that a rolled pet that gets lost charges its petal and is rolled again.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_rolled_pet_that_gets_lost_charges_its_petal_and_is_rolled_again) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wand");
    // Check whether the expected squad has formed.
    // Callback time O(pets), space O(pets).
    CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }));
    // Whatever was rolled, it is this wand's to answer for.
    for (const Entity pet : rolledSquad(rig)) {
        rig.world.get<Transform>(pet).position =
            rig.position(rig.player) + Vec2{kPetRecallDistance * 2.0, 0.0};
    }
    rig.tick();
    CHECK(rolledSquad(rig).empty());
    CHECK(rig.slot(0).broken);
    // Check whether the expected squad has formed.
    // Callback time O(pets), space O(pets).
    CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }));
    CHECK(!rig.slot(0).broken);
}

// Check that a rolled squad pays for every pet it rolls and waits when it cannot.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_rolled_squad_pays_for_every_pet_it_rolls_and_waits_when_it_cannot) {
    if (!contentLoaded()) return;
    Rig rig;
    // 100 mana and nothing refilling it.
    rig.equip(0, "vessel");
    rig.equip(1, "manawand");
    rig.settleEquips();
    // Get the mana.
    // Callback time O(1), space O(1).
    const auto mana = [&] { return rig.world.get<ManaPool>(rig.player).current; };
    double spent = 0.0;
    int squads = 0;
    // Each squad costs 20 a pet: what left the pool is 20 times what came out.
    while (mana() >= 60.0 && squads < 10) {
        const double before = mana();
        // Check whether the expected squad has formed.
        // Callback time O(pets), space O(pets).
        CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }));
        const std::vector<Entity> squad = rolledSquad(rig);
        CHECK(squad.size() >= 1 && squad.size() <= 3);
        CHECK_NEAR(before - mana(), 20.0 * static_cast<double>(squad.size()), 1e-6);
        spent += before - mana();
        ++squads;
        for (const Entity pet : squad) rig.world.destroy(pet);
    }
    CHECK(squads >= 1);
    // Drained: below one pet's price, nothing is summoned and nothing taken.
    rig.world.get<ManaPool>(rig.player).current = 10.0;
    rig.tick(90);
    CHECK(rolledSquad(rig).empty());
    CHECK_NEAR(mana(), 10.0, 1e-6);
    // Paid up, the roll it was waiting on comes out.
    rig.world.get<ManaPool>(rig.player).current = 100.0;
    // Check whether the expected squad has formed.
    // Callback time O(pets), space O(pets).
    CHECK(rig.tickUntil([&] { return !rolledSquad(rig).empty(); }, 40));
    CHECK_NEAR(100.0 - mana(), 20.0 * static_cast<double>(rolledSquad(rig).size()), 1e-6);
}

// Check that a timed rolled summon stacks a roll per reload and pays for each.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_timed_rolled_summon_stacks_a_roll_per_reload_and_pays_for_each) {
    if (!contentLoaded()) return;
    Rig rig;
    // 100 mana and nothing refilling it: five rolls' worth, and no sixth.
    rig.equip(0, "vessel");
    rig.equip(1, "stormwand");
    rig.settleEquips();
    // Get the rolls paid.
    // Callback time O(1), space O(1).
    const auto rollsPaid = [&] {
        return static_cast<int>(std::lround((100.0 - rig.world.get<ManaPool>(rig.player).current) / 20.0));
    };
    // Check whether the simulation reached the expected state.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return timedPetCount(rig.world) > 0; }));
    CHECK_EQ(rollsPaid(), 1);
    const std::size_t first = rig.petCount();
    CHECK(first >= 1 && first <= 3);
    // Check the expected rolls paid.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return rollsPaid() == 2; }, 40));
    CHECK(rig.petCount() > first);
    CHECK(rig.petCount() <= 6);
}

// Check that eggs of one type stack a squad each.
// Time O(setup + ticks * tickCost), space O(state).
TEST(eggs_of_one_type_stack_a_squad_each) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    rig.equip(1, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 4; }));
    rig.tick(60);
    CHECK_EQ(rig.petCount(), std::size_t(4));
    int fromFirst = 0;
    int fromSecond = 0;
    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        const int slot = rig.world.get<Pet>(pet).slot;
        if (slot == 0) ++fromFirst;
        if (slot == 1) ++fromSecond;
    }
    CHECK_EQ(fromFirst, 2);
    CHECK_EQ(fromSecond, 2);

    // Losing one of the second egg's pair rebuilds that pair alone, and leaves
    // the first egg's squad standing.
    std::vector<Entity> first;
    for (const Entity pet : pets.collect()) {
        if (rig.world.get<Pet>(pet).slot == 0) first.push_back(pet);
    }
    for (const Entity pet : pets.collect()) {
        if (rig.world.get<Pet>(pet).slot == 1) {
            rig.world.destroy(pet);
            break;
        }
    }
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 4; }));
    for (const Entity pet : first) CHECK(rig.world.isAlive(pet));

    // Unequipping one egg takes back its own pair only.
    rig.unequip(1);
    rig.tick();
    CHECK_EQ(rig.petCount(), std::size_t(2));
    for (const Entity pet : first) CHECK(rig.world.isAlive(pet));
}

// Check that a lost pet reloads the egg that hatched it and no other.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_lost_pet_reloads_the_egg_that_hatched_it_and_no_other) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    rig.equip(1, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 4; }));
    // Both eggs broke on the hatch; wait for them to be back.
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken && !rig.slot(1).broken; }));

    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        if (rig.world.get<Pet>(pet).slot == 1) {
            rig.world.get<MobAi>(pet).petRecall = true;
            break;
        }
    }
    rig.tick();
    CHECK(!rig.slot(0).broken);
    CHECK(rig.slot(1).broken);
}

// Check that a row of eggs stops at thirty pets.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_row_of_eggs_stops_at_thirty_pets) {
    if (!contentLoaded()) return;
    Rig rig;
    // Two from a common egg, then six an apex egg: 2 + 6 * 4 = 26 leaves the
    // next apex egg room for four of its six, and the rest none.
    rig.equip(0, "summoner");
    for (int i = 1; i < kLoadoutActiveSlots; ++i) rig.equip(i, "summoner", Rarity::Apex);
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 30; }));
    // And it holds there: the same thirty, not a squad cut short by the cap
    // being recalled and re-hatched every tick.
    Query<Pet> pets{rig.world};
    const std::vector<Entity> before = pets.collect();
    rig.tick(100);
    CHECK_EQ(rig.petCount(), std::size_t(30));
    for (const Entity pet : before) CHECK(rig.world.isAlive(pet));
}

// Check that unequipping a summoner recalls its pets.
// Time O(setup + ticks * tickCost), space O(state).
TEST(unequipping_a_summoner_recalls_its_pets) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));
    rig.unequip(0);
    rig.tick();
    CHECK_EQ(rig.petCount(), std::size_t(0));
}

// Check that a summoning shot brings one summon per landing up to its cap.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_summoning_shot_brings_one_summon_per_landing_up_to_its_cap) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(2, "saucer");
    rig.settleEquips();
    // Sitting on the ring hatches nothing: it is not an egg.
    CHECK_EQ(rig.petCount(), std::size_t(0));

    const std::uint16_t saucer = petalId("saucer");
    // Resolve the shots that landed during the test.
    // Callback time O(T), space O(S) (including landShots() and fixture()).
    const auto land = [&](Vec2 at) {
        rig.system.landShots(rig.world, fixture().registry,
                             {ShotLanding{rig.player, 2, saucer, Rarity::Common,
                                          Realm::Overworld, at}},
                             nullptr);
    };
    // Get the summons.
    // Callback time O(items), space O(items).
    const auto summons = [&] { return rig.world.get<PetalSlotState>(rig.player).shotSummons; };

    const Vec2 spots[] = {{1500, 1000}, {1000, 1500}, {500, 1000}};
    for (const Vec2 at : spots) land(at);
    CHECK_EQ(rig.petCount(), std::size_t(3));
    const std::vector<Entity> placed = summons();
    CHECK_EQ(placed.size(), std::size_t(3));
    if (placed.size() != 3) return;
    for (std::size_t i = 0; i < placed.size(); ++i) {
        const Entity pet = placed[i];
        CHECK_EQ(rig.world.get<MobType>(pet).configIndex, fixture().registry.mobIndex("critter"));
        CHECK_EQ(rig.world.get<Pet>(pet).owner, rig.player);
        CHECK_EQ(static_cast<int>(rig.world.get<Pet>(pet).slot), 2);
        // Where the shot landed, give or take the spread a squad lands with.
        const double spread = rig.world.get<Body>(pet).radius * 2.0 + kPlayerBaseRadius;
        CHECK(distance(rig.position(pet), spots[i]) <= spread + 1e-9);
    }

    // At the cap a landing moves the oldest there instead, and makes it the
    // newest: the next landing moves the one after it.
    land({1200, 1200});
    CHECK_EQ(rig.petCount(), std::size_t(3));
    CHECK_NEAR(rig.position(placed[0]).x, 1200.0, 1e-9);
    CHECK_NEAR(rig.position(placed[0]).y, 1200.0, 1e-9);
    CHECK_EQ(summons().back(), placed[0]);
    land({800, 800});
    CHECK_NEAR(rig.position(placed[1]).x, 800.0, 1e-9);
    CHECK_NEAR(rig.position(placed[1]).y, 800.0, 1e-9);
    CHECK_NEAR(rig.position(placed[0]).x, 1200.0, 1e-9);

    // A summon killed in the field frees its place for the next landing.
    rig.world.add<Dead>(placed[2]);
    rig.reap();
    land({1000, 600});
    CHECK_EQ(rig.petCount(), std::size_t(3));
    CHECK(rig.world.isAlive(placed[0]));
    CHECK(rig.world.isAlive(placed[1]));

    // The ring leaves them be while the petal stays on, and recalls them
    // with it.
    rig.tick(30);
    CHECK_EQ(rig.petCount(), std::size_t(3));
    rig.unequip(2);
    rig.tick();
    CHECK_EQ(rig.petCount(), std::size_t(0));
}

// Check that a summoning shot landing after its petal came off summons nothing.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_summoning_shot_landing_after_its_petal_came_off_summons_nothing) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(2, "basic");
    rig.settleEquips();
    // In flight when the saucer was swapped out for the basic.
    rig.system.landShots(rig.world, fixture().registry,
                         {ShotLanding{rig.player, 2, petalId("saucer"), Rarity::Common,
                                      Realm::Overworld, {1500, 1000}}},
                         nullptr);
    CHECK_EQ(rig.petCount(), std::size_t(0));
}

// Check that a pet is smaller than the wild mob of its tier.
// Time O(pets + T), space O(pets + S).
TEST(a_pet_is_smaller_than_the_wild_mob_of_its_tier) {
    if (!contentLoaded()) return;
    const ContentRegistry& content = fixture().registry;
    const std::uint16_t critter = content.mobIndex("critter");
    // Sized on the old, smaller mob ladder (kPetSizeScale), then the pet
    // ramp: the old size at common, a third of it by eternal.
    for (const Rarity rarity : {Rarity::Common, Rarity::Epic, Rarity::Eternal}) {
        Rig rig;
        rig.equip(0, "summoner", rarity);
        // Check whether the expected number of pets is present.
        // Callback time O(archetypes), space O(1).
        CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));
        const std::size_t tier = static_cast<std::size_t>(ladderIndex(rarity));
        const double wild = content.mobStats(critter, rarity).radius;
        const double old = wild * kPetSizeScale[tier] / kMobSizeScale[tier];
        const double expected = old * mobSizeRamp(rarity, 1.0 / 3.0);
        if (rarity != Rarity::Common) { CHECK(expected < wild); }
        Query<Pet> pets{rig.world};
        for (const Entity pet : pets.collect()) {
            CHECK_NEAR(rig.world.get<Body>(pet).radius, expected, 1e-9);
        }
    }
}

// Check that a pet climbs the petal ladder not the mob one.
// Time O(pets + T), space O(pets + S).
TEST(a_pet_climbs_the_petal_ladder_not_the_mob_one) {
    if (!contentLoaded()) return;
    const ContentRegistry& content = fixture().registry;
    const std::uint16_t critter = content.mobIndex("critter");
    const MobConfig& config = content.mob(critter);
    // The egg's tier is the pet's tier, and a tier of egg is worth what a tier
    // of any other petal is: 3x, health and damage alike. Eternal is the top a
    // pet reaches, and where the wild ladder is furthest from it.
    for (const Rarity rarity : {Rarity::Common, Rarity::Rare, Rarity::Eternal}) {
        Rig rig;
        rig.equip(0, "summoner", rarity);
        // Check whether the expected number of pets is present.
        // Callback time O(archetypes), space O(1).
        CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));
        const double ladder = petalStatScale(rarity);
        Query<Pet> pets{rig.world};
        for (const Entity pet : pets.collect()) {
            const Health& health = rig.world.get<Health>(pet);
            CHECK_NEAR(health.max, config.health * ladder, 1e-9);
            CHECK_NEAR(health.current, health.max, 1e-9);
            CHECK_NEAR(rig.world.get<ContactDamage>(pet).amount, config.damage * ladder, 1e-9);
        }
    }
    // What the pet used to inherit, and what it no longer does: an eternal
    // critter in the wild has far more health than the petal ladder gives.
    CHECK(content.mobStats(critter, Rarity::Eternal).health >
          config.health * petalStatScale(Rarity::Eternal) * 100.0);
}

// Check that a universal egg hatches the apex squad with sqrt2 its strength.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_universal_egg_hatches_the_apex_squad_with_sqrt2_its_strength) {
    if (!contentLoaded()) return;
    const ContentRegistry& content = fixture().registry;
    const MobConfig& config = content.mob(content.mobIndex("critter"));
    // An apex egg hatches three squads' worth at eternal, the top a pet
    // reaches. A universal egg hatches exactly that squad, and its 3x on
    // health and damage is carried onto the pets -- they ARE the egg's damage.
    for (const Rarity rarity : {Rarity::Apex, Rarity::Universal}) {
        Rig rig;
        rig.equip(0, "summoner", rarity);
        // Check whether the expected number of pets is present.
        // Callback time O(archetypes), space O(1).
        CHECK(rig.tickUntil([&] { return rig.petCount() == 6; }));
        rig.tick(5);
        CHECK_EQ(rig.petCount(), std::size_t(6));
        const double strength = petalStatScale(Rarity::Eternal) *
                                (rarity == Rarity::Universal ? 3.0 : 1.0);
        Query<Pet> pets{rig.world};
        for (const Entity pet : pets.collect()) {
            CHECK(rig.world.get<MobType>(pet).rarity == Rarity::Eternal);
            const double health = rig.world.get<Health>(pet).max;
            const double damage = rig.world.get<ContactDamage>(pet).amount;
            CHECK_NEAR(health, config.health * strength, config.health * strength * 1e-12);
            CHECK_NEAR(damage, config.damage * strength, config.damage * strength * 1e-12);
        }
    }
}

// Check that the pet health talent multiplies pets and nothing else.
// Time O(pets + T), space O(pets + S).
TEST(the_pet_health_talent_multiplies_pets_and_nothing_else) {
    if (!contentLoaded()) return;
    const MobConfig& critter = fixture().registry.mob(fixture().registry.mobIndex("critter"));
    const Rarity tier = Rarity::Legendary;
    const double talent = kHealthSkillScale[static_cast<std::size_t>(rarityIndex(tier))];

    Rig rig;
    rig.world.add<PlayerSkillTree>(rig.player);
    rig.world.get<PlayerSkillTree>(rig.player).skills.set(SkillId::PetHealth, rarityIndex(tier));
    rig.equip(0, "summoner");
    rig.equip(1, "basic");
    rig.settleEquips();
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));

    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        // The pool grows on the Petal Health talent's own table...
        CHECK_NEAR(rig.world.get<Health>(pet).max, critter.health * talent, 1e-9);
        // ...and it is health alone: what the pet hits for is untouched.
        CHECK_NEAR(rig.world.get<ContactDamage>(pet).amount, critter.damage, 1e-9);
    }
    // The ring does not share in it. A basic petal is worth its own 10.
    const std::vector<Entity> basic = rig.petals(1);
    CHECK_EQ(basic.size(), std::size_t(1));
    if (!basic.empty()) CHECK_NEAR(rig.world.get<Health>(basic.front()).max, 10.0, 1e-9);
    // Nor does the flower.
    CHECK_NEAR(rig.world.get<Health>(rig.player).max, maxHealthForLevel(1), 1e-9);
}

// Check that both health talents grant what their tooltip quotes.
// Time O(pets + T), space O(pets + S).
TEST(both_health_talents_grant_what_their_tooltip_quotes) {
    if (!contentLoaded()) return;
    const MobConfig& critter = fixture().registry.mob(fixture().registry.mobIndex("critter"));
    // Apex on both branches is 450%, on the ring and on the squad alike: the
    // server reads the very table the talent tooltip prints.
    Rig rig;
    rig.world.add<PlayerSkillTree>(rig.player);
    SkillSet& skills = rig.world.get<PlayerSkillTree>(rig.player).skills;
    skills.set(SkillId::PetalHealth, rarityIndex(Rarity::Apex));
    skills.set(SkillId::PetHealth, rarityIndex(Rarity::Apex));
    rig.equip(0, "summoner");
    rig.equip(1, "basic");
    rig.settleEquips();
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));

    const std::vector<Entity> basic = rig.petals(1);
    CHECK_EQ(basic.size(), std::size_t(1));
    if (!basic.empty()) CHECK_NEAR(rig.world.get<Health>(basic.front()).max, 45.0, 1e-9);
    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        CHECK_NEAR(rig.world.get<Health>(pet).max, critter.health * 4.5, 1e-9);
    }
}

// Check that a petal health pool is rounded to a whole number.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_petal_health_pool_is_rounded_to_a_whole_number) {
    if (!contentLoaded()) return;
    // Cotton's 2 under the epic tier's 135% is 2.7, and the petal gets 3.
    Rig rig;
    rig.world.add<PlayerSkillTree>(rig.player);
    rig.world.get<PlayerSkillTree>(rig.player)
        .skills.set(SkillId::PetalHealth, rarityIndex(Rarity::Epic));
    rig.equip(0, "cotton");
    rig.settleEquips();
    const std::vector<Entity> cotton = rig.petals(0);
    CHECK_EQ(cotton.size(), std::size_t(1));
    if (!cotton.empty()) CHECK_NEAR(rig.world.get<Health>(cotton.front()).max, 3.0, 1e-9);
}

// Check that the petal health talent leaves pets alone.
// Time O(pets + T), space O(pets + S).
TEST(the_petal_health_talent_leaves_pets_alone) {
    if (!contentLoaded()) return;
    const MobConfig& critter = fixture().registry.mob(fixture().registry.mobIndex("critter"));
    Rig rig;
    rig.world.add<PlayerSkillTree>(rig.player);
    rig.world.get<PlayerSkillTree>(rig.player)
        .skills.set(SkillId::PetalHealth, rarityIndex(Rarity::Apex));
    rig.equip(0, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2; }));
    Query<Pet> pets{rig.world};
    for (const Entity pet : pets.collect()) {
        CHECK_NEAR(rig.world.get<Health>(pet).max, critter.health, 1e-9);
    }
}

// ---------------------------------------------------------------------------
// Duplicator
// ---------------------------------------------------------------------------

/// Gives the rig's flower the tree a Duplicator node needs -- mythic
/// Absorption -- and the node itself: tier 0 Duplicator, 1 Triplicator.
/// Buy the duplicator.
/// Time O(1), space O(1).
void buyDuplicator(Rig& rig, int tier) {
    SkillSet& skills = rig.world.ensure<PlayerSkillTree>(rig.player).skills;
    skills.set(kDuplicatorParent, rarityIndex(kDuplicatorRequirement));
    skills.set(SkillId::Duplicator, tier);
}

// Check that the icosahedron equipped copies do not cancel each others second hit protection.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_equipped_copies_do_not_cancel_each_others_second_hit_protection) {
    // Both copies must survive their first recoil independently.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.equip(1, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const std::array<Entity, 2> petals{rig.petals(0).front(), rig.petals(1).front()};
    const Vec2 start = rig.position(petals[0]);
    rig.world.get<Transform>(petals[1]).position = start;
    const Entity first = addMob(rig, start);
    const Entity second = addMob(rig, start + Vec2{100, 0});
    rig.world.add<ContactDamage>(first, ContactDamage{10000});
    rig.world.add<ContactDamage>(second, ContactDamage{10000});
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    rig.tick();
    for (const Entity petal : petals) {
        CHECK(!rig.world.has<Dead>(petal));
        CHECK(rig.world.isAlive(petal));
        CHECK_NEAR(rig.world.get<Health>(petal).current, 1.0, 1e-9);
    }
    // Check whether the expected petals are present.
    // Callback time O(T), space O(S) (including ricochetCombatTick()).
    CHECK(rig.tickUntil([&] {
        ricochetCombatTick(rig, combat);
        return rig.world.has<Dead>(petals[0]) && rig.world.has<Dead>(petals[1]);
    }, 60));
    for (const Entity petal : petals) {
        CHECK_EQ(rig.world.get<PetalInstance>(petal).ricochet.hits, 2);
    }
}

// Check that duplicator adds one copy to a clump and triplicator two.
// Time O(entities + T), space O(S).
TEST(duplicator_adds_one_copy_to_a_clump_and_triplicator_two) {
    if (!contentLoaded()) return;
    for (int tier = 0; tier < 2; ++tier) {
        Rig rig;
        buyDuplicator(rig, tier);
        rig.equip(0, "sandy");
        rig.equip(1, "basic");
        rig.settleEquips();

        const int expected = 4 + kDuplicatorExtraCopies[static_cast<std::size_t>(tier)];
        const std::vector<Entity> grains = rig.petals(0);
        CHECK_EQ(grains.size(), static_cast<std::size_t>(expected));
        // Every grain knows the clump it belongs to is the bigger one, which is
        // what fans them evenly round its centre.
        for (const Entity grain : grains) {
            CHECK_EQ(int(rig.world.get<PetalInstance>(grain).subCount), expected);
        }
        // A single petal is not a clump, and is left alone.
        CHECK_EQ(rig.petals(1).size(), std::size_t(1));
    }
}

// Check that duplicator without mythic absorption adds nothing.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(duplicator_without_mythic_absorption_adds_nothing) {
    if (!contentLoaded()) return;
    Rig rig;
    buyDuplicator(rig, 1);
    rig.world.get<PlayerSkillTree>(rig.player)
        .skills.set(kDuplicatorParent, rarityIndex(kDuplicatorRequirement) - 1);
    rig.equip(0, "sandy");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(4));
}

// Check that a duplicated unclumped petal takes a ring place per copy.
// Time O(petals + T), space O(S).
TEST(a_duplicated_unclumped_petal_takes_a_ring_place_per_copy) {
    if (!contentLoaded()) return;
    // Epic pollen fields two, unclumped, so Duplicator makes it three
    // ring places -- with the anchor, the ring is quartered.
    Rig rig;
    buyDuplicator(rig, 0);
    rig.equip(0, "pollen", Rarity::Epic);
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    const std::vector<Entity> pollen = rig.petals(0);
    CHECK_EQ(pollen.size(), std::size_t(3));
    const double wedge = kTau / 4.0;
    const double spin = rig.ring().spin;
    for (const Entity petal : rig.petals()) {
        const PetalInstance& instance = rig.world.get<PetalInstance>(petal);
        const int ordinal = instance.slot == 0 ? instance.subIndex : 3;
        CHECK_NEAR(angularGap(rig.angleOf(petal), spin + wedge * ordinal), 0.0, 1e-6);
    }
}

// Check that buying or resetting duplicator rebuilds the slots it resizes.
// Time O(entities + petals + T), space O(S).
TEST(buying_or_resetting_duplicator_rebuilds_the_slots_it_resizes) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.world.add<PlayerSkillTree>(rig.player);
    rig.equip(0, "pollen", Rarity::Epic);       // two copies, one shared pool
    rig.equip(1, "sandy");                      // four copies, each its own
    rig.equip(2, "basic");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(2));
    CHECK_EQ(rig.petals(1).size(), std::size_t(4));
    const Entity basic = rig.petals(2).front();

    // Bought mid-life, under slots whose petal never changed. The shared pool
    // must come back whole -- not with the new copy charged as one just lost --
    // and the clump must grow a fifth grain on a timer sized for five.
    buyDuplicator(rig, 0);
    rig.settleEquips();
    const std::vector<Entity> pollen = rig.petals(0);
    CHECK_EQ(pollen.size(), std::size_t(3));
    const double pool = fixture().registry.petalStats(petalId("pollen"), Rarity::Epic).health;
    for (const Entity petal : pollen) {
        CHECK_NEAR(rig.world.get<Health>(petal).max, pool, 1e-9);
        CHECK_NEAR(rig.healthOf(petal), pool, 1e-9);
    }
    CHECK_EQ(rig.petals(1).size(), std::size_t(5));
    // A slot the talent does not resize keeps the petal it had.
    CHECK(rig.petals(2).front() == basic);

    // And back: a reset must take the extra grain away, not leave it orbiting
    // past the end of a clump that no longer counts it.
    rig.world.get<PlayerSkillTree>(rig.player).skills.clear();
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(2));
    CHECK_EQ(rig.petals(1).size(), std::size_t(4));
    for (const Entity grain : rig.petals(1)) {
        CHECK(rig.world.get<PetalInstance>(grain).subIndex < 4);
    }
}

// ---------------------------------------------------------------------------
// Wiring
// ---------------------------------------------------------------------------

/// A petal leaving the field -- broken, swapped out, or its flower down -- is
/// cued as Killed where it was, so every client in view plays its death
/// animation there, as gardn's does for every petal its server deletes.
/// Check that a slot broken from outside a tick still plays the petals death.
/// Time O(events + T), space O(S).
TEST(a_slot_broken_from_outside_a_tick_still_plays_the_petals_death) {
    // A divider breaks on what combat saw, after run() has let go of its event
    // queue, and a petal that goes without a cue just blinks out.
    if (!contentLoaded()) return;
    Rig rig;
    std::uint32_t counter = 0;
    // Assign the next network ID.
    // Callback time O(1), space O(1).
    rig.system.allocateNetId = [&counter] { return ++counter; };
    rig.equip(0, "basic");
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();
    const std::uint32_t id = rig.world.get<NetId>(petal).value;
    const Vec2 at = rig.position(petal);
    const std::uint16_t type = rig.world.get<PetalInstance>(petal).configIndex;
    const Rarity tier = rig.world.get<PetalInstance>(petal).rarity;
    rig.events.clear();

    CHECK(rig.system.breakSlot(rig.world, content(), rig.player, 0, rig.now, rig.events));
    CHECK(!rig.world.isAlive(petal));
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.slot(0).reloadReadyAtMillis,
               rig.now + content().petalStats(type, tier).reloadMillis, 1e-6);
    bool cued = false;
    for (const WireEvent& e : rig.events.events()) {
        if (e.kind != net::EventKind::Killed || e.netId != id) continue;
        cued = true;
        CHECK_NEAR((e.position - at).length(), 0.0, 1e-9);
    }
    CHECK(cued);

    // Broken already: nothing left to break, and no second cue.
    rig.events.clear();
    CHECK(!rig.system.breakSlot(rig.world, content(), rig.player, 0, rig.now, rig.events));
    CHECK(rig.events.events().empty());
}

// Check that a petal leaving the field is cued as killed where it was.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_petal_leaving_the_field_is_cued_as_killed_where_it_was) {
    if (!contentLoaded()) return;
    Rig rig;
    std::uint32_t counter = 0;
    // Assign the next network ID.
    // Callback time O(1), space O(1).
    rig.system.allocateNetId = [&counter] { return ++counter; };
    rig.equip(0, "basic");
    rig.equip(1, "basic");
    rig.equip(2, "basic");
    rig.settleEquips();
    // Get the cue.
    // Callback time O(events), space O(1).
    const auto cue = [&](std::uint32_t netId) -> const WireEvent* {
        for (const WireEvent& e : rig.events.events()) {
            if (e.kind == net::EventKind::Killed && e.netId == netId) return &e;
        }
        return nullptr;
    };
    // Look up the ID.
    // Callback time O(petals + items log items), space O(log items).
    const auto idOf = [&](int slot) { return rig.world.get<NetId>(rig.petals(slot).front()).value; };

    const std::uint32_t broken = idOf(0);
    const Vec2 brokenAt = rig.position(rig.petals(0).front());
    rig.damage(rig.petals(0).front(), 10.0);
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK(cue(broken) != nullptr);
    if (cue(broken) != nullptr) CHECK_NEAR((cue(broken)->position - brokenAt).length(), 0.0, 1e-9);

    const std::uint32_t swapped = idOf(1);
    rig.unequip(1);
    rig.tick();
    CHECK(cue(swapped) != nullptr);

    const std::uint32_t downed = idOf(2);
    rig.world.add<Dead>(rig.player, Dead{NULL_ENTITY});
    rig.tick();
    CHECK(cue(downed) != nullptr);
}


// Check that spawned entities take net IDs when an allocator is installed.
// Time O(setup + ticks * tickCost), space O(state).
TEST(spawned_entities_take_net_ids_when_an_allocator_is_installed) {
    if (!contentLoaded()) return;
    Rig rig;
    std::uint32_t counter = 0;
    // Assign the next network ID.
    // Callback time O(1), space O(1).
    rig.system.allocateNetId = [&counter] { return ++counter; };
    rig.equip(0, "peas");
    rig.settleEquips();
    rig.setFlags(net::InputAttack);
    rig.tick();

    const Entity petal = rig.petals(0).front();
    CHECK(rig.world.has<NetId>(petal));
    CHECK_EQ(rig.world.get<NetId>(petal).value, std::uint32_t(1));
    CHECK_EQ(rig.world.get<Replicated>(petal).kind, net::EntityKind::Petal);
    CHECK_EQ(rig.world.get<Replicated>(petal).typeIndex, petalId("peas"));

    // Check whether the count matches.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] { return rig.countOf(net::EntityKind::Projectile) == 3; }));
    Query<ProjectileTag, NetId> shots{rig.world};
    CHECK_EQ(shots.count(), std::size_t(3));
    CHECK_EQ(counter, std::uint32_t(4));
}

// Check that petals carry no motion so movement cannot fight the ring.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(petals_carry_no_motion_so_movement_cannot_fight_the_ring) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();
    CHECK(!rig.world.has<Motion>(petal));
    CHECK(!rig.world.has<Knockback>(petal));
    CHECK(rig.world.has<Body>(petal));
    CHECK(rig.world.has<ContactDamage>(petal));
    CHECK(rig.world.has<HitCooldowns>(petal));
    CHECK(rig.world.get<Faction>(petal).team == Team::Players);
}

// Check that the ring follows the flower it belongs to.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_ring_follows_the_flower_it_belongs_to) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.world.get<Transform>(rig.player).position = Vec2{5000.0, -2000.0};
    // The ring is sprung to its owner and centred on where that owner was at
    // the end of the LAST tick, so a flower that jumps five thousand units
    // drags its petals after it rather than teleporting them: they arrive over
    // the following ticks.
    rig.tick();
    CHECK(rig.radiusOf(rig.petals(0).front()) > rig.ring().radius * 10.0);
    rig.settleRing();
    CHECK_NEAR(rig.radiusOf(rig.petals(0).front()), rig.ring().radius, 1e-4);
    CHECK_NEAR(rig.position(rig.petals(0).front()).x - 5000.0,
               std::cos(rig.ring().spin) * rig.ring().radius, 1e-4);
}

// Check that two players keep separate rings.
// Time O(n + T), space O(entities + S).
TEST(two_players_keep_separate_rings) {
    if (!contentLoaded()) return;
    Rig rig;
    Rig other;   // a second world, to prove nothing here is process-wide state
    rig.equip(0, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    other.equip(0, "sandy");
    other.freezeRing();
    other.settleEquips();
    other.settleRing();
    CHECK_EQ(rig.petals().size(), std::size_t(2));    // basic and the anchor
    CHECK_EQ(other.petals().size(), std::size_t(5));  // four grains and the anchor

    // ...and a second flower in the SAME world.
    const Entity second = rig.world.create();
    rig.world.add<PlayerTag>(second);
    rig.world.add<Transform>(second, Transform{{-500.0, 400.0}, 0.0});
    rig.world.add<Body>(second, Body{kPlayerBaseRadius, 1.0});
    rig.world.add<Health>(second, Health{100.0, 100.0, 0.0, 0.0});
    rig.world.add<Faction>(second, Faction{Team::Players, false});
    rig.world.add<PlayerInput>(second);
    rig.world.add<PlayerModifiers>(second);
    rig.world.add<Loadout>(second);
    rig.world.add<PetalRing>(second);
    rig.world.get<Loadout>(second).slots[0].configIndex = petalId("shards");
    rig.settleRing();

    CHECK_EQ(rig.petals().size(), std::size_t(2));
    Query<PetalInstance> all{rig.world};
    CHECK_EQ(all.count(), std::size_t(5));            // plus the second flower's three shards
    for (const Entity petal : all.collect()) {
        const PetalInstance& instance = rig.world.get<PetalInstance>(petal);
        const Vec2 owner = rig.world.get<Transform>(instance.owner).position;
        // The second flower's ring still turns -- it wears no anchor -- so its
        // shards hold the steady orbit a spring settles into rather than the
        // ring radius exactly.
        // gardn's own 20 Hz step settles a 65-unit ring 1.02 out; ours is
        // bouncier (kRingPetalKeep / kRingPetalPull) and settles about 1.74 out.
        const double slack = instance.owner == rig.player ? 1e-6 : 2.0;
        CHECK_NEAR((rig.world.get<Transform>(petal).position - owner).length(),
                   rig.world.get<PetalRing>(instance.owner).radius, slack);
    }
}


// ---------------------------------------------------------------------------
// The fraction the loadout bar drains its tile by
// ---------------------------------------------------------------------------

// Check that a hurt petal reports a part full slot.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_hurt_petal_reports_a_part_full_slot) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.settleEquips();
    CHECK_NEAR(rig.slotHealth(0), 1.0, 1e-9);

    rig.damage(rig.petals(0).front(), 4.0);
    rig.tick();
    CHECK_NEAR(rig.slotHealth(0), 0.6, 1e-9);

    // A broken slot is empty, not merely low: the tile drains all the way to
    // the plate colour and refills when the reload hands the pool back.
    rig.damage(rig.petals(0).front(), 6.0);
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.slotHealth(0), 0.0, 1e-9);

    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));
    CHECK_NEAR(rig.slotHealth(0), 1.0, 1e-9);
}

// Check that a clump reports the share of its grains still standing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_clump_reports_the_share_of_its_grains_still_standing) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sandy");
    rig.settleEquips();
    CHECK_EQ(rig.petals(0).size(), std::size_t(4));
    CHECK_NEAR(rig.slotHealth(0), 1.0, 1e-9);

    // A grain off the field counts as none of its own health rather than as
    // absent, so three whole grains of four is a tile three quarters full --
    // which is the only reading that makes a half-broken clump legible.
    rig.damage(rig.petalWithSub(0, 0), 12.0);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), std::size_t(3));
    CHECK_NEAR(rig.slotHealth(0), 0.75, 1e-9);

    // Damage on a surviving grain is its own share of the same total.
    rig.damage(rig.petalWithSub(0, 1), 6.0);
    rig.tick();
    CHECK_NEAR(rig.slotHealth(0), 0.625, 1e-9);
}

// Check that an unbreakable petal never drains its tile.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_unbreakable_petal_never_drains_its_tile) {
    if (!contentLoaded()) return;
    // Rock has no health at all. Reading a pool it does not own would leave its
    // tile permanently empty.
    Rig rig;
    rig.equip(0, "rock");
    rig.settleEquips();
    rig.tick(20);
    CHECK_NEAR(rig.slotHealth(0), 1.0, 1e-9);
}

/// "It comes and goes": gardn's wing is the one petal that does not simply
/// ride the ring out on a swing -- it is thrown a further 120 units past it on
/// a squared sine and pulled back, over and over, for as long as the button is
/// held. Everything about the petal reads as broken without it: the tooltip
/// says nothing else, and a wing that just sits in the ring is a basic.
/// Check that a wing lunges past the ring and comes back while attacking.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_wing_lunges_past_the_ring_and_comes_back_while_attacking) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wing");
    // A turning ring makes the spring hold station slightly outside its target
    // point, and this test measures distances against that target. Freezing it
    // takes that steady offset out; the lunge itself is unaffected either way.
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    // At rest it is an ordinary petal. The lunge is gated on the button, not
    // on the petal, so a wing left alone sits on the ring with everything else.
    CHECK_NEAR(rig.radiusOf(rig.petals(0).front()), rig.ring().radius, 0.5);
    rig.tick(60);
    CHECK_NEAR(rig.radiusOf(rig.petals(0).front()), rig.ring().radius, 0.5);

    rig.setFlags(net::InputAttack);
    // Long enough for the swing out to the extended ring to die away, so
    // every sample below is taken against petals that have stopped moving out
    // and the only thing left travelling is the wing.
    rig.tick(60);
    CHECK_NEAR(rig.ring().radius, kAttackOrbit, 1e-6);

    const double ring = rig.ring().radius;
    std::vector<double> reach;
    for (int i = 0; i < 120; ++i) {
        rig.tick();
        reach.push_back(rig.radiusOf(rig.petals(0).front()));
    }

    // The crest is a full lunge past the extended ring and the trough is back
    // on it. The slack is the spring's: it is pulled toward the moving point
    // rather than pinned to it, so it carries a little past the top and a
    // little inside the bottom.
    const double low = *std::min_element(reach.begin(), reach.end());
    const double high = *std::max_element(reach.begin(), reach.end());
    CHECK_NEAR(high, ring + 120.0, 8.0);
    CHECK_NEAR(low, ring, 8.0);

    // And it does it REPEATEDLY, on gardn's period: squaring the sine halves
    // it, so one out-and-back is pi / 2.5 = 1.26s rather than 2.5s.
    std::vector<int> crests;
    for (std::size_t i = 1; i + 1 < reach.size(); ++i) {
        if (reach[i] > reach[i - 1] && reach[i] >= reach[i + 1] && reach[i] > ring + 60.0) {
            crests.push_back(static_cast<int>(i));
        }
    }
    CHECK(crests.size() >= 2);
    const double period = (kPi / 2.5) / net::kTickSeconds;
    CHECK_NEAR(period * net::kTickSeconds, 1.2566, 0.001);
    for (std::size_t i = 1; i < crests.size(); ++i) {
        CHECK_NEAR(static_cast<double>(crests[i] - crests[i - 1]), period, 2.0);
    }

    // Letting go brings it home and leaves it there: the lunge is not a
    // wind-down the petal finishes on its own.
    rig.setFlags(0);
    rig.tick(120);
    CHECK_NEAR(rig.radiusOf(rig.petals(0).front()), rig.ring().radius, 0.5);
}

/// The lunge belongs to the wing alone. Sharing a ring with one must not throw
/// the rest of the loadout around -- it is read per petal, off the config the
/// instance was spawned from.
/// Check that only the wing lunges.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(only_the_wing_lunges) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wing");
    rig.equip(1, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    rig.setFlags(net::InputAttack);
    rig.tick(60);

    bool wingMoved = false;
    for (int i = 0; i < 120; ++i) {
        rig.tick();
        const double ring = rig.ring().radius;
        if (rig.radiusOf(rig.petals(0).front()) > ring + 60.0) wingMoved = true;
        CHECK_NEAR(rig.radiusOf(rig.petals(1).front()), ring, 0.5);
    }
    CHECK(wingMoved);
}

// ---------------------------------------------------------------------------
// Pearl: shot out onto the ground while attacking
// ---------------------------------------------------------------------------

namespace {

/// How far a pearl may be from its flower: the stock leash, grown by whatever
/// the body has grown, as the pearl's own placement works it out.
/// Get the pearl leash.
/// Time O(1), space O(1).
double pearlLeash(Rig& rig) {
    return 1000.0 + rig.world.get<Body>(rig.player).radius - kPlayerBaseRadius;
}

/// A rig holding attack with its pearl already shot out and at rest.
/// Get the resting pearl.
/// Time O(T), space O(S) (including equip() and freezeRing()).
Entity restingPearl(Rig& rig) {
    rig.equip(0, "pearl");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    rig.setFlags(net::InputAttack);
    rig.tick(90);
    return rig.petals(0).front();
}

} // namespace

/// "Shoots out from orbit": on attack the pearl leaves the ring straight out
/// along its bearing, slides to a stop on the ground well past the extended
/// ring, and stays there for as long as the button is held.
/// Check that a pearl is shot out and comes to rest on the ground while attacking.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pearl_is_shot_out_and_comes_to_rest_on_the_ground_while_attacking) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "pearl");
    rig.equip(1, "basic");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();

    const Entity pearl = rig.petals(0).front();
    const Entity basic = rig.petals(1).front();
    // At rest it is a petal on the ring like any other.
    const double start = rig.ring().radius;
    CHECK_NEAR(rig.radiusOf(pearl), start, 0.5);
    CHECK(!rig.world.get<PetalInstance>(pearl).thrown);
    const double bearing = rig.angleOf(pearl);

    rig.setFlags(net::InputAttack);
    double previous = rig.radiusOf(pearl);
    for (int i = 0; i < 90; ++i) {
        rig.tick();
        CHECK(rig.world.get<PetalInstance>(pearl).thrown);
        // Straight out and only ever out, and never past the leash.
        const double reach = rig.radiusOf(pearl);
        CHECK(reach >= previous - 1e-9);
        CHECK(reach <= pearlLeash(rig) + 1e-9);
        CHECK(angularGap(rig.angleOf(pearl), bearing) < 0.02);
        previous = reach;
    }
    // It slid its authored distance, which puts it well past the extended ring.
    CHECK_NEAR(previous, start + 900.0 / 5.0, 1.5);
    CHECK(previous > kAttackOrbit + 80.0);
    CHECK(rig.world.get<PetalInstance>(pearl).flightVelocity.lengthSq() == 0.0);

    // At rest means at rest: not creeping, not drifting back.
    const Vec2 landed = rig.position(pearl);
    rig.tick(60);
    CHECK_NEAR(rig.position(pearl).x, landed.x, 1e-9);
    CHECK_NEAR(rig.position(pearl).y, landed.y, 1e-9);
    // The rest of the ring does what it always did.
    CHECK_NEAR(rig.radiusOf(basic), rig.ring().radius, 0.5);

    // Letting go hands it back to the ring -- once the ring has drawn back in
    // to rest, a few ticks later -- and leaves it there.
    rig.setFlags(0);
    const bool home = rig.tickUntil(
        // Check whether the simulation reached the expected state.
        // Callback time O(1), space O(1).
        [&] { return !rig.world.get<PetalInstance>(pearl).thrown; }, 10);
    CHECK(home);
    CHECK_NEAR(rig.ring().gap, kPetalOrbitRestGap, 1e-9);
    rig.tick(120);
    CHECK_NEAR(rig.radiusOf(pearl), rig.ring().radius, 0.5);
}

/// On the ground, not on the flower: a flower moving about inside the leash
/// leaves its pearl exactly where it came to rest.
/// Check that a pearl stays where it landed while its flower moves inside the leash.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pearl_stays_where_it_landed_while_its_flower_moves_inside_the_leash) {
    if (!contentLoaded()) return;
    Rig rig;
    const Entity pearl = restingPearl(rig);
    const Vec2 landed = rig.position(pearl);
    const Vec2 toward = (landed - rig.position(rig.player)).normalized();
    const Vec2 across{-toward.y, toward.x};

    for (int i = 0; i < 40; ++i) {
        // Toward it, then sideways: never far enough to pull on the leash.
        rig.world.get<Transform>(rig.player).position += (i < 20 ? toward : across) * 5.0;
        rig.tick();
        CHECK_NEAR(rig.position(pearl).x, landed.x, 1e-9);
        CHECK_NEAR(rig.position(pearl).y, landed.y, 1e-9);
        CHECK(rig.world.get<PetalInstance>(pearl).thrown);
    }
}

/// The leash: a flower walking away drags its pearl along at the maximum
/// distance rather than leaving it behind.
/// Check that a pearl is dragged along at its leash by a flower walking away.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pearl_is_dragged_along_at_its_leash_by_a_flower_walking_away) {
    if (!contentLoaded()) return;
    Rig rig;
    const Entity pearl = restingPearl(rig);
    const Vec2 landed = rig.position(pearl);
    const Vec2 away = (rig.position(rig.player) - landed).normalized();

    // Far enough to go a good way past the leash, whatever it is set to.
    const int ticks = static_cast<int>(std::ceil((pearlLeash(rig) + 300.0) / 12.0));
    for (int i = 0; i < ticks; ++i) {
        rig.world.get<Transform>(rig.player).position += away * 12.0;
        rig.tick();
        CHECK(rig.radiusOf(pearl) <= pearlLeash(rig) + 1e-6);
    }
    // Taut, trailing straight behind, and carried most of the way.
    CHECK_NEAR(rig.radiusOf(pearl), pearlLeash(rig), 1e-6);
    CHECK(angularGap(rig.angleOf(pearl), (-away).angle()) < 1e-6);
    CHECK((rig.position(pearl) - landed).length() > 500.0);

    // Dragged, it still lies where the leash left it once the flower stops.
    const Vec2 stopped = rig.position(pearl);
    rig.tick(30);
    CHECK_NEAR(rig.position(pearl).x, stopped.x, 1e-9);
    CHECK_NEAR(rig.position(pearl).y, stopped.y, 1e-9);
}

/// The pearl goes out and comes in with the ring's EXTENSION, not with the
/// buttons. Attack and defend held together is an extended ring -- attack wins
/// -- so the pearl stays out; the ring drawing in brings it home on the tick
/// the extension is back at rest, which -- the ring switching at once, as
/// gardn's does -- is the tick attack is let go.
/// Check that a pearl follows the rings extension not the buttons.
/// Time O(setup + ticks * tickCost), space O(state).
TEST(a_pearl_follows_the_rings_extension_not_the_buttons) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "pearl");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity pearl = rig.petals(0).front();

    // Out on the first tick the ring reaches past its rest radius.
    rig.setFlags(net::InputAttack);
    rig.tick();
    CHECK(rig.ring().gap > kPetalOrbitRestGap);
    CHECK(rig.world.get<PetalInstance>(pearl).thrown);
    rig.tick(9);
    CHECK(rig.radiusOf(pearl) > kAttackOrbit);

    // Defend on top of attack leaves the ring extended, and the pearl with it.
    rig.setFlags(net::InputAttack | net::InputDefend);
    rig.tick(30);
    CHECK_NEAR(rig.ring().gap, kPetalOrbitAttackGap, 1e-9);
    CHECK(rig.world.get<PetalInstance>(pearl).thrown);

    // Defend alone draws the ring in, and the pearl comes home with it.
    rig.setFlags(net::InputDefend);
    rig.tick();
    CHECK_NEAR(rig.ring().gap, kPetalOrbitDefendGap, 1e-9);
    CHECK(!rig.world.get<PetalInstance>(pearl).thrown);
    rig.tick(120);
    CHECK(!rig.world.get<PetalInstance>(pearl).thrown);
    CHECK_NEAR(rig.radiusOf(pearl), rig.ring().radius, 0.5);

    // Extending again throws it again.
    rig.setFlags(net::InputAttack);
    rig.tick();
    CHECK(rig.world.get<PetalInstance>(pearl).thrown);
}

// ---------------------------------------------------------------------------
// Bone and cotton, as the ring spawns them
// ---------------------------------------------------------------------------

// Check that a spawned bone wears its armor and a spawned cotton soaks.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_spawned_bone_wears_its_armor_and_a_spawned_cotton_soaks) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "bone", Rarity::Rare);
    rig.equip(1, "cotton");
    rig.equip(2, "basic");
    rig.settleEquips();

    const Entity bone = rig.petals(0).front();
    const Entity cotton = rig.petals(1).front();
    const Entity basic = rig.petals(2).front();
    // 10 at common, up the mob armour ladder to rare.
    CHECK(rig.world.has<Armor>(bone));
    CHECK_NEAR(rig.world.get<Armor>(bone).amount, 10.0 * kMobArmorScale[2], 1e-9);
    CHECK(!rig.world.has<Armor>(basic));
    CHECK(!rig.world.has<Armor>(cotton));

    CHECK(rig.world.get<PetalInstance>(cotton).soaksOwnerDamage);
    CHECK(!rig.world.get<PetalInstance>(bone).soaksOwnerDamage);
    CHECK(!rig.world.get<PetalInstance>(basic).soaksOwnerDamage);
}

// ---------------------------------------------------------------------------
// Bramble
// ---------------------------------------------------------------------------

TEST(bramble_drops_behind_the_flower_and_leaves_the_ring_free) {
    if (!contentLoaded()) return;
    const auto& shipped = testsupport::shippedContent();
    const auto id = shipped.petalIndex("bramble");
    CHECK(id != kNoPetal);
    if (id == kNoPetal) return;
    const auto& stats = shipped.petalStats(id, Rarity::Common);
    CHECK(stats.slowFactor < 1.0 && stats.slowDurationMillis > net::kTickMillis);
    CHECK_EQ(stats.knockback, 0.0);
    CHECK_EQ(shipped.petalStats(id, Rarity::Apex).radius, stats.radius);

    Rig rig;
    rig.equip(0, "bramble");
    rig.equip(1, "basic");
    rig.freezeRing();
    rig.settleEquips();
    const Entity trap = rig.petals(0).front();
    const Vec2 dropped = rig.position(trap);
    CHECK(rig.world.get<Replicated>(trap).spawnFlags & net::SpawnLoosePetal);
    CHECK(dropped.x < rig.position(rig.player).x - kPlayerBaseRadius);
    rig.settleRing();
    CHECK_NEAR(angularGap(rig.angleOf(rig.petals(1).front()),
                          rig.angleOf(rig.petals(Rig::kAnchorSlot).front())), kPi, 1e-6);
    rig.world.get<Transform>(rig.player).position.x += 500;
    rig.setFlags(net::InputAttack);
    rig.tick(20);
    CHECK(rig.position(trap) == dropped);
}

TEST(bramble_catches_one_mob_follows_it_and_refreshes_its_slow) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "bramble");
    rig.settleEquips();
    CombatSystem combat;
    const Entity trap = rig.petals(0).front();
    const Vec2 dropped = rig.position(trap);
    const Entity pet = addMob(rig, dropped);
    rig.world.add<Pet>(pet, Pet{rig.player});
    const Entity first = addMob(rig, dropped + Vec2{40, 0});
    rig.tick();
    ricochetCombatTick(rig, combat);
    CHECK_EQ(rig.world.get<BrambleLatch>(trap).mob, NULL_ENTITY);
    CHECK(rig.position(trap) == dropped);

    // Both overlap on the first hit. The order of grid candidates doesn't matter.
    rig.world.get<Transform>(first).position = dropped + Vec2{15, 0};
    const Entity second = addMob(rig, dropped + Vec2{15, 0});
    rig.tick();
    ricochetCombatTick(rig, combat);
    const Entity caught = rig.world.get<BrambleLatch>(trap).mob;
    CHECK(caught == first || caught == second);
    if (caught != first && caught != second) return;
    const Entity other = caught == first ? second : first;
    const double afterHit = rig.world.get<Health>(caught).current;
    CHECK(afterHit < 10000);
    CHECK_NEAR(rig.world.get<Afflictions>(caught).slowFactor, 0.5, 1e-9);
    const double firstExpiry = rig.world.get<Afflictions>(caught).slowUntilMillis;

    // Move farther than a hitbox in a single step, as a dashing mob can.
    const Vec2 moved = dropped + Vec2{350, 80};
    rig.world.get<Transform>(caught).position = moved;
    rig.world.get<Transform>(other).position = moved;
    rig.system.placeBrambles(rig.world);
    CHECK_NEAR(distance(rig.position(trap), moved - Vec2{10, 0}), 0.0, 1e-9);
    for (int i = 0; i < ticksFor(0.5); ++i) {
        rig.tick();
        ricochetCombatTick(rig, combat);
    }
    CHECK(rig.now > firstExpiry);
    CHECK(rig.world.get<Health>(caught).current < afterHit);
    CHECK(rig.world.get<Afflictions>(caught).slowed(rig.now));
    CHECK_EQ(rig.world.get<Health>(other).current, 10000);
    CHECK_EQ(rig.world.get<Health>(pet).current, 10000);

    rig.world.destroy(caught);
    rig.tick();
    ricochetCombatTick(rig, combat);
    CHECK_EQ(rig.world.get<BrambleLatch>(trap).mob, other);
    rig.world.get<Transform>(rig.player).realm = Realm::Maze;
    rig.tick();
    CHECK_EQ(rig.world.get<BrambleLatch>(trap).mob, NULL_ENTITY);
    CHECK_EQ(rig.world.get<Transform>(trap).realm, Realm::Maze);
    CHECK(rig.radiusOf(trap) < 100);
}

TEST(bramble_breaks_reloads_and_stops_slowing_its_former_target) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "bramble");
    rig.settleEquips();
    CombatSystem combat;
    const Entity trap = rig.petals(0).front();
    const Entity mob = addMob(rig, rig.position(trap));
    ricochetCombatTick(rig, combat);
    CHECK_EQ(rig.world.get<BrambleLatch>(trap).mob, mob);
    rig.world.add<ContactDamage>(mob, ContactDamage{300, kMobHitIntervalMillis});
    rig.tick();
    ricochetCombatTick(rig, combat);
    CHECK(rig.world.has<Dead>(trap));
    rig.reap();
    rig.world.get<Transform>(rig.player).position.x += 500;
    rig.tick(ticksFor(0.5));
    ricochetCombatTick(rig, combat);
    CHECK(rig.slot(0).broken);
    CHECK(!rig.world.get<Afflictions>(mob).slowed(rig.now));
    CHECK(rig.tickUntil([&] { return !rig.slot(0).broken; }));
    const Entity fresh = rig.petals(0).front();
    CHECK(fresh != trap);
    CHECK_EQ(rig.world.get<BrambleLatch>(fresh).mob, NULL_ENTITY);
    CHECK(rig.radiusOf(fresh) < 100);
}

// ---------------------------------------------------------------------------
// Loose petals (wax)
// ---------------------------------------------------------------------------

namespace {

/// Ticks enough to serve wax's thirty-second equip reload, which is longer
/// than settleEquips waits by default.
constexpr int kWaxEquipTicks = 1000;

/// The flower's one loose petal, or NULL_ENTITY.
/// Get the loose petal.
/// Time O(petals + items log items), space O(log items).
Entity loosePetalOf(Rig& rig) {
    for (const Entity e : rig.petals()) {
        if (rig.world.has<LoosePetal>(e)) return e;
    }
    return NULL_ENTITY;
}

} // namespace

// Check that wax is thirty units across at common and thirty more every tier.
// Time O(T), space O(S) (including contentLoaded() and petalId()).
TEST(wax_is_thirty_units_across_at_common_and_thirty_more_every_tier) {
    if (!contentLoaded()) return;
    const std::uint16_t wax = petalId("wax");
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        const PetalStats stats =
            fixture().registry.petalStats(wax, static_cast<Rarity>(tier));
        CHECK_NEAR(stats.radius, 30.0 * (tier + 1), 1e-12);
    }
    CHECK_NEAR(fixture().registry.petalStats(wax, Rarity::Apex).radius, 300.0, 1e-12);
    // Universal is apex-sized: only its health and damage are above apex.
    CHECK_NEAR(fixture().registry.petalStats(wax, Rarity::Universal).radius, 300.0, 1e-12);
    // Every other petal keeps the radius its size gives it.
    CHECK_NEAR(fixture().registry.petalStats(petalId("basic"), Rarity::Apex).radius, 20.0, 1e-12);
    CHECK(petalIsLooseBody(fixture().registry.petal(wax)));
    CHECK(!petalIsLooseBody(fixture().registry.petal(petalId("pearl"))));

    // The body it is spawned with is that radius -- and a quarter of a
    // flower's mass, the same at every tier, so a big slab is no harder to
    // push than a small one.
    Rig rig;
    rig.equip(0, "wax", Rarity::Legendary);
    rig.settleEquips(kWaxEquipTicks);
    const Entity slab = loosePetalOf(rig);
    CHECK(slab != NULL_ENTITY);
    if (slab == NULL_ENTITY) return;
    CHECK_NEAR(rig.world.get<Body>(slab).radius, 150.0, 1e-12);
    CHECK_NEAR(rig.world.get<Body>(slab).mass, kLoosePetalMass, 1e-12);
    CHECK_NEAR(kLoosePetalMass, 0.25, 1e-12);
    CHECK(rig.world.get<Replicated>(slab).spawnFlags & net::SpawnLoosePetal);
    CHECK(!(rig.world.get<Replicated>(slab).spawnFlags & net::SpawnRingPetal));
}

// Check that wax is put down behind the flower and takes no place on the ring.
// Time O(setup + ticks * tickCost), space O(state).
TEST(wax_is_put_down_behind_the_flower_and_takes_no_place_on_the_ring) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wax");
    rig.equip(1, "basic");
    rig.freezeRing();
    rig.settleEquips(kWaxEquipTicks);
    rig.settleRing();

    // Behind the flower's heading (east, at angle 0), clear of its body and
    // its own by the gap.
    const Entity slab = loosePetalOf(rig);
    CHECK(slab != NULL_ENTITY);
    if (slab == NULL_ENTITY) return;
    const Vec2 flower = rig.position(rig.player);
    CHECK_NEAR(rig.position(slab).x,
               flower.x - (kPlayerBaseRadius + 30.0 + kLoosePetalSpawnGap), 1e-9);
    CHECK_NEAR(rig.position(slab).y, flower.y, 1e-9);

    // The basic and the anchor split the ring between them, as if the wax
    // were not equipped at all: half a turn apart, on the ring's radius.
    const Entity basic = rig.petals(1).front();
    const Entity anchor = rig.petals(Rig::kAnchorSlot).front();
    CHECK_NEAR(angularGap(rig.angleOf(basic), rig.angleOf(anchor)), kPi, 1e-6);
    CHECK_NEAR(rig.radiusOf(basic), rig.ring().radius, 1e-6);

    // Attacking throws the ring out and leaves the slab where it lies; no
    // spring, no orbit, no attraction.
    const Vec2 laid = rig.position(slab);
    rig.setFlags(net::InputAttack);
    rig.tick(30);
    CHECK_NEAR(rig.position(slab).x, laid.x, 1e-12);
    CHECK_NEAR(rig.position(slab).y, laid.y, 1e-12);

    // And the flower walking away from it leaves it standing there.
    rig.setFlags(0);
    rig.withMovement();
    rig.setMove(0.0);
    rig.tick(20);
    CHECK(rig.position(rig.player).x > flower.x + 100.0);
    CHECK_NEAR(rig.position(slab).x, laid.x, 1e-12);
    CHECK_NEAR(rig.position(slab).y, laid.y, 1e-12);
}

// Check that a wax stays however far its flower goes and follows it across realms.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_wax_stays_however_far_its_flower_goes_and_follows_it_across_realms) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wax");
    rig.settleEquips(kWaxEquipTicks);
    const Entity slab = loosePetalOf(rig);
    CHECK(slab != NULL_ENTITY);
    if (slab == NULL_ENTITY) return;

    // Far off the screen -- a whole map away -- it is neither taken back nor
    // moved, and the slot does not reload: it is still out there.
    const Vec2 laid = rig.position(slab);
    rig.world.get<Transform>(rig.player).position = laid + Vec2{20000.0, 15000.0};
    rig.tick(50);
    CHECK(rig.world.isAlive(slab));
    CHECK_NEAR(rig.position(slab).x, laid.x, 1e-12);
    CHECK_NEAR(rig.position(slab).y, laid.y, 1e-12);
    CHECK(!rig.slot(0).broken);

    // Stranded in another realm from its flower -- which is what a teleporter
    // or joining the maze leaves it -- it is the SAME slab put down behind the
    // flower on its side, with no reload.
    Transform& flower = rig.world.get<Transform>(rig.player);
    flower.realm = Realm::Maze;
    flower.angle = kPi * 0.5;
    const Vec2 arrived = flower.position;
    rig.tick();
    CHECK(rig.world.isAlive(slab));
    CHECK(!rig.slot(0).broken);
    CHECK(rig.world.get<Transform>(slab).realm == Realm::Maze);
    CHECK_NEAR(rig.position(slab).x, arrived.x, 1e-9);
    CHECK_NEAR(rig.position(slab).y,
               arrived.y - (kPlayerBaseRadius + 30.0 + kLoosePetalSpawnGap), 1e-9);
}

// Check that each wax lands at its own random rotation and keeps it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(each_wax_lands_at_its_own_random_rotation_and_keeps_it) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "wax");
    rig.equip(1, "wax");
    rig.settleEquips(kWaxEquipTicks);
    std::vector<Entity> slabs;
    for (const Entity e : rig.petals()) {
        if (rig.world.has<LoosePetal>(e)) slabs.push_back(e);
    }
    CHECK_EQ(slabs.size(), std::size_t(2));
    if (slabs.size() != 2) return;

    std::vector<double> angles;
    for (const Entity slab : slabs) {
        const double angle = rig.world.get<Transform>(slab).angle;
        // What the client is sent to draw it at is the instance's facing.
        CHECK_NEAR(rig.world.get<PetalInstance>(slab).facingAngle, angle, 1e-12);
        CHECK(angle >= 0.0 && angle < kTau);
        angles.push_back(angle);
    }
    // Two rolls, not one angle for every slab -- and not the 0 every other
    // petal is born at.
    CHECK(std::fabs(angles[0] - angles[1]) > 1e-6);
    CHECK(std::fabs(angles[0]) > 1e-6 && std::fabs(angles[1]) > 1e-6);

    // Kept: nothing turns a slab once it is down, attacking or not.
    rig.setFlags(net::InputAttack);
    rig.tick(30);
    for (std::size_t i = 0; i < slabs.size(); ++i) {
        CHECK_NEAR(rig.world.get<Transform>(slabs[i]).angle, angles[i], 1e-12);
        CHECK_NEAR(rig.world.get<PetalInstance>(slabs[i]).facingAngle, angles[i], 1e-12);
    }
}

// ---------------------------------------------------------------------------
// The moon: a loose body the ring orbits
// ---------------------------------------------------------------------------

namespace {

/// Ticks enough to serve the moon's ten-second equip reload.
constexpr int kMoonEquipTicks = 400;

/// The flower's moon on the field, or NULL_ENTITY.
/// Get the moon.
/// Time O(petals + items log items), space O(log items).
Entity moonOf(Rig& rig) {
    for (const Entity e : rig.petals()) {
        if (rig.world.has<RingAnchor>(e)) return e;
    }
    return NULL_ENTITY;
}

} // namespace

// Check that a moon is a loose body thirty units a tier like wax.
// Time O(T), space O(S) (including contentLoaded() and petalId()).
TEST(a_moon_is_a_loose_body_thirty_units_a_tier_like_wax) {
    if (!contentLoaded()) return;
    const std::uint16_t moon = petalId("moon");
    for (int tier = 0; tier < kLadderRarityCount; ++tier) {
        CHECK_NEAR(fixture().registry.petalStats(moon, static_cast<Rarity>(tier)).radius,
                   30.0 * (tier + 1), 1e-12);
    }
    CHECK(petalIsLooseBody(fixture().registry.petal(moon)));
    CHECK(petalAnchorsRing(fixture().registry.petal(moon)));
    // Wax is loose and anchors nothing.
    CHECK(!petalAnchorsRing(fixture().registry.petal(petalId("wax"))));

    Rig rig;
    rig.equip(0, "moon", Rarity::Legendary);
    rig.settleEquips(kMoonEquipTicks);
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    CHECK(rig.world.has<LoosePetal>(body));
    CHECK_NEAR(rig.world.get<Body>(body).radius, 150.0, 1e-12);
    // As heavy as a mob of its tier, so a mob pushing on it splits by rarity.
    CHECK_NEAR(rig.world.get<Body>(body).mass, rarityMass(Rarity::Legendary), 1e-12);
    // The one petal with momentum, for a bubble to throw.
    CHECK(rig.world.has<Motion>(body));
    CHECK(rig.world.get<Replicated>(body).spawnFlags & net::SpawnLoosePetal);
    // Put down behind the flower, clear of it, as wax is.
    const Vec2 flower = rig.position(rig.player);
    CHECK_NEAR(rig.position(body).x,
               flower.x - (kPlayerBaseRadius + 150.0 + kLoosePetalSpawnGap), 1e-9);
    CHECK_NEAR(rig.position(body).y, flower.y, 1e-9);
}

// Check that golden leaves and the petal health talent leave the moon alone.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(golden_leaves_and_petal_health_leave_the_moon_alone) {
    if (!contentLoaded()) return;
    const ContentRegistry& registry = fixture().registry;
    const PetalStats& moon = registry.petalStats(petalId("moon"), Rarity::Common);
    const PetalStats& basic = registry.petalStats(petalId("basic"), Rarity::Common);
    // The talent still shortens it; the leaves shorten only the rest.
    const ReloadScale scale(0.5, 0.4);
    CHECK_NEAR(scale.apply(moon, 10000.0), 5000.0, 1e-9);
    CHECK_NEAR(scale.apply(basic, 10000.0), 3000.0, 1e-9);

    Rig rig;
    rig.world.add<PlayerSkillTree>(rig.player);
    rig.world.get<PlayerSkillTree>(rig.player)
        .skills.set(SkillId::PetalHealth, rarityIndex(Rarity::Apex));
    rig.equip(0, "moon");
    rig.settleEquips(kMoonEquipTicks);
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body != NULL_ENTITY) CHECK_NEAR(rig.world.get<Health>(body).max, 1000.0, 1e-9);
}

// Check that a flower walks straight through its moon.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_walks_straight_through_its_moon) {
    // The moon is the body the ring orbits, and getting shoved about by it was
    // only ever in the way: a flower has no collision with a moon. Mobs still
    // meet it.
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "moon");
    rig.settleEquips(kMoonEquipTicks);
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const Vec2 moon = rig.position(body);
    CHECK(moon.x < rig.position(rig.player).x);   // put down behind, to the west
    rig.withMovement();
    rig.setMove(kPi);
    rig.tick(40);
    CHECK(rig.position(rig.player).x < moon.x);
    CHECK_NEAR(rig.position(body).x, moon.x, 1e-6);
    CHECK_NEAR(rig.position(body).y, moon.y, 1e-6);
}

// Check that the ring orbits the moon as it would a flower that size.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_ring_orbits_the_moon_as_it_would_a_flower_that_size) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "moon");
    rig.equip(1, "basic");
    rig.freezeRing();
    rig.settleEquips(kMoonEquipTicks);
    rig.settleRing();

    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const Vec2 centre = rig.position(body);

    // The rest radius off the MOON's edge: 60 for a 25-unit flower, so 65
    // around a 30-unit moon.
    CHECK_NEAR(rig.ring().radius, 30.0 + kPetalOrbitRestGap, 1e-9);
    const Entity basic = rig.petals(1).front();
    const Entity anchor = rig.petals(Rig::kAnchorSlot).front();
    CHECK_NEAR(distance(rig.position(basic), centre), rig.ring().radius, 1e-3);
    CHECK_NEAR(distance(rig.position(anchor), centre), rig.ring().radius, 1e-3);
    // The moon takes no place on its own ring: the basic and the anchor split
    // it half and half, about the moon.
    CHECK_NEAR(angularGap((rig.position(basic) - centre).angle(),
                          (rig.position(anchor) - centre).angle()),
               kPi, 1e-3);

    // Attacking throws the ring out around the moon, which stays put.
    rig.setFlags(net::InputAttack);
    rig.tick(60);
    CHECK_NEAR(rig.position(body).x, centre.x, 1e-12);
    CHECK_NEAR(rig.position(body).y, centre.y, 1e-12);
    CHECK(distance(rig.position(basic), centre) > 65.0 * 1.5);

    // And the flower walking off leaves the moon, and the ring with it.
    rig.setFlags(0);
    rig.withMovement();
    rig.setMove(0.0);
    rig.tick(30);
    CHECK(rig.position(rig.player).x > centre.x + 300.0);
    CHECK_NEAR(distance(rig.position(basic), centre), rig.ring().radius, 2.0);
}

// Check that the ring flies back to the flower when its moon breaks.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_ring_flies_back_to_the_flower_when_its_moon_breaks) {
    if (!contentLoaded()) return;
    Rig rig;
    // Facing west, so the moon is put down east of the flower and the basic's
    // place on its ring is further east again, well off the flower.
    rig.world.get<Transform>(rig.player).angle = kPi;
    rig.equip(0, "moon");
    rig.equip(1, "basic");
    rig.freezeRing();
    rig.settleEquips(kMoonEquipTicks);
    rig.settleRing();
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const Entity basic = rig.petals(1).front();
    CHECK(distance(rig.position(basic), rig.position(rig.player)) > 100.0);

    rig.damage(body, 1e12);
    rig.tick();
    CHECK(moonOf(rig) == NULL_ENTITY);
    CHECK(rig.slot(0).broken);

    // Flown home on the glide, not flung past it on the spring: no tick of the
    // trip carries it further from the flower than it started.
    double gap = distance(rig.position(basic), rig.position(rig.player));
    for (int i = 0; i < ticksFor(10 / 30.0); ++i) {   // the 300 ms glide, and a tick
        rig.tick();
        const double now = distance(rig.position(basic), rig.position(rig.player));
        CHECK(now <= gap + 1e-9);
        gap = now;
    }
    rig.settleRing();
    CHECK_NEAR(rig.ring().radius, kRestOrbit, 1e-9);
    CHECK_NEAR(rig.radiusOf(basic), rig.ring().radius, 1e-3);
}

// Check that a uranium on a moon pulses mobs but does not bite its wearer.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_uranium_on_a_moon_pulses_mobs_but_does_not_bite_its_wearer) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "moon");
    rig.equip(1, "uranium", Rarity::Rare);
    rig.settleEquips(kMoonEquipTicks);
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    // Combat is not run here, so clouds are never reaped: each check clears
    // the ones before it and waits for a fresh one.
    Query<GroundEffect> fields{rig.world};
    // Get the fresh cloud.
    // Callback time O(entities + fields + T), space O(fields + S).
    const auto freshCloud = [&] {
        std::vector<Entity> old;
        fields.collect(old);
        for (const Entity e : old) rig.world.destroy(e);
        // Check whether the simulation reached the expected state.
        // Callback time O(archetypes), space O(1).
        CHECK(rig.tickUntil([&] { return fields.count() > 0; }, 120));
        GroundEffect cloud;
        // Inspect each field.
        // Callback time O(1), space O(1).
        fields.each([&](Entity, GroundEffect& field) { cloud = field; });
        return cloud;
    };

    const GroundEffect onMoon = freshCloud();
    CHECK_EQ(onMoon.kind, GroundEffectKind::Radiation);
    CHECK(onMoon.damagePerHit > 0.0);
    CHECK_NEAR(onMoon.ownerPoisonPerSecond, 0.0, 1e-12);

    // Back on the flower once the moon breaks, and biting again.
    rig.damage(body, 1e12);
    rig.tick();
    CHECK(moonOf(rig) == NULL_ENTITY);
    const GroundEffect onFlower = freshCloud();
    CHECK_NEAR(onFlower.ownerPoisonPerSecond, onFlower.damagePerHit, 1e-9);
}

// Check that a flower has one moon however many are equipped.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_has_one_moon_however_many_are_equipped) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "moon");
    rig.equip(2, "moon", Rarity::Rare);
    rig.equip(4, "moon", Rarity::Rare);
    rig.settleEquips(kMoonEquipTicks);
    rig.tick(10);

    // The best tier comes out, and the leftmost of the two rares.
    std::vector<Entity> moons;
    for (const Entity e : rig.petals()) {
        if (rig.world.has<LoosePetal>(e)) moons.push_back(e);
    }
    CHECK_EQ(moons.size(), std::size_t(1));
    if (moons.size() != 1) return;
    CHECK_EQ(int(rig.world.get<PetalInstance>(moons.front()).slot), 2);
    CHECK_EQ(liveMoonSlotOf(fixture().registry, rig.world.get<Loadout>(rig.player)), 2);
    // The others sit ready, holding nothing.
    CHECK(!rig.slot(0).broken);
    CHECK(!rig.slot(4).broken);

    // Breaking the live moon does not let another one out.
    rig.damage(moons.front(), 1e12);
    rig.tick(20);
    CHECK(moonOf(rig) == NULL_ENTITY);

    // Taking it off hands the moon to the next best, after its own reload.
    rig.unequip(2);
    rig.tick();
    CHECK_EQ(liveMoonSlotOf(fixture().registry, rig.world.get<Loadout>(rig.player)), 4);
    // Check whether the simulation reached the expected state.
    // Callback time O(petals + items log items), space O(log items).
    CHECK(rig.tickUntil([&] { return moonOf(rig) != NULL_ENTITY; }, kMoonEquipTicks));
    const Entity next = moonOf(rig);
    if (next != NULL_ENTITY) {
        CHECK_EQ(int(rig.world.get<PetalInstance>(next).slot), 4);
    }
}

// Check that a bubble on a moons ring throws the moon and not the flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_bubble_on_a_moons_ring_throws_the_moon_and_not_the_flower) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.withMovement();
    rig.equip(0, "moon");
    rig.equip(1, "bubble");
    rig.freezeRing();
    rig.settleEquips(kMoonEquipTicks);
    rig.settleRing();
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;
    const Entity bubble = rig.petals(1).front();
    const Vec2 moonBefore = rig.position(body);
    const Vec2 flowerBefore = rig.position(rig.player);
    // Clear of ITSELF, as a flower is: away from the bubble's side of the ring.
    const Vec2 away = (moonBefore - rig.position(bubble)).normalized();

    rig.setFlags(net::InputDefend);
    rig.tick();
    CHECK(rig.velocity(body).length() > 0.0);
    CHECK_NEAR(rig.velocity(rig.player).length(), 0.0, 1e-12);
    rig.setFlags(0);
    rig.tick(90);

    // The flower's reach, carried by the moon instead; the flower never moved.
    const Vec2 thrown = rig.position(body) - moonBefore;
    CHECK_NEAR(thrown.length(), kBubblePopDistance, 1.0);
    CHECK_NEAR(thrown.normalized().x * away.x + thrown.normalized().y * away.y, 1.0, 1e-6);
    CHECK_NEAR(rig.velocity(body).length(), 0.0, 0.01);
    CHECK_NEAR(distance(rig.position(rig.player), flowerBefore), 0.0, 1e-9);
}

// Check that a heal on a moons ring dives to the flower.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_heal_on_a_moons_ring_dives_to_the_flower) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "moon");
    rig.equip(1, "healer");
    rig.settleEquips(kMoonEquipTicks);
    rig.tick(40);   // past the healer's charge, still orbiting a full flower
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    // Missing health calls it home -- to the flower, not to the moon its ring
    // is laid out around -- and it lands by touch, well inside the window an
    // undelivered dive is paid out at.
    rig.world.get<Health>(rig.player).current = 50.0;
    const int window = static_cast<int>(kPetalHomingTimeoutMillis / net::kTickMillis);
    // Check whether the slot has the expected contents.
    // Callback time O(1), space O(1).
    const bool delivered = rig.tickUntil([&] { return rig.slot(1).broken; }, window * 2 / 3);
    CHECK(delivered);
    // The burst's 10, and a few ticks of regeneration.
    CHECK(rig.world.get<Health>(rig.player).current >= 60.0);
}

// Check that a moon carried to another realm lays its ring out where it lands.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_moon_carried_to_another_realm_lays_its_ring_out_where_it_lands) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "moon");
    rig.equip(1, "basic");
    rig.settleEquips(kMoonEquipTicks);
    const Entity body = moonOf(rig);
    CHECK(body != NULL_ENTITY);
    if (body == NULL_ENTITY) return;

    // A teleporter takes the flower to another realm; the moon is carried
    // after it, the same body put down behind it, and the ring's centre is
    // the moon's new place on that same tick -- not the coordinates it left
    // in the old realm.
    Transform& flower = rig.world.get<Transform>(rig.player);
    flower.realm = Realm::Maze;
    flower.position += Vec2{4000.0, 0.0};
    // The server puts the rest of the kit on the flower as it moves it
    // (GameServer::moveEntityToRealm); the moon it leaves to this system.
    const Entity basic = rig.petals(1).front();
    rig.world.get<Transform>(basic).realm = Realm::Maze;
    rig.world.get<Transform>(basic).position = flower.position;
    rig.tick();
    CHECK(rig.world.isAlive(body));
    CHECK(rig.world.get<Transform>(body).realm == Realm::Maze);
    CHECK(distance(rig.position(body), rig.position(rig.player)) < 100.0);
    const PetalSlotState& state = rig.world.get<PetalSlotState>(rig.player);
    CHECK(state.ringAnchor == body);
    CHECK_NEAR(distance(state.ringCentre, rig.position(body)), 0.0, 1e-9);
    // Sprung toward a place on the moon's new ring, a step from the flower --
    // not hurled at a centre four thousand units back in the old realm.
    CHECK(distance(rig.position(basic), rig.position(rig.player)) < 200.0);
}

// ---------------------------------------------------------------------------
// Mimic: the petal to its left, at its own tier, on the left petal's reload
// ---------------------------------------------------------------------------

namespace {

// Get the instance.
// Time O(1), space O(1).
const PetalInstance& instanceOf(Rig& rig, Entity petal) {
    return rig.world.get<PetalInstance>(petal);
}

} // namespace

TEST(terminal_changes_form_once_per_completed_reload_and_keeps_its_identity) {
    if (!contentLoaded()) return;
    const auto& registry = fixture().registry;
    Rig rig;
    rig.world.get<Loadout>(rig.player).scaling = StatScaling::Rift;
    rig.equip(0, "terminal", Rarity::Universal);
    rig.equip(1, "mimic", Rarity::Rare);
    rig.equip(kLoadoutActiveSlots, "terminal", Rarity::Universal);
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_EQ(rig.slot(kLoadoutActiveSlots).terminalForm, kNoPetal);
    const auto initial = rig.slot(0).terminalForm;
    CHECK(initial != kNoPetal);
    const auto loaded = [&] { return !rig.slot(0).broken; };
    CHECK(rig.tickUntil(loaded));
    CHECK_EQ(rig.slot(0).terminalForm, initial);
    for (int roll = 0; roll < 12; ++roll) {
        const auto form = rig.slot(0).terminalForm;
        CHECK_EQ(rig.slot(0).configIndex, petalId("terminal"));
        CHECK(petalIsMobLoot(registry, form));
        CHECK(!petalMimicsLeft(registry.petal(form)));
        CHECK(!registry.petal(form).hatchesPets());
        CHECK_EQ(registry.petal(form).projectile.summonMobIndex, kInvalidIndex);
        const auto& stats = registry.petalStats(form, Rarity::Universal, StatScaling::Rift);
        CHECK(stats.breakable && stats.health > 0 && std::isfinite(stats.health));
        CHECK(!registry.petal(form).ignoresMobs);
        CHECK(!stats.healsOwnPets);
        const auto pieces = rig.petals(0);
        CHECK(!pieces.empty());
        CHECK_EQ(pieces.size(), static_cast<std::size_t>(stats.count));
        for (const auto e : pieces) {
            CHECK_EQ(instanceOf(rig, e).configIndex, form);
            CHECK(instanceOf(rig, e).rarity == Rarity::Universal);
            CHECK(instanceOf(rig, e).scaling == StatScaling::Rift);
            CHECK_EQ(rig.world.get<Replicated>(e).typeIndex, form);
            CHECK(rig.world.has<Health>(e));
        }
        const auto mimic = equippedPetal(registry, rig.world.get<Loadout>(rig.player), 1);
        CHECK_EQ(mimic.configIndex, form == petalId("ram") ? petalId("sawblade") : form);
        CHECK(mimic.rarity == Rarity::Rare);
        CHECK(rig.system.breakSlot(rig.world, registry, rig.player, 0, rig.now, rig.events));
        const double due = rig.slot(0).reloadReadyAtMillis;
        CHECK(due > rig.now);
        while (rig.now + net::kTickMillis < due) {
            rig.tick();
            CHECK_EQ(rig.slot(0).terminalForm, form);
            CHECK(rig.slot(0).broken);
        }
        rig.tick();
        CHECK(!rig.slot(0).broken);
        CHECK(rig.slot(0).terminalForm != form);
        CHECK(!rig.petals(0).empty());
    }
    rig.equip(0, registry.petal(rig.slot(0).terminalForm).id.c_str(), Rarity::Universal);
    rig.tick();
    CHECK_EQ(rig.slot(0).terminalForm, kNoPetal);
    CHECK(rig.slot(0).broken);
}

TEST(terminal_rerolls_when_a_broken_piece_returns_even_across_a_ring_transfer) {
    if (!contentLoaded()) return;
    const auto& registry = fixture().registry;
    Rig rig;
    rig.equip(0, "terminal", Rarity::Universal);
    rig.world.get<Loadout>(rig.player).slots[0].terminalForm = petalId("sandy");
    rig.settleEquips();
    const auto pieces = rig.petals(0);
    CHECK_EQ(pieces.size(), 4u);
    if (pieces.empty()) return;
    rig.damage(pieces.front(), 1e12);
    rig.tick();
    CHECK_EQ(rig.petals(0).size(), 3u);
    const auto carried = rig.system.captureRing(rig.world, registry, rig.player, rig.now);
    Rig next;
    next.equip(0, "terminal", Rarity::Universal);
    next.system.restoreRing(next.world, registry, next.player, carried, next.now);
    next.tick();
    CHECK_EQ(next.slot(0).terminalForm, petalId("sandy"));
    CHECK_EQ(next.petals(0).size(), 3u);
    CHECK(next.tickUntil([&] { return next.slot(0).terminalForm != petalId("sandy"); }, 20));
    CHECK(!next.petals(0).empty());
}

TEST(terminal_rejects_mob_spawning_and_unbreakable_forms_even_when_restoring_a_ring) {
    const auto& registry = testsupport::shippedContent();
    const auto terminal = registry.petalIndex("terminal");
    CHECK(terminal != kNoPetal);
    // Supply each forbidden form directly so coverage does not depend on luck.
    for (const char* id : {"bee_egg", "stick", "magic_stick", "magic_wand", "spaceship",
                           "flower", "divider", "sacrifice", "air", "glass", "infinity", "sponge",
                           "basil", "totem", "glitch", "dark_mark", "dungeon_key"}) {
        Rig rig;
        auto& bar = rig.world.get<Loadout>(rig.player);
        bar.scaling = StatScaling::Rift;
        bar.slots[0] = LoadoutSlot{terminal, Rarity::Universal};
        cluster::RingSlot carried;
        carried.petal = terminal;
        carried.rarity = static_cast<std::uint8_t>(Rarity::Universal);
        carried.terminalForm = registry.petalIndex(id);
        carried.terminalDeployed = true;
        CHECK(carried.terminalForm != kNoPetal);
        rig.system.restoreRing(rig.world, registry, rig.player, {carried}, rig.now);
        const auto form = rig.slot(0).terminalForm;
        CHECK(form != kNoPetal && form != carried.terminalForm);
        CHECK(!registry.petal(form).hatchesPets());
        CHECK_EQ(registry.petal(form).projectile.summonMobIndex, kInvalidIndex);
        CHECK(!registry.petal(form).ignoresMobs);
        CHECK(registry.petalStats(form, Rarity::Universal, StatScaling::Rift).breakable);
        CHECK(rig.slot(0).broken);
    }
}

// Check that a mimic fields the petal to its left at its own tier.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_mimic_fields_the_petal_to_its_left_at_its_own_tier) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic", Rarity::Common);
    rig.equip(1, "mimic", Rarity::Rare);
    rig.settleEquips();

    const std::vector<Entity> copies = rig.petals(1);
    CHECK_EQ(copies.size(), std::size_t(1));
    if (copies.empty()) return;
    const PetalInstance& copy = instanceOf(rig, copies[0]);
    CHECK_EQ(copy.configIndex, petalId("basic"));
    CHECK(copy.rarity == Rarity::Rare);
    // Drawn as the petal it copies, at the mimic's tier.
    CHECK_EQ(rig.world.get<Replicated>(copies[0]).typeIndex, petalId("basic"));
    CHECK(rig.world.get<Replicated>(copies[0]).rarity == Rarity::Rare);
    // A rare basic's body, not the mimic's own zero-health one.
    const PetalStats rare = fixture().registry.petalStats(petalId("basic"), Rarity::Rare);
    CHECK_NEAR(rig.healthOf(copies[0]), rare.health, 1e-9);
    CHECK_NEAR(rig.world.get<ContactDamage>(copies[0]).amount, rare.damage, 1e-9);
    // And the left slot is untouched by it.
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    CHECK(instanceOf(rig, rig.petals(0)[0]).rarity == Rarity::Common);
}

// Check that a mimic reloads on the left petals reload not its own.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mimic_reloads_on_the_left_petals_reload_not_its_own) {
    if (!contentLoaded()) return;
    Rig rig;
    // Bubble is a petal whose reload shortens with tier, so it tells the left
    // slot's reload apart from the mimic tier's -- and both from the mimic's
    // own ten seconds.
    rig.equip(0, "bubble", Rarity::Common);
    rig.equip(1, "mimic", Rarity::Legendary);
    const double equippedAt = rig.now + net::kTickMillis;
    rig.tick();

    const double leftReload =
        fixture().registry.petalStats(petalId("bubble"), Rarity::Common).reloadMillis;
    const double ownTierReload =
        fixture().registry.petalStats(petalId("bubble"), Rarity::Legendary).reloadMillis;
    CHECK(ownTierReload < leftReload);
    CHECK(rig.slot(1).broken);
    CHECK_NEAR(rig.slot(1).reloadReadyAtMillis, equippedAt + leftReload, 1e-9);

    // Broken in the field, it pays the same one again.
    rig.settleEquips();
    const std::vector<Entity> copies = rig.petals(1);
    CHECK_EQ(copies.size(), std::size_t(1));
    if (copies.empty()) return;
    rig.damage(copies[0], 1000.0);
    const double brokeAt = rig.now + net::kTickMillis;
    rig.tick();
    CHECK(rig.slot(1).broken);
    CHECK_NEAR(rig.slot(1).reloadReadyAtMillis, brokeAt + leftReload, 1e-9);
}

// Check that a mimic with nothing to its left is a mimic.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mimic_with_nothing_to_its_left_is_a_mimic) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "mimic");       // the row's first slot
    rig.equip(3, "mimic");       // slot 2 is empty
    const double equippedAt = rig.now + net::kTickMillis;
    rig.tick();
    const double ownReload =
        fixture().registry.petalStats(petalId("mimic"), Rarity::Common).reloadMillis;
    for (const int i : {0, 3}) {
        CHECK_EQ(rig.world.get<PetalSlotState>(rig.player).slots[static_cast<std::size_t>(i)]
                     .configIndex,
                 petalId("mimic"));
        CHECK_NEAR(rig.slot(i).reloadReadyAtMillis, equippedAt + ownReload, 1e-9);
    }
    rig.settleEquips(1000);
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    if (!rig.petals(0).empty()) {
        CHECK_EQ(instanceOf(rig, rig.petals(0)[0]).configIndex, petalId("mimic"));
    }
}

// Check that a mimic follows its neighbour when the neighbour changes.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mimic_follows_its_neighbour_when_the_neighbour_changes) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic");
    rig.equip(1, "mimic", Rarity::Epic);
    rig.settleEquips();
    CHECK_EQ(rig.petals(1).size(), std::size_t(1));

    // A clump to its left makes the mimic a clump, grain for grain, and it
    // serves the clump's reload before any of them appear.
    rig.equip(0, "sandy");
    rig.tick();
    CHECK(rig.petals(1).empty());
    rig.settleEquips();
    const std::vector<Entity> grains = rig.petals(1);
    CHECK_EQ(grains.size(), std::size_t(4));
    for (const Entity grain : grains) {
        CHECK_EQ(instanceOf(rig, grain).configIndex, petalId("sandy"));
        CHECK(instanceOf(rig, grain).rarity == Rarity::Epic);
    }

    // And emptying the slot to its left hands it back its own stats.
    rig.unequip(0);
    rig.tick();
    CHECK(rig.petals(1).empty());
    CHECK_EQ(rig.world.get<PetalSlotState>(rig.player).slots[1].configIndex, petalId("mimic"));
}

// Check that a run of mimics copies the first real petal each at its own tier.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_run_of_mimics_copies_the_first_real_petal_each_at_its_own_tier) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic", Rarity::Common);
    rig.equip(1, "mimic", Rarity::Rare);
    rig.equip(2, "mimic", Rarity::Epic);
    rig.settleEquips();
    for (const auto& [slot, tier] : {std::pair{1, Rarity::Rare}, std::pair{2, Rarity::Epic}}) {
        const std::vector<Entity> copies = rig.petals(slot);
        CHECK_EQ(copies.size(), std::size_t(1));
        if (copies.empty()) continue;
        CHECK_EQ(instanceOf(rig, copies[0]).configIndex, petalId("basic"));
        CHECK(instanceOf(rig, copies[0]).rarity == tier);
    }
}

// Check that a mimic beside ram fields a sawblade.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mimic_beside_ram_fields_a_sawblade) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "ram", Rarity::Common);
    rig.equip(1, "mimic", Rarity::Rare);
    rig.equip(2, "mimic", Rarity::Epic);
    const double equippedAt = rig.now + net::kTickMillis;
    rig.tick();
    // On the sawblade's reload at RAM's tier.
    CHECK_NEAR(rig.slot(1).reloadReadyAtMillis,
               equippedAt +
                   fixture().registry.petalStats(petalId("sawblade"), Rarity::Common).reloadMillis,
               1e-9);

    rig.settleEquips();
    // A run of mimics reaches the RAM too, and each comes out a sawblade.
    for (const auto& [slot, tier] : {std::pair{1, Rarity::Rare}, std::pair{2, Rarity::Epic}}) {
        const std::vector<Entity> copies = rig.petals(slot);
        CHECK_EQ(copies.size(), std::size_t(1));
        if (copies.empty()) continue;
        CHECK_EQ(instanceOf(rig, copies[0]).configIndex, petalId("sawblade"));
        CHECK(instanceOf(rig, copies[0]).rarity == tier);
        CHECK_EQ(rig.world.get<Replicated>(copies[0]).typeIndex, petalId("sawblade"));
    }
    // The RAM itself stays a RAM.
    CHECK_EQ(rig.petals(0).size(), std::size_t(1));
    if (!rig.petals(0).empty()) {
        CHECK_EQ(instanceOf(rig, rig.petals(0)[0]).configIndex, petalId("ram"));
    }
}

// Check that a mimic grants the modifiers of the petal it copies.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mimic_grants_the_modifiers_of_the_petal_it_copies) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "lucky");
    rig.tick();
    const double one = rig.modifiers().luck;
    rig.equip(1, "mimic");
    rig.tick();
    // Worn modifiers count from the moment of equipping, reload or not.
    CHECK_NEAR(rig.modifiers().luck - 1.0, 2.0 * (one - 1.0), 1e-9);
}

// Check that a mimic never reaches back into the row above.
// Time O(T), space O(S) (including contentLoaded() and petalId()).
TEST(a_mimic_never_reaches_back_into_the_row_above) {
    if (!contentLoaded()) return;
    Loadout loadout;
    loadout.slots[kLoadoutActiveSlots - 1] = LoadoutSlot{petalId("basic"), Rarity::Common};
    loadout.slots[kLoadoutActiveSlots] = LoadoutSlot{petalId("mimic"), Rarity::Rare};
    const EquippedPetal resolved =
        equippedPetal(fixture().registry, loadout, kLoadoutActiveSlots);
    CHECK_EQ(resolved.configIndex, petalId("mimic"));
    CHECK(resolved.rarity == Rarity::Rare);
    CHECK(resolved.reloadRarity == Rarity::Rare);
}

// ---------------------------------------------------------------------------
// The termite petals
// ---------------------------------------------------------------------------

namespace {

// Get the wild mob.
// Time O(bytes + T), space O(bytes + S) (including mobIndex() and fixture()).
Entity wildMob(Rig& rig, Vec2 at, Rarity rarity, const char* kind = "brute") {
    const Entity mob = rig.world.create();
    rig.world.add<MobTag>(mob);
    rig.world.add<MobType>(mob, MobType{fixture().registry.mobIndex(kind), rarity, 1.0});
    rig.world.add<Transform>(mob, Transform{at, 0.0});
    rig.world.add<Body>(mob, Body{20.0, 1.0});
    rig.world.add<Health>(mob, Health{500.0, 500.0, 0.0, 0.0});
    rig.world.add<Faction>(mob, Faction{Team::Hostiles, false});
    return mob;
}

/// How far `angle` is from the bearing `from` -> `to`.
/// Get the off bearing.
/// Time O(1), space O(1).
double offBearing(double angle, Vec2 from, Vec2 to) {
    return std::abs(wrapAngle(angle - (to - from).angle()));
}

} // namespace

// Check that a compass points at the nearest apex in its realm and a magnet does not turn it.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_compass_points_at_the_nearest_apex_in_its_realm_and_a_magnet_does_not_turn_it) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.freezeRing();
    rig.equip(0, "compass");
    rig.settleEquips();
    // A super close by to the south, two apexes east -- one near, one far --
    // and a nearer apex in another realm: the near eastern apex is the quarry.
    wildMob(rig, {1000.0, 1300.0}, Rarity::Super);
    const Entity nearApex = wildMob(rig, {3000.0, 1000.0}, Rarity::Apex);
    wildMob(rig, {-6000.0, 1000.0}, Rarity::Apex);
    const Entity elsewhere = wildMob(rig, {1000.0, 600.0}, Rarity::Apex);
    rig.world.get<Transform>(elsewhere).realm = Realm::Arena;
    // A needle with nothing to find only looks again every half second, so
    // these are noticed on the next look rather than the next tick.
    rig.tick(20);

    const auto compass = rig.petals(0);
    CHECK_EQ(compass.size(), std::size_t(1));
    if (compass.empty()) return;
    const Vec2 at = rig.world.get<Transform>(compass[0]).position;
    const double facing = rig.world.get<PetalInstance>(compass[0]).facingAngle;
    // Within florr's 0.1 rad wobble, and the tick of travel since it aimed.
    CHECK(offBearing(facing, at, rig.world.get<Transform>(nearApex).position) < 0.12);

    // A magnet on the same ring leaves the needle where it was: on the apex,
    // not across the ring through the flower's centre.
    rig.equip(1, "magnet");
    rig.settleEquips();
    rig.tick();
    const auto magnets = rig.petals(1);
    CHECK_EQ(magnets.size(), std::size_t(1));
    if (magnets.empty()) return;
    const Vec2 needle = rig.world.get<Transform>(compass[0]).position;
    const double facingNow = rig.world.get<PetalInstance>(compass[0]).facingAngle;
    CHECK(offBearing(facingNow, needle, rig.world.get<Transform>(nearApex).position) < 0.12);
    CHECK(offBearing(facingNow, needle, rig.world.get<Transform>(magnets[0]).position) > 0.5);
}

// Check that a compass with no apex in its realm holds still.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_compass_with_no_apex_in_its_realm_holds_still) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.freezeRing();
    rig.equip(0, "compass");
    rig.settleEquips();
    // Nothing below apex is worth pointing at.
    wildMob(rig, {3000.0, 1000.0}, Rarity::Eternal);
    rig.tick(2);
    const auto compass = rig.petals(0);
    CHECK_EQ(compass.size(), std::size_t(1));
    if (compass.empty()) return;
    const PetalInstance& needle = rig.world.get<PetalInstance>(compass[0]);
    CHECK(!needle.compassSpinning);
    CHECK(needle.compassTarget == NULL_ENTITY);
    // The ring is frozen, so the needle has no reason to turn at all (user's
    // rule, 2026-12-02: it used to spin at random).
    const double before = needle.facingAngle;
    rig.tick(10);
    CHECK(std::abs(wrapAngle(rig.world.get<PetalInstance>(compass[0]).facingAngle - before)) <
          1e-9);
}

// Check that a glitch compass prefers a square over the luckiest band.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_glitch_compass_prefers_a_square_over_the_luckiest_band) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.freezeRing();
    Vec2 band{1000.0, -5000.0};
    int asked = 0;
    // Check the luckiest band.
    // Callback time O(1), space O(1).
    rig.system.luckiestBand = [&](Realm realm, Vec2, Vec2& out) {
        ++asked;
        if (realm != Realm::Overworld) return false;
        out = band;
        return true;
    };
    rig.equip(0, "glitch_compass");
    rig.settleEquips();
    // An apex means nothing to it; with no Square about it heads for the band.
    wildMob(rig, {3000.0, 1000.0}, Rarity::Apex);
    rig.tick(3);
    const auto compass = rig.petals(0);
    CHECK_EQ(compass.size(), std::size_t(1));
    if (compass.empty()) return;
    CHECK(asked > 0);
    {
        const Vec2 at = rig.world.get<Transform>(compass[0]).position;
        CHECK(offBearing(rig.world.get<PetalInstance>(compass[0]).facingAngle, at, band) < 0.12);
    }

    // A Square anywhere in the realm -- even a common one, farther off than
    // the band -- wins on the next look.
    const Entity square = wildMob(rig, {-9000.0, 1000.0}, Rarity::Common, "square");
    rig.tick(20);  // past the half-second rescan
    {
        const Vec2 at = rig.world.get<Transform>(compass[0]).position;
        CHECK(offBearing(rig.world.get<PetalInstance>(compass[0]).facingAngle, at,
                         rig.world.get<Transform>(square).position) < 0.12);
    }
}

// Check that a relic raises max health by a tenth a tier and marks the flower a sharer.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_relic_raises_max_health_by_a_tenth_a_tier_and_marks_the_flower_a_sharer) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.tick();
    CHECK(!rig.modifiers().sharesDamage);
    rig.equip(0, "relic", Rarity::Rare);
    rig.tick();
    CHECK_NEAR(rig.modifiers().maxHealthScale, 1.3, 1e-9);
    CHECK(rig.modifiers().sharesDamage);
    CHECK_NEAR(fixture().registry.petalStats(petalId("relic"), Rarity::Ultra).modifiers.maxHealth,
               1.7, 1e-9);
}

// Check that flower health petals add up rather than multiply.
// Time O(setup + ticks * tickCost), space O(state).
TEST(flower_health_petals_add_up_rather_than_multiply) {
    if (!contentLoaded()) return;
    // Seven of them multiplied used to put a row of super cacti in the
    // billions; each slot now adds its own bonus to the pool.
    Rig rig;
    rig.tick();
    const double one =
        fixture().registry.petalStats(petalId("relic"), Rarity::Rare).modifiers.maxHealth - 1.0;
    for (int slot = 0; slot < 3; ++slot) rig.equip(slot, "relic", Rarity::Rare);
    rig.tick();
    CHECK_NEAR(rig.modifiers().maxHealthScale, 1.0 + 3.0 * one, 1e-9);
}

// Check that a worn cursor hands its best tier to the pet controls.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_worn_cursor_hands_its_best_tier_to_the_pet_controls) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.tick();
    CHECK(!rig.modifiers().controlsPets);
    rig.equip(0, "cursor", Rarity::Common);
    rig.equip(1, "cursor", Rarity::Epic);
    rig.tick();
    CHECK(rig.modifiers().controlsPets);
    CHECK_EQ(rig.modifiers().petControlRarity, Rarity::Epic);
    rig.equip(1, "rubber", Rarity::Epic);
    rig.tick();
    CHECK(rig.modifiers().controlsPets);
    CHECK_EQ(rig.modifiers().petControlRarity, Rarity::Common);
}

// Check that rubber adds knockback per tier and soaks lightning.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(rubber_adds_knockback_per_tier_and_soaks_lightning) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "rubber", Rarity::Epic);
    rig.equip(1, "rubber", Rarity::Common);
    rig.settleEquips();
    // +1.2 at epic, +0.3 at common, summed.
    CHECK_NEAR(rig.modifiers().knockbackTakenScale, 1.0 + 1.2 + 0.3, 1e-9);
    const auto rubber = rig.petals(0);
    CHECK_EQ(rubber.size(), std::size_t(1));
    if (!rubber.empty()) {
        CHECK(rig.world.get<PetalInstance>(rubber[0]).soaksOwnerLightning);
        CHECK(!rig.world.get<PetalInstance>(rubber[0]).soaksOwnerDamage);
    }
}

// Check that an amulet turns its tiers share of overheal into shield.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(an_amulet_turns_its_tiers_share_of_overheal_into_shield) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "amulet", Rarity::Epic);
    rig.equip(1, "amulet", Rarity::Common);
    rig.settleEquips();
    // +5% a tier, florr's figure: 20% at epic. The better one, not the sum.
    CHECK_NEAR(rig.modifiers().overhealShield, 0.2, 1e-9);
    CHECK_NEAR(fixture().registry.petalStats(petalId("amulet"), Rarity::Ultra).overhealShield,
               0.35, 1e-9);

    Health& health = rig.world.get<Health>(rig.player);
    ShieldState& shield = rig.world.get<ShieldState>(rig.player);
    shield.amount = 0.0;
    health.current = health.max - 10.0;
    // Ten points fill the bar; the other fifty spill, and a fifth of it stays.
    CombatSystem::landHeal(rig.world, rig.player, health, 60.0);
    CHECK_NEAR(health.current, health.max, 1e-9);
    CHECK_NEAR(shield.amount, 10.0, 1e-9);
    // Capped at max health, as a shell's shield is.
    CombatSystem::landHeal(rig.world, rig.player, health, health.max * 100.0);
    CHECK_NEAR(shield.amount, health.max, 1e-9);
}

// Check that a basil grows every heal by florrs bonus and stacks harmonically.
// Time O(T), space O(S) (including contentLoaded() and fixture()).
TEST(a_basil_grows_every_heal_by_florrs_bonus_and_stacks_harmonically) {
    if (!contentLoaded()) return;
    // florr's Heal Bonus, 0.2 + 0.05 a tier: 45% at mythic, 50% at ultra.
    CHECK_NEAR(fixture().registry.petalStats(petalId("basil"), Rarity::Mythic).healBonus, 0.45,
               1e-9);
    CHECK_NEAR(fixture().registry.petalStats(petalId("basil"), Rarity::Ultra).healBonus, 0.5,
               1e-9);
    CHECK_NEAR(fixture().registry.petalStats(petalId("basic"), Rarity::Ultra).healBonus, 0.0,
               1e-12);

    Rig rig;
    Health& health = rig.world.get<Health>(rig.player);
    health.current = health.max - 100.0;
    CombatSystem::landHeal(rig.world, rig.player, health, 10.0);
    CHECK_NEAR(health.current, health.max - 90.0, 1e-9);

    rig.equip(0, "basil", Rarity::Mythic);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().healBonus, 0.45, 1e-9);
    // On the ring like any other petal: it has a body, unlike a disc -- one
    // that mobs pass through (user's rule; see combat_tests).
    const auto basils = rig.petals(0);
    CHECK_EQ(basils.size(), std::size_t(1));
    if (!basils.empty()) CHECK(rig.world.get<PetalInstance>(basils[0]).ignoresMobs);
    CHECK(!fixture().registry.petal(petalId("basic")).ignoresMobs);

    // Harmonically: best first, the n-th best at 1/n -- the mythic counts
    // half once an ultra is worn, and a third once two are.
    rig.equip(1, "basil", Rarity::Ultra);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().healBonus, 0.5 + 0.45 / 2.0, 1e-9);
    rig.equip(2, "basil", Rarity::Ultra);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().healBonus, 0.5 + 0.5 / 2.0 + 0.45 / 3.0, 1e-9);
    Health& grown = rig.world.get<Health>(rig.player);
    grown.current = grown.max - 100.0;
    CombatSystem::landHeal(rig.world, rig.player, grown, 10.0);
    CHECK_NEAR(grown.current, grown.max - 81.0, 1e-9);
    // Still never past max.
    CombatSystem::landHeal(rig.world, rig.player, grown, grown.max);
    CHECK_NEAR(grown.current, grown.max, 1e-9);
}

// Check that a basil grows the heal an amulet keeps the overflow of.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_basil_grows_the_heal_an_amulet_keeps_the_overflow_of) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basil", Rarity::Ultra);
    rig.equip(1, "amulet", Rarity::Epic);
    rig.settleEquips();
    Health& health = rig.world.get<Health>(rig.player);
    ShieldState& shield = rig.world.get<ShieldState>(rig.player);
    shield.amount = 0.0;
    health.current = health.max - 10.0;
    // 40 grows to 60: ten fill the bar, fifty spill, and the amulet keeps a fifth.
    CombatSystem::landHeal(rig.world, rig.player, health, 40.0);
    CHECK_NEAR(health.current, health.max, 1e-9);
    CHECK_NEAR(shield.amount, 10.0, 1e-9);
}

// Check that a disc resists collisions by florrs curve and does not stack.
// Time O(T), space O(S) (including contentLoaded() and fixture()).
TEST(a_disc_resists_collisions_by_florrs_curve_and_does_not_stack) {
    if (!contentLoaded()) return;
    // florr's 1 - 0.91^(tier+1): 9% at common, 1 - 0.91^7 at ultra.
    CHECK_NEAR(fixture().registry.petalStats(petalId("disc"), Rarity::Common).collisionResist,
               0.09, 1e-9);
    CHECK_NEAR(fixture().registry.petalStats(petalId("disc"), Rarity::Ultra).collisionResist,
               1.0 - std::pow(0.91, 7), 1e-9);
    CHECK_NEAR(fixture().registry.petalStats(petalId("basic"), Rarity::Ultra).collisionResist,
               0.0, 1e-12);

    Rig rig;
    rig.world.add<PlayerVisuals>(rig.player);
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().collisionDamageTakenScale, 1.0, 1e-12);
    rig.equip(0, "disc", Rarity::Epic);
    rig.equip(1, "disc", Rarity::Common);
    rig.settleEquips();
    // The better one alone: the common is a spare.
    CHECK_NEAR(rig.modifiers().collisionDamageTakenScale, std::pow(0.91, 4), 1e-9);
    // Worn, never out: florr gives it no body on the ring. Other flowers see
    // it as the ring drawn around this one.
    CHECK(rig.petals(0).empty());
    CHECK(rig.world.get<PlayerVisuals>(rig.player).equipFlags & EquipDisc);
}

// Check that a bandage carries florrs undead figures and does not stack.
// Time O(T), space O(S) (including contentLoaded() and fixture()).
TEST(a_bandage_carries_florrs_undead_figures_and_does_not_stack) {
    if (!contentLoaded()) return;
    // florr's tooltip: Undead 1.5 s x 1.4^tier, Unrevivable 30 s, Body
    // Damage -75%, the last two flat.
    const PetalStats mythic = fixture().registry.petalStats(petalId("bandage"), Rarity::Mythic);
    CHECK_NEAR(mythic.undeadMillis, 1500.0 * std::pow(1.4, 5), 1e-6);
    CHECK_NEAR(fixture().registry.petalStats(petalId("bandage"), Rarity::Ultra).undeadMillis,
               1500.0 * std::pow(1.4, 6), 1e-6);
    CHECK_NEAR(fixture().registry.petalStats(petalId("bandage"), Rarity::Common).undeadMillis,
               1500.0, 1e-9);
    CHECK_NEAR(mythic.unrevivableMillis, 30000.0, 1e-9);
    CHECK_NEAR(mythic.undeadBodyDamageCut, 0.75, 1e-12);
    CHECK_NEAR(fixture().registry.petalStats(petalId("basic"), Rarity::Ultra).undeadMillis, 0.0,
               1e-12);

    Rig rig;
    rig.settleEquips();
    CHECK_NEAR(rig.modifiers().undeadMillis, 0.0, 1e-12);
    rig.equip(0, "bandage", Rarity::Common);
    rig.equip(1, "bandage", Rarity::Mythic);
    rig.settleEquips();
    // The better one alone: the common is a spare.
    CHECK_NEAR(rig.modifiers().undeadMillis, 1500.0 * std::pow(1.4, 5), 1e-6);
    CHECK_NEAR(rig.modifiers().unrevivableMillis, 30000.0, 1e-9);
    CHECK_NEAR(rig.modifiers().undeadBodyDamageScale, 0.25, 1e-12);
    // Worn, never out: florr gives it no body on the ring.
    CHECK(rig.petals(0).empty());
    CHECK(rig.petals(1).empty());
}

// Check that without an amulet overheal is simply lost.
// Time O(T), space O(S) (including contentLoaded() and settleEquips()).
TEST(without_an_amulet_overheal_is_simply_lost) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.settleEquips();
    Health& health = rig.world.get<Health>(rig.player);
    ShieldState& shield = rig.world.get<ShieldState>(rig.player);
    shield.amount = 0.0;
    CombatSystem::landHeal(rig.world, rig.player, health, 500.0);
    CHECK_NEAR(health.current, health.max, 1e-9);
    CHECK_NEAR(shield.amount, 0.0, 1e-12);
}

// Check that a carrot is fired as a shot that bounces.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_carrot_is_fired_as_a_shot_that_bounces) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "carrot");
    rig.settleEquips();
    rig.setFlags(net::InputAttack);
    int shots = 0;
    bool bounces = true;
    // Check whether the simulation reached the expected state.
    // Callback time O(entities), space O(1).
    CHECK(rig.tickUntil([&] {
        Query<ProjectileTag, Projectile> query{rig.world};
        // Count matching projectiles.
        // Callback time O(1), space O(1).
        query.each([&](Entity, ProjectileTag&, Projectile& projectile) {
            ++shots;
            bounces = bounces && projectile.bouncesOffWalls;
        });
        return shots > 0;
    }, 200));
    CHECK(bounces);
}

// ---------------------------------------------------------------------------
// The Champion's Crown
// ---------------------------------------------------------------------------

namespace {

/// A second flower beside the rig's own, carrying everything the rig's does.
/// Add the flower.
/// Time O(1), space O(1).
Entity addFlower(Rig& rig, Vec2 at, Realm realm = Realm::Overworld) {
    const Entity e = rig.world.create();
    rig.world.add<PlayerTag>(e);
    rig.world.add<Transform>(e, Transform{at, 0.0, realm});
    rig.world.add<Motion>(e);
    rig.world.add<Knockback>(e);
    rig.world.add<Body>(e, Body{kPlayerBaseRadius, 1.0});
    rig.world.add<Health>(e, Health{maxHealthForLevel(1), maxHealthForLevel(1), 0.0, 0.0});
    rig.world.add<Faction>(e, Faction{Team::Players, false});
    rig.world.add<PlayerProgress>(e, PlayerProgress{});
    rig.world.add<PlayerInput>(e);
    rig.world.add<PlayerModifiers>(e);
    rig.world.add<PlayerLocation>(e);
    rig.world.add<Loadout>(e);
    rig.world.add<PetalRing>(e);
    rig.world.add<Afflictions>(e);
    rig.world.add<HitCooldowns>(e);
    return e;
}

// Equip the petal on the selected player.
// Time O(T), space O(S) (including petalId()).
void equipOn(Rig& rig, Entity flower, int slot, const char* id, Rarity rarity = Rarity::Common) {
    LoadoutSlot& s = rig.world.get<Loadout>(flower).slots[static_cast<std::size_t>(slot)];
    s.configIndex = petalId(id);
    s.rarity = rarity;
}

/// The petals a crown has lent `flower`: zero or one.
/// Choose the destination for the lent.
/// Time O(petals), space O(1).
std::vector<Entity> lentTo(Rig& rig, Entity flower) {
    std::vector<Entity> out;
    Query<PetalTag, PetalInstance> query{rig.world};
    // Collect matching petals.
    // Callback time O(1), space O(1) (amortized).
    query.each([&](Entity e, PetalTag&, PetalInstance& instance) {
        if (instance.owner == flower && instance.slot == kLentPetalSlot) out.push_back(e);
    });
    return out;
}

/// What a crown of `tier` lends -- a Basic of its own tier. Eternal is the tier
/// florr has the crown at, and the one every test below wears.
/// Get the lent stats.
/// Time O(T), space O(S) (including fixture() and petalId()).
PetalStats lentStats(Rarity tier = Rarity::Eternal) {
    return fixture().registry.petalStats(petalId(kCrownLentPetalId), tier);
}

} // namespace

// Check that a crown lends a flower in reach a basic of its tier once its reload has run.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_crown_lends_a_flower_in_reach_a_basic_of_its_tier_once_its_reload_has_run) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.world.add<PlayerVisuals>(rig.player);
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    rig.tick();
    const double lentAt = rig.now;
    // Worn on the head, and on no ring.
    CHECK(rig.world.get<PlayerVisuals>(rig.player).equipFlags & EquipCrown);
    CHECK(rig.petals().empty());
    // A new loan serves the lent petal's reload first, as an equip does.
    CHECK(lentTo(rig, other).empty());
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.now >= lentAt + lentStats().reloadMillis - 1e-9);
    CHECK(rig.now < lentAt + lentStats().reloadMillis + net::kTickMillis);

    const std::vector<Entity> lent = lentTo(rig, other);
    CHECK_EQ(lent.size(), std::size_t(1));
    if (lent.empty()) return;
    const PetalInstance& instance = rig.world.get<PetalInstance>(lent[0]);
    CHECK_EQ(instance.configIndex, petalId(kCrownLentPetalId));
    CHECK(instance.rarity == Rarity::Eternal);
    CHECK(instance.creditTo == rig.player);
    CHECK_EQ(rig.world.get<Replicated>(lent[0]).typeIndex, petalId(kCrownLentPetalId));
    CHECK(rig.world.get<Replicated>(lent[0]).rarity == Rarity::Eternal);
    CHECK_NEAR(rig.healthOf(lent[0]), lentStats().health, 1e-9);
    // And to its own wearer, on the same reload.
    const std::vector<Entity> own = lentTo(rig, rig.player);
    CHECK_EQ(own.size(), std::size_t(1));
    if (own.empty()) return;
    CHECK(rig.world.get<PetalInstance>(own[0]).creditTo == rig.player);
    CHECK(rig.world.get<PetalInstance>(own[0]).rarity == Rarity::Eternal);
}

// Check that a wearer keeps its own crowns basic beside a better crown.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_wearer_keeps_its_own_crowns_basic_beside_a_better_crown) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Common);
    const Entity rival = addFlower(rig, {1100.0, 1000.0});
    equipOn(rig, rival, 0, "champion_crown", Rarity::Mythic);
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] {
        return !lentTo(rig, rig.player).empty() && !lentTo(rig, rival).empty();
    }));
    const PetalInstance& own = rig.world.get<PetalInstance>(lentTo(rig, rig.player).front());
    CHECK(own.creditTo == rig.player);
    CHECK(own.rarity == Rarity::Common);
    CHECK(rig.world.get<PetalInstance>(lentTo(rig, rival).front()).creditTo == rival);
}

// Check that a crown lends at most its count and keeps the flowers it already lends.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_crown_lends_at_most_its_count_and_keeps_the_flowers_it_already_lends) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    // Five more flowers than the crown has Basics for, the wearer aside, each
    // a step further out than the last.
    std::vector<Entity> flowers;
    for (int i = 0; i < kCrownMaxLoans + 4; ++i) {
        flowers.push_back(addFlower(rig, {1000.0 + 10.0 * (i + 1), 1000.0}));
    }
    // Get the number of lents.
    // Callback time O(flowers * petals), space O(1).
    const auto lentCount = [&] {
        int n = static_cast<int>(lentTo(rig, rig.player).size());
        for (const Entity flower : flowers) n += static_cast<int>(lentTo(rig, flower).size());
        return n;
    };
    // Check whether the simulation reached the expected state.
    // Callback time O(flowers * petals), space O(1).
    CHECK(rig.tickUntil([&] { return lentCount() > 0; }));
    rig.tick();
    // The wearer's own, and the nearest flowers to it for the rest.
    CHECK_EQ(lentCount(), kCrownMaxLoans);
    CHECK_EQ(lentTo(rig, rig.player).size(), std::size_t(1));
    for (int i = 0; i < static_cast<int>(flowers.size()); ++i) {
        CHECK_EQ(lentTo(rig, flowers[static_cast<std::size_t>(i)]).size(),
                 std::size_t(i < kCrownMaxLoans - 1 ? 1 : 0));
    }

    // A newcomer nearer than any of them takes nobody's place...
    const Entity last = flowers.back();
    rig.world.get<Transform>(last).position = {1005.0, 1000.0};
    rig.tick(5);
    CHECK(lentTo(rig, last).empty());
    CHECK_EQ(lentCount(), kCrownMaxLoans);

    // ...but a place one leaves is the nearest waiting flower's.
    rig.world.get<Transform>(flowers.front()).position = {1000.0 + kCrownLendRadius + 1.0, 1000.0};
    rig.tick();
    CHECK(lentTo(rig, flowers.front()).empty());
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, last).empty(); }));
    CHECK(rig.world.get<PetalInstance>(lentTo(rig, last).front()).creditTo == rig.player);
    CHECK_EQ(lentCount(), kCrownMaxLoans);
}

// Check that a flower a full crown turns away is lent by the next crown in reach.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_flower_a_full_crown_turns_away_is_lent_by_the_next_crown_in_reach) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity rival = addFlower(rig, {1500.0, 1000.0});
    equipOn(rig, rival, 0, "champion_crown", Rarity::Eternal);
    std::vector<Entity> flowers;
    for (int i = 0; i < kCrownMaxLoans; ++i) {
        flowers.push_back(addFlower(rig, {1000.0 + 5.0 * (i + 1), 1000.0}));
    }
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, flowers.front()).empty(); }));
    rig.tick();
    // The wearer and 24 of them are the first crown's; the farthest, turned
    // away, is the rival's though the first is nearer.
    for (int i = 0; i < kCrownMaxLoans; ++i) {
        const std::vector<Entity> lent = lentTo(rig, flowers[static_cast<std::size_t>(i)]);
        CHECK_EQ(lent.size(), std::size_t(1));
        if (lent.empty()) continue;
        CHECK(rig.world.get<PetalInstance>(lent.front()).creditTo ==
              (i < kCrownMaxLoans - 1 ? rig.player : rival));
    }
}

// Check that a crowns slot counts its basics out on the field.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_crowns_slot_counts_its_basics_out_on_the_field) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    rig.tick();
    // A gauge: it reads 0 while the loans reload, rather than nothing.
    CHECK_NEAR(rig.slotCounter(0), 0.0, 1e-9);
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    rig.tick();
    CHECK_NEAR(rig.slotCounter(0), 2.0, 1e-9);
    // A mimic of it prints the same figure.
    rig.equip(1, "mimic", Rarity::Eternal);
    rig.tick();
    CHECK_NEAR(rig.slotCounter(1), 2.0, 1e-9);

    // One broken is one fewer out.
    rig.world.add<Dead>(lentTo(rig, other).front());
    rig.reap();
    rig.tick(2);
    CHECK_NEAR(rig.slotCounter(0), 1.0, 1e-9);
    // Any other petal has none.
    rig.equip(2, "basic");
    rig.tick();
    CHECK_NEAR(rig.slotCounter(2), -1.0, 1e-9);
}

// Check that a lent petal goes when its flower leaves reach and a new loan reloads again.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_lent_petal_goes_when_its_flower_leaves_reach_and_a_new_loan_reloads_again) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1000.0 + kCrownLendRadius, 1000.0});
    // The edge of the reach counts.
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    const Entity first = lentTo(rig, other).front();

    rig.world.get<Transform>(other).position = {1000.0 + kCrownLendRadius + 1.0, 1000.0};
    rig.tick();
    CHECK(lentTo(rig, other).empty());
    CHECK(!rig.world.isAlive(first));

    rig.world.get<Transform>(other).position = {1300.0, 1000.0};
    rig.tick();
    const double lentAt = rig.now;
    CHECK(lentTo(rig, other).empty());
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.now >= lentAt + lentStats().reloadMillis - 1e-9);
}

// Check that a broken lent petal comes back after its reload.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_broken_lent_petal_comes_back_after_its_reload) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));

    // Killed in combat: marked Dead, and reaped at the end of the tick.
    rig.world.add<Dead>(lentTo(rig, other).front());
    rig.reap();
    rig.tick();
    const double brokeAt = rig.now;
    CHECK(lentTo(rig, other).empty());
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.now >= brokeAt + lentStats().reloadMillis - 1e-9);
    CHECK(rig.now < brokeAt + lentStats().reloadMillis + net::kTickMillis);

    // Worn down to nothing without combat's mark, it goes all the same.
    rig.damage(lentTo(rig, other).front(), lentStats().health);
    rig.tick();
    CHECK(lentTo(rig, other).empty());
}

// Check that a loan ends with the crown.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_loan_ends_with_the_crown) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    rig.unequip(0);
    rig.tick();
    CHECK(lentTo(rig, other).empty());

    // And with its wearer going down.
    rig.equip(0, "champion_crown", Rarity::Eternal);
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    rig.world.get<Health>(rig.player).current = 0.0;
    rig.tick();
    CHECK(lentTo(rig, other).empty());
}

// Check that a crown lends nothing into another realm.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_crown_lends_nothing_into_another_realm) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1000.0, 1000.0}, Realm::Arena);
    rig.tick(static_cast<int>(lentStats().reloadMillis / net::kTickMillis) + 10);
    CHECK(lentTo(rig, other).empty());
}

// Check that the nearest crown holds the loan.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_nearest_crown_holds_the_loan) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity rival = addFlower(rig, {1500.0, 1000.0});
    equipOn(rig, rival, 0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1400.0, 1000.0});
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.world.get<PetalInstance>(lentTo(rig, other).front()).creditTo == rival);

    // Walked over to the first, the loan changes hands without a reload.
    const Entity petal = lentTo(rig, other).front();
    rig.world.get<Transform>(other).position = {1100.0, 1000.0};
    rig.tick();
    CHECK(rig.world.isAlive(petal));
    CHECK(rig.world.get<PetalInstance>(petal).creditTo == rig.player);
}

// Check that a lent petal takes the last place on its flowers ring.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_lent_petal_takes_the_last_place_on_its_flowers_ring) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    equipOn(rig, other, 0, "basic");
    // Frozen, as Rig::freezeRing freezes the rig's own: three places, then --
    // the basic, the anchor, and the loan.
    equipOn(rig, other, Rig::kAnchorSlot, "anchor");
    // Look up the petal.
    // Callback time O(petals), space O(1).
    const auto petalIn = [&](int slot) {
        Entity found = NULL_ENTITY;
        Query<PetalTag, PetalInstance> query{rig.world};
        // Find the matching petal.
        // Callback time O(1), space O(1).
        query.each([&](Entity e, PetalTag&, PetalInstance& instance) {
            if (instance.owner == other && instance.slot == slot) found = e;
        });
        return found;
    };
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] {
        return petalIn(0) != NULL_ENTITY && petalIn(Rig::kAnchorSlot) != NULL_ENTITY &&
               !lentTo(rig, other).empty();
    }));
    rig.settleRing();
    const Vec2 centre = rig.position(other);
    const double basicAngle = (rig.position(petalIn(0)) - centre).angle();
    const double lentAngle = (rig.position(lentTo(rig, other).front()) - centre).angle();
    CHECK_NEAR(wrapAngle(lentAngle - basicAngle), -kTau / 3.0, 0.02);
}

// Check that the lent basic follows the crowns tier.
// Time O(setup + ticks * tickCost), space O(state).
TEST(the_lent_basic_follows_the_crowns_tier) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Common);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.world.get<PetalInstance>(lentTo(rig, other).front()).rarity == Rarity::Common);
    CHECK_NEAR(rig.healthOf(lentTo(rig, other).front()), lentStats(Rarity::Common).health, 1e-9);

    // A better crown is a different petal: the common one goes, and the epic
    // one serves its own reload before it comes out.
    const Entity common = lentTo(rig, other).front();
    rig.equip(0, "champion_crown", Rarity::Epic);
    rig.tick();
    const double swappedAt = rig.now;
    CHECK(!rig.world.isAlive(common));
    CHECK(lentTo(rig, other).empty());
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.now >= swappedAt + lentStats(Rarity::Epic).reloadMillis - 1e-9);
    CHECK(rig.world.get<PetalInstance>(lentTo(rig, other).front()).rarity == Rarity::Epic);
    CHECK_NEAR(rig.healthOf(lentTo(rig, other).front()), lentStats(Rarity::Epic).health, 1e-9);
}

// Check that the universal crown lends apex basics.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(the_universal_crown_lends_apex_basics) {
    if (!contentLoaded()) return;
    CHECK(crownLentRarity(Rarity::Universal) == Rarity::Apex);
    CHECK(crownLentRarity(Rarity::Apex) == Rarity::Apex);
    CHECK(crownLentRarity(Rarity::Mythic) == Rarity::Mythic);
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Universal);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.world.get<PetalInstance>(lentTo(rig, other).front()).rarity == Rarity::Apex);
    CHECK_NEAR(rig.healthOf(lentTo(rig, other).front()), lentStats(Rarity::Apex).health, 1e-9);
}

// Check that a wearers best crown sets the tier and a mimic counts.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(a_wearers_best_crown_sets_the_tier_and_a_mimic_counts) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Rare);
    rig.equip(3, "champion_crown", Rarity::Common);
    const Entity other = addFlower(rig, {1300.0, 1000.0});
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    CHECK(rig.world.get<PetalInstance>(lentTo(rig, other).front()).rarity == Rarity::Rare);

    // A legendary mimic beside the common crown is a legendary crown.
    rig.equip(4, "mimic", Rarity::Legendary);
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] {
        return !lentTo(rig, other).empty() &&
               rig.world.get<PetalInstance>(lentTo(rig, other).front()).rarity ==
                   Rarity::Legendary;
    }));
}

// Check that a nearer crown of another tier lends its own.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_nearer_crown_of_another_tier_lends_its_own) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "champion_crown", Rarity::Eternal);
    const Entity rival = addFlower(rig, {1500.0, 1000.0});
    equipOn(rig, rival, 0, "champion_crown", Rarity::Mythic);
    const Entity other = addFlower(rig, {1400.0, 1000.0});
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    const Entity mythic = lentTo(rig, other).front();
    CHECK(rig.world.get<PetalInstance>(mythic).creditTo == rival);
    CHECK(rig.world.get<PetalInstance>(mythic).rarity == Rarity::Mythic);

    rig.world.get<Transform>(other).position = {1100.0, 1000.0};
    rig.tick();
    CHECK(!rig.world.isAlive(mythic));
    // Check whether the requested server holds the lease.
    // Callback time O(petals), space O(1).
    CHECK(rig.tickUntil([&] { return !lentTo(rig, other).empty(); }));
    const PetalInstance& eternal = rig.world.get<PetalInstance>(lentTo(rig, other).front());
    CHECK(eternal.creditTo == rig.player);
    CHECK(eternal.rarity == Rarity::Eternal);
}

// Check that admin faster stacked ring stays outside the flower and lands hits.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_faster_stacked_ring_stays_outside_the_flower_and_lands_hits) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "basic", Rarity::Admin);
    for (int slot = 1; slot < kLoadoutActiveSlots; ++slot) rig.equip(slot, "faster", Rarity::Admin);
    rig.setFlags(net::InputAttack);
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const double radius = rig.ring().radius;
    const Entity mob = addMob(rig, rig.position(rig.player) + Vec2{radius * 1.25, 0});
    rig.world.get<Body>(mob).radius = 35;
    rig.world.get<Health>(mob) = Health{1e9, 1e9};
    CombatSystem combat;
    for (int i = 0; i < 120; ++i) {
        rig.tick();
        CHECK(rig.radiusOf(petal) > radius * 0.7);
        CHECK(rig.radiusOf(petal) < radius * 2.0);
        ricochetCombatTick(rig, combat);
    }
    CHECK(rig.world.get<Health>(mob).current < 1e9);
}

// Check that admin powder speed is effective and resets when unequipped.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_powder_speed_is_effective_and_resets_when_unequipped) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "powder", Rarity::Admin);
    rig.withMovement();
    rig.setMove(0);
    rig.tick(90);
    CHECK(rig.world.get<PlayerModifiers>(rig.player).adminSpeed);
    CHECK(rig.world.get<Motion>(rig.player).velocity.length() > kPlayerMaxSpeed * 15.0);
    rig.unequip(0);
    rig.tick(90);
    CHECK(!rig.world.get<PlayerModifiers>(rig.player).adminSpeed);
    CHECK(rig.world.get<Motion>(rig.player).velocity.length() < kPlayerMaxSpeed * 1.1);
}

// Check that admin web has a snail slow and larger longer lived field.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_web_has_a_snail_slow_and_larger_longer_lived_field) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "web", Rarity::Admin);
    rig.settleEquips();
    rig.settleRing();
    rig.setFlags(net::InputAttack);
    rig.tick();
    Query<GroundEffect, Lifetime> fields{rig.world};
    CHECK_EQ(fields.count(), std::size_t(1));
    // Check each field against the expected state.
    // Callback time O(1), space O(1).
    fields.each([&](Entity, GroundEffect& field, Lifetime& lifetime) {
        CHECK_NEAR(field.slowFactor, 0.05, 1e-9);
        CHECK(field.radius > 1000.0);
        CHECK_NEAR(lifetime.remainingSeconds, 30.0, 1e-9);
    });
}

// Check that the icosahedron scaled armor is spawned and blunts real damage.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(icosahedron_scaled_armor_is_spawned_and_blunts_real_damage) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron", Rarity::Apex);
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();
    const double armor = 10.0 * petalStatScale(Rarity::Apex);
    CHECK_NEAR(rig.world.get<Armor>(petal).amount, armor, 1e-9);
    const double before = rig.world.get<Health>(petal).current;
    const Entity mob = addMob(rig, rig.position(petal));
    CombatSystem combat;
    combat.applyDamage(rig.world, petal, mob, armor + 7.0, rig.now, DamageKind::Recoil);
    CHECK_NEAR(rig.world.get<Health>(petal).current, before - 7.0, 1e-9);
}

// Check that the icosahedron reaches a distant moving second target within one second.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_reaches_a_distant_moving_second_target_within_one_second) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron");
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 start = rig.position(petal);
    const Entity first = addMob(rig, start);
    const Entity second = addMob(rig, start + Vec2{10000, 0});
    rig.world.add<ContactDamage>(first, ContactDamage{1000000.0});
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    CHECK_EQ(rig.world.get<PetalInstance>(petal).ricochet.hits, 1);
    CHECK(rig.world.get<PetalInstance>(petal).ricochet.protectSecondHit);
    const double started = rig.now;
    for (int i = 0; i < 60 && rig.world.get<PetalInstance>(petal).ricochet.hits < 2; ++i) {
        rig.world.get<Transform>(second).position.x += 100.0;
        rig.tick();
        ricochetCombatTick(rig, combat);
    }
    CHECK(rig.now - started <= 1050.0); // One tick to acquire the target.
    CHECK_EQ(rig.world.get<PetalInstance>(petal).ricochet.hits, 2);
    CHECK(rig.world.get<Health>(second).current < 10000.0);
}

// Check that the icosahedron admin chain stops at its rarity limit without rehitting mobs.
// Time O(setup + ticks * tickCost), space O(state).
TEST(icosahedron_admin_chain_stops_at_its_rarity_limit_without_rehitting_mobs) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "icosahedron", Rarity::Admin);
    rig.freezeRing();
    rig.settleEquips();
    rig.settleRing();
    const Entity petal = rig.petals(0).front();
    const Vec2 start = rig.position(petal);
    std::vector<Entity> mobs;
    for (int i = 0; i < 40; ++i) {
        const Entity mob = addMob(rig, start + Vec2{(i % 8) * 18.0, (i / 8) * 18.0});
        rig.world.get<Health>(mob) = Health{1e9, 1e9};
        mobs.push_back(mob);
    }
    CHECK_EQ(rig.world.get<PetalInstance>(petal).ricochet.maxHits, 32);
    CombatSystem combat;
    ricochetCombatTick(rig, combat);
    for (int i = 0; i < 400 && rig.world.get<PetalInstance>(petal).ricochet.hits < 32; ++i) {
        rig.tick();
        ricochetCombatTick(rig, combat);
    }
    const auto& flight = rig.world.get<PetalInstance>(petal).ricochet;
    CHECK_EQ(flight.hits, 32);
    CHECK(flight.returning);
    int hit = 0;
    for (const Entity mob : mobs) hit += rig.world.get<Health>(mob).current < 1e9;
    CHECK_EQ(hit, 32);
    // Check whether the effect is active.
    // Callback time O(1), space O(1).
    CHECK(rig.tickUntil([&] { return !rig.world.get<PetalInstance>(petal).ricochet.active; }, 120));
    CHECK_NEAR(rig.world.get<PetalInstance>(petal).ricochet.readyAtMillis - rig.now, 1250.0, 1e-6);
}

// Check that admin sparkle two to 64 stats spawn without combat overflow.
// Time O(T), space O(S) (including contentLoaded() and equip()).
TEST(admin_sparkle_two_to_64_stats_spawn_without_combat_overflow) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "sparkle", Rarity::Admin);
    rig.settleEquips();
    const Entity petal = rig.petals(0).front();
    constexpr double limit = 0x1p64;
    CHECK_NEAR(rig.world.get<Health>(petal).max, limit, 0.01);
    CHECK_NEAR(rig.world.get<Armor>(petal).amount, limit, 0.01);
    CHECK_NEAR(rig.world.get<ContactDamage>(petal).amount, limit, 0.01);
    const Entity mob = addMob(rig, rig.position(petal));
    CombatSystem combat;
    combat.applyDamage(rig.world, petal, mob, limit * 1.25, rig.now, DamageKind::Recoil);
    CHECK_NEAR(rig.world.get<Health>(petal).current, limit * 0.75, 0.01);
    combat.applyDamage(rig.world, mob, petal, limit, rig.now);
    CHECK(std::isfinite(rig.world.get<Health>(mob).current));
    CHECK(rig.world.get<Health>(mob).current <= 0);
}

// Check that admin orb keeps mana full and pays costs larger than the pool.
// Time O(setup + ticks * tickCost), space O(state).
TEST(admin_orb_keeps_mana_full_and_pays_costs_larger_than_the_pool) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "magic_orb", Rarity::Admin);
    rig.equip(1, "magicmissile");
    rig.settleEquips();
    CHECK(!rig.petals(1).empty()); // Costs 30, while the pool only holds 1.
    CHECK(rig.world.get<ManaPool>(rig.player).infinite);
    CHECK(rig.world.get<ManaPool>(rig.player).canAfford(1e57));
    for (int i = 0; i < 4; ++i) {
        rig.world.get<ManaPool>(rig.player).current = 0;
        rig.world.add<Dead>(rig.petals(1).front(), Dead{});
        rig.tick(60);
        CHECK(!rig.petals(1).empty());
        const auto& mana = rig.world.get<ManaPool>(rig.player);
        CHECK_NEAR(mana.current, mana.max, 0.01);
        CHECK(std::isfinite(mana.current));
        CHECK(std::isfinite(mana.max));
    }
    rig.unequip(0);
    rig.tick();
    const auto& mana = rig.world.get<ManaPool>(rig.player);
    CHECK(!mana.infinite);
    CHECK(!mana.canAfford(30));
    CHECK_NEAR(mana.max, 0, 0.01);
}

/// A flower whose pool is far past 75 points with a starfish worn, set to
/// `fraction` of its max. The line is 75% of the pool, so a flat-75 HP guard
/// would leave every case here alone.
struct StarfishRig : Rig {
    // Initialize the starfish rig.
    // Time O(T), space O(S) (including equip() and settleEquips()).
    explicit StarfishRig(double fraction) {
        world.get<PlayerProgress>(player).level = 5;
        equip(0, "starfish");
        settleEquips();
        Health& health = world.get<Health>(player);
        health.current = health.max * fraction;
    }
    // Look up the current.
    // Time O(1), space O(1).
    double current() { return world.get<Health>(player).current; }
    // Get the maximum.
    // Time O(1), space O(1).
    double max() { return world.get<Health>(player).max; }

    /// Health gained over `ticks` ticks, and the biggest single tick's gain.
    /// Get the gain.
    /// Time O(ticks + T), space O(S) (including tick()).
    std::pair<double, double> gainOver(int ticks) {
        double total = 0.0, biggest = 0.0;
        for (int i = 0; i < ticks; ++i) {
            const double before = current();
            tick();
            total += current() - before;
            biggest = std::max(biggest, current() - before);
        }
        return {total, biggest};
    }
};

/// The flower's own regen, which every flower has whatever it wears.
constexpr double kBaseRegenPerSecond = 1.0;

// Check that a starfish is a steady regen under three quarters health.
// Time O(T), space O(S) (including contentLoaded() and gainOver()).
TEST(a_starfish_is_a_steady_regen_under_three_quarters_health) {
    if (!contentLoaded()) return;
    StarfishRig rig(0.1);
    CHECK(rig.max() > 300.0);
    // A common starfish adds 2.25/s on top of the flower's own 1/s, spread
    // evenly over the ticks: no burst like a rose's.
    const auto [gained, biggest] = rig.gainOver(ticksFor(4.0));
    CHECK_NEAR(gained, 4.0 * (kBaseRegenPerSecond + 2.25), 0.01);
    CHECK_NEAR(biggest, (kBaseRegenPerSecond + 2.25) * net::kTickSeconds, 1e-6);
}

// Check that a starfish stops once the flower is back over three quarters.
// Time O(T), space O(S) (including contentLoaded() and gainOver()).
TEST(a_starfish_stops_once_the_flower_is_back_over_three_quarters) {
    if (!contentLoaded()) return;
    StarfishRig rig(0.8);
    const auto [gained, biggest] = rig.gainOver(ticksFor(4.0));
    CHECK_NEAR(gained, 4.0 * kBaseRegenPerSecond, 0.01);
    (void)biggest;

    // And it picks up again the moment the bar drops under the line.
    rig.world.get<Health>(rig.player).current = rig.max() * 0.74;
    const auto [regained, _] = rig.gainOver(ticksFor(2.0));
    CHECK_NEAR(regained, 2.0 * (kBaseRegenPerSecond + 2.25), 0.01);
}

TEST(monstera_healing_falls_off_from_the_live_petal_and_stops_during_reload) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.freezeRing();
    rig.equip(0, "monstera", Rarity::Rare);
    rig.world.add<PlayerSkillTree>(rig.player).skills.set(SkillId::Healing, 2);
    rig.settleRing();
    const Entity petal = rig.petalWithSub(0, 0);
    CHECK(petal != NULL_ENTITY);
    if (petal == NULL_ENTITY) return;
    const Vec2 at = rig.position(petal);
    const Entity centre = addFlower(rig, at);
    const Entity halfway = addFlower(rig, at + Vec2{100, 0});
    const Entity edge = addFlower(rig, at + Vec2{200, 0});
    for (Entity flower : {rig.player, centre, halfway, edge}) {
        rig.world.get<Health>(flower).current = 10.0;
    }
    const double talent =
        rig.world.get<PlayerSkillTree>(rig.player).skills.effectScale(SkillId::Healing);
    const double peak = 4.0 * petalHealScale(Rarity::Rare) * talent;
    rig.tick();
    const auto rate = [&](Entity flower) {
        return (rig.healthOf(flower) - 10.0) / net::kTickSeconds - kBaseRegenPerSecond;
    };
    CHECK_NEAR(rate(centre), peak, 1e-6);
    CHECK_NEAR(rate(halfway), peak / 2, 1e-6);
    CHECK_NEAR(rate(edge), 0.0, 1e-6);
    CHECK_NEAR(rate(rig.player), peak * (1.0 - rig.radiusOf(petal) / 200.0), 1e-6);

    rig.damage(petal, rig.healthOf(petal));
    const double before = rig.healthOf(centre);
    rig.tick();
    CHECK(rig.slot(0).broken);
    CHECK_NEAR(rig.modifiers().passiveHealPerSecond, kBaseRegenPerSecond, 1e-9);
    CHECK_NEAR(rig.healthOf(centre) - before, kBaseRegenPerSecond * net::kTickSeconds, 1e-9);
}

TEST(monstera_respects_hostility_realms_and_healing_blocks) {
    if (!contentLoaded()) return;
    Rig rig;
    rig.equip(0, "monstera");
    rig.settleEquips();
    const Vec2 at = rig.position(rig.player);
    const Entity enemy = addFlower(rig, at);
    const Entity elsewhere = addFlower(rig, at, Realm::Maze);
    const Entity blocked = addFlower(rig, at);
    const Entity fallen = addFlower(rig, at);
    rig.world.get<Faction>(enemy).friendlyFireEnabled = true;
    rig.world.get<Afflictions>(blocked).noHealUntilMillis = rig.now + 1000.0;
    rig.world.get<Health>(fallen).current = 0.0;
    for (Entity flower : {enemy, elsewhere, blocked}) rig.world.get<Health>(flower).current = 10.0;
    rig.tick();
    CHECK_NEAR(rig.healthOf(enemy), 10.0 + kBaseRegenPerSecond * net::kTickSeconds, 1e-9);
    CHECK_NEAR(rig.healthOf(elsewhere), 10.0 + kBaseRegenPerSecond * net::kTickSeconds, 1e-9);
    CHECK_NEAR(rig.healthOf(blocked), 10.0, 1e-9);
    CHECK_NEAR(rig.healthOf(fallen), 0.0, 1e-9);
}

// A mob standing on the flower sits in every puff the grains lay, and used to
// be bitten by each one every 500 ms for its five seconds: ~7x the listed
// damage per grain. Each puff now hits it once, so the total is bounded by the
// grain's damage times the puffs laid.
// Check that a mob under the flower takes one hit per pollen puff.
// Time O(setup + ticks * tickCost), space O(state).
TEST(a_mob_under_the_flower_takes_one_hit_per_pollen_puff) {
    if (!contentLoaded()) return;
    for (Rarity rarity : {Rarity::Common, Rarity::Rare, Rarity::Mythic}) {
        Rig rig;
        rig.equip(0, "pollen", rarity);
        rig.settleEquips();
        const Entity mob = addMob(rig, {1000.0, 1000.0});
        rig.world.get<Health>(mob) = Health{1e15, 1e15, 0.0, 0.0};
        rig.setFlags(net::InputDefend);
        CombatSystem combat;
        std::vector<Entity> puffs;
        const int ticks = static_cast<int>(10000.0 / net::kTickMillis);
        for (int i = 0; i < ticks; ++i) {
            rig.tick();
            Query<GroundEffect> fields{rig.world};
            // Collect matching fields.
            // Callback time O(items), space O(1) (amortized).
            fields.each([&](Entity e, GroundEffect&) {
                if (std::find(puffs.begin(), puffs.end(), e) == puffs.end()) puffs.push_back(e);
            });
            ricochetCombatTick(rig, combat);
            rig.reap();
        }
        const double perGrain = fixture().registry.petalStats(petalId("pollen"), rarity).damage;
        const double taken = 1e15 - rig.world.get<Health>(mob).current;
        CHECK(puffs.size() > 1u);
        CHECK(taken >= perGrain);
        CHECK(taken <= perGrain * static_cast<double>(puffs.size()) + 1e-6);
    }
}

// ---------------------------------------------------------------------------
// rarityBuffs: petals.json's per-tier balance buffs
// ---------------------------------------------------------------------------

// Check that rarity buffs apply from their tier up and compound.
// Time O(T), space O(S) (including contentLoaded() and petalId()).
TEST(rarity_buffs_apply_from_their_tier_up_and_compound) {
    if (!contentLoaded()) return;
    const std::uint16_t stacked = petalId("stacked");
    // Look up the entry at these coordinates.
    // Callback time O(T), space O(S) (including fixture()).
    const auto at = [&](Rarity r) { return fixture().registry.petalStats(stacked, r); };
    CHECK_NEAR(at(Rarity::Super).damage, 10.0 * petalStatScale(Rarity::Super), 1e-6);
    CHECK_NEAR(at(Rarity::Super).reloadMillis, 3000.0, 1e-9);
    CHECK_NEAR(at(Rarity::Eternal).damage, 10.0 * petalStatScale(Rarity::Eternal) * 2.0, 1e-6);
    CHECK_NEAR(at(Rarity::Eternal).health, 10.0 * petalStatScale(Rarity::Eternal) * 1.5, 1e-6);
    CHECK_NEAR(at(Rarity::Eternal).reloadMillis, 1500.0, 1e-9);
    // Apex is above eternal, so it takes both entries.
    CHECK_NEAR(at(Rarity::Apex).damage, 10.0 * petalStatScale(Rarity::Apex) * 6.0, 1e-6);
    CHECK_NEAR(at(Rarity::Apex).health, 10.0 * petalStatScale(Rarity::Apex) * 1.5, 1e-6);
    CHECK_NEAR(at(Rarity::Universal).damage,
               10.0 * petalStrengthScale(Rarity::Universal) * 6.0, 1e-6);
}

// Check that an apex egg with extra pets hatches them on top of its trio.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_apex_egg_with_extra_pets_hatches_them_on_top_of_its_trio) {
    if (!contentLoaded()) return;
    CHECK_EQ(fixture().registry.petalStats(petalId("brood"), Rarity::Eternal).extraPets, 0);
    Rig rig;
    rig.equip(0, "brood", Rarity::Apex);
    // An apex squad is three (kApexPetCount), and the buff adds two.
    // Check whether the expected number of pets is present.
    // Callback time O(archetypes), space O(1).
    CHECK(rig.tickUntil([&] { return rig.petCount() == std::size_t(5); }));
    rig.tick(100);
    CHECK_EQ(rig.petCount(), std::size_t(5));
}

// Check that an eternal glitch heals its own pets and swings at nothing.
// Time O(setup + ticks * tickCost), space O(state).
TEST(an_eternal_glitch_heals_its_own_pets_and_swings_at_nothing) {
    if (!contentLoaded()) return;
    const std::uint16_t mender = petalId("mender");
    CHECK(!fixture().registry.petalStats(mender, Rarity::Super).healsOwnPets);
    CHECK(fixture().registry.petalStats(mender, Rarity::Eternal).healsOwnPets);

    Rig rig;
    rig.equip(0, "mender", Rarity::Eternal);
    rig.equip(1, "summoner");
    // Check whether the expected number of pets is present.
    // Callback time O(n log n), space O(log items).
    CHECK(rig.tickUntil([&] { return rig.petCount() == 2 && !rig.petals(0).empty(); }));
    Query<Pet> pets{rig.world};
    const Entity pet = pets.collect().front();
    Health& health = rig.world.get<Health>(pet);
    health.current = 1.0;
    // Parked on the glitch: a pet anywhere else on the field is not touched.
    rig.world.get<Transform>(pet).position =
        rig.world.get<Transform>(rig.petals(0).front()).position;
    rig.tick();
    CHECK(rig.world.get<Health>(pet).current > 1.0);
    CHECK(rig.world.get<Health>(pet).current <= rig.world.get<Health>(pet).max);
}

// Check that golden leaves cut a shovel even below its talent floor.
// Time O(T), space O(S) (including contentLoaded() and petalId()).
TEST(golden_leaves_cut_a_shovel_even_below_its_talent_floor) {
    if (!contentLoaded()) return;
    const std::uint16_t spade = petalId("spade");
    const ReloadScale fastest(0.25, 0.9);
    for (int t = 0; t < kRarityCount; ++t) {
        const Rarity r = static_cast<Rarity>(t);
        const PetalStats s = fixture().registry.petalStats(spade, r);
        const double reload = fastest.apply(s, s.reloadMillis);
        // The talent stops at the floor; the leaves cut a shovel as they cut
        // any petal, below the floor too.
        CHECK_NEAR(reload, std::max(s.reloadMillis * 0.25, s.minReloadMillis) * 0.1, 1e-9);
        if (t < rarityIndex(Rarity::Apex)) {
            CHECK_NEAR(ReloadScale(0.25).apply(s, s.reloadMillis),
                       std::max(s.reloadMillis * 0.25, s.burrowMillis + 1000.0),
                       1e-9);
            CHECK(ReloadScale(0.25, 0.5).apply(s, s.reloadMillis) <
                  ReloadScale(0.25).apply(s, s.reloadMillis));
        }
    }
    // An apex shovel has no floor: half its reload with half off for leaves.
    const PetalStats apex = fixture().registry.petalStats(spade, Rarity::Apex);
    CHECK_NEAR(ReloadScale(1.0, 0.5).apply(apex, apex.reloadMillis), apex.reloadMillis * 0.5,
               1e-9);
    // And every other petal.
    const PetalStats basic = fixture().registry.petalStats(petalId("basic"), Rarity::Common);
    CHECK_NEAR(ReloadScale(1.0, 0.5).apply(basic, 1000.0), 500.0, 1e-9);
}

// Check that only as many copies of a limited petal come out as its limit allows.
// Time O(T), space O(S).
TEST(copies_past_a_petals_limit_never_come_out) {
    Rig rig;
    for (const int slot : {0, 1, 2, 4}) rig.equip(slot, "pair");
    // Get the slots with a petal on the ring.
    // Callback time O(petals), space O(slots).
    const auto out = [&] {
        std::vector<int> slots;
        for (const Entity petal : rig.world.get<Loadout>(rig.player).spawned) {
            const auto* instance = rig.world.tryGet<PetalInstance>(petal);
            if (instance != nullptr && !rig.world.has<Dead>(petal)) slots.push_back(instance->slot);
        }
        std::sort(slots.begin(), slots.end());
        return slots;
    };
    rig.settleEquips();
    rig.tick(100);
    CHECK(out() == (std::vector<int>{0, 1}));
    // The first one taken off: the next in line comes out in its place.
    rig.unequip(0);
    rig.tick(100);
    CHECK(out() == (std::vector<int>{1, 2}));
}

// Check that the only shipped tier buffs are the glitch and egg abilities.
// Time O(items * bytes + T), space O(S).
TEST(the_only_shipped_tier_buffs_are_the_glitch_and_egg_abilities) {
    const ContentRegistry& content = testsupport::shippedContent();
    if (content.petalCount() == 0) return;
    // Get the stats.
    // Callback time O(bytes), space O(bytes).
    const auto stats = [&](const char* id, Rarity r) {
        return content.petalStats(content.petalIndex(id), r);
    };
    // The per-tier stat buffs were reverted (user's rule, 2026-12-02): every
    // tier is the plain 3x ladder again. What stays are two abilities that are
    // not stats -- an apex egg's two extra pets and an eternal glitch healing
    // its wearer's own pets.
    for (std::uint16_t i = 0; i < content.petalCount(); ++i) {
        const PetalConfig& petal = content.petal(i);
        // Disguise: a shorter reload per tier, its ability rather than a stat.
        if (petal.id == "egg" || petal.id == "glitch" || petal.id == "disguise") continue;
        // The mana makers: more of it from eternal up, never damage or health.
        if (petal.id == "magic_leaf" || petal.id == "magic_orb") {
            for (const auto& buff : petal.rarityBuffs)
                CHECK(buff.mana > 1.0 && buff.damage == 1.0 && buff.health == 1.0);
            continue;
        }
        if (!petal.rarityBuffs.empty()) {
            std::printf("    %s still has a tier buff\n", petal.id.c_str());
            CHECK(false);
        }
    }
    CHECK_EQ(stats("egg", Rarity::Apex).extraPets, 2);
    CHECK_EQ(stats("egg", Rarity::Eternal).extraPets, 0);
    CHECK(stats("glitch", Rarity::Eternal).healsOwnPets);
    CHECK(!stats("glitch", Rarity::Super).healsOwnPets);
    // An eternal c++ is the ladder's figure, as is an apex fang.
    const auto& cpp = content.petal(content.petalIndex("c++"));
    CHECK_NEAR(stats("c++", Rarity::Eternal).damage,
               cpp.damage * petalStatScale(Rarity::Eternal), 1e-6);
    const auto& fang = content.petal(content.petalIndex("fang"));
    const auto& wing = content.petal(content.petalIndex("wing"));
    CHECK_NEAR(stats("wing", Rarity::Apex).health, wing.health * petalStatScale(Rarity::Apex), 1e-6);
    CHECK_NEAR(stats("fang", Rarity::Apex).health, fang.health * petalStatScale(Rarity::Apex), 1e-12);
}

TEST(super_pet_rocks_and_bubbles_launch_ultra_copies_from_their_own_health_bands) {
    const auto& registry = testsupport::shippedContent();
    for (const char* id : {"rock", "bubble"}) {
        for (Rarity tier : {Rarity::Ultra, Rarity::Super, Rarity::Eternal, Rarity::Apex}) {
            Rig rig;
            auto& world = rig.world;
            auto& egg = world.get<Loadout>(rig.player).slots[0];
            egg.configIndex = registry.petalIndex(std::string(id) + "_egg");
            egg.rarity = tier;
            const auto tick = [&] {
                rig.now += net::kTickMillis;
                rig.system.run(world, registry, rig.now, net::kTickSeconds,
                               rig.commands, &rig.terrain, &rig.events);
                rig.commands.flush();
            };
            for (int t = 0; t < ticksFor(15) && rig.petCount() == 0; ++t) tick();
            CHECK(rig.petCount() > 0);
            if (!rig.petCount()) continue;
            const auto pets = [&] { return world.get<PetalSlotState>(rig.player).slots[0].pets; };
            const auto parents = pets();
            const Entity parent = parents.front();
            const double full = world.get<Health>(parent).max;
            world.get<Health>(parent).current = full * 0.99;
            tick();
            if (tier == Rarity::Ultra) {
                CHECK_EQ(rig.petCount(), 1u);
                CHECK(!world.has<PetBrood>(parent));
                continue;
            }
            CHECK_EQ(rig.petCount(), parents.size() + 1);
            world.get<Health>(parent).current = full * 0.5;
            tick();
            CHECK_EQ(rig.petCount(), parents.size() + 5);
            for (Entity child : pets()) {
                if (std::find(parents.begin(), parents.end(), child) != parents.end()) continue;
                CHECK_EQ(world.get<Pet>(child).owner, rig.player);
                CHECK_EQ(world.get<Pet>(child).slot, 0);
                CHECK_EQ(world.get<Faction>(child).team, Team::Players);
                CHECK_EQ(world.get<MobType>(child).configIndex, registry.mobIndex(id));
                CHECK_EQ(world.get<MobType>(child).rarity, Rarity::Ultra);
                CHECK(!world.has<Bounty>(child) && !world.has<PetBrood>(child));
                const auto* tether = world.tryGet<HoleTether>(child);
                CHECK(tether && tether->hole == parent && tether->launchRemaining.length() >
                      world.get<Body>(parent).radius + world.get<Body>(child).radius);
                world.get<Health>(child).current *= 0.5;
            }
            world.get<Health>(parent).current = full;
            tick();
            CHECK_EQ(rig.petCount(), parents.size() + 5);
            if (tier == Rarity::Apex) {
                for (Entity e : parents) world.get<Health>(e).current *= 0.01;
                tick();
                CHECK_EQ(rig.petCount(), 30u);
            }
            // Losing a copy must neither spend the egg nor hold a place in the squad.
            rig.now = world.get<Loadout>(rig.player).slots[0].reloadReadyAtMillis;
            tick();
            const Entity lost = pets().back();
            world.get<Transform>(lost).position.x += 2 * kPetRecallDistance;
            tick();
            CHECK(!world.isAlive(lost));
            CHECK(!world.get<Loadout>(rig.player).slots[0].broken);
            world.destroy(parent);
            for (int t = 0; t < ticksFor(2); ++t) tick();
            const auto remaining = pets();
            CHECK(std::none_of(remaining.begin(), remaining.end(), [&](Entity e) {
                const auto* tether = world.tryGet<HoleTether>(e);
                return tether && tether->hole == parent;
            }));
            CHECK_EQ(std::count_if(remaining.begin(), remaining.end(),
                                   [&](Entity e) { return !world.has<HoleTether>(e); }),
                     static_cast<int>(parents.size()));
            rig.unequip(0);
            tick();
            CHECK_EQ(rig.petCount(), 0u);
        }
    }
}

TEST(digger_egg_summons_have_rebalanced_health_and_five_times_original_damage) {
    const auto& registry = testsupport::shippedContent();
    const auto egg = registry.petalIndex("digger_egg");
    CHECK(egg != kNoPetal);
    if (egg == kNoPetal) return;
    for (int tier = rarityIndex(Rarity::Common); tier <= rarityIndex(Rarity::Universal); ++tier) {
        const auto rarity = static_cast<Rarity>(tier);
        Rig rig;
        auto& slot = rig.world.get<Loadout>(rig.player).slots[0];
        slot.configIndex = egg;
        slot.rarity = rarity;
        for (int tick = 0; tick < 2000 && rig.petCount() == 0; ++tick) {
            rig.now += net::kTickMillis;
            rig.system.run(rig.world, registry, rig.now, net::kTickSeconds,
                           rig.commands, &rig.terrain, &rig.events);
            rig.commands.flush();
        }
        CHECK(rig.petCount() > 0);
        Query<Pet, MobType, Health, ContactDamage> pets{rig.world};
        pets.each([&](Entity, Pet&, MobType& type, Health& hp, ContactDamage& damage) {
            CHECK_EQ(type.configIndex, registry.mobIndex("digger"));
            const double strength = rarity == Rarity::Universal ? 3.0 : 1.0;
            const double ladder = petalStatScale(type.rarity) * strength;
            // Original: 500 HP / 12.5 damage. New HP is 75% of the 1000 HP local buff.
            CHECK_NEAR(hp.max, 750.0 * ladder, 1e-6);
            CHECK_NEAR(damage.amount, 62.5 * ladder, 1e-6);
        });
    }
    // The buff belongs to summons, not to the Digger coming out of the hole.
    const auto wild = registry.mobStats(registry.mobIndex("digger"), Rarity::Common);
    CHECK_NEAR(wild.health, 1000.0, 1e-9);
    CHECK_NEAR(wild.damage, 25.0, 1e-9);
}
