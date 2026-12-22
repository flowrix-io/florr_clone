// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// setup covers the fixture, tickCost covers one tick and state is peak test storage.
#include "test.h"

#include <cstdio>
#include <functional>
#include <string>
#include <unistd.h>

#include "server/routine_log_policy.h"
#include "server_harness.h"

using namespace flix;
using namespace flix::testsupport;

namespace {

// Get the captured output.
// Time O(bytes^2 + T), space O(bytes + S).
std::string capturedOutput(const std::function<void()>& action) {
    FILE* file = std::tmpfile();
    if (!file) { CHECK(false); return {}; }
    std::fflush(stdout);
    const int original = dup(fileno(stdout));
    if (original < 0) { std::fclose(file); CHECK(false); return {}; }
    if (dup2(fileno(file), fileno(stdout)) < 0) {
        close(original); std::fclose(file); CHECK(false); return {};
    }
    action();
    std::fflush(stdout);
    dup2(original, fileno(stdout));
    close(original);
    std::rewind(file);
    std::string result;
    char buffer[1024];
    while (const auto count = std::fread(buffer, 1, sizeof buffer, file)) {
        result.append(buffer, count);
    }
    std::fclose(file);
    return result;
}

} // namespace

// Check that routine logging is temporarily enabled for all accounts.
// Time O(items), space O(1).
TEST(routine_logging_is_temporarily_enabled_for_all_accounts) {
    CHECK(!kRoutineLogExclusionsEnabled);
    CHECK(shouldLogRoutineActivity("a19kisme"));
    CHECK(shouldLogRoutineActivity("A19KIsMe"));
    CHECK(shouldLogRoutineActivity("a19kisme2"));
    CHECK(shouldLogRoutineActivity("other"));
    CHECK(shouldLogRoutineActivity(""));
}

// Check that routine logging exclusion keeps admin and database audits.
// Time O(setup + ticks * tickCost), space O(state).
TEST(routine_logging_exclusion_keeps_admin_and_database_audits) {
    // Create the test account.
    // Callback time O(bytes * log records), space O(bytes).
    Harness h("routine-logging-audits", [](const std::string& path) {
        seedUser(path, "a19kisme", "hunter2!", true);
    }, dataDir(), 0);
    CHECK(h.ready);
    if (!h.ready) return;
    NetClient admin;
    CHECK(loginAs(h, admin, "a19kisme", "hunter2!"));
    // Check the result of this step.
    // Callback time O(bytes + T), space O(bytes + S).
    const auto output = capturedOutput([&] {
        CHECK(say(h, admin, "/admin give_xp 1"));
        CHECK(say(h, admin, "/admin db " + h.server.adminDbKey()));
        admin.adminDbOpen(net::AdminDbScope::Account, "a19kisme");
        // Check whether the database view has updated.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&admin}, [&] { return admin.adminDb().loaded; }));
        const auto before = admin.adminDb().resultSeq;
        admin.adminDbSet({"progress", "stars"}, "1");
        // Check whether the database view has updated.
        // Callback time O(1), space O(1).
        CHECK(h.stepUntil({&admin}, [&] { return admin.adminDb().resultSeq != before; }));
        CHECK(admin.adminDb().resultOk);
    });
    CHECK(output.find("[admin] a19kisme") != std::string::npos);
    CHECK(output.find("gave 1 XP to a19kisme") != std::string::npos);
    CHECK(output.find("[ADMIN-DB] a19kisme") != std::string::npos);
}
