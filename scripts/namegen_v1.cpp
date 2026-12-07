#include <array>
#include <cctype>      // Added for std::tolower
#include <iostream>
#include <random>
#include <string>
#include <string_view>

struct NameProfile {
    std::string_view sceneName;
    double middleSyllableChance;
    char bridgeVowel;
    std::array<std::string_view, 32> starts;
    std::array<std::string_view, 32> middles;
    std::array<std::string_view, 32> ends;
};

constexpr NameProfile MODERN_PROFILE = {
    "Modern",
    0.45,
    'i',
    {"El", "Al", "Ma", "Ja", "Ca", "Li", "Lu", "Em", "Ev", "Ad", "An", "Ar", "Au", "Be", "Br", "Ch",
     "Cl", "Co", "Da", "De", "Ed", "Es", "Et", "Ga", "Gr", "Ha", "He", "Is", "Jo", "Ju", "Ka", "No"},
    {"li", "ri", "na", "la", "le", "ni", "ti", "mi", "el", "ro", "lo", "ra", "sa", "vi", "to", "be",
     "si", "di", "ne", "ca", "ma", "do", "ja", "ki", "mo", "go", "va", "no", "phi", "tha", "so", "ve"},
    {"a", "na", "la", "ia", "ra", "ee", "ly", "ry", "o", "ah", "en", "an", "on", "son", "ton", "in",
     "yn", "ian", "er", "el", "elle", "le", "ett", "ic", "as", "is", "es", "am", "id", "ard", "ine", "ie"}
};

constexpr NameProfile INTERNATIONAL_PROFILE = {
    "International",
    0.55,
    'a',
    {"Ma", "Ka", "Sa", "Ta", "Na", "Ra", "Am", "An", "Ar", "Da", "Di", "Fa", "Ha", "Hi", "In", "Ja",
     "Ji", "Ke", "Ki", "La", "Le", "Lu", "Me", "Mi", "Mo", "Ni", "No", "Om", "Pa", "Re", "Ro", "Su"},
    {"ri", "na", "la", "ra", "mi", "ni", "ta", "ka", "sa", "ya", "va", "da", "ma", "no", "ro", "to",
     "ki", "si", "zi", "sha", "li", "di", "ha", "ja", "ku", "mu", "nu", "ru", "su", "te", "ti", "vi"},
    {"a", "o", "i", "ra", "na", "la", "ta", "ka", "ya", "ma", "sa", "ri", "ni", "li", "ki", "mi",
     "ro", "to", "no", "lo", "ko", "do", "an", "in", "en", "ar", "ir", "al", "el", "im", "am", "os"}
};

bool isVowel(char c) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y';
}

std::string joinSyllables(std::string_view a, std::string_view b, char bridgeVowel) {
    if (a.empty()) return std::string(b);
    if (b.empty()) return std::string(a);

    std::string res(a);

    // 1. Prevent duplicate boundary letters
    if (std::tolower(static_cast<unsigned char>(res.back())) == 
        std::tolower(static_cast<unsigned char>(b.front()))) {
        b.remove_prefix(1);
        if (b.empty()) return res;
    }

    // 2. Prevent consonant-to-consonant clashes
    if (!isVowel(res.back()) && !isVowel(b.front())) {
        res += bridgeVowel;
    }

    // 3. Prevent 3+ vowels in a row (fixed variable name 'res')
    if (res.size() >= 2 && isVowel(res[res.size() - 2]) && isVowel(res.back()) && isVowel(b.front())) {
        b.remove_prefix(1);
    }

    res += b;
    return res;
}

std::string generateName(const NameProfile& profile, std::mt19937& rng) {
    std::uniform_int_distribution<size_t> dist(0, 31);
    std::uniform_real_distribution<double> chance(0.0, 1.0);

    std::string name(profile.starts[dist(rng)]);

    if (chance(rng) < profile.middleSyllableChance) {
        name = joinSyllables(name, profile.middles[dist(rng)], profile.bridgeVowel);
    }

    name = joinSyllables(name, profile.ends[dist(rng)], profile.bridgeVowel);
    return name;
}

int main() {
    std::random_device rd;
    std::mt19937 rng(rd());

    std::cout << "--- Modern Scene ---\n";
    for (int i = 0; i < 6; ++i) {
        std::cout << generateName(MODERN_PROFILE, rng) << '\n';
    }

    std::cout << "\n--- International Scene ---\n";
    for (int i = 0; i < 6; ++i) {
        std::cout << generateName(INTERNATIONAL_PROFILE, rng) << '\n';
    }

    return 0;
}
