package com.swagstream.client.stream

import android.view.KeyEvent

/** Android keycode -> Linux evdev code, for soft/virtual keyboards that have no scan code. */
object KeyMap {
    private val map: Map<Int, Int> by lazy {
        val m = HashMap<Int, Int>()
        val letters = intArrayOf(30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44)
        for (i in 0 until 26) m[KeyEvent.KEYCODE_A + i] = letters[i]
        m[KeyEvent.KEYCODE_0] = 11
        for (i in 1..9) m[KeyEvent.KEYCODE_0 + i] = 1 + i
        m[KeyEvent.KEYCODE_ENTER] = 28; m[KeyEvent.KEYCODE_ESCAPE] = 1; m[KeyEvent.KEYCODE_DEL] = 14
        m[KeyEvent.KEYCODE_FORWARD_DEL] = 111; m[KeyEvent.KEYCODE_TAB] = 15; m[KeyEvent.KEYCODE_SPACE] = 57
        m[KeyEvent.KEYCODE_MINUS] = 12; m[KeyEvent.KEYCODE_EQUALS] = 13; m[KeyEvent.KEYCODE_LEFT_BRACKET] = 26
        m[KeyEvent.KEYCODE_RIGHT_BRACKET] = 27; m[KeyEvent.KEYCODE_BACKSLASH] = 43; m[KeyEvent.KEYCODE_SEMICOLON] = 39
        m[KeyEvent.KEYCODE_APOSTROPHE] = 40; m[KeyEvent.KEYCODE_GRAVE] = 41; m[KeyEvent.KEYCODE_COMMA] = 51
        m[KeyEvent.KEYCODE_PERIOD] = 52; m[KeyEvent.KEYCODE_SLASH] = 53; m[KeyEvent.KEYCODE_CAPS_LOCK] = 58
        m[KeyEvent.KEYCODE_SHIFT_LEFT] = 42; m[KeyEvent.KEYCODE_SHIFT_RIGHT] = 54; m[KeyEvent.KEYCODE_CTRL_LEFT] = 29
        m[KeyEvent.KEYCODE_CTRL_RIGHT] = 97; m[KeyEvent.KEYCODE_ALT_LEFT] = 56; m[KeyEvent.KEYCODE_ALT_RIGHT] = 100
        m[KeyEvent.KEYCODE_META_LEFT] = 125; m[KeyEvent.KEYCODE_META_RIGHT] = 126
        m[KeyEvent.KEYCODE_DPAD_UP] = 103; m[KeyEvent.KEYCODE_DPAD_DOWN] = 108; m[KeyEvent.KEYCODE_DPAD_LEFT] = 105
        m[KeyEvent.KEYCODE_DPAD_RIGHT] = 106; m[KeyEvent.KEYCODE_PAGE_UP] = 104; m[KeyEvent.KEYCODE_PAGE_DOWN] = 109
        m[KeyEvent.KEYCODE_MOVE_HOME] = 102; m[KeyEvent.KEYCODE_MOVE_END] = 107; m[KeyEvent.KEYCODE_INSERT] = 110
        for (i in 0 until 10) m[KeyEvent.KEYCODE_F1 + i] = 59 + i
        m[KeyEvent.KEYCODE_F11] = 87; m[KeyEvent.KEYCODE_F12] = 88
        m
    }
    fun toLinux(keyCode: Int): Int = map[keyCode] ?: 0
}
