// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "lichii/applets/keyboard_layouts.h"

namespace {

using namespace KeyboardLayouts;

/// Presses the keys one after the other. '-' is backspace.
std::u16string Type(std::u16string_view keys) {
    const auto& layout = LAYOUTS[KOREAN];
    std::u16string text;
    for (const char16_t key : keys) {
        const char16_t previous = text.empty() ? char16_t{} : text.back();
        const auto replacement =
            key == u'-' ? layout.erase(previous) : layout.compose(previous, key);
        if ((key == u'-' || !replacement.empty()) && !text.empty()) {
            text.pop_back();
        }
        text += replacement;
        if (key != u'-' && replacement.empty()) {
            text += key;
        }
    }
    return text;
}

} // namespace

TEST_CASE("Hangul keys build syllables", "[lichii][keyboard]") {
    REQUIRE(Type(u"ㅎㅏㄴㄱㅡㄹ") == u"한글");
    REQUIRE(Type(u"ㄱㅏㄴㅏㄷㅏ") == u"가나다");
    // Two keys for one vowel or one final.
    REQUIRE(Type(u"ㅇㅗㅐㄱㅜㅓㄴㅇㅡㅣ") == u"왜권의");
    REQUIRE(Type(u"ㄱㅏㅂㅅ") == u"값");
    REQUIRE(Type(u"ㄱㅗㅐㄴㅊㅏㄴㅎㅇㅏ") == u"괜찮아");
    // A vowel takes the final, or its second half, along.
    REQUIRE(Type(u"ㄱㅏㅂㅅㅣ") == u"갑시");
    REQUIRE(Type(u"ㅇㅣㅆㅓ") == u"이써");
    // Double consonants that can't end a syllable start the next one.
    REQUIRE(Type(u"ㄱㅏㄸㅏ") == u"가따");
    // Letters without a syllable, and other keys, stay on their own.
    REQUIRE(Type(u"ㅋㅋㅋㅠㅠ") == u"ㅋㅋ큐ㅠ");
    REQUIRE(Type(u"ㅗㅏㅏ") == u"ㅘㅏ");
    REQUIRE(Type(u"ㅏㄱ") == u"ㅏㄱ");
    REQUIRE(Type(u"ㄱㅏ.ㅏ1ㄴ") == u"가.ㅏ1ㄴ");
    REQUIRE(Type(u"ㅎㅣㅎ") == u"힣");
}

TEST_CASE("Backspace takes Hangul apart key by key", "[lichii][keyboard]") {
    REQUIRE(Type(u"ㄷㅏㄹㄱ-") == u"달");
    REQUIRE(Type(u"ㄷㅏㄹㄱ--") == u"다");
    REQUIRE(Type(u"ㄷㅏㄹㄱ---") == u"ㄷ");
    REQUIRE(Type(u"ㄷㅏㄹㄱ----") == u"");
    REQUIRE(Type(u"ㅇㅗㅐ-") == u"오");
    REQUIRE(Type(u"ㅗㅏ-") == u"ㅗ");
    REQUIRE(Type(u"ㅎㅏㄴ-ㅁ") == u"함");
}

TEST_CASE("The language key starts with the system's language", "[lichii][keyboard]") {
    REQUIRE(LAYOUTS[LayoutForLocale("ko_KR")].name == u"한글");
    REQUIRE(LAYOUTS[LayoutForLocale("ru")].name == u"РУС");
    REQUIRE(LAYOUTS[LayoutForLocale("fr_FR")].name == u"ÀÉÜ");
    REQUIRE(LAYOUTS[LayoutForLocale("")].name == u"ÀÉÜ");

    // Shift goes through every other language and never to LATIN.
    std::size_t index = KOREAN;
    for (std::size_t step = 1; step < LAYOUTS.size() - 1; ++step) {
        index = NextLayout(index);
        REQUIRE(index != LATIN);
        REQUIRE(index != KOREAN);
    }
    REQUIRE(NextLayout(index) == KOREAN);
}
