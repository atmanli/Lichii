// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

/// What the letter keys of the on-screen keyboard type in each language.
namespace KeyboardLayouts {

namespace Hangul {

// In the order Unicode builds its syllables from.
constexpr std::u16string_view LEADS = u"ㄱㄲㄴㄷㄸㄹㅁㅂㅃㅅㅆㅇㅈㅉㅊㅋㅌㅍㅎ";
constexpr std::u16string_view VOWELS = u"ㅏㅐㅑㅒㅓㅔㅕㅖㅗㅘㅙㅚㅛㅜㅝㅞㅟㅠㅡㅢㅣ";
constexpr std::u16string_view TAILS = u"ㄱㄲㄳㄴㄵㄶㄷㄹㄺㄻㄼㄽㄾㄿㅀㅁㅂㅄㅅㅆㅇㅈㅊㅋㅌㅍㅎ";
static_assert(LEADS.size() == 19 && VOWELS.size() == 21 && TAILS.size() == 27);

// Two keys and the letter they make.
constexpr std::array<std::u16string_view, 18> PAIRS{
    u"ㅗㅏㅘ", u"ㅗㅐㅙ", u"ㅗㅣㅚ", u"ㅜㅓㅝ", u"ㅜㅔㅞ", u"ㅜㅣㅟ",
    u"ㅡㅣㅢ", u"ㄱㅅㄳ", u"ㄴㅈㄵ", u"ㄴㅎㄶ", u"ㄹㄱㄺ", u"ㄹㅁㄻ",
    u"ㄹㅂㄼ", u"ㄹㅅㄽ", u"ㄹㅌㄾ", u"ㄹㅍㄿ", u"ㄹㅎㅀ", u"ㅂㅅㅄ",
};

/// The letters of a syllable, or of a letter on its own. 0 where there is none.
struct Letters {
    char16_t lead{};
    char16_t vowel{};
    char16_t tail{};
};

constexpr Letters Split(char16_t c) {
    if (c >= u'가' && c <= u'힣') {
        const std::size_t index = c - u'가';
        const std::size_t tail = index % 28;
        return {LEADS[index / (21 * 28)], VOWELS[index / 28 % 21],
                tail == 0 ? char16_t{} : TAILS[tail - 1]};
    }
    if (LEADS.find(c) != LEADS.npos) {
        return {.lead = c};
    }
    if (VOWELS.find(c) != VOWELS.npos) {
        return {.vowel = c};
    }
    return {};
}

constexpr char16_t Join(const Letters& letters) {
    if (!letters.lead || !letters.vowel) {
        return letters.lead ? letters.lead : letters.vowel;
    }
    const std::size_t tail = letters.tail ? TAILS.find(letters.tail) + 1 : 0;
    return static_cast<char16_t>(
        u'가' + (LEADS.find(letters.lead) * 21 + VOWELS.find(letters.vowel)) * 28 + tail);
}

constexpr char16_t JoinPair(char16_t first, char16_t second) {
    const auto pair =
        std::ranges::find_if(PAIRS, [=](auto p) { return p[0] == first && p[1] == second; });
    return pair == PAIRS.end() ? char16_t{} : (*pair)[2];
}

/// The two keys that made a letter, or nothing if it was one key.
constexpr std::u16string_view SplitPair(char16_t joined) {
    const auto pair = std::ranges::find_if(PAIRS, [=](auto p) { return p[2] == joined; });
    return pair == PAIRS.end() ? std::u16string_view{} : pair->substr(0, 2);
}

inline std::u16string Compose(char16_t previous, char16_t key) {
    auto letters = Split(previous);
    if (VOWELS.find(key) != VOWELS.npos) {
        if (letters.tail) {
            // The last consonant starts the next syllable: 간 and ㅏ make 가나.
            const auto pair = SplitPair(letters.tail);
            const char16_t moved = pair.empty() ? letters.tail : pair[1];
            letters.tail = pair.empty() ? char16_t{} : pair[0];
            return {Join(letters), Join({.lead = moved, .vowel = key})};
        }
        if (!letters.lead && !letters.vowel) {
            return {};
        }
        letters.vowel = letters.vowel ? JoinPair(letters.vowel, key) : key;
        return letters.vowel ? std::u16string{Join(letters)} : std::u16string{};
    }
    if (!letters.lead || !letters.vowel) {
        return {};
    }
    letters.tail = letters.tail ? JoinPair(letters.tail, key) : key;
    if (!letters.tail || TAILS.find(letters.tail) == TAILS.npos) {
        return {};
    }
    return std::u16string{Join(letters)};
}

inline std::u16string Erase(char16_t previous) {
    auto letters = Split(previous);
    char16_t& last = letters.tail ? letters.tail : letters.vowel ? letters.vowel : letters.lead;
    const auto pair = SplitPair(last);
    last = pair.empty() ? char16_t{} : pair[0];
    const char16_t left = Join(letters);
    return left ? std::u16string{left} : std::u16string{};
}

} // namespace Hangul

constexpr std::size_t NUM_ROWS = 3;
constexpr std::size_t NUM_COLUMNS = 11;

struct Layout {
    /// Shown on the language key.
    std::u16string_view name;
    /// ISO 639 code of the system language that starts with this layout. None if it has several.
    std::string_view language{};
    /// The keys below the numbers, row by row, without and with Shift.
    std::u16string_view lower;
    std::u16string_view upper;
    /// For languages that build a character from several keys. Returns what replaces the character
    /// being built once key is pressed, or nothing if key starts a new one.
    std::u16string (*compose)(char16_t previous, char16_t key){};
    /// Returns what backspace leaves of the character being built.
    std::u16string (*erase)(char16_t previous){};
};

constexpr std::size_t LATIN = 0;
constexpr std::size_t KOREAN = 1;

/// The language key switches between LATIN and one of the others. With Shift it picks which one,
/// in this order. A new language only needs an entry here.
constexpr std::array LAYOUTS{
    Layout{
        .name = u"ABC",
        .lower = u"qwertyuiop/"
                 u"asdfghjkl:'"
                 u"zxcvbnm,.?!",
        .upper = u"QWERTYUIOP@"
                 u"ASDFGHJKL;\""
                 u"ZXCVBNM<>+=",
    },
    Layout{
        .name = u"한글",
        .language = "ko",
        .lower = u"ㅂㅈㄷㄱㅅㅛㅕㅑㅐㅔ/"
                 u"ㅁㄴㅇㄹㅎㅗㅓㅏㅣ:'"
                 u"ㅋㅌㅊㅍㅠㅜㅡ,.?!",
        .upper = u"ㅃㅉㄸㄲㅆㅛㅕㅑㅒㅖ@"
                 u"ㅁㄴㅇㄹㅎㅗㅓㅏㅣ;\""
                 u"ㅋㅌㅊㅍㅠㅜㅡ<>+=",
        .compose = Hangul::Compose,
        .erase = Hangul::Erase,
    },
    Layout{
        .name = u"РУС",
        .language = "ru",
        .lower = u"йцукенгшщзх"
                 u"фывапролджэ"
                 u"ячсмитьбюъё",
        .upper = u"ЙЦУКЕНГШЩЗХ"
                 u"ФЫВАПРОЛДЖЭ"
                 u"ЯЧСМИТЬБЮЪЁ",
    },
    Layout{
        .name = u"ÀÉÜ",
        .lower = u"àáâãäåæçèéê"
                 u"ëìíîïñòóôõö"
                 u"øœßùúûüýÿ¿¡",
        .upper = u"ÀÁÂÃÄÅÆÇÈÉÊ"
                 u"ËÌÍÎÏÑÒÓÔÕÖ"
                 u"ØŒẞÙÚÛÜÝŸ«»",
    },
};
static_assert(std::ranges::all_of(LAYOUTS, [](const Layout& layout) {
    return layout.lower.size() == NUM_ROWS * NUM_COLUMNS &&
           layout.upper.size() == NUM_ROWS * NUM_COLUMNS;
}));
static_assert(LAYOUTS[KOREAN].name == u"한글");

/// The layout to start with next to LATIN. locale is like "ko_KR". The last one has the accents
/// that most languages with Latin letters need.
constexpr std::size_t LayoutForLocale(std::string_view locale) {
    const auto language = locale.substr(0, locale.find('_'));
    for (std::size_t index = LATIN + 1; index < LAYOUTS.size(); ++index) {
        if (LAYOUTS[index].language == language) {
            return index;
        }
    }
    return LAYOUTS.size() - 1;
}

/// The one after index, without LATIN.
constexpr std::size_t NextLayout(std::size_t index) {
    return index % (LAYOUTS.size() - 1) + 1;
}

} // namespace KeyboardLayouts
