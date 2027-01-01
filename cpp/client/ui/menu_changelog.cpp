// The changelog overlay: what changed, newest release first.
//
// An overlay rather than one of the tall list panels -- it hangs under the top
// icon row at a fixed 600x500, which is why its bounds come from
// `ChangelogPanel::bounds` and not from the shared list anchor.
//
// The table below began as the browser build's CHANGELOG array
// (src/changelog.ts, in git history; it ends at August 26, 2026), taken
// verbatim and in its own order -- oldest first -- and is walked backwards to
// paint. Every release since exists only here. A new one is appended at the
// end, with nothing to re-sort and no way to get the order wrong.
//
// Row pitch is written as literals rather than derived from the face's line
// height: the reference advances 25px under a date and 24px under a bullet
// whatever the face's own leading is, and deriving it would put every row of a
// 7896px list a little further out of place than the row above it.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "client/ui/menu_theme.h"
#include "client/ui/menus.h"
#include "client/ui/text.h"

namespace flix {

using namespace flix::ui;

namespace {

constexpr double kPadding = 20.0;
/// Chrome above the scrolling body: the title row and the header buttons.
constexpr double kHeaderHeight = 40.0;
constexpr double kScrollbarWidth = 10.0;
/// A date row advances 25, a bullet 24, and 15 separates two entries.
constexpr double kDatePitch = 25.0;
constexpr double kBulletPitch = 24.0;
constexpr double kEntryGap = 15.0;
/// A change too wide for the panel wraps; each line after its first sits this
/// far below the one above it, closer than a new bullet would.
constexpr double kWrapPitch = 18.0;
constexpr double kChangeSize = 14.0;
/// Bullet glyph to change text.
constexpr double kBulletIndent = 20.0;
/// One wheel notch is ~100px of deltaY in a browser, and this panel consumes
/// that unscaled, so the same gesture covers the ground it covers in the
/// reference.
constexpr double kWheelStep = 100.0;

/// The card's own colours come from kChangelogSkin; this is the border shade
/// reused as a rule and a scrollbar thumb on the body.
constexpr std::uint32_t kBodyBorder = kChangelogSkin.border;
constexpr std::uint32_t kLinkFill = 0xD8F7FFu;

constexpr int kMaxChanges = 96;

struct ChangelogEntry {
    const char* date;
    const char* changes[kMaxChanges];
};

constexpr ChangelogEntry kChangelog[] = {
    {"October 18, 2025", {"Added changelog"}},
    {"October 19, 2025",
     {"Added 3 new biomes", "New admin petal: Sparkle", "New admin command: spawn_special_mobs"}},
    {"October 22, 2025",
     {"New petal: Lightning", "New petal: Iris",
      "It is discovered that mobs have round hitboxes, so the setting is now more accurate"}},
    {"October 24, 2025", {"Overhauled the settings menu", "Ultra+ petals now have particle effects"}},
    {"November 20, 2025", {"New biome: Jungle"}},
    {"November 21, 2025", {"Some recolors and tweaks to the graphics", "New petal: Jelly", "fixes"}},
    {"November 22, 2025", {"New petal: Yucca", "New petal: Leaf", "Target dummy now shows DPS"}},
    {"November 23, 2025", {"Added skills system"}},
    {"November 29, 2025",
     {"New mob: Item Spawner", "New petal: Cutter", "New petal: Lightning Cutter", "New petal: Wing",
      "New biome: Sewers"}},
    {"December 3, 2025",
     {"Some UI changes", "Recolored some biomes", "New petal: Square",
      "A global notification is now shown when a rare petal is crafted"}},
    {"December 10, 2025",
     {"New petal: Blood Leaf, it damages the player when exploding",
      "Healing and self-damage now scales by rarity",
      "Cactus and Poison Cactus now give max health to the player"}},
    {"December 11, 2025",
     {"New petal: Ant Egg", "New petal: Fire Ant Egg", "Some rebalancing of mobs"}},
    {"December 15, 2025", {"All mobs now have eggs", "Added mob gallery", "Some optimizations"}},
    {"December 18, 2025", {"New ant hell map"}},
    {"December 20, 2025",
     {"Added shop, note that you cannot buy petals with real money, only stars",
      "Stars are awarded for killing mobs or claiming codes", "New admin command: generate_code"}},
    {"December 23, 2025",
     {"Added notifications system, check it to see when there might be an event",
      "Fixed a negative petal health bug", "New admin command: clear_notifications",
      "New admin command: notification"}},
    {"December 26, 2025", {"Changed title screen UI", "New admin command: give"}},
    {"December 31, 2025",
     {"New petal: Splitter", "New petal: Gas", "New petal: Bulb",
      "Petals now have physics and are attracted to mobs"}},
    {"January 19, 2026",
     {"Changed the map of most biomes", "Some biomes are temporarily disabled for now"}},
    {"January 22, 2026",
     {"Ocean is back!", "New petal: Starfish", "New petal: Sponge", "New mob: Starfish",
      "New mob: Sponge"}},
    {"January 31, 2026", {"New biome: MATRIX", "˜´∑ µø∫Ú øßå", "˜ªº˜˚¬ˆçß••", "New petal: ∆å√åßç®ˆπ†"}},
    {"February 16, 2026",
     {"New petal: Glass", "New petal: Third Eye", "New petal: Corn",
      "Commands are now suggested in the chat"}},
    {"February 20, 2026", {"Buffed droprates of ultras by 20x", "Changed the UI of mobs"}},
    {"February 21, 2026", {"Bugfix"}},
    {"February 22, 2026", {"Fixed an animation loop bug"}},
    {"February 22-March 25, 2026",
     {"Fixed performance issues", "Your settings now save", "Fixed teleporter system",
      "Backend changes", "FPS should be higher now, and ping should be lower"}},
    {"March 27, 2026", {"New petal: Faster", "More bug fixes and UI improvements"}},
    {"April 2, 2026",
     {"New mob: Sun", "New petal: Pollen", "Bulb now emits light", "Nerfed blood leaf",
      "Fixed some bugs"}},
    {"April 5, 2026", {"You now have a second row of loadout slots"}},
    {"April 12, 2026",
     {"Changed the UI of the skills panel", "Changed the UI of the inventory",
      "Changed the UI of the crafting panel", "Added second chance skill",
      "Fixed players getting damaged during invulnerability"}},
    {"April 13, 2026", {"Added apex rarity", "Recolored eternal and apex petals"}},
    {"April 17, 2026",
     {"New petal: Powder", "New petal: Peas", "New mob: Desert Centipede", "New mob: Centipede"}},
    {"April 18, 2026",
     {"Faster now stacks additively instead of multiplicatively",
      "Fixed players glitching into walls when going very fast", "Added squads", "Added guilds",
      "New mob: Worker Ant", "New mob: Baby Ant", "New mob: Worker Fire Ant", "New mob: Baby Fire Ant",
      "A new portal has opened in desert", "Ant hell background looks much nicer now"}},
    {"April 19, 2026",
     {"Sun no longer drops eggs (to fix an exploit)",
      "Sun now drops glass, rock, sand, pollen, speed boost, and shield", "Added PVP mode",
      "Added Daily Streak", "Any obtained sun egg is now deleted"}},
    {"April 22, 2026", {"New mob: Ant Hole", "New mob: Fire Ant Hole"}},
    {"April 23, 2026",
     {"New petal: Magnet", "New petal: Air", "New petal: Soil",
      "Changed Ant Hole and Fire Ant Hole drops"}},
    {"April 24, 2026",
     {"Optimize the game", "Added API keys(you can now create discord bot)", "Secured the server",
      "Roach now looks better", "Added ultra zones"}},
    {"April 26, 2026",
     {"Changed keybinds for using items from 1-10 to U+1-10", "New petal: Yin Yang",
      "New petal: Lentil", "New petal: Bubble",
      "Clover now gives luck, and increases the rarity of mobs around you",
      "Changed petal attraction system", "Special petals no longer work in inactive loadout slots"}},
    {"April 30, 2026",
     {"Server now restarts every 24 hours", "Optimizations and bug fixes",
      "The keybinds for using items can now be swapped between U+1-10 and 1-10 in the settings menu",
      "New setting: Show Admin Commands", "Fixed show hitboxes not working", "Fixed moth rendering bug",
      "Ant Hell can now spawn bosses", "Added a bridge to the Mythic zone in Garden",
      "Changed sewers wall textures"}},
    {"May 3, 2026", {"New petal: Antennae", "New petal: Observer"}},
    {"May 4, 2026",
     {"Pollen drops on the ground now", "Changed mob spawning algorithm", "Bee now drops pollen"}},
    {"May 20, 2026", {"New petal: Bomb", "New petal: Flower", "New petal: Raindrop", "Optimize game"}},
    {"June 2, 2026", {"Added discord link"}},
    {"June 19, 2026",
     {"Server crashes should now be fixed(hopefully)", "Admin names are no longer shown on leaderboard",
      "Added skins menu"}},
    {"June 30, 2026",
     {"Fixed unobtainable petals being in the shop", "Bugfix(from discord/youtube bug reports)",
      "New link: link:https://flowrix.sussybite.dev"}},
    {"July 7, 2026",
     {"Patched exploits to get sun egg", "Changed bee AI", "Changed most mob speeds",
      "Clover now increases craft chance", "Added debug menu",
      "Added maze mode(testing phase, if you find exploits, please bug report in discord)",
      "Petals collected in maze increase in rarity by 1 outside of maze",
      "Petals collected outside of maze decrease by 1 in maze",
      "Only Mythic- petals are allowed in maze", "Maze changes each day",
      "Added absorbing(only for petals collected in maze)"}},
    {"July 8, 2026",
     {"Maze now has a seperate leveling system than the main game", "Made maze larger",
      "Fixed some server bugs", "Added mobile support", "Added absorb talents"}},
    {"July 9, 2026", {"New desert background", "Server and client optimizations"}},
    {"July 14, 2026",
     {"Fix client FPS", "New setting: GPU Acceleration",
      "Patched some glitches where players could get into walls",
      "Admin give and spawn mob commands can now have amounts", "New admin command: killall"}},
    {"July 20, 2026",
     {"Reworked Rose", "New petal: Dahlia", "New petal: Azalea", "Sandstorm now spins faster",
      "Fixed mobile login", "Fixed common mobs dropping better petals than uncommon mobs"}},
    {"July 26, 2026",
     {"Fixed petals reloading instantly(there are no bugs)", "Fixed inventory getting corrupted"}},
    {"July 29, 2026",
     {"New mob: Evil Centipede", "New mob: Queen Ant", "New mob: Digger", "New petal: Shell",
      "New petal: Uranium", "New petal: Pincer", "New petal: Web", "New petal: Guided Missile",
      "New petal: Blue Iris", "New petal: Stick", "New petal: Moon", "New petal: Lotus",
      "New petal: Heaviest", "New petal: Rice", "Poison damage numbers are purple now",
      "Added stalling mechanics to the game", "Honey slows, not a lure petal"}},
    {"August 1, 2026",
     {"Target dummies now spawn less often at garden spawn",
      "Pets and target dummies no longer have bossbars"}},
    {"August 2, 2026", {"Made pets smaller", "Nerf digger egg"}},
    {"August 3, 2026", {"Patched duping exploit"}},
    {"August 4, 2026", {"Removed some petals that were duped"}},
    {"August 6, 2026",
     {"Patched a cheat", "Fixed apex mobs despawning", "Admins can now post images in chat",
      "/spawn command now announces boss mobs"}},
    {"August 7, 2026",
     {"All players can post images in chat now(use <img src=\"Image Link\">)", "Fix crafting bugs",
      "Added curves to skin editor"}},
    {"August 10, 2026",
     {"New mob: Glitch Flower", "Reworked flower petal", "Added corruption",
      "New admin command: /corrupt"}},
    {"August 17, 2026", {"Apex mobs now have 100x HP and XP", "Server optimizations"}},
    {"August 23, 2026",
     {"Fix bugs", "Magnet no longer instantly attracts petals without playing animation",
      "Jungle coming soon", "Looting requirements changed"}},
    {"August 24, 2026", {"Balanced all mob HP/damage", "Changed some mob sizes"}},
    {"August 26, 2026", {"Fixed server crash bug"}},
    {"September 20, 2026",
     {"New map for many biomes",
      "Jellyfish now spawns lightning",
      "New mob: Leech",
      "New mob: Crab",
      "New mob: Leafbug",
      "New mob: Firefly",
      "New mob: Bush",
      "New mob: Mantis",
      "New mob: Golden Leafbug",
      "New mob: Magic Firefly",
      "Added ant hell ultra zone",
      "Fixes skins not working",
      "Changed loadout style",
      "Changed petal style",
      "Changed petal rarity colors",
      "Nerfed apex mob HP",
      "You can now change your password",
      "Slightly change hornet color and AI",
      "Dandelion now shoots projectiles",
      "Added Grant Admin button in singleplayer mode",
      "Squad menu changes",
      "New petal: Root",
      "New petal: Battery",
      "New petal: Bur",
      "Added Reload talents",
      "Sponge now shows damage",
      "Added chat bubble",
      "Changed Rock visual"}},
    {"September 21, 2026",
     {
         "Added magic petals",
         "Splitter now splits you the moment it is equipped, and clicking the "
         "loaded petal swaps you to your other half",
         "Fixed some bugs",
     }},
    {"September 25, 2026",
     {
         "Sewers overhaul",
         "New petal: Fang",
         "New petal: Pearl",
         "New petal: Claw",
         "New petal: Poo",
         "New petal: Talisman",
         "Mob aggro range bugs fixed",
         "Patched some pet duping glitches",
         "Reload talent now stops at eternal; an apex tier is refunded",
         "Only a centipede's or leech's head shows a bossbar or a kill message",
     }},
    {"September 26, 2026",
     {"Added Pet HP talents", "Fixed Petal HP talent applying only 190%",
      "Pet health and damage now scale with rarity like petals, not like mobs",
      "Pet HP bars now say \"summon\"", "Looting a mob now takes at least 1% of its health",
      "New petal: Oranges", "New petal: Grapes", "New magic petal: Blueberries",
      "Fixed peas and grapes only shooting when attacking", "New petal: Salt", "Added oracle"}},
    {"September 29, 2026", {"New petal: Wax", "New mob: Bumble Bee", "Bugfixes and optimizations"}},
    {"October 3, 2026",
     {"Added Universal rarity petals", "Added Titan NPC",
      "Changed the size of every single mob in the game", "Made Computer mobs smaller",
      "Changed chat style", "Added different chat channels",
      "Fire ant hole now pops instead of acting like regular ant hole",
      "Queen ants always spawn from ant hole now"}},
    {"October 4, 2026",
     {"Added Duplicator and Triplicator talents", "Make moon work like florr",
      "Added Magnetism talent after Legendary Absorption"}},
    {"October 7, 2026",
     {"Added termites", "New petal: Rubber", "New petal: Plank", "New petal: Relic",
      "New petal: Tomato", "New petal: Compass", "New petal: Carrot"}},
    {"October 10, 2026",
     {"Added debug console for certain devices",
      "DO NOT USE DEBUG CONSOLE FOR CHEATING OR YOU WILL GET BANNED", "New petal: Sacrifice",
      "All consumable items are converted to petals", "Fixed target dummies being too large",
      "Fixed pets being too large"}},
    {"October 11, 2026",
     {"Added termite ant hell", "Completely reworked pets", "Added screen shake",
      "Added damage flash"}},
    {"October 13, 2026",
     {"New petal: Sawblade", "New petal: Mimic", "New petal: Ram", "New petal: Cursor",
      "New petal: Computer Chip", "New petal: Champion's Crown", "Added new drops for Computer mobs"}},
    {"October 14, 2026", {"Added Assembler", "Added C++ mob and petal"}},
    {"October 16, 2026",
     {"Added super zones in Prestige biomes", "Added Prestige talent", "Added Prestiged biomes"}},
    {"October 18, 2026", {"New mob: Ant Egg", "New mob: Fire Ant Egg", "New petal: Amulet"}},
    {"October 22, 2026",
     {"Added pyramid", "Rate limited and added moderation to chat", "New petal: Bandage",
      "Bugfixes and polished some UI"}},
    {"October 25, 2026",
     {
         "Changed petal physics",
         "New petal: Basil",
     }},
    {"October 28, 2026",
     {"New petal: Spaceship", "New petal: Cube", "New petal: Pentagon", "Improved rates of many zones",
      "Clover from soldier ant rate increased from 0.1 to 0.4", "Optimized server performance",
      "Fixed ocean mob AI", "Fixed most top UI not sliding in",
      "Admins now can level up infinitely, past level 500", "Added admin tiers",
      "Reworked bubble petal"}},
    {"October 30, 2026",
     {"New petal: Icosahedron", "Buffed Icosahedron with armor that scales with rarity"}},
    {"November 1, 2026", {"New petal: C--", "New petal: Totem", "New mob: C--"}},
    {"November 3, 2026", {"New petal: Magic Wand", "New petal: Divider", "New mob: Magician"}},
    {"November 5, 2026", {"New mob: Nazar Beetle", "New petal: Nazar", "Reverted camera changes"}},
    {"November 6, 2026",
     {
         "New petal: Glitch Orb",
         "New mob: Glitch Missile",
         "New mob: Glitch Lightning",
         "New petal: Glitch Light",
     }},
    {"November 8, 2026",
     {
         "Improved server performance",
         "Added waves (currently admin only)",
         "Restyled mob gallery tiles",
         "New petal: Privet",
     }},
    {"November 10, 2026",
     {
         "Fixed bug where player projectiles caused lag",
         "Added a new zone in Termite Ant Hell",
         "Reworked some petals",
     }},
    {"November 12, 2026",
     {
         "Rebalanced some petals",
     }},
    {"November 13, 2026", {"Added Waves (opens randomly)"}},
    {"November 17, 2026",
     {
         "Petal stats now show when hovering a petal anywhere, not just in the inventory",
         "Petal stats now show instantly and fade in and out",
         "New petal: Blood Stinger",
         "New petal: Dice",
         "Fixed termite mounds building up in jungle",
         "Bossbars now show the position of the mob",
     }},
    {"November 18, 2026",
     {
         "Petal stats now show exact numbers for every effect, like Extra Health",
         "Healing petals now show how much they heal",
         "Mob gallery stats now show instantly and fade in and out",
         "Petal stats now show while dragging a petal on mobile",
         "Shop lock now works",
         "Projectiles no longer get pushed by your movement",
         "Projectiles now face where they will fire",
         "Projectiles now fly twice as far",
         "Carrots now refresh their flight time when bouncing",
         "Inventory now hides while dragging a petal out of it",
         "Equipping antennae now zooms smoothly",
         "The edge of the map now shows wall instead of black",
         "New players now start with 10 Basics",
         "Buffed Leaf",
     }},
    {"November 19, 2026",
     {"Carrots no longer refresh their flight time when bouncing off walls",
      "Fixed lag when equipping antennae", "Added a setting to turn off the antennae zoom animation",
      "Dropped pollen can now be destroyed by mobs",
      "Removed the white outline when hovering mobs in the mob gallery", "Added Secret Trials"}},
    {"November 20, 2026",
     {"Fixed /biome showing the wrong player counts",
      "Crafting now accepts every petal you own, not just multiples of 5",
      "Hold Alt (Option) and click a petal in crafting to craft it right away",
      "Buffed Yucca to heal twice as much as Leaf of the same rarity",
      "Pressing / now opens chat with a / already typed"}},
    {"November 21, 2026",
     {"Buffed Sponge", "Sponge no longer has damage or health and can't be destroyed by mobs",
      "Moving Sponge to your second row or removing it now deals all its stored damage at once",
      "Fixed Sponge's stored damage getting stuck at 65,534",
      "Fixed healing petals like Azalea, Dahlia and Rose sometimes not getting eaten"}},
    {"November 22, 2026", {"New petal: Shovel", "New petal: Bean", "New mob: Folder"}},
    {"November 23, 2026",
     {"Each player now gets their own drop rolls", "Added some more info in petal tooltips",
      "New petal: Paperclip", "New petal: File", "Increased Super to Eternal craft chance",
      "Apexes have twice the health and damage and now spawn every 2 to 3 hours",
      "Apexes drop Eternals more often and can now drop Ultras", "Mythics and Ultras spawn more often",
      "Mythic, Ultra, Super and Eternal mobs drop their own rarity much more often",
      "Mob gallery now shows apex drops per petal, with an x10 badge",
      "New settings: Invert Attack and Invert Defend in Controls",
      "Buffed Triangle: 1s reload, and each other Triangle equipped adds damage to every Triangle",
      "Buffed Wing: twice the damage and health",
      "Fixed Gas not doing anything; it now poisons every mob it drifts through",
      "Target dummies now show the real damage of pets like Stick's sandstorms",
      "Fixed Splitter counting you twice in /biome", "Improvements and bugfixes"}},
    {"November 24, 2026",
     {
         "Squad invites now pop up under your name with Join and Ignore buttons",
         "New command: /players-online",
         "New setting: Show Super Spawn/Kill Messages in Graphics",
         "Invert Attack and Invert Defend now work on both Splitter copies",
         "Fixed Jelly sometimes not knocking mobs back, especially with Lentil",
         "Nerfed Jelly: 30% less knockback",
         "Apexes deal much less damage but have twice the health",
         "Doubled Eternal to Apex craft chance",
         "Super mobs drop more Ultras and fewer Mythics",
         "Doubled Magic Leaf and Magic Orb mana regen",
         "Antennae zoom animation is twice as fast",
     }},
    {"November 25, 2026",
     {"Made bone much stronger", "Carrot is now much faster and bounces off mobs too",
      "Increased server mob cap", "Mobs now spawn 3x as fast", "Magnet attracts petals slower now",
      "Projectile petal changes", "Fixed squad members not getting loot"}},
    {"November 26, 2026",
     {
         "Fixed keyboard lag in busy areas (hopefully)",
         "Press F10 to hide the HUD",
         "/players-online now shows how many players are in game and on the title screen",
         "Doubled Magic Leaf and Magic Orb mana regen again",
         "Fixed Common talents doing nothing",
         "Looting a mob now takes at least 3% of its health",
         "Magic Wand now costs mana for each pet it summons",
         "Magic Stick now costs 3x less mana",
         "Made the antennae zoom animation smooth",
         "Buffed grapes",
         "Added more assembler recipes",
         "Increased rainbow petal projectile speed",
         "An Apex mob now has a 0.1% chance to drop a Universal Champion Crown, and it can be stolen by other players",
     }},
    {"November 27, 2026",
     {"Your account name now shows above your flower as @name",
      "Damaging a Super or Apex now tells you in chat how much damage you dealt when it dies",
      "You now keep your skin when you die",
      "Purchases and crafts are now saved more safely when the server restarts",
      "Mythic and Ultra Fire Ant Hell mobs now respawn in 0.5s",
      "Magic Stick and Magic Wand now cost 3x less mana", "Magic Stick now summons 4x as often",
      "Peas have 3x less health", "Gave Rainbow less health", "Carrot now flies twice as fast",
      "Battery lightning now does 3x damage", "Moved \"Spawn At\" on the title screen",
      "Reduced server lag while farming", "Rainbow petal causes less lag",
      "Hidden Super spawn/kill messages no longer push other chat messages away",
      "Fixed Air and Splitter pushing you through sewer walls", "Cactus now gives 3x more extra health",
      "You can now hide your profile in the Account menu"}},
    {"November 28, 2026",
     {
         "Finally fixed lag",
         "Nerfed Magic Stick",
         "Added Luck and Poison talents",
         "Rebalanced many petals above Eternal rarity",
         "Buffed Prism Mirror",
         "Bossbars now show the percent of damage you dealt to a mob",
         "The profile page looks a bit better now",
         "Sandstorm pets now stack on top of each other instead of spreading out",
         "Suggested balance changes",
         "Glass now hits multiple mobs, and now instead of each glass being able to hit once per second, each mob can get hit by each piece of glass once per second.",
     }},
    {"November 29, 2026",
     {"Removed any votes that review bombers created from skins menus",
      "Fixed shovel bug and reverted stats to original", "Buffed Blue Iris", "Buffed Grapes",
      "Fixed damage numbers showing on non-boss Super mobs", "Rebuffed Magic Stick a bit",
      "Fixed Amulet not working with Rose", "Fixed players getting stuck outside of sewers map",
      "Fixed a bug where you lose loot",
      "If a mob that you looted goes outside your view, the drops pick up immediately instead of disappearing",
      "Changed Apex loot requirement to 0.75%"}},
    {"December 1, 2026",
     {"Rebuffed glitch light a bit", "Reverted coin and fang buff", "Sawblade can now be lentiled",
      "New petal: Glitch Bubble (does nothing yet)", "New petal: Glitch Compass",
      "Reworked compass logic"}},
    {"December 2, 2026",
     {"Big petal balance update (all numbers are Common stats)",
      "Changed Battery price from 10 to 60",
      "Buffs:",
      "  Stinger Damage: 100 -> 150",
      "  Blood Stinger Damage: 100 -> 250",
      "  Dice Damage: 10 -> 20",
      "  Bean Damage: 10 -> 18",
      "  Cutter Body Damage: 10 -> 100",
      "  Corn Damage: 8 -> 16",
      "  Corn Health: 200 -> 400",
      "  Uranium Damage: 4 -> 12",
      "  Uranium Self Poison: 100% -> 33%",
      "  Coral Damage: 35 -> 70",
      "  RAM Damage: 20 -> 50",
      "  RAM Health: 9 -> 25",
      "  Sawblade Damage: 30 -> 90",
      "  Sawblade Health: 10 -> 30",
      "  Cube Damage: 10 -> 30",
      "  File Damage: 20 -> 30",
      "  Claw Crit Damage: 100 -> 200",
      "  Claw Reload: 3.5s -> 1.75s",
      "  Cotton Health: 2 -> 12",
      "  Bubble Reload: 2s -> 1s",
      "  Magic Bubble Reload: 2s -> 1s",
      "  Glitch Bubble Reload: 2s -> 1s",
      "  Dahlia Heal: 1.25 -> 2.5",
      "  Azalea Heal: 9 -> 18",
      "  Carrot Range: 500 -> 1000",
      "  Bur Armor Reduction: 1.5 -> 30 (armor removed past zero is added as extra damage)",
      "  Mob Egg Hatch Time: 5s -> 0.5s",
      "  Cactus Extra Health: now grows x1.5 every rarity, no cap",
      "  Blood Leaf Explosion Damage: 100 at every rarity -> 70, now grows with rarity",
      "  Cursor: now also controls pets of its own rarity",
      "  Universal petals: x1.41 Apex stats -> x3 Apex stats",
      "  Bomb: fixed bombs doing nothing when several went off at once",
      "Other changes (resulting stacking DPS is higher than before):",
      "  Poison Cactus Poison: 25/s not stackable-> 8/s stacking",
      "  Iris Poison: 30/s not stackable-> 12/s stacking",
      "  Blue Iris Poison: 56/s not stackable-> 30/s stacking",
      "  Gas Poison: 30/s not stackable-> 22/s stacking",
      "  Poison now stacks",
      "  Compass no longer spins when there's no Apex in your biome",
      "  Server default port changed from 3000 to 2096"}},
    {"December 5, 2026",
     {
         "Added Infinite zone",
         "New biome: Infinite",
         "New petal: Fire Stick",
         "New petal: Ice Stick",
         "New petal: Lightning Stick",
         "New petal: Water Stick",
         "New petal: Glitch Stick",
         "Certain petals now have elemental types",
         "Elemental types deal extra damage, and can stack even stronger",
         "Reduced bur armor reduction to 1/2 of its previous value",
     }},
    {"December 6, 2026",
     {"Added placeable checkpoints in Infinite zone",
      "You can now click the map in Infinite zone to show the full discovered map", "New UI icons",
      "Changed Account menu layout"}},
    {"December 7, 2026",
     {"New petal: Fragment (drops from every Computer mob except Sun, with great drop rates)",
      "New petal: Mjölnir (forge 5 Apex Fragments at the Titan; only exists at Universal)",
      "Sawblade recipe: Mimic + RAM -> 10 Fragments + 10 Triangles + 5 RAM",
      "Every Assembler now offers a new random recipe every hour",
      "Petal balance update #2 (all numbers are Common stats)",
      "Buffs:",
      "  Sawblade Damage: 90 -> 190",
      "  Guided Missile Damage: 25 -> 85",
      "  Glitch Missile Damage: 10 -> 70",
      "  Missile Damage: 10 -> 55",
      "  Carrot Damage: 18 -> 42",
      "  Peas Damage: 10 -> 37.6 (all 4 peas together)",
      "  Orange Damage: 24 -> 40 (all 3 oranges together)",
      "  Sand Damage: 20 -> 22 (all 4 grains together)",
      "  Pollen Damage: 10 each -> 26 shared between its pollen",
      "  Fang Damage: 15 -> 50",
      "  File Damage: 30 -> 50",
      "  Plank Damage: 18 -> 45",
      "  Javascript Damage: 24 -> 44",
      "  Pentagon Damage: 20 -> 38",
      "  Cube Damage: 30 -> 38",
      "  Square Damage: 10 -> 31.6",
      "  Bone Damage: 14 -> 30",
      "  Icosahedron Damage: 19 -> 29",
      "  Uranium Damage: 12 -> 26",
      "  Rock Damage: 15 -> 24",
      "  Lightning Damage: 12 -> 24",
      "  Bean Damage: 18 -> 24",
      "  Dice Damage: 20 -> 23.6",
      "  Raindrop Damage: 16 -> 22",
      "  Glitch Lightning Damage: 13 -> 18",
      "  Bur Damage: 5 -> 8.6",
      "  Pincer Damage: 5 -> 8",
      "  Triangle Damage: 5 -> 7",
      "  Soil Extra Health: +10% (barely grew) -> +4%, doubles every rarity (+513% at Super)",
      "  Poison Cactus Extra Health: +6% -> +2%, doubles every rarity (+256% at Super)",
      "  Buffed Prism Mirror",
      "Other changes:",
      "  Cactus Extra Health: +30% (x1.5 every rarity) -> +2% (x2 every rarity, half of Soil)",
      "  Petals with several pieces (Sand, Peas, Grapes, Orange, Light, Pollen, Magic Peas) now list the damage of the whole petal, shared between its pieces",
      "  Flower health petals now add together instead of multiplying (7 Super Cactus no longer give billions of health)",
      "  If you disconnect, your flower stays where it was for 10 seconds; come back in time and you're put straight back in it (it can still die while you're gone)",
      "  Bone and Sawblade now look 2x bigger on the field (looks only: hitbox and inventory icons unchanged)",
      "  Glitch Light Damage: 8 each -> 20.8 shared between its lights (kept in line with Light)",
      "  Shop prices lowered for the most expensive petals (Super C++: 64M -> 2M stars, Super C--: 6.4B -> 6.4M stars)",
      "  Crafting: a crafted petal only shows up in your petal grid once the spin reveals it",
      "  Crafting: the menu remembers how far down you scrolled",
      "  Less server lag: Super mobs left behind in the Infinite zone now despawn, and drops no longer re-check walls every tick",
      "  Less lag on big screens: the game lowers its own resolution past about an iPad's (Settings can still lower it further)",
      "  Less lag zoomed out (Antennae): tiny far-away mobs are drawn simpler, and names and health bars hide when too small to read"}},
    {"December 9, 2026",
     {"New mob: Gambler", "New mob: Hel Wasp", "New mob: Hel Centipede", "New mob: Hel Spider",
      "Hel now has rarity zones"}},
    {"December 10, 2026",
     {"New petal: Disguise", "Balanced sawblade", "Fixed Hel mobs droprates", "Buffed Capacitor",
      "Corruption now begins at Eternal rarity"}},
    {"December 11, 2026", {"New mob: Lurker"}},
    {"December 12, 2026",
     {"Changes:",
      "  Sawblade recipe: 5 Fragment, 10 Triangle and 1 RAM (was 10, 10 and 5)",
      "  Petals trade hits with mobs 2x as fast",
      "  Apex mobs don't one-shot petals and pets anymore (they still hit you 50x harder)",
      "  Projectile petals now wait in your orbit for 0.5s before they shoot (reload shows as \"2s + 0.5s\"). They can still hit mobs while they wait. Spaceship still fires right away",
      "  Heaviest can't be pushed by mobs anymore, it pushes them out of the way instead",
      "  Moon doesn't collide with you anymore",
      "  Pets attack target dummies and bump into them",
      "  Mobs get pushed by pets instead of walking through them",
      "  Infinite minimap keeps you in the middle, scrolls smoothly, and no longer freezes the game for a moment when you walk into a new area",
      "  Your dot on the minimap is yellow now",
      "  Hide Other Players' Pets also hides their pets' Dandelion seeds",
      "  Hide Other Players' Petals also hides their bomb explosions",
      "  Antennae zoom should lag a lot less the first time",
      "  Stats overlay (Settings > Graphics > Show Performance Stats) has new Ground and Worst frame lines, send us a screenshot if something lags",
      "Fixes:",
      "  Disconnecting could leave ghost petals on the ground that never died and killed mobs (and bosses with no name)",
      "  Two people using elemental sticks on one mob: now both get their own burn, chill or venom",
      "  Poison (Iris, Blue Iris...) got cut off when a few people poisoned the same mob or dummy, so the dummy showed less DPS than you really did",
      "  Magic Eye's lightning works again",
      "  Split servers: the Infinite's explored map is saved again, a server crash can't pay a sale or banked drops twice, a dropped shop request can't freeze your flower, and walking to another server keeps your Disguise and Corruption",
      "Admins: new /admin take, and /admin apex and /admin trials work on split servers",
      "Changed some UI colors",
      "Daily streak now gives petals",
      "Waves can now spawn in all biomes"}},
    {"December 13, 2026",
     {
         "DPS of builds are now similar to florr.io, instead of wildly inflated",
         "Added 43 achievements in the Achievements menu",
         "Achievements now unlock name styles for your nameplate instead of paying stars: colours, pulses, shimmers and rainbows, worn from the Achievements menu",
         "Pressing ALT in inventory now shows the amount of petals for each rarity",
         "Increased Ant Hell biome density in Infinite",
         "You can now create mobs and petals in skin editor",
         "New profile menu",
         "Clicking on a loadout slot now swaps the petal below it",
         "While holding K or L, click a saved loadout to load it (Shift + click saves)",
         "Added mobile loadouts, hold the yellow swap button for 1 second and tap the loadout",
     }},
    {"December 15, 2026",
      {
        "Fixed a bug where you would not loot Apex mobs",
        "Added gradients in skin editor",
        "New sewer map",
        "Added Universal mobs"
      }
    },
    {"December 16, 2026",
      {
        "Petals now pop in when they reload, overshooting their size a little and settling, like florr.io",
        "Petals pulled toward a mob (Lentil) now fly there smoothly at up to 800 speed instead of jumping, so being closer to the mob means faster hits",
        "A petal that dies on a mob now plays its death at the mob, not halfway there",
        "Bubble now waits a moment after reloading before it can pop, shorter at higher rarities: 0.8s at Common down to 0.1s at Super and 0.05s above (shown on its card as \"1.0s + 0.8s\")",
        "Petals are bouncier: they swing further past their spot when you attack, defend, let go, or stop moving",
        "Petals on a mob now have a little friction, like florr.io: they slide along its side a bit slower than your ring turns, without getting stuck (e.g. Third Eye on a big mob)",
        "Shots no longer push mobs around. Mobs push the shots instead",
        "Poison stacks again: every petal adds its own poison to a mob (it was one poison per player for a few days)",
        "Poison: one petal (or one shot) now keeps a single poison stack on a mob, and hitting again refreshes it instead of adding another. A Gas held on a mob by a Lentil used to stack itself 64 times (over 30M DPS from one petal)",
        "Eggs now take 10s to reload (was 5s), and break into that reload when their pet hatches instead of staying on your ring while the pet is out. Sticks and Magic Sticks are unchanged",
        "Powder no longer stacks: only your best speed petal counts",
        "Hel mobs drop at their full rarity less often (Wasp and Centipede 30% of kills, Beetle 70%, Spider 75%); otherwise the drop is one rarity lower",
        "Flowers now collide with each other",
        "The camera now stops at the sides of the map and your flower moves across the screen instead, so you don't see the black outside the map (e.g. with Antennae)",
        "The mana bar is smooth now, like the health bar",
        "Holding Alt now shows a petal's exact reload time (e.g. 0.07s instead of 0.1s)",
        "Fixed mobs walking through Moon",
        "Fixed boss kills (often apex) saying \"has been defeated!\" with no name. The kill now goes to whoever did the most damage, and counts for everyone who fought it",
        "Fixed mobs that were chasing you giving up when your Poo came back from reloading",
        "New loading screen: just \"Loading...\" on a dark grey background",
        "Talent changes:",
        "  Petal Health, Flower Health, Pet Health, Healing, Absorption and Luck are cheaper: a full branch is 77 points instead of 130, and you get the difference back on what you already bought",
        "  Magnetism: costs 2 / 4 / 6 (was 5 / 8 / 12) and adds 150 / 275 / 400 pickup range (was 50 / 100 / 150)",
        "  Flower Health: up to x3.8 at the top tier (was x1.9)",
        "  Healing: up to x2 (was x1.35)",
        "Petal changes:",
        "  Sawblade recipe: 5 Fragment and 10 Triangle (no more RAM)",
        "  Mjölnir spins like other petals instead of always facing outward",
        "  C++: Damage 40 -> 80. C++ and C-- are meant to be the top damage petals",
        "  C--: Damage 40 -> 90, Health 30 -> 35 (a bit stronger than C++)",
        "  Elemental sticks: Damage and elemental damage x0.75 (15 -> 11.25), Mana 5 -> 6",
        "  Domino: Damage 1 -> 2",
        "  Pincer: slows mobs of its rarity or lower by 80% (was 50%), still a lot less on higher rarity mobs",
        "  Jelly: pushes mobs of its rarity or lower much further, and a lot less on higher rarity mobs"
      }
    },
    {"December 17, 2026",
     {"Buffed some petals", "Fixed Universal mobs not giving loot to some players",
      "Fixed some settings not working", "Fixed mobile loadouts not saving", "Buffed rainbow",
      "Changed button colors in Achievements menu",
#ifdef __EMSCRIPTEN__
      "Your DPS is now 1½ of what it was before", // 1½ does not render on native versions, so there is ifdef emscripten
#else
      "Your DPS is now 3/2 of what it was before",
#endif
      "Added \"Hide Other Players' Damage\" setting", "Fixed privet"}},
    {"December 18, 2026",
     {
         "Increased DPS of some petals",
         "Better leaderboard UI",
         "Better notifications UI",
         "Better mob gallery UI",
     }},
    {"December 19, 2026",
     {
         "Reverted the DPS nerfs (stats will be final if players like it)"
    }},
    {"December 19, 2026",
     {
      "Added Custom gamemode"
    }},
    {"December 20, 2026",
      {
         "Added boosts", 
         "Improved the experience of Custom gamemode"
    }},
    {"December 21, 2026",
     {
        "Bugfixes and optimizations",
        "Boost now only activates with button in shop",
     }},
    {"December 22, 2026",
     {
        "Honey now lures every mob around you, not only the ones it hits",
        "Moderators can now time mutes",
        "Moderators and admins can now mute/ban players with the profile page",
        "You can now click a player's name in chat to open their profile",
        "Mob Gallery shows your total kills of each rarity",
        "Reverted the camera changes",
        "Added AFK checks",
        "Disabled images in chat"
     }},
    {"December 24, 2026",
     {
        "New petal: Bramble",
        "New petal: Terminal",
        "New petal: Ivy",
        "Added Kill Coins currency",
        "Added Bounty Keeper NPC",
        "Rebalanced mana petals",
        "Hold a petal in Crafting for 2 seconds to put its whole stack in",
        "Change how pets push mobs",
        "Moon now has mass and collision",
        "Fixed AFK checks",
        "Guest accounts cannot chat until they pick a username",
     }},
    {"December 26, 2026",
     {
        "Added friends list",
        "Forging a Universal stops anyone forging that petal for 32 hours",
        "Notifications: choose which rarities' crafts are listed",
        "Fixed Apex and Universal mobs vanishing while part of them was still on screen",
        "Fixed petals sliding on Universals",
     }},
    {"December 29, 2026",
     {
        "Made Computer biome a bit easier",
        "New petal: Electric Web",
        "Splitter's reload now scales with rarity",
        "Jungle and Computer biomes now have checkpoints",
        "New petal: Key",
        "Dungeons can be opened by consuming a Key petal",
        "Ant Hole and similar mobs now can spawn a mob with the same rarity as itself, at Super+ rarities",
        "Digger now spawns at 10% chance from Ant Hole and 5% chance from Fire Ant Hole",
        "Garbage now only drops obtainable petals",
        "Light now has 7 petals at Apex and above",
        "Buffed Blood Leaf to deal more damage and explode more often",
        "Buffed Lighting cutter so it actually deals lightning damage",
        "Lightning cutter only works when the player is moving",
        "Buffed honey: Pulls mobs from way farther (radius 400 -> 1000, and more per tier) Lasts 90s instead of 30s More damage, more health, faster cooldown",
        "Buffed daily reward ods",
        "Added squad button for friend menu",
    }},
    {"December 31, 2026",
     {
        "Fixed Electric Web attacking players after its owner respawns",
        "Added a Weekly Leaderboard, resetting every friday and by Apex kills",
        "Buffed Magnet range: Common 500 -> 600, Eternal 2000 -> 3300, Apex 2190 -> 9900",
        "Fixed Apex Antennae: it now lets you see farther than Eternal",
        "Nerfed the 30s anti-AFK super: it only spawns if you are completely still",
        "New trials",
        "Some mobs now have special attacks at Super+ rarity"
    }},
    };

constexpr int kEntryCount = static_cast<int>(sizeof(kChangelog) / sizeof(kChangelog[0]));

// Change the count.
// Time O(changes), space O(1).
int changeCount(const ChangelogEntry& entry) {
    int count = 0;
    while (count < kMaxChanges && entry.changes[count] != nullptr)
        ++count;
    return count;
}

/// Splits a change into lines no wider than `maxWidth`, breaking between
/// words. A line carrying a link is left whole, since its link's underline and
/// hit box are laid out along one row; a single word wider than the line is
/// left to overhang rather than be cut.
/// Wrap the change.
/// Time O(bytes^2), space O(bytes) (amortized).
std::vector<std::string> wrapChange(const std::string& change, double maxWidth) {
    if (maxWidth <= 0.0 || change.find("link:") != std::string::npos ||
        measure(change, kChangeSize) <= maxWidth) {
        return {change};
    }
    std::vector<std::string> lines;
    std::string line;
    std::size_t at = 0;
    while (at < change.size()) {
        const std::size_t space = change.find(' ', at);
        const std::size_t end = space == std::string::npos ? change.size() : space;
        const std::string word = change.substr(at, end - at);
        at = end == change.size() ? end : end + 1;
        if (word.empty()) continue;
        const std::string candidate = line.empty() ? word : line + " " + word;
        if (!line.empty() && measure(candidate, kChangeSize) > maxWidth) {
            lines.push_back(line);
            line = word;
        } else {
            line = candidate;
        }
    }
    if (!line.empty()) lines.push_back(line);
    if (lines.empty()) lines.push_back(change);
    return lines;
}

/// How far a change is nested: every two leading spaces push its bullet one
/// bullet-indent further right, so a release can group changes under a
/// heading ("Buffs:" with the buffs beneath it).
/// Change the depth.
/// Time O(iterations), space O(1).
int changeDepth(const char* change) {
    int depth = 0;
    while (change[depth * 2] == ' ' && change[depth * 2 + 1] == ' ')
        ++depth;
    return depth;
}

/// A change without its nesting spaces.
/// Change the text.
/// Time O(bytes + iterations), space O(bytes).
std::string changeText(const char* change) {
    return change + changeDepth(change) * 2;
}

/// The wrap width left to a change once its nesting is taken off.
/// Calculate the nested width.
/// Time O(iterations), space O(1).
double nestedWidth(const char* change, double maxWidth) {
    return maxWidth - kBulletIndent * static_cast<double>(changeDepth(change));
}

// Change the height.
// Time O(bytes^2 + iterations), space O(bytes).
double changeHeight(const char* change, double maxWidth) {
    return kBulletPitch +
           kWrapPitch * static_cast<double>(
                            wrapChange(changeText(change), nestedWidth(change, maxWidth)).size() - 1);
}

// Calculate the entry height.
// Time O(changes + T), space O(S) (including changeCount() and changeHeight()).
double entryHeight(const ChangelogEntry& entry, double maxWidth) {
    double height = kDatePitch + kEntryGap;
    const int changes = changeCount(entry);
    for (int c = 0; c < changes; ++c)
        height += changeHeight(entry.changes[c], maxWidth);
    return height;
}

/// One clickable link, recorded while painting so the click pass has the same
/// geometry the glyphs were drawn at. Recorded UNCLIPPED, as the reference
/// does; `render` gates the hit on the content rect instead.
struct LinkHit {
    Rect rect;
    std::string url;
};

/// A run of a change line: literal text, or a link when `url` is set.
struct Segment {
    std::string text;
    std::string url;
};

/// Thumb-drag state for the scrollbar.
///
/// At file scope because it lives entirely between one press and the release
/// that ends it, and because the panel's own declaration sits in a header
/// every panel shares -- widening it for one panel's transient would cost
/// every other panel a recompile and tell a reader nothing.
struct ThumbDrag {
    bool active = false;
    double startY = 0;
    double startOffset = 0;
};

// Get the thumb drag.
// Time O(1), space O(1).
ThumbDrag& thumbDrag() {
    static ThumbDrag drag;
    return drag;
}

// Check for whitespace.
// Time O(1), space O(1).
bool isSpaceByte(char c) {
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

// Check for the scheme.
// Time O(bytes), space O(1).
bool hasScheme(const std::string& url) {
    // Check for the expected prefix.
    // Callback time O(bytes), space O(1).
    const auto starts = [&url](const char* prefix) {
        const std::size_t n = std::char_traits<char>::length(prefix);
        if (url.size() < n) return false;
        for (std::size_t i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(url[i])) != prefix[i]) return false;
        }
        return true;
    };
    return starts("http://") || starts("https://");
}

// Normalize the URL.
// Time O(bytes), space O(bytes).
std::string normalizeUrl(const std::string& raw) {
    return hasScheme(raw) ? raw : "https://" + raw;
}

/// `new URL(u).host + pathname`, with a trailing slash trimmed: a link is
/// shown by where it goes, not by how it was written.
/// Get the link label.
/// Time O(bytes), space O(bytes).
std::string linkLabel(const std::string& raw) {
    const std::string url = normalizeUrl(raw);
    const std::size_t afterScheme = url.find("//");
    std::string rest = afterScheme == std::string::npos ? url : url.substr(afterScheme + 2);
    // Neither the query nor the fragment is part of a host or a pathname.
    rest = rest.substr(0, rest.find_first_of("?#"));
    if (rest.size() > 1 && rest.back() == '/') rest.pop_back();
    return rest;
}

/// Splits a change line on `link:<token>`, exactly as the reference's regex
/// does. A bare "link:" with no token after it is not a match and stays text.
/// Parse the change.
/// Time O(bytes * iterations + bytes^2), space O(bytes) (amortized).
std::vector<Segment> parseChange(const std::string& change) {
    std::vector<Segment> segments;
    std::size_t last = 0;
    std::size_t from = 0;
    while (true) {
        const std::size_t at = change.find("link:", from);
        if (at == std::string::npos) break;
        std::size_t end = at + 5;
        while (end < change.size() && !isSpaceByte(change[end]))
            ++end;
        if (end == at + 5) {
            from = end;
            continue;
        }
        if (at > last) segments.push_back({change.substr(last, at - last), {}});
        const std::string raw = change.substr(at + 5, end - at - 5);
        segments.push_back({linkLabel(raw), normalizeUrl(raw)});
        last = from = end;
    }
    if (last < change.size()) segments.push_back({change.substr(last), {}});
    if (segments.empty()) segments.push_back({change, {}});
    return segments;
}

/// The one glyph in the build that is filled and THEN stroked.
///
/// The reference paints the bullet with fillText followed by strokeText, so
/// its black outline sits ON TOP of the white dot instead of behind it. At
/// 14px that outline is most of what the bullet looks like, which is why the
/// order is reproduced rather than routed through ui::text().
/// Render the bullet.
/// Time O(bytes + pixels), space O(bytes + pixels).
void drawBullet(Canvas& canvas, double x, double y, double strokeWidth) {
    TextStyle style;
    style.size = kChangeSize;
    style.fill = kPaper;
    style.stroke = kInk;
    // Clamped, not passed through: a negative strokeWidth means "derive one"
    // to paintRun, where here it has always meant "no outline".
    style.strokeWidth = std::max(0.0, strokeWidth);
    paintRun(canvas, "•", x, y + (ascent(kChangeSize) + descent(kChangeSize)) * 0.5, style, 1.0, 1.0,
             /*fillFirst=*/true);
}

/// Paints one change line. `strokeWidth` is the BULLET outline, threaded by
/// reference because a link underline leaves it at 1 for every bullet after
/// it, which the reference does by leaking ctx.lineWidth. The line's own text
/// takes the shared outline.
/// Render the change.
/// Time O(items * bytes + T), space O(bytes + S) (amortized).
void drawChange(Canvas& canvas, const std::string& change, double x, double y, double& strokeWidth,
                std::vector<LinkHit>& links) {
    double penX = x;
    for (const Segment& segment : parseChange(change)) {
        if (segment.text.empty()) continue;
        const double width = measure(segment.text, kChangeSize);

        TextStyle style;
        style.size = kChangeSize;
        style.fill = segment.url.empty() ? kPaper : kLinkFill;
        text(canvas, segment.text, penX, y, style);

        if (!segment.url.empty()) {
            canvas.save();
            setStroke(canvas, kLinkFill);
            canvas.setLineWidth(1.0f);
            canvas.beginPath();
            canvas.moveTo(static_cast<float>(penX), static_cast<float>(y + 17.0));
            canvas.lineTo(static_cast<float>(penX + width), static_cast<float>(y + 17.0));
            canvas.stroke();
            canvas.restore();
            strokeWidth = 1.0;
            links.push_back({Rect{penX, y, width, 18.0}, segment.url});
        }
        penX += width;
    }
}

} // namespace

// Get the number of changelog releases.
// Time O(1), space O(1).
int changelogReleaseCount() {
    return kEntryCount;
}

// Get the preferred width.
// Time O(1), space O(1).
double ChangelogPanel::preferredWidth() {
    return 600.0;
}

// Reset the changelog panel.
// Time O(1), space O(1).
void ChangelogPanel::reset() {
    scroll_ = {};
    thumbDrag() = {};
}

// Render the changelog panel.
// Time O(n^2 + T), space O(bytes + S).
bool ChangelogPanel::render(MenuContext& ctx) {
    Canvas& canvas = ctx.canvas;
    const Rect panel = ctx.bounds;
    const Vec2 mouse = ctx.mouse();

    const double viewport = panel.h - kHeaderHeight;
    // The widest a change line may run: the body, less the bullet column and
    // the scrollbar's lane (the list is always long enough to scroll).
    const double wrapWidth = panel.w - kPadding * 2 - kBulletIndent - kScrollbarWidth - 5.0;
    double contentHeight = 0;
    for (const ChangelogEntry& entry : kChangelog)
        contentHeight += entryHeight(entry, wrapWidth);
    scroll_.contentHeight = contentHeight;
    scroll_.viewHeight = viewport;
    const double maxScroll = scroll_.maxOffset();
    const bool scrollable = contentHeight > viewport;

    const Rect track{panel.right() - kScrollbarWidth - 5.0, panel.y + kHeaderHeight, kScrollbarWidth,
                     panel.h - kHeaderHeight - 5.0};

    // The wheel is INVERTED here: in the reference a notch DOWN walks the list
    // back toward the newest entry. Odd, deliberate there, kept here.
    if (panel.contains(mouse)) scroll_.offset += ctx.wheel() * kWheelStep;
    // A finger is NOT inverted: the text follows it, whichever way the wheel
    // goes. Everything under the heading but the thumb's track, which a finger
    // drags the other way.
    const Rect body{panel.x, panel.y + kHeaderHeight, track.x - panel.x, panel.h - kHeaderHeight};
    scroll_.offset -= touchScroll(ctx.window, body, scrollable);

    ThumbDrag& drag = thumbDrag();
    if (ctx.pressed() && scrollable && track.contains(mouse)) {
        drag.active = true;
        drag.startY = mouse.y;
        drag.startOffset = scroll_.offset;
    }
    if (!ctx.window.mouseDown(MouseButton::Left)) drag.active = false;
    if (drag.active) {
        // The reference maps the drag over panelHeight - 45, not over the
        // track: the thumb runs slightly ahead of the cursor by design.
        const double ratio = (mouse.y - drag.startY) / (panel.h - 45.0);
        scroll_.offset = drag.startOffset + ratio * maxScroll;
    }
    scroll_.offset = clamp(scroll_.offset, 0.0, maxScroll);

    panelCard(canvas, panel, kChangelogSkin);

    TextStyle heading;
    heading.size = 20.0;
    heading.fill = kPaper;
    heading.baseline = Baseline::Top;
    text(canvas, "Changelog", panel.x + kPadding, panel.y + kPadding, heading);

    // No hover and no press state, exactly as the reference pill has none.
    const Rect closeRect = closeButtonRect(panel);
    panelClose(canvas, closeRect, closeRect.contains(mouse));

    const Rect view{panel.x + kPadding, panel.y + kHeaderHeight, panel.w - kPadding * 2,
                    panel.h - kHeaderHeight - kPadding};

    canvas.save();
    roundPath(canvas, view, 8.0);
    canvas.clip();

    // The date strip yields its right edge to the scrollbar when there is one.
    const double stripWidth = view.w - (scrollable ? kScrollbarWidth + 5.0 : 0.0);
    double contentY = view.y + kPadding - scroll_.offset;
    std::vector<LinkHit> links;

    // Newest first: the table is stored oldest-first and read backwards.
    for (int i = kEntryCount - 1; i >= 0; --i) {
        const ChangelogEntry& entry = kChangelog[i];
        const double height = entryHeight(entry, wrapWidth);
        // A row's glyphs reach past its pitch, so the cull keeps a line of
        // slack on each side rather than trusting the box.
        if (contentY + height < view.y - kBulletPitch || contentY > view.bottom() + kBulletPitch) {
            contentY += height;
            continue;
        }

        setFill(canvas, kPaper, 0.05);
        roundPath(canvas, Rect{view.x, contentY - 5.0, stripWidth, 10.0}, 8.0);
        canvas.fill();

        TextStyle date;
        date.size = 20.0;
        date.fill = kPaper;
        text(canvas, entry.date, view.x, contentY, date);
        contentY += kDatePitch;

        // The first bullet of an entry is outlined at 1px and the rest at
        // 0.5, which is what makes the top bullet of every group read darker.
        double strokeWidth = 1.0;
        const int changes = changeCount(entry);
        for (int c = 0; c < changes; ++c) {
            const double indent = kBulletIndent * static_cast<double>(changeDepth(entry.changes[c]));
            drawBullet(canvas, view.x + indent, contentY, strokeWidth);
            strokeWidth = 0.5;
            const std::vector<std::string> lines =
                wrapChange(changeText(entry.changes[c]), nestedWidth(entry.changes[c], wrapWidth));
            for (std::size_t l = 0; l < lines.size(); ++l) {
                drawChange(canvas, lines[l], view.x + indent + kBulletIndent,
                           contentY + kWrapPitch * static_cast<double>(l), strokeWidth, links);
            }
            contentY += kBulletPitch + kWrapPitch * static_cast<double>(lines.size() - 1);
        }
        contentY += kEntryGap;
    }
    canvas.restore();

    if (scrollable) {
        setFill(canvas, kPaper, 0.1);
        roundPath(canvas, track, 5.0);
        canvas.fill();
        // No minimum thumb height: on a 7896px list the reference's thumb is
        // 26px, and clamping it to a comfortable size would move it off the
        // scroll position it is meant to report.
        const double thumbHeight = (viewport - 5.0) * viewport / contentHeight;
        const double travelled = maxScroll > 0 ? scroll_.offset / maxScroll : 0.0;
        setFill(canvas, kBodyBorder);
        roundPath(canvas,
                  Rect{track.x, track.y + travelled * (track.h - thumbHeight), track.w, thumbHeight},
                  5.0);
        canvas.fill();
    }

    if (!ctx.released()) return true;
    if (closeButtonHit(panel, ctx.window).contains(mouse)) return false;
    // Link rects are recorded unclipped, so the hit is gated on the body the
    // way the reference gates it.
    if (view.contains(mouse)) {
        for (const LinkHit& link : links) {
            if (!link.rect.contains(mouse)) continue;
            openExternalLink(link.url);
            break;
        }
    }
    return true;
}

} // namespace flix
