package com.swagstream.client.stream

import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.roundToInt

/** PROTOCOL §8 gamepad button bits. */
object Btn {
    const val A = 1 shl 0; const val B = 1 shl 1; const val X = 1 shl 2; const val Y = 1 shl 3
    const val LB = 1 shl 4; const val RB = 1 shl 5; const val BACK = 1 shl 6; const val START = 1 shl 7
    const val GUIDE = 1 shl 8; const val LS = 1 shl 9; const val RS = 1 shl 10
    const val UP = 1 shl 11; const val DOWN = 1 shl 12; const val LEFT = 1 shl 13; const val RIGHT = 1 shl 14
    const val MISC = 1 shl 15
    const val DPAD = UP or DOWN or LEFT or RIGHT
}

class PadState(val index: Int) {
    var buttons = 0
    var lx = 0; var ly = 0; var rx = 0; var ry = 0
    var lt = 0; var rt = 0
    /** dpad bits coming from HAT axes (kept apart from key-event dpad bits) */
    var hatBits = 0
    var keyDpadBits = 0
    /** analog triggers seen: ignore digital L2/R2 keys then */
    var analogTriggers = false
    fun allButtons() = buttons or hatBits or keyDpadBits
}

/**
 * Translates Android gamepad events (the Odin's built-in pad and external controllers) to full pad states.
 * Returns true from [onKey]/[onMotion] when the event changed the pad state; the caller sends it immediately.
 */
class GamepadMapper {
    private val pads = HashMap<Int, PadState>()   // deviceId -> state
    private val freeSlots = java.util.TreeSet((0 until 16).toList())

    fun isGamepad(dev: InputDevice?): Boolean {
        if (dev == null || dev.isVirtual) return false
        val s = dev.sources
        return (s and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
            (s and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
    }

    fun pad(deviceId: Int): PadState = pads.getOrPut(deviceId) { PadState(freeSlots.pollFirst() ?: 15) }

    fun remove(deviceId: Int): PadState? = pads.remove(deviceId)?.also { freeSlots.add(it.index) }

    fun all(): Collection<PadState> = pads.values

    fun deviceForSlot(slot: Int): InputDevice? =
        pads.entries.firstOrNull { it.value.index == slot }?.key?.let { InputDevice.getDevice(it) }

    private fun keyBit(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_BUTTON_A -> Btn.A
        KeyEvent.KEYCODE_BUTTON_B -> Btn.B
        KeyEvent.KEYCODE_BUTTON_X -> Btn.X
        KeyEvent.KEYCODE_BUTTON_Y -> Btn.Y
        KeyEvent.KEYCODE_BUTTON_L1 -> Btn.LB
        KeyEvent.KEYCODE_BUTTON_R1 -> Btn.RB
        KeyEvent.KEYCODE_BUTTON_SELECT, KeyEvent.KEYCODE_BACK -> Btn.BACK
        KeyEvent.KEYCODE_BUTTON_START, KeyEvent.KEYCODE_MENU -> Btn.START
        KeyEvent.KEYCODE_BUTTON_MODE -> Btn.GUIDE
        KeyEvent.KEYCODE_BUTTON_THUMBL -> Btn.LS
        KeyEvent.KEYCODE_BUTTON_THUMBR -> Btn.RS
        KeyEvent.KEYCODE_BUTTON_C, KeyEvent.KEYCODE_BUTTON_Z -> Btn.MISC
        else -> 0
    }

    private fun dpadBit(code: Int): Int = when (code) {
        KeyEvent.KEYCODE_DPAD_UP -> Btn.UP
        KeyEvent.KEYCODE_DPAD_DOWN -> Btn.DOWN
        KeyEvent.KEYCODE_DPAD_LEFT -> Btn.LEFT
        KeyEvent.KEYCODE_DPAD_RIGHT -> Btn.RIGHT
        else -> 0
    }

    /** true if handled as a gamepad key (consumed); [changed] tells whether state moved. */
    fun onKey(ev: KeyEvent, changed: (PadState) -> Unit): Boolean {
        val dev = ev.device
        if (!isGamepad(dev) && !KeyEvent.isGamepadButton(ev.keyCode)) return false
        if (ev.repeatCount > 0) return true
        val p = pad(ev.deviceId)
        val down = ev.action == KeyEvent.ACTION_DOWN
        val before = p.allButtons() to (p.lt to p.rt)
        when (ev.keyCode) {
            KeyEvent.KEYCODE_BUTTON_L2 -> if (!p.analogTriggers) p.lt = if (down) 65535 else 0
            KeyEvent.KEYCODE_BUTTON_R2 -> if (!p.analogTriggers) p.rt = if (down) 65535 else 0
            else -> {
                val d = dpadBit(ev.keyCode)
                if (d != 0) {
                    p.keyDpadBits = if (down) p.keyDpadBits or d else p.keyDpadBits and d.inv()
                } else {
                    val b = keyBit(ev.keyCode)
                    if (b == 0) return false
                    p.buttons = if (down) p.buttons or b else p.buttons and b.inv()
                }
            }
        }
        if (before != (p.allButtons() to (p.lt to p.rt))) changed(p)
        return true
    }

    private fun axis(ev: MotionEvent, dev: InputDevice, a: Int): Float {
        val r = dev.getMotionRange(a, ev.source) ?: return 0f
        val v = ev.getAxisValue(a)
        return if (abs(v) < r.flat) 0f else v
    }

    private fun s16(v: Float) = (v.coerceIn(-1f, 1f) * 32767f).roundToInt()
    private fun u16(v: Float) = (v.coerceIn(0f, 1f) * 65535f).roundToInt()

    fun onMotion(ev: MotionEvent, changed: (PadState) -> Unit): Boolean {
        val dev = ev.device ?: return false
        if ((ev.source and InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK || ev.action != MotionEvent.ACTION_MOVE) return false
        val p = pad(ev.deviceId)
        val old = longArrayOf(p.lx.toLong(), p.ly.toLong(), p.rx.toLong(), p.ry.toLong(), p.lt.toLong(), p.rt.toLong(), p.hatBits.toLong())
        p.lx = s16(axis(ev, dev, MotionEvent.AXIS_X)); p.ly = s16(axis(ev, dev, MotionEvent.AXIS_Y))
        // right stick: Z/RZ on most pads (Odin, Xbox over Bluetooth), RX/RY on some
        if (dev.getMotionRange(MotionEvent.AXIS_Z, ev.source) != null) {
            p.rx = s16(axis(ev, dev, MotionEvent.AXIS_Z)); p.ry = s16(axis(ev, dev, MotionEvent.AXIS_RZ))
        } else {
            p.rx = s16(axis(ev, dev, MotionEvent.AXIS_RX)); p.ry = s16(axis(ev, dev, MotionEvent.AXIS_RY))
        }
        val hasLT = dev.getMotionRange(MotionEvent.AXIS_LTRIGGER, ev.source) != null || dev.getMotionRange(MotionEvent.AXIS_BRAKE, ev.source) != null
        if (hasLT) {
            p.analogTriggers = true
            p.lt = u16(max(axis(ev, dev, MotionEvent.AXIS_LTRIGGER), axis(ev, dev, MotionEvent.AXIS_BRAKE)))
            p.rt = u16(max(axis(ev, dev, MotionEvent.AXIS_RTRIGGER), axis(ev, dev, MotionEvent.AXIS_GAS)))
        }
        val hx = ev.getAxisValue(MotionEvent.AXIS_HAT_X); val hy = ev.getAxisValue(MotionEvent.AXIS_HAT_Y)
        p.hatBits = (if (hx < -0.5f) Btn.LEFT else 0) or (if (hx > 0.5f) Btn.RIGHT else 0) or
            (if (hy < -0.5f) Btn.UP else 0) or (if (hy > 0.5f) Btn.DOWN else 0)
        val now = longArrayOf(p.lx.toLong(), p.ly.toLong(), p.rx.toLong(), p.ry.toLong(), p.lt.toLong(), p.rt.toLong(), p.hatBits.toLong())
        if (!old.contentEquals(now)) changed(p)
        return true
    }
}
