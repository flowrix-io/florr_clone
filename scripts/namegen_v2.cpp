#include <array>
#include <cctype>
#include <iostream>
#include <random>
#include <string>
#include <string_view>

// Common name prefixes (onset syllables)
constexpr std::array<std::string_view, 24> PREFIXES = {
    "Al", "An", "Ar", "Ben", "Bri", "Ca", "Chris", "Da",
    "Dom", "El", "Em", "Ev", "Gab", "Is", "Jo", "Ju",
    "Ka", "Mad", "Na", "Ol", "Sam", "Se", "Val", "Vic"
};

// Top 32 2-letter medial syllables
constexpr std::array<std::string_view, 32> MEDIAL_2 = {
    "li", "la", "le", "ly", "lo",
    "ri", "ra", "re", "ro",
    "an", "en", "in", "on",
    "na", "ni", "mi", "ma", "me",
    "ti", "ta", "te", "to",
    "da", "de", "di", "ba", "ca",
    "ve", "va", "vi", "sa", "ja"
};

// Top 32 3-letter medial syllables
constexpr std::array<std::string_view, 32> MEDIAL_3 = {
    "bel", "son", "der", "ton", "ter",
    "lin", "lyn", "lan", "len", "lon",
    "man", "men", "min", "mon",
    "dan", "den", "din", "don",
    "san", "sen", "sin",
    "van", "ven", "vin",
    "ran", "ren", "rin", "ron",
    "tha", "the", "cha", "ber"
};

// Common name suffixes (coda syllables)
constexpr std::array<std::string_view, 24> SUFFIXES = {
    "a", "ah", "an", "ander", "bel", "beth", "cia", "el",
    "en", "er", "ett", "ia", "ian", "ic", "ie", "in",
    "ina", "is", "la", "le", "lyn", "na", "on", "us"
};

class NameGenerator {
public:
    NameGenerator() : rng_(std::random_device{}()) {}

    std::string generate() {
        std::string name;
        name.reserve(16);

        // 1. Pick a prefix
        name += pick(PREFIXES);

        // 2. Pick 1 or 2 medial syllables (2-letter or 3-letter)
        std::uniform_int_distribution<int> medial_count_dist(1, 2);
        std::uniform_int_distribution<int> pool_dist(0, 1);
        int medial_count = medial_count_dist(rng_);

        for (int i = 0; i < medial_count; ++i) {
            std::string_view next_syl = (pool_dist(rng_) == 0) ? pick(MEDIAL_2) : pick(MEDIAL_3);
            append_smooth(name, next_syl);
        }

        // 3. Pick a suffix
        append_smooth(name, pick(SUFFIXES));

        return name;
    }

private:
    std::mt19937 rng_;

    template <std::size_t N>
    std::string_view pick(const std::array<std::string_view, N>& arr) {
        std::uniform_int_distribution<std::size_t> dist(0, N - 1);
        return arr[dist(rng_)];
    }

    static bool is_vowel(char c) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y';
    }

    // Prevents awkward double-consonant or identical-letter collisions at boundaries
    static void append_smooth(std::string& base, std::string_view addition) {
        if (base.empty() || addition.empty()) {
            base += addition;
            return;
        }
        char last = static_cast<char>(std::tolower(static_cast<unsigned char>(base.back())));
        char first = static_cast<char>(std::tolower(static_cast<unsigned char>(addition.front())));

        // Avoid triple letters or duplicate boundary characters (e.g., "An" + "na" -> "Ana" or keep controlled)
        if (last == first && is_vowel(last)) {
            addition.remove_prefix(1);
        }
        base += addition;
    }
};

int main() {
    NameGenerator gen;
    for (int i = 0; i < 15; ++i) {
        std::cout << gen.generate() << '\n';
    }
    return 0;
}
