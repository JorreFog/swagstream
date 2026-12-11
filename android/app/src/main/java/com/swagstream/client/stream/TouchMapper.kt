package com.swagstream.client.stream

import android.view.MotionEvent
import com.swagstream.client.NativeBridge
import com.swagstream.client.data.TouchMode
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

/**
 * Touch screen -> host input. TOUCH sends contacts (PROTOCOL §8 kind 4); TRACKPAD is a relative mouse
 * (1-finger move, tap = left click, 2-finger tap = right click, 2-finger drag = wheel, tap-and-hold-then-drag = drag);
 * MOUSE is an absolute pointer (tap = click).
 * Coordinates are normalised to the view that shows the stream (the picture fills it).
 */
class TouchMapper(private val session: () -> Long) {
    var mode = TouchMode.TRACKPAD
    var sensitivity = 1.6f

    private var viewW = 1; private var viewH = 1
    fun setViewSize(w: Int, h: Int) { viewW = maxOf(1, w); viewH = maxOf(1, h) }

    private val contacts = IntArray(4 * 10)

    // trackpad state
    private var lastX = 0f; private var lastY = 0f
    private var downTime = 0L; private var maxPointers = 0; private var moved = 0f
    private var fracX = 0f; private var fracY = 0f; private var wheelFrac = 0f
    private var buttons = 0
    private var dragging = false

    private fun nx(x: Float) = ((x / viewW) * 65535f).roundToInt().coerceIn(0, 65535)
    private fun ny(y: Float) = ((y / viewH) * 65535f).roundToInt().coerceIn(0, 65535)
    private fun tns(ev: MotionEvent) = ev.eventTime * 1_000_000L

    fun onTouch(ev: MotionEvent): Boolean {
        val s = session()
        when (mode) {
            TouchMode.TOUCH -> sendContacts(s, ev)
            TouchMode.MOUSE -> absMouse(s, ev)
            TouchMode.TRACKPAD -> trackpad(s, ev)
        }
        return true
    }

    private fun sendContacts(s: Long, ev: MotionEvent) {
        val lifting = ev.actionMasked == MotionEvent.ACTION_UP || ev.actionMasked == MotionEvent.ACTION_CANCEL
        val liftIdx = if (ev.actionMasked == MotionEvent.ACTION_POINTER_UP) ev.actionIndex else -1
        var n = 0
        if (!lifting) for (i in 0 until minOf(ev.pointerCount, 10)) {
            if (i == liftIdx) continue
            contacts[n * 4] = ev.getPointerId(i) and 0xff
            contacts[n * 4 + 1] = nx(ev.getX(i)); contacts[n * 4 + 2] = ny(ev.getY(i))
            contacts[n * 4 + 3] = (ev.getPressure(i).coerceIn(0f, 1f) * 65535f).roundToInt()
            n++
        }
        NativeBridge.sendTouch(s, contacts, n, tns(ev))
    }

    private fun absMouse(s: Long, ev: MotionEvent) {
        val x = nx(ev.x); val y = ny(ev.y)
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> NativeBridge.sendMouse(s, 0, 0, 1, 0, 0, true, x, y, tns(ev))
            MotionEvent.ACTION_MOVE -> NativeBridge.sendMouse(s, 0, 0, 1, 0, 0, true, x, y, tns(ev))
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> NativeBridge.sendMouse(s, 0, 0, 0, 0, 0, true, x, y, tns(ev))
        }
    }

    private fun trackpad(s: Long, ev: MotionEvent) {
        val t = tns(ev)
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                // tap-and-hold: a second touch within 250 ms of a tap starts a drag (left held)
                dragging = ev.eventTime - downTime < 250 && moved < 12f && maxPointers == 1
                downTime = ev.eventTime; maxPointers = 1; moved = 0f
                lastX = ev.x; lastY = ev.y
                if (dragging) { buttons = buttons or 1; NativeBridge.sendMouse(s, 0, 0, buttons, 0, 0, false, 0, 0, t) }
            }
            MotionEvent.ACTION_POINTER_DOWN -> { maxPointers = maxOf(maxPointers, ev.pointerCount); lastX = ev.x; lastY = ev.y }
            MotionEvent.ACTION_MOVE -> {
                val dx = ev.x - lastX; val dy = ev.y - lastY
                lastX = ev.x; lastY = ev.y
                moved += hypot(dx, dy)
                if (ev.pointerCount >= 2) {
                    wheelFrac += -dy * 4f   // 1/120 notch units
                    val w = wheelFrac.toInt(); wheelFrac -= w
                    if (w != 0) NativeBridge.sendMouse(s, 0, 0, buttons, w, 0, false, 0, 0, t)
                } else {
                    fracX += dx * sensitivity; fracY += dy * sensitivity
                    val ix = fracX.toInt(); val iy = fracY.toInt()
                    fracX -= ix; fracY -= iy
                    if (ix != 0 || iy != 0) NativeBridge.sendMouse(s, ix, iy, buttons, 0, 0, false, 0, 0, t)
                }
            }
            MotionEvent.ACTION_POINTER_UP -> { lastX = ev.getX(if (ev.actionIndex == 0) 1 else 0); lastY = ev.getY(if (ev.actionIndex == 0) 1 else 0) }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val tap = ev.actionMasked == MotionEvent.ACTION_UP && ev.eventTime - downTime < 220 && moved < 12f
                if (dragging) {
                    buttons = buttons and 1.inv(); dragging = false
                    NativeBridge.sendMouse(s, 0, 0, buttons, 0, 0, false, 0, 0, t)
                } else if (tap) {
                    val b = if (maxPointers >= 2) 2 else 1
                    NativeBridge.sendMouse(s, 0, 0, buttons or b, 0, 0, false, 0, 0, t)
                    NativeBridge.sendMouse(s, 0, 0, buttons, 0, 0, false, 0, 0, t + 1)
                }
            }
        }
    }

    /** External mouse with pointer capture: relative motion + buttons + wheel. */
    fun onCapturedPointer(ev: MotionEvent): Boolean {
        val s = session()
        val b = ev.buttonState
        val btn = (if (b and MotionEvent.BUTTON_PRIMARY != 0) 1 else 0) or
            (if (b and MotionEvent.BUTTON_SECONDARY != 0) 2 else 0) or
            (if (b and MotionEvent.BUTTON_TERTIARY != 0) 4 else 0) or
            (if (b and MotionEvent.BUTTON_BACK != 0) 8 else 0) or
            (if (b and MotionEvent.BUTTON_FORWARD != 0) 16 else 0)
        var dx = 0f; var dy = 0f
        for (h in 0 until ev.historySize) { dx += ev.getHistoricalX(h); dy += ev.getHistoricalY(h) }
        dx += ev.x; dy += ev.y
        val wv = (ev.getAxisValue(MotionEvent.AXIS_VSCROLL) * 120f).roundToInt()
        val wh = (ev.getAxisValue(MotionEvent.AXIS_HSCROLL) * 120f).roundToInt()
        if (abs(dx) > 0f || abs(dy) > 0f || wv != 0 || wh != 0 || btn != buttons) {
            buttons = btn
            NativeBridge.sendMouse(s, dx.roundToInt(), dy.roundToInt(), btn, wv, wh, false, 0, 0, tns(ev))
        }
        return true
    }
}
