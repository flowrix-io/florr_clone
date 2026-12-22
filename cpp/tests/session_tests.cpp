// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include "test.h"

#include "server/db.h"
#include "server/session.h"

#include <string>

using namespace flix;

// The account rules live on the Database, which is the one copy registration
// and createUser both ask (server/db.h).

// Check that usernames accept reasonable names and reject the rest.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(usernames_accept_reasonable_names_and_reject_the_rest) {
    std::string reason;
    CHECK(Database::validUsername("bob", reason));
    CHECK(Database::validUsername("Player_1", reason));
    CHECK(Database::validUsername("a_very_long_name", reason));

    // Too short, too long.
    CHECK(!Database::validUsername("ab", reason));
    CHECK(!Database::validUsername("abcdefghijklmnopq", reason));
    CHECK(!Database::validUsername("", reason));

    // Chat's word check, with the word kept from the player as a chat line's is.
    CHECK(!Database::validUsername("BigDick", reason));
    CHECK_EQ(reason, std::string("That username is not allowed. Pick another."));

    // Must start with a letter, so a name cannot mimic a system line.
    CHECK(!Database::validUsername("1bob", reason));
    CHECK(!Database::validUsername("_bob", reason));
    CHECK(!Database::validUsername("-bob", reason));

    // No spaces, control characters, or anything that would need escaping
    // wherever the name is later rendered -- and no hyphen, which one of the
    // two validators this replaced let through and the other refused.
    CHECK(!Database::validUsername("bo b", reason));
    CHECK(!Database::validUsername("bob\n", reason));
    CHECK(!Database::validUsername("bob<b>", reason));
    CHECK(!Database::validUsername("bob\xC3\xA9", reason));
    CHECK(!Database::validUsername("my-name", reason));

    // A rejection always says why.
    CHECK(!Database::validUsername("", reason));
    CHECK(!reason.empty());
}

// Check that passwords have a floor and a ceiling.
// Time O(bytes + T), space O(state + S) (including database operations).
TEST(passwords_have_a_floor_and_a_ceiling) {
    std::string reason;
    CHECK(Database::validPassword("hunter2!", reason));
    CHECK(!Database::validPassword("hunter2", reason));
    CHECK(!Database::validPassword("short", reason));
    CHECK(!Database::validPassword("", reason));
    // The upper bound is bcrypt's: it reads 72 bytes and ignores the rest, so
    // anything longer would be a password whose tail did nothing.
    CHECK(Database::validPassword(std::string(72, 'x'), reason));
    CHECK(!Database::validPassword(std::string(73, 'x'), reason));
    CHECK(!Database::validPassword(std::string(200, 'x'), reason));
    CHECK(!Database::validPassword("pass\tword1", reason));
}

// Check that chat is stripped of anything that could forge a line.
// Time O(bytes), space O(bytes).
TEST(chat_is_stripped_of_anything_that_could_forge_a_line) {
    CHECK_EQ(sanitizeChat("hello there"), std::string("hello there"));
    // Newlines would let one message pose as several.
    CHECK_EQ(sanitizeChat("line one\nline two"), std::string("line one line two"));
    CHECK_EQ(sanitizeChat("tab\there"), std::string("tab here"));
    CHECK_EQ(sanitizeChat(std::string("null\0byte", 9)), std::string("nullbyte"));

    // Whitespace-only messages are dropped rather than shown as blanks.
    CHECK_EQ(sanitizeChat("     "), std::string());
    CHECK_EQ(sanitizeChat(""), std::string());
    CHECK_EQ(sanitizeChat("  padded  "), std::string("padded"));

    // Length is capped so one message cannot fill the chat panel.
    const std::string huge(5000, 'x');
    CHECK(sanitizeChat(huge).size() <= std::size_t(200));

    // UTF-8 passes through untouched.
    CHECK_EQ(sanitizeChat("caf\xC3\xA9"), std::string("caf\xC3\xA9"));
}

// Check that allowances are spent and refill over time.
// Time O(1), space O(1).
TEST(allowances_are_spent_and_refill_over_time) {
    double allowance = 2.0;
    CHECK(spend(allowance));
    CHECK(spend(allowance));
    // Exhausted: the next attempt is refused rather than going negative.
    CHECK(!spend(allowance));
    CHECK(allowance >= 0.0);

    Session session;
    session.chatAllowance = 0;
    session.loginAttemptsAllowed = 0;
    session.inputAllowance = 0;
    session.lastRefillMillis = 0;

    // The first call only establishes the baseline; it must not hand out a
    // full refill for time before the session existed.
    refillAllowances(session, 100000);
    CHECK_NEAR(session.chatAllowance, 0.0, 1e-9);

    refillAllowances(session, 100000 + 4000);   // four seconds later
    CHECK(session.chatAllowance > 0.0);
    CHECK(session.loginAttemptsAllowed > 0.0);
    CHECK(session.inputAllowance > 0.0);
}

// Check that allowances are capped so idling does not bank a flood.
// Time O(1), space O(1).
TEST(allowances_are_capped_so_idling_does_not_bank_a_flood) {
    Session session;
    session.chatAllowance = 0;
    session.lastRefillMillis = 1000;
    // An hour of silence must not buy an hour's worth of messages at once.
    refillAllowances(session, 1000 + 3600000);
    CHECK(session.chatAllowance <= 4.0 + 1e-9);
    CHECK(session.inputAllowance <= net::kInputsPerSecond * 2.0 + 1e-9);
    CHECK(session.loginAttemptsAllowed <= 5.0 + 1e-9);
}

// Check that session stages gate what is allowed.
// Time O(1), space O(1).
TEST(session_stages_gate_what_is_allowed) {
    Session session;
    // A brand new connection has neither an account nor a body.
    CHECK_EQ(static_cast<int>(session.stage), static_cast<int>(SessionStage::Greeting));
    CHECK(!session.authenticated());
    CHECK(!session.playing());

    session.stage = SessionStage::Authenticated;
    CHECK(session.authenticated());
    // Authenticated is not playing: an account without a body is the lobby.
    CHECK(!session.playing());

    session.stage = SessionStage::Playing;
    // Playing still requires an actual entity; the stage alone is not enough,
    // which is what stops a half-finished join from being treated as live.
    CHECK(!session.playing());
    session.entity = makeEntity(3, 0);
    CHECK(session.playing());
}

// Check that inventory allowance refills without banking or spending movement.
// Time O(1), space O(1).
TEST(inventory_allowance_refills_without_banking_or_spending_movement) {
    Session session;
    session.lastRefillMillis = 1000;
    for (int i = 0; i < 20; ++i) CHECK(spend(session.inventoryAllowance));
    CHECK(!spend(session.inventoryAllowance));
    CHECK_NEAR(session.inputAllowance, net::kInputsPerSecond * 2.0, 1e-9);
    refillAllowances(session, 1050);
    CHECK(!spend(session.inventoryAllowance));
    refillAllowances(session, 1100);
    CHECK(spend(session.inventoryAllowance));
    CHECK(!spend(session.inventoryAllowance));
    refillAllowances(session, 1000); // Backwards clocks earn no extra tokens.
    CHECK(!spend(session.inventoryAllowance));
    refillAllowances(session, 3601100);
    CHECK_NEAR(session.inventoryAllowance, 20.0, 1e-9);
}

// Check that chat cooldown requires half a second without extending on rejected attempts.
// Time O(1), space O(1).
TEST(chat_cooldown_requires_half_a_second_without_extending_on_rejected_attempts) {
    Session session;
    CHECK(claimChatCooldown(session,1000));
    CHECK(!claimChatCooldown(session,1000));CHECK(!claimChatCooldown(session,1499));
    CHECK_EQ(session.nextChatMillis,1500.0);
    CHECK(claimChatCooldown(session,1500));CHECK(!claimChatCooldown(session,1999));
    CHECK(claimChatCooldown(session,2000));
}
