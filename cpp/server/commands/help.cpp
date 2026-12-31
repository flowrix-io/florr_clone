// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "server/game_server_internal.h"
#include "server/commands/arguments.h"
#include "server/text.h"
#include "server/guilds.h"

namespace flix {
using namespace command;

// Build the help text for chat commands.
// Time O(bytes), space O(bytes) (including generated help).
std::string GameServer::commandHelp(const Session& session) const {
    std::string help = "<b>Available commands:</b><br/>";
    help += "/biome - Show the most populated biome <br/>";
    help += "/boss-timers - Show each biome's eternal/apex cooldown <br/>";
    help += "/players-online - Show how many players are online <br/>";
    help += "/rot-speed &lt;value&gt; - Set base petal rotation from 0 (0.75 rad/s) "
            "to 1 (2.5 rad/s)<br/>";
    help += "/profile [username] - Show a player's level, stats, loadout and inventory <br/>";
    help += "/level-from-string &lt;name&gt; - Show what level a bot named &lt;name&gt; would "
            "roll <br/>";
    help += "/loadout-from-string &lt;name&gt; - Show the loadout a bot named &lt;name&gt; "
            "would roll <br/>";
    help += "<br/><b>Friend commands:</b><br/>";
    help += "/friend &lt;username&gt; - Send a friend request, or accept theirs<br/>";
    help += "/friend-accept / /friend-decline &lt;username&gt; - Respond to a friend request<br/>";
    help += "/friend-star &lt;username&gt; - Star or unstar a friend: starred friends can see your "
            "private profile<br/>";
    help += "/friend-list - List your friends<br/>";
    help += "/friend-menu - Toggle the friends menu<br/>";
    help += "/unfriend &lt;username&gt; - Remove a friend<br/>";
    help += "/block &lt;username&gt; / /unblock &lt;username&gt; - Hide or show a player's messages<br/>";
    help += "/block-list - List the players you blocked<br/>";
    help += "<br/><b>Squad commands (groups of " + std::to_string(kMaxSquadSize) +
            ", share loot as one instance):</b><br/>";
    help += "Stay in the same biome and within the squad leader's level range.<br/>";
    help += "Leader levels 1-49 allow ±5, 50-99 ±10, 100-149 ±15, 150-199 ±20, "
            "200-249 ±25, 250-299 ±30 and 300+ ±35.<br/>";
    help += "/squad-create [public|private] - Create a new squad (defaults to private)<br/>";
    help += "/squad-invite &lt;username&gt; - Invite a player to your squad<br/>";
    help += "/squad-find-public - List joinable public squads<br/>";
    help += "/squad-join &lt;squadId&gt; - Join a public squad<br/>";
    help += "/squad-public / /squad-private - Toggle your squad's visibility (leader "
            "only)<br/>";
    help += "/squad-accept / /squad-decline - Respond to an invite<br/>";
    help += "/squad-leave - Leave your squad<br/>";
    help += "/squad-info - Show squad members<br/>";
    help += "/s &lt;message&gt; - Send a message to your squad<br/>";
    help += "<br/><b>Guild commands (up to " + std::to_string(kMaxGuildSize) +
            " members, persistent):</b><br/>";
    help += "/guild-create &lt;tag&gt; [name] - Create a new guild (5-char alphanumeric "
            "tag, optional display name)<br/>";
    help += "/guild-invite &lt;username&gt; - Invite a player (leader or officer)<br/>";
    help += "/guild-accept / /guild-decline - Respond to a guild invite<br/>";
    help += "/guild-leave - Leave your guild<br/>";
    help += "/guild-kick &lt;username&gt; - Kick a member (leader only)<br/>";
    help += "/guild-rename &lt;name&gt; - Rename the guild (leader only)<br/>";
    help += "/guild-description [text] - Set or clear the description (leader or officer)<br/>";
    help += "/guild-promote &lt;username&gt; - Make a member an officer (leader only)<br/>";
    help += "/guild-demote &lt;username&gt; - Remove an officer (leader only)<br/>";
    help += "/guild-info - Show guild info<br/>";
    help += "/guild-squad - Invite online guildmates into a squad<br/>";
    help += "/guild-list - List all guilds<br/>";
    help += "/guild-menu - Toggle guild menu panel (client, also \"G\" key)<br/>";
    help += "/g &lt;message&gt; - Send a message to your guild<br/>";
    help += "<br/>Chat supports HTML tags: <b>bold</b>, <i>italic</i>, <u>underline</u>, "
            "<span style=\"color: red\">colored text</span>, <blink>blinking text</blink>";
    if (chatModerates(session)) {
        help += "<br/><br/><b>Moderator commands" +
                std::string(effectiveAdmin(session) ? " (admins have them too)" : "") + ":</b><br/>";
        help += "Open chat and select Delete beside a player message, then Confirm.<br/>";
        help += "/mod mute &lt;username&gt; [time] - Bar a player from chat for 10s, 10m, 1h or 1d, "
                "or until unmuted with no time (not admins" +
                std::string(effectiveAdmin(session) ? "" : " or other moderators") + ")<br/>";
        help += "/mod unmute &lt;username&gt; - Let a muted player chat again<br/>";
        help += "/mod muted - List muted accounts<br/>";
        help += "/mod afk &lt;username&gt; - Send a player an AFK check (60s to finish it)<br/>";
        help += "/mod sac - Summon a sacrifice that runs away, in front of you" +
                std::string(effectiveAdmin(session)
                                ? ""
                                : " (one every 32 hours between all moderators, who cannot catch it)") +
                "<br/>";
        help += "/mod terms - The chat filter: what was changed here, and how to change it<br/>";
        help += "/mod terms list - Every term the filter blocks, and the words it allows<br/>";
        help += "/mod terms block &lt;word&gt; [word|start|anywhere] - Block a term (default: "
                "the whole word or its plural)<br/>";
        help += "/mod terms unblock &lt;word&gt; - Stop blocking a term, built-in ones "
                "included<br/>";
        help += "/mod terms allow &lt;word&gt; - Let through a word that holds a blocked term "
                "(snigger)<br/>";
        help += "/mod terms unallow &lt;word&gt; - Stop allowing a word<br/>";
        help += "/mod terms check &lt;text&gt; - What the filter says of a line";
    }
    if (effectiveAdmin(session)) {
        help += "<br/><br/><b>Admin commands:</b><br/>";
        help += "/admin &lt;command&gt; - Execute server command<br/>";
        help += "/cmd &lt;command&gt; - Execute server command (alternative)<br/>";
        help += "A &lt;username&gt; is an account name, or a bot's name.<br/>";
        help += "An &lt;accounts&gt; is one or more usernames, or a database editor search "
                "(is:guest created&lt;1d, level&lt;5 active&gt;30d, username:alt): a search "
                "lists who it finds, and acts when sent again with --confirm.<br/>";
        help += (adminTier(session) == kOwnerAdminTier
                     ? std::string("You are the server owner.")
                     : "You are a tier " + std::to_string(adminTier(session)) + " admin.") +
                " Tier 1 can do everything; tier 2 cannot update the server or manage "
                "wave rooms; tier 3 also cannot give petals except to themselves; tier 4 "
                "also cannot spawn mobs. The server owner is tier 1 that can also manage "
                "tier 1 admins.<br/>";
        help += "<br/><b>Server commands (after /admin or /cmd):</b>";
        // Build the command.
        // Callback time O(bytes), space O(bytes).
        const auto command = [&](const std::string& line) { help += "<br/>" + line; };
        command("save - Save the database now");
        command("list-players, list-sockets - Who is connected");
        command("set_max_enemies");
        command("set_bot_count &lt;0-" + std::to_string(kMaxBots) +
                "|default&gt; - Set the bot population");
        command("bots - What the bot population is doing");
        command("squads - Who the loot rule pools");
        command("apex (or trials) - Apex mobs alive, and who is in the Trial Grounds");
        command("spawn &lt;mobType&gt; &lt;rarity&gt; [x] [y] [amount] [stack|unstack] - "
                "Spawn mobs (tiers 1-3)");
        command("triggerspawn [biome] [rarity] - Make a biome spawn its own mob of that "
                "rarity in one of its bands now; default your biome and apex (tiers 1-3)");
        command(
            "universal status|list|spawn [mob|random] - Universal event in an Ultra zone; shared 72-hour cooldown (tiers 1-3)");
        command(
            "universal here [mob|random] - Spawn at your current location; shared cooldown (tiers 1-3)");
        command(
            "universal bypass [here] [mob|random] - Spawn a Universal without changing the normal cooldown (tiers 1-3)");
        command("spawn_npc &lt;mobType&gt; [rarity] [players|hostile|neutral] - Any mob, as "
                "an NPC where you stand (tiers 1-3)");
        command("arena - Hosted games: bring/return/map/empty/build/wall/floor/pvp");
        command("start_waves [garden|desert|ocean|jungle|computer|hel|sewers|pyramid] "
                "[starting wave] - Open a rift to the wave survival mode (tier 1 only)");
        command("stop_waves - Close it and bring everyone back (tier 1 only)");
        command("clear_npcs");
        command("killall - Kill all wild mobs");
        command("teleport &lt;username&gt; &lt;x&gt; &lt;y&gt;");
        command("teleport_all &lt;x&gt; &lt;y&gt; - Move every player and bot");
        command("teleport_bots &lt;x&gt; &lt;y&gt; - Move every bot only");
        command("give &lt;username&gt; &lt;itemType&gt; &lt;rarity&gt; [amount] - Give "
                "petals (tiers 1-2; tiers 3-4 to themselves only)");
        command("give all &lt;rarity&gt; &lt;amount&gt; [username] [--exclude &lt;petal&gt; "
                "...] - Every petal (same give permissions)");
        command("give_xp &lt;amount&gt; [username] - (same give permissions)");
        command("alt [username] - Replace level with 289 and inventory with a randomized alt kit; clears equipped petals and saved loadouts (same give permissions)");
        command("take &lt;username&gt; &lt;petal&gt; &lt;rarity|all&gt; [amount|all] - Take "
                "petals, from the bag then the bar (tiers 1-2)");
        command("set_skin &lt;username&gt; &lt;skin|none&gt;");
        command("corrupt &lt;username&gt; [on|off|toggle] - Corrupted flowers fight players "
                "anywhere, not just in PVP");
        command("god [on|off|toggle] - Make yourself invulnerable");
        command("kill &lt;username&gt; - Kill a player's flower (or a bot); they respawn "
                "as usual");
        command("kill all - Kill every eligible player in the world");
        command("revive &lt;username|all&gt; - Revive fallen players where they are");
        command("kick &lt;username&gt; - Send a player back to the title screen");
        command("phase [on|off|toggle] - Pass through walls");
        command("control &lt;username&gt; - Steer another player's flower with your own "
                "controls");
        command("release - Give it back");
        command("announce &lt;message&gt; - A banner for every player (full admins only)");
        command("gui - Open the admin dashboard");
        command("grant_admin &lt;username&gt; [tier] - Lend the admin console until they "
                "respawn, at your own tier or below");
        command("revoke_admin &lt;username&gt;");
        command("list_admins - Temporary grants and banned admins");
        command("ban_admin &lt;username&gt; - Bar a lower-tier admin from every admin power "
                "until unbanned");
        command("unban_admin &lt;username&gt;");
        command("promote_admin &lt;username&gt; [tier] - Raise a lower-tier admin, up to "
                "your own tier (default one tier up)");
        command("demote_admin &lt;username&gt; [tier] - Lower a lower-tier admin (default "
                "one tier down)");
        command("rename &lt;username&gt; &lt;new username&gt; - Change any account's "
                "username; another admin's only from a higher tier (tier 1 only)");
        command("mute &lt;accounts&gt; - Bar accounts from chat, persists across sessions");
        command("unmute &lt;accounts&gt;");
        command("unmute_all - Lift every mute");
        command("mute_history [username] - Who muted and unmuted an account, and when; "
                "without a name, the newest on every account (tier 1 only)");
        command("ban &lt;username&gt; - Bar an account from the game and sign it out (full admins "
                "only)");
        command("unban &lt;username&gt;");
        command("list_bans");
        command("grant_mod &lt;accounts&gt; - Let moderators delete messages, mute and unmute "
                "players and edit the chat filter (full admins only)");
        command("revoke_mod &lt;accounts&gt;");
        command("list_mods");
        command("notification &lt;type&gt; &lt;message&gt;");
        command("clear_notifications");
        command("delete_guests");
        if (adminTier(session) == kOwnerAdminTier) {
            command("wipe_ip &lt;ip hash|username&gt; [--confirm] - Delete every account made "
                    "from that address; refused if any of them is an admin (owner only)");
        }
        command("block_guests &lt;ip hash|accounts&gt; - No new guest accounts from that "
                "address; an account means the hash it was made from (tier 1 only)");
        command("unblock_guests &lt;ip hash|accounts&gt;");
        command("list_guest_blocks");
        command("block_signups &lt;ip hash|accounts&gt; - No new accounts of any kind, "
                "registered or guest, from that address (tier 1 only)");
        command("unblock_signups &lt;ip hash|accounts&gt;");
        command("list_signup_blocks");
        command("skin_votes &lt;skin id|skin name&gt; - Who liked and disliked a skin, with "
                "each account's level and age, newest first (tier 1 only)");
        command("clear_skin_votes &lt;accounts&gt; - Take every skin vote off those "
                "accounts (tier 1 only)");
        command("list_today_logins");
        command("guild_list");
        command("guild_info &lt;guild name&gt;");
        command("guild_force_join &lt;guild name&gt; &lt;username&gt;");
        if (adminMay(session, AdminPower::RenameGuilds)) {
            command(
                "guild rename &lt;old tag&gt; &lt;new tag&gt; - Change a guild tag (owner and tier 1)");
        }
        command("fixnpc");
        if (gateway_) {
            command("shards - Which server simulates which biome, and how busy each is");
            command("shards move &lt;biome&gt; &lt;server&gt; - Hand a biome to another server "
                    "(tier 1 only)");
        }
        command("restart [&lt;biome&gt; ...|&lt;N&gt;(s|m|h)|cancel|status|list]");
        command("backup_db [list]");
        command("db [username] - Open the database editor (full admins only, tiers 1-2)");
        command("update [now|&lt;N&gt;(s|m|h)|status|cancel] - Backs up DB first, then "
                "installs latest build + restarts (tier 1 only)");
        command("change-maze [next|garden|desert|ocean|&lt;dayNumber&gt;]");
        command("sacrifice - Lay an Apex Sacrifice in Hel that runs away (tiers 1-2)");
        command("sac_here - Summon a sacrifice that runs away, in front of you");
        command("generate_code &lt;stars&gt; [maxUses] - Make a star code (tiers 1-2)");
        command("list_codes, delete_code &lt;code&gt; - Star codes (tiers 1-2)");
    }
    return help;
}

} // namespace flix
