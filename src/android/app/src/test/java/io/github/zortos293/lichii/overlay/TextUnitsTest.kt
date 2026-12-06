// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.overlay

import org.junit.Assert.assertEquals
import org.junit.Test

class TextUnitsTest {
    private val emoji = "\uD83D\uDE00"

    @Test
    fun plainText() = assertEquals(2, delsForUnitsBefore("abc", 3, 2))

    @Test
    fun onePair() = assertEquals(1, delsForUnitsBefore("a$emoji", 3, 2))

    @Test
    fun pairThenLetter() = assertEquals(2, delsForUnitsBefore("a${emoji}b", 4, 3))

    @Test
    fun halfPair() = assertEquals(1, delsForUnitsBefore("a$emoji", 3, 1))

    @Test
    fun cursorInside() = assertEquals(1, delsForUnitsBefore("a${emoji}b", 3, 2))

    @Test
    fun negative() = assertEquals(0, delsForUnitsBefore("abc", 3, -1))

    @Test
    fun emptyFieldKeepsOneDelPerUnit() = assertEquals(1, delsForUnitsBefore("", 0, 1))

    @Test
    fun cursorAtStartKeepsOneDelPerUnit() = assertEquals(2, delsForUnitsBefore("abc", 0, 2))

    @Test
    fun pastTheStart() = assertEquals(2 + 3, delsForUnitsBefore("a$emoji", 3, 6))

    @Test
    fun hugeCountDoesNotOverflow() =
        assertEquals(Int.MAX_VALUE - 1, delsForUnitsBefore("a$emoji", 3, Int.MAX_VALUE))

    @Test
    fun zwjSequence() {
        // Man, zero-width joiner, woman: three code points, five units.
        val family = "\uD83D\uDC68\u200D\uD83D\uDC69"
        assertEquals(3, delsForUnitsBefore(family, family.length, family.length))
    }
}
