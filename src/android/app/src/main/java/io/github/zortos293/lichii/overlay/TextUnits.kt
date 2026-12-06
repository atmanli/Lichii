// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.overlay

import android.text.Selection

/**
 * How many KEYCODE_DEL deleting the last [units] UTF-16 units before the cursor of [text] takes,
 * native removing one character (code point) per DEL. The cursor is the start of the selection,
 * or the end of the text when there is none.
 */
internal fun delsForUnitsBeforeCursor(text: CharSequence, units: Int): Int {
    val selStart = Selection.getSelectionStart(text)
    val selEnd = Selection.getSelectionEnd(text)
    val cursor = if (selStart < 0 || selEnd < 0) text.length else minOf(selStart, selEnd)
    return delsForUnitsBefore(text, cursor, units)
}

/**
 * [delsForUnitsBeforeCursor] for an explicit [cursor]: one DEL per code point in the units the
 * text holds before the cursor, and one per unit past its start. The field can hold less than
 * native's text (it starts empty each time the keyboard connects, and key events, from a hardware
 * keyboard or a soft keyboard's key events, reach only native), and a keyboard that sees nothing
 * before the cursor still asks to delete one unit, so those units each stay one DEL, as before. A
 * range that starts inside a surrogate pair counts its low half as one. The count never exceeds
 * [units], so it doesn't overflow.
 */
internal fun delsForUnitsBefore(text: CharSequence, cursor: Int, units: Int): Int {
    val end = cursor.coerceIn(0, text.length)
    val wanted = units.coerceAtLeast(0)
    val held = minOf(wanted, end)
    return Character.codePointCount(text, end - held, end) + (wanted - held)
}
