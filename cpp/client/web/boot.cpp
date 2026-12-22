// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "client/web/boot.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

#include <fstream>

#include "client/web/persist.h"
#include "shared/core/file.h"
#endif

namespace flix::web {

#ifdef __EMSCRIPTEN__

EM_JS_DEPS(flix_boot, "$stringToUTF8,$lengthBytesUTF8");

// clang-format off
// Check whether the browser supports boot scripts.
// Time O(1), space O(1).
EM_JS(int, flix_boot_supported, (), { return Module.flixBoot ? 1 : 0; });
// clang-format on

// The path in two calls -- its length, then the bytes into a buffer the caller
// sized -- rather than one that returns a malloc'd string, which would need
// _malloc exported to JavaScript for this alone. See persist.cpp's storedSize.
// clang-format off
// Measure the boot script path in bytes.
// Time O(bytes), space O(bytes).
EM_JS(int, flix_boot_path_length, (), {
  const path = (Module.flixBoot && Module.flixBoot.path) || "";
  return lengthBytesUTF8(path);
});
// Copy the boot script path into the game buffer.
// Time O(bytes), space O(bytes).
EM_JS(void, flix_boot_path_copy, (char* out, int capacity), {
  const path = (Module.flixBoot && Module.flixBoot.path) || "";
  stringToUTF8(path, out, capacity);
});
// clang-format on

// clang-format off
// Reload the page.
// Time O(1), space O(1).
EM_JS(void, flix_reload_page, (), { location.reload(); });
// clang-format on

namespace {

// Get the storage path.
// Time O(bytes), space O(bytes).
std::string storagePath(const char* name) {
    return std::string(kStorageDirectory) + "/" + name;
}

/// Whether the mount made the two files. It makes them up front, and it makes
/// nothing at all when the browser refuses the page storage.
/// Check the storage mounted.
/// Time O(1), space O(1).
bool storageMounted() {
    std::ifstream probe(storagePath(kBootScriptName));
    return static_cast<bool>(probe);
}

// Write the stored.
// Time O(bytes), space O(bytes).
bool writeStored(const char* name, const std::string& bytes) {
    // Truncated in place, never removed and recreated: the mount pairs each
    // storage key with the file object it made (persist.cpp).
    std::ofstream out(storagePath(name), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
    return static_cast<bool>(out);
}

} // namespace

// Check the boot scripts supported.
// Time O(1), space O(1).
bool bootScriptsSupported() {
    return flix_boot_supported() != 0;
}

// Get the boot unavailable reason.
// Time O(1), space O(1).
std::string bootUnavailableReason() {
    if (!bootScriptsSupported()) return "this page does not run boot scripts";
    if (!storageMounted()) return "this browser gives the page no storage to keep one in";
    return {};
}

// Get the booted.
// Time O(bytes), space O(bytes).
std::string bootedThrough() {
    const int length = flix_boot_path_length();
    if (length <= 0) return {};
    std::string path(static_cast<std::size_t>(length) + 1, '\0');
    flix_boot_path_copy(path.data(), length + 1);
    path.resize(static_cast<std::size_t>(length));
    return path;
}

// Read the stored boot choice.
// Time O(bytes), space O(bytes).
BootChoice storedBootChoice() {
    BootChoice choice;
    readFile(storagePath(kBootScriptName), choice.source);
    if (!choice.source.empty()) readFile(storagePath(kBootPathName), choice.path);
    return choice;
}

// Store the boot choice.
// Time O(bytes), space O(bytes).
bool storeBootChoice(const std::string& path, const std::string& source, std::string& error) {
    error = bootUnavailableReason();
    if (!error.empty()) return false;
    if (source.empty()) {
        error = "the script is empty";
        return false;
    }
    if (!writeStored(kBootPathName, path) || !writeStored(kBootScriptName, source)) {
        error = "browser storage refused it (it may be full)";
        return false;
    }
    return true;
}

// Clear the boot choice.
// Time O(1), space O(1).
bool clearBootChoice(std::string& error) {
    error = bootUnavailableReason();
    if (!error.empty()) return false;
    if (!writeStored(kBootScriptName, {}) || !writeStored(kBootPathName, {})) {
        error = "browser storage refused it";
        return false;
    }
    return true;
}

// Reload the page.
// Time O(1), space O(1).
void reloadPage() {
    flix_reload_page();
}

#else

// Check the boot scripts supported.
// Time O(1), space O(1) (native stub).
bool bootScriptsSupported() {
    return false;
}
// Get the boot unavailable reason.
// Time O(1), space O(1) (native stub).
std::string bootUnavailableReason() {
    return "boot scripts are a feature of the browser build";
}
// Get the booted.
// Time O(bytes), space O(bytes).
std::string bootedThrough() {
    return {};
}
// Read the stored boot choice.
// Time O(bytes), space O(bytes).
BootChoice storedBootChoice() {
    return {};
}

// Store the boot choice.
// Time O(bytes), space O(bytes).
bool storeBootChoice(const std::string&, const std::string&, std::string& error) {
    error = bootUnavailableReason();
    return false;
}

// Clear the boot choice.
// Time O(1), space O(1) (native stub).
bool clearBootChoice(std::string& error) {
    error = bootUnavailableReason();
    return false;
}

// Reload the page.
// Time O(1), space O(1) (native stub).
void reloadPage() {
}

#endif

} // namespace flix::web
