/*
 * Copyright (C) 2025 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
package com.android.virtualization.terminal

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.View
import android.view.ViewConfiguration
import com.android.virtualization.terminal.MainActivity.Companion.TAG
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.ByteArrayOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.IOException
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.zip.DataFormatException
import java.util.zip.Deflater
import java.util.zip.DeflaterOutputStream
import java.util.zip.Inflater
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

class LocalLinuxDisplayClient(
    private val surfaceView: DisplaySurfaceView,
    private val host: String = "127.0.0.1",
    private val port: Int = 5900,
    private val onServerCutText: ((String) -> Unit)? = null,
    private val onDesktopSizeChanged: ((Int, Int) -> Unit)? = null,
    private val onConnected: (() -> Unit)? = null,
) : SurfaceHolder.Callback {
    private val running = AtomicBoolean(false)
    private val surfaceReady = AtomicBoolean(false)
    private val destroyed = AtomicBoolean(false)
    private val mainHandler = Handler(Looper.getMainLooper())
    private val writeExecutor = Executors.newSingleThreadExecutor()

    @Volatile private var readerThread: Thread? = null
    @Volatile private var outStream: DataOutputStream? = null
    @Volatile private var socket: Socket? = null
    @Volatile private var inPictureInPicture: Boolean = false
    @Volatile private var supportsExtendedDesktopSize: Boolean = false
    @Volatile private var supportsExtendedClipboard: Boolean = false
    @Volatile private var serverMaxProvideUtf8Bytes: Int = 0
    @Volatile private var latestOutgoingClipboardUtf8: String? = null
    @Volatile private var primaryScreenId: Int = 0
    @Volatile private var primaryScreenFlags: Int = 0

    private var fbWidth: Int = DEFAULT_WIDTH
    private var fbHeight: Int = DEFAULT_HEIGHT
    private var framebuffer: Bitmap? = null
    private val fbLock = Any()
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)
    @Volatile private var lastDrawBounds: Rect = Rect()

    private var surfaceWidthPx: Int = 0
    private var surfaceHeightPx: Int = 0
    private var pendingResizeWidth: Int = 0
    private var pendingResizeHeight: Int = 0
    private var lastRequestedResizeWidth: Int = 0
    private var lastRequestedResizeHeight: Int = 0
    private var lastFailedResizeWidth: Int = 0
    private var lastFailedResizeHeight: Int = 0

    private val pressedKeysyms = HashSet<Int>()
    private val pressedEventKeysyms = HashMap<Long, Int>()

    @Volatile private var pointerX: Int = DEFAULT_WIDTH / 2
    @Volatile private var pointerY: Int = DEFAULT_HEIGHT / 2
    private var buttonMask: Int = 0

    // Touchscreen gesture state
    private val touchSlopPx = ViewConfiguration.get(surfaceView.context).scaledTouchSlop.toFloat()
    private val scrollStepPx = (28f * surfaceView.resources.displayMetrics.density).coerceAtLeast(16f)
    private var activeSingleDownX: Float = 0f
    private var activeSingleDownY: Float = 0f
    private var dragStarted: Boolean = false
    private var longPressTriggered: Boolean = false
    private var twoFingerMode: Boolean = false
    private var twoFingerMoved: Boolean = false
    private var twoFingerTapSent: Boolean = false
    private var ignoreRemainingTouchUntilUp: Boolean = false
    private var twoFingerDownTimeMs: Long = 0L
    private var twoFingerStartX: Float = 0f
    private var twoFingerStartY: Float = 0f
    private var twoFingerLastX: Float = 0f
    private var twoFingerLastY: Float = 0f
    private var twoFingerAccumDx: Float = 0f
    private var twoFingerAccumDy: Float = 0f

    private val longPressRunnable = Runnable {
        if (!twoFingerMode && !dragStarted && !ignoreRemainingTouchUntilUp && !longPressTriggered) {
            longPressTriggered = true
            surfaceView.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
            sendPointerEvent(BUTTON_RIGHT, pointerX, pointerY)
            sendPointerEvent(0, pointerX, pointerY)
        }
    }

    private val resizeRunnable = Runnable {
        val targetW = pendingResizeWidth
        val targetH = pendingResizeHeight
        if (
            !running.get() ||
                inPictureInPicture ||
                !supportsExtendedDesktopSize ||
                targetW < MIN_RESIZE_WIDTH ||
                targetH < MIN_RESIZE_HEIGHT
        ) {
            return@Runnable
        }
        val curW: Int
        val curH: Int
        synchronized(fbLock) {
            curW = fbWidth
            curH = fbHeight
        }
        if (abs(targetW - curW) <= 2 && abs(targetH - curH) <= 2) {
            return@Runnable
        }
        if (targetW == lastFailedResizeWidth && targetH == lastFailedResizeHeight) {
            return@Runnable
        }
        lastRequestedResizeWidth = targetW
        lastRequestedResizeHeight = targetH
        sendSetDesktopSize(targetW, targetH)
    }

    init {
        surfaceView.holder.addCallback(this)
        if (surfaceView.holder.surface.isValid) {
            surfaceReady.set(true)
            surfaceWidthPx = surfaceView.width
            surfaceHeightPx = surfaceView.height
        }
        setupInputHandlers()
    }

    fun start() {
        if (destroyed.get()) return
        if (running.compareAndSet(false, true)) {
            val thread = Thread({ runClientLoop() }, "LocalLinuxDisplayRfbReader").apply {
                isDaemon = true
            }
            readerThread = thread
            thread.start()
        }
        if (surfaceReady.get()) {
            drawCurrentFrame()
        }
    }

    fun stop() {
        running.set(false)
        mainHandler.removeCallbacks(resizeRunnable)
        mainHandler.removeCallbacks(longPressRunnable)
        clearPressedKeysyms()
        try {
            socket?.close()
        } catch (_: IOException) {}
        readerThread?.interrupt()
        readerThread = null
    }

    fun destroy() {
        if (destroyed.compareAndSet(false, true)) {
            stop()
            surfaceView.holder.removeCallback(this)
            writeExecutor.shutdown()
        }
    }

    fun setInPictureInPicture(inPip: Boolean) {
        inPictureInPicture = inPip
        if (inPip) {
            mainHandler.removeCallbacks(resizeRunnable)
        } else if (surfaceWidthPx >= MIN_RESIZE_WIDTH && surfaceHeightPx >= MIN_RESIZE_HEIGHT) {
            scheduleResizeIfNeeded(surfaceWidthPx, surfaceHeightPx)
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        surfaceReady.set(true)
        val rect = holder.surfaceFrame
        if (rect.width() > 0 && rect.height() > 0) {
            surfaceWidthPx = rect.width()
            surfaceHeightPx = rect.height()
            scheduleResizeIfNeeded(surfaceWidthPx, surfaceHeightPx)
        }
        drawCurrentFrame()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        surfaceReady.set(true)
        surfaceWidthPx = width
        surfaceHeightPx = height
        scheduleResizeIfNeeded(width, height)
        drawCurrentFrame()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        surfaceReady.set(false)
        mainHandler.removeCallbacks(longPressRunnable)
    }

    private fun computeTargetDesktopSize(surfaceW: Int, surfaceH: Int): Pair<Int, Int>? {
        if (inPictureInPicture || surfaceW < MIN_RESIZE_WIDTH || surfaceH < MIN_RESIZE_HEIGHT) {
            return null
        }
        val aspect = surfaceW.toDouble() / surfaceH.toDouble()
        var targetW: Int
        var targetH: Int
        if (surfaceW >= surfaceH) {
            if (surfaceW > MAX_LONG_EDGE) {
                targetW = MAX_LONG_EDGE
                targetH = (MAX_LONG_EDGE / aspect).roundToInt()
            } else {
                targetW = surfaceW
                targetH = surfaceH
            }
        } else {
            if (surfaceH > MAX_LONG_EDGE) {
                targetH = MAX_LONG_EDGE
                targetW = (MAX_LONG_EDGE * aspect).roundToInt()
            } else {
                targetW = surfaceW
                targetH = surfaceH
            }
        }
        targetW = (targetW and 1.inv()).coerceIn(MIN_RESIZE_WIDTH, MAX_LONG_EDGE)
        targetH = (targetH and 1.inv()).coerceIn(MIN_RESIZE_HEIGHT, MAX_LONG_EDGE)
        return targetW to targetH
    }

    private fun scheduleResizeIfNeeded(surfaceW: Int, surfaceH: Int) {
        val target = computeTargetDesktopSize(surfaceW, surfaceH) ?: return
        val curW: Int
        val curH: Int
        synchronized(fbLock) {
            curW = fbWidth
            curH = fbHeight
        }
        if (abs(target.first - curW) <= 2 && abs(target.second - curH) <= 2) {
            mainHandler.removeCallbacks(resizeRunnable)
            return
        }
        pendingResizeWidth = target.first
        pendingResizeHeight = target.second
        mainHandler.removeCallbacks(resizeRunnable)
        if (supportsExtendedDesktopSize) {
            mainHandler.postDelayed(resizeRunnable, RESIZE_DEBOUNCE_MS)
        }
    }

    private fun setupInputHandlers() {
        surfaceView.localKeyCallback = { event ->
            sendKeyEvent(event)
            true
        }

        surfaceView.setOnTouchListener { v: View, event: MotionEvent ->
            if (isDirectPointerTouchEvent(event)) {
                handlePointerTouchEvent(v, event)
            } else {
                handleTouchScreenEvent(v, event)
            }
            true
        }

        surfaceView.setOnGenericMotionListener { v: View, event: MotionEvent ->
            if (!isPointerMotionSource(event)) {
                return@setOnGenericMotionListener false
            }
            updatePointerFromViewCoords(v, event.x, event.y)
            when (event.actionMasked) {
                MotionEvent.ACTION_HOVER_ENTER,
                MotionEvent.ACTION_HOVER_MOVE,
                MotionEvent.ACTION_HOVER_EXIT,
                MotionEvent.ACTION_BUTTON_PRESS,
                MotionEvent.ACTION_BUTTON_RELEASE -> {
                    buttonMask = mapMouseButtons(event.buttonState)
                    sendPointerEvent(buttonMask, pointerX, pointerY)
                    true
                }
                MotionEvent.ACTION_SCROLL -> {
                    sendScrollAxes(
                        event.getAxisValue(MotionEvent.AXIS_VSCROLL),
                        event.getAxisValue(MotionEvent.AXIS_HSCROLL),
                    )
                    true
                }
                else -> false
            }
        }

        surfaceView.setOnCapturedPointerListener { _: View?, event: MotionEvent? ->
            if (event == null) return@setOnCapturedPointerListener false
            val curW: Int
            val curH: Int
            synchronized(fbLock) {
                curW = fbWidth
                curH = fbHeight
            }
            when (event.actionMasked) {
                MotionEvent.ACTION_MOVE,
                MotionEvent.ACTION_BUTTON_PRESS,
                MotionEvent.ACTION_BUTTON_RELEASE -> {
                    pointerX = (pointerX + event.x.roundToInt()).coerceIn(0, curW - 1)
                    pointerY = (pointerY + event.y.roundToInt()).coerceIn(0, curH - 1)
                    buttonMask = mapMouseButtons(event.buttonState)
                    sendPointerEvent(buttonMask, pointerX, pointerY)
                    true
                }
                MotionEvent.ACTION_SCROLL -> {
                    sendScrollAxes(
                        event.getAxisValue(MotionEvent.AXIS_VSCROLL),
                        event.getAxisValue(MotionEvent.AXIS_HSCROLL),
                    )
                    true
                }
                else -> false
            }
        }
    }

    private fun isPointerMotionSource(event: MotionEvent): Boolean {
        return event.isFromSource(InputDevice.SOURCE_MOUSE) ||
            event.isFromSource(InputDevice.SOURCE_TOUCHPAD) ||
            (event.pointerCount > 0 && event.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE)
    }

    private fun isDirectPointerTouchEvent(event: MotionEvent): Boolean {
        if (event.isFromSource(InputDevice.SOURCE_MOUSE)) return true
        if (event.pointerCount > 0 && event.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) return true
        return event.isFromSource(InputDevice.SOURCE_TOUCHPAD) && event.buttonState != 0
    }

    private fun updatePointerFromViewCoords(v: View, rawX: Float, rawY: Float) {
        val curW: Int
        val curH: Int
        synchronized(fbLock) {
            curW = fbWidth
            curH = fbHeight
        }
        val bounds = lastDrawBounds
        val left: Float
        val top: Float
        val drawW: Float
        val drawH: Float
        if (bounds.width() > 0 && bounds.height() > 0) {
            left = bounds.left.toFloat()
            top = bounds.top.toFloat()
            drawW = bounds.width().toFloat()
            drawH = bounds.height().toFloat()
        } else {
            left = 0f
            top = 0f
            drawW = v.width.coerceAtLeast(1).toFloat()
            drawH = v.height.coerceAtLeast(1).toFloat()
        }
        val normX = ((rawX - left) / drawW).coerceIn(0f, 1f)
        val normY = ((rawY - top) / drawH).coerceIn(0f, 1f)
        pointerX = (normX * curW).toInt().coerceIn(0, curW - 1)
        pointerY = (normY * curH).toInt().coerceIn(0, curH - 1)
    }

    private fun handlePointerTouchEvent(v: View, event: MotionEvent) {
        updatePointerFromViewCoords(v, event.x, event.y)
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN,
            MotionEvent.ACTION_MOVE,
            MotionEvent.ACTION_BUTTON_PRESS,
            MotionEvent.ACTION_BUTTON_RELEASE -> {
                buttonMask = mapMouseButtons(event.buttonState)
                sendPointerEvent(buttonMask, pointerX, pointerY)
            }
            MotionEvent.ACTION_UP,
            MotionEvent.ACTION_CANCEL -> {
                buttonMask = 0
                sendPointerEvent(0, pointerX, pointerY)
            }
        }
    }

    private fun handleTouchScreenEvent(v: View, event: MotionEvent) {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                resetTouchGestureState()
                activeSingleDownX = event.x
                activeSingleDownY = event.y
                updatePointerFromViewCoords(v, event.x, event.y)
                buttonMask = 0
                sendPointerEvent(0, pointerX, pointerY)
                mainHandler.postDelayed(longPressRunnable, LONG_PRESS_TIMEOUT_MS)
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                mainHandler.removeCallbacks(longPressRunnable)
                if (dragStarted) {
                    dragStarted = false
                    buttonMask = 0
                    sendPointerEvent(0, pointerX, pointerY)
                }
                if (event.pointerCount == 2 && !longPressTriggered && !ignoreRemainingTouchUntilUp) {
                    twoFingerMode = true
                    twoFingerMoved = false
                    twoFingerTapSent = false
                    twoFingerDownTimeMs = SystemClock.uptimeMillis()
                    val cx = (event.getX(0) + event.getX(1)) * 0.5f
                    val cy = (event.getY(0) + event.getY(1)) * 0.5f
                    twoFingerStartX = cx
                    twoFingerStartY = cy
                    twoFingerLastX = cx
                    twoFingerLastY = cy
                    twoFingerAccumDx = 0f
                    twoFingerAccumDy = 0f
                    updatePointerFromViewCoords(v, cx, cy)
                    sendPointerEvent(0, pointerX, pointerY)
                }
            }
            MotionEvent.ACTION_MOVE -> {
                if (longPressTriggered || ignoreRemainingTouchUntilUp) {
                    return
                }
                if (twoFingerMode && event.pointerCount >= 2) {
                    val cx = (event.getX(0) + event.getX(1)) * 0.5f
                    val cy = (event.getY(0) + event.getY(1)) * 0.5f
                    if (!twoFingerMoved &&
                        hypot((cx - twoFingerStartX).toDouble(), (cy - twoFingerStartY).toDouble()) > touchSlopPx
                    ) {
                        twoFingerMoved = true
                    }
                    val dx = cx - twoFingerLastX
                    val dy = cy - twoFingerLastY
                    twoFingerLastX = cx
                    twoFingerLastY = cy
                    if (twoFingerMoved) {
                        twoFingerAccumDx += dx
                        twoFingerAccumDy += dy
                        while (twoFingerAccumDy >= scrollStepPx) {
                            sendWheelTick(BUTTON_WHEEL_UP)
                            twoFingerAccumDy -= scrollStepPx
                        }
                        while (twoFingerAccumDy <= -scrollStepPx) {
                            sendWheelTick(BUTTON_WHEEL_DOWN)
                            twoFingerAccumDy += scrollStepPx
                        }
                        while (twoFingerAccumDx >= scrollStepPx) {
                            sendWheelTick(BUTTON_WHEEL_LEFT)
                            twoFingerAccumDx -= scrollStepPx
                        }
                        while (twoFingerAccumDx <= -scrollStepPx) {
                            sendWheelTick(BUTTON_WHEEL_RIGHT)
                            twoFingerAccumDx += scrollStepPx
                        }
                    }
                    return
                }

                if (!twoFingerMode && event.pointerCount == 1) {
                    val dist = hypot(
                        (event.x - activeSingleDownX).toDouble(),
                        (event.y - activeSingleDownY).toDouble(),
                    )
                    if (!dragStarted && dist > touchSlopPx) {
                        mainHandler.removeCallbacks(longPressRunnable)
                        dragStarted = true
                        updatePointerFromViewCoords(v, activeSingleDownX, activeSingleDownY)
                        buttonMask = BUTTON_LEFT
                        sendPointerEvent(BUTTON_LEFT, pointerX, pointerY)
                    }
                    if (dragStarted) {
                        updatePointerFromViewCoords(v, event.x, event.y)
                        buttonMask = BUTTON_LEFT
                        sendPointerEvent(BUTTON_LEFT, pointerX, pointerY)
                    }
                }
            }
            MotionEvent.ACTION_POINTER_UP -> {
                mainHandler.removeCallbacks(longPressRunnable)
                if (twoFingerMode) {
                    if (!twoFingerMoved &&
                        !twoFingerTapSent &&
                        SystemClock.uptimeMillis() - twoFingerDownTimeMs <= TWO_FINGER_TAP_TIMEOUT_MS
                    ) {
                        twoFingerTapSent = true
                        sendPointerEvent(BUTTON_RIGHT, pointerX, pointerY)
                        sendPointerEvent(0, pointerX, pointerY)
                    }
                    ignoreRemainingTouchUntilUp = true
                }
            }
            MotionEvent.ACTION_UP -> {
                mainHandler.removeCallbacks(longPressRunnable)
                if (!twoFingerMode && !longPressTriggered && !ignoreRemainingTouchUntilUp) {
                    updatePointerFromViewCoords(v, event.x, event.y)
                    if (dragStarted) {
                        buttonMask = 0
                        sendPointerEvent(0, pointerX, pointerY)
                    } else {
                        sendPointerEvent(BUTTON_LEFT, pointerX, pointerY)
                        sendPointerEvent(0, pointerX, pointerY)
                    }
                } else if (buttonMask != 0) {
                    buttonMask = 0
                    sendPointerEvent(0, pointerX, pointerY)
                }
                resetTouchGestureState()
            }
            MotionEvent.ACTION_CANCEL -> {
                mainHandler.removeCallbacks(longPressRunnable)
                if (buttonMask != 0) {
                    buttonMask = 0
                    sendPointerEvent(0, pointerX, pointerY)
                }
                resetTouchGestureState()
            }
        }
    }

    private fun resetTouchGestureState() {
        dragStarted = false
        longPressTriggered = false
        twoFingerMode = false
        twoFingerMoved = false
        twoFingerTapSent = false
        ignoreRemainingTouchUntilUp = false
        twoFingerAccumDx = 0f
        twoFingerAccumDy = 0f
    }

    private fun sendScrollAxes(vScroll: Float, hScroll: Float) {
        if (vScroll > 0f) {
            val steps = vScroll.roundToInt().coerceIn(1, 5)
            repeat(steps) { sendWheelTick(BUTTON_WHEEL_UP) }
        } else if (vScroll < 0f) {
            val steps = (-vScroll).roundToInt().coerceIn(1, 5)
            repeat(steps) { sendWheelTick(BUTTON_WHEEL_DOWN) }
        }
        if (hScroll < 0f) {
            val steps = (-hScroll).roundToInt().coerceIn(1, 5)
            repeat(steps) { sendWheelTick(BUTTON_WHEEL_LEFT) }
        } else if (hScroll > 0f) {
            val steps = hScroll.roundToInt().coerceIn(1, 5)
            repeat(steps) { sendWheelTick(BUTTON_WHEEL_RIGHT) }
        }
    }

    private fun sendWheelTick(wheelMask: Int) {
        sendPointerEvent(buttonMask or wheelMask, pointerX, pointerY)
        sendPointerEvent(buttonMask, pointerX, pointerY)
    }

    private fun mapMouseButtons(buttonState: Int): Int {
        var mask = 0
        if ((buttonState and MotionEvent.BUTTON_PRIMARY) != 0) mask = mask or BUTTON_LEFT
        if ((buttonState and MotionEvent.BUTTON_TERTIARY) != 0) mask = mask or BUTTON_MIDDLE
        if ((buttonState and MotionEvent.BUTTON_SECONDARY) != 0) mask = mask or BUTTON_RIGHT
        return mask
    }

    fun sendLinuxKeyCode(linuxKeyCode: Short, down: Boolean) {
        val keysym = linuxKeyCodeToKeysym(linuxKeyCode.toInt())
        if (keysym != 0) {
            sendKeysym(keysym, down)
        }
    }

    fun handleAndroidKeyEvent(event: KeyEvent) {
        sendKeyEvent(event)
    }

    fun sendKeyEvent(event: KeyEvent) {
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return
        }
        val down = event.action == KeyEvent.ACTION_DOWN
        if (down && event.repeatCount > 0 && isModifierKeyCode(event.keyCode)) {
            return
        }
        val isEscape =
            event.scanCode == 1 ||
                event.scanCode == 158 ||
                event.keyCode == KeyEvent.KEYCODE_ESCAPE ||
                event.keyCode == KeyEvent.KEYCODE_BACK
        val eventSlot =
            if (event.keyCode != KeyEvent.KEYCODE_UNKNOWN) {
                (event.deviceId.toLong() shl 32) or (event.keyCode.toLong() and 0xffffffffL)
            } else {
                0L
            }
        val keysym =
            if (isEscape) {
                0xff1b // XK_Escape
            } else if (!down && eventSlot != 0L) {
                synchronized(pressedKeysyms) { pressedEventKeysyms.remove(eventSlot) }
                    ?: androidKeyEventToKeysym(event)
            } else {
                androidKeyEventToKeysym(event)
            }
        if (keysym == 0) return
        if (down && eventSlot != 0L) {
            synchronized(pressedKeysyms) {
                pressedEventKeysyms[eventSlot] = keysym
            }
        }
        if (!down && event.isCanceled && (keysym == 0xffeb || keysym == 0xffec)) {
            val shouldCancelMetaKickoff =
                synchronized(pressedKeysyms) {
                    pressedKeysyms.contains(keysym) && pressedKeysyms.all { it in 0xffe1..0xffee }
                }
            if (shouldCancelMetaKickoff) {
                // Cancel KWin's single-modifier Meta Kickoff shortcut when OS switch cancels Super.
                writeKeyEvent(0xffe3, down = true)
                writeKeyEvent(0xffe3, down = false)
            }
        }
        sendKeysym(keysym, down)
    }

    fun sendUnicodeText(text: CharSequence) {
        var i = 0
        while (i < text.length) {
            val cp = Character.codePointAt(text, i)
            i += Character.charCount(cp)
            val keysym = codePointToKeysym(cp)
            if (keysym != 0) {
                sendKeysym(keysym, true)
                sendKeysym(keysym, false)
            }
        }
    }

    fun releaseAllKeys() {
        val toRelease: List<Int>
        synchronized(pressedKeysyms) {
            pressedEventKeysyms.clear()
            if (pressedKeysyms.isEmpty()) return
            toRelease = pressedKeysyms.toList()
            pressedKeysyms.clear()
        }
        val hasSuper = toRelease.any { it == 0xffeb || it == 0xffec }
        val onlyModifiers = toRelease.all { it in 0xffe1..0xffee }
        if (hasSuper && onlyModifiers) {
            // Cancel KWin's single-modifier Meta Kickoff shortcut before releasing Super_L/Super_R.
            writeKeyEvent(0xffe3, down = true)
            writeKeyEvent(0xffe3, down = false)
        }
        for (keysym in toRelease) {
            writeKeyEvent(keysym, down = false)
        }
    }

    private fun clearPressedKeysyms() {
        synchronized(pressedKeysyms) {
            pressedEventKeysyms.clear()
            pressedKeysyms.clear()
        }
    }

    fun sendKeysym(keysym: Int, down: Boolean) {
        if (keysym == 0) return
        synchronized(pressedKeysyms) {
            if (down) {
                pressedKeysyms.add(keysym)
            } else {
                val removed = pressedKeysyms.remove(keysym)
                if (!removed) return
            }
        }
        writeKeyEvent(keysym, down)
    }

    private fun writeKeyEvent(keysym: Int, down: Boolean) {
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(4) // KeyEvent
                    out.writeByte(if (down) 1 else 0)
                    out.writeShort(0)
                    out.writeInt(keysym)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send KeyEvent", e)
            }
        }
    }

    fun sendCutText(text: String) {
        latestOutgoingClipboardUtf8 = text
        if (!supportsExtendedClipboard) {
            val bytes = text.toByteArray(Charsets.ISO_8859_1)
            if (bytes.size > MAX_CLIPBOARD_BYTES) {
                Log.w(TAG, "Outgoing legacy clipboard exceeds max bytes: ${bytes.size}")
                return
            }
            writeLegacyCutText(bytes)
            return
        }
        val utf8Nul = buildUtf8NulPayload(text)
        if (utf8Nul.size > MAX_CLIPBOARD_BYTES) {
            Log.w(TAG, "Outgoing ExtendedClipboard UTF-8 exceeds max bytes: ${utf8Nul.size}")
            return
        }
        val serverMax = serverMaxProvideUtf8Bytes
        if (serverMax > 0 && utf8Nul.size <= serverMax) {
            writeExtendedClipboardProvideUtf8(utf8Nul)
        } else {
            writeExtendedClipboardFlags(CLIP_NOTIFY or CLIP_UTF8)
        }
    }

    private fun buildUtf8NulPayload(text: String): ByteArray {
        val normalized = text.replace("\r\n", "\n").replace("\n", "\r\n")
        val utf8 = normalized.toByteArray(Charsets.UTF_8)
        return ByteArray(utf8.size + 1).apply {
            System.arraycopy(utf8, 0, this, 0, utf8.size)
            this[utf8.size] = 0
        }
    }

    private fun compressExtendedClipboardUtf8(utf8Nul: ByteArray): ByteArray {
        val raw = ByteArray(4 + utf8Nul.size)
        ByteBuffer.wrap(raw, 0, 4).order(ByteOrder.BIG_ENDIAN).putInt(utf8Nul.size)
        System.arraycopy(utf8Nul, 0, raw, 4, utf8Nul.size)
        val baos = ByteArrayOutputStream(raw.size)
        val deflater = Deflater()
        try {
            DeflaterOutputStream(baos, deflater).use { dos ->
                dos.write(raw)
                dos.finish()
            }
        } finally {
            deflater.end()
        }
        return baos.toByteArray()
    }

    private fun inflateBounded(
        compressed: ByteArray,
        offset: Int,
        length: Int,
        maxOut: Int,
    ): ByteArray? {
        val inflater = Inflater()
        return try {
            inflater.setInput(compressed, offset, length)
            val out = ByteArrayOutputStream()
            val tmp = ByteArray(4096)
            while (!inflater.finished()) {
                val count = inflater.inflate(tmp)
                if (count == 0) {
                    break
                }
                if (out.size() + count > maxOut) {
                    Log.w(TAG, "ExtendedClipboard inflated payload exceeds limit $maxOut")
                    return null
                }
                out.write(tmp, 0, count)
            }
            if (!inflater.finished() && (!inflater.needsInput() || inflater.remaining != 0)) {
                Log.w(
                    TAG,
                    "ExtendedClipboard zlib stream truncated (needsInput=${inflater.needsInput()}, remaining=${inflater.remaining})",
                )
                return null
            }
            if (out.size() < 4) {
                Log.w(TAG, "ExtendedClipboard zlib payload too short: ${out.size()} bytes")
                return null
            }
            out.toByteArray()
        } catch (e: DataFormatException) {
            Log.w(TAG, "Failed to inflate ExtendedClipboard payload", e)
            null
        } finally {
            inflater.end()
        }
    }

    private fun writeLegacyCutText(bytes: ByteArray) {
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(6) // ClientCutText
                    out.writeByte(0)
                    out.writeShort(0)
                    out.writeInt(bytes.size)
                    out.write(bytes)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send ClientCutText", e)
            }
        }
    }

    private fun writeClientExtendedClipboardCapsAndPeek() {
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(6) // ClientCutText: CLIP_CAPS
                    out.writeByte(0)
                    out.writeShort(0)
                    out.writeInt(-8)
                    out.writeInt(CLIENT_CLIPBOARD_CAPS_FLAGS)
                    out.writeInt(CLIENT_CLIPBOARD_MAX_BYTES)

                    out.writeByte(6) // ClientCutText: CLIP_PEEK
                    out.writeByte(0)
                    out.writeShort(0)
                    out.writeInt(-4)
                    out.writeInt(CLIP_PEEK)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send ExtendedClipboard caps/peek", e)
            }
        }
    }

    private fun writeExtendedClipboardFlags(flags: Int) {
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(6) // ClientCutText
                    out.writeByte(0)
                    out.writeShort(0)
                    out.writeInt(-4)
                    out.writeInt(flags)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send ExtendedClipboard flags", e)
            }
        }
    }

    private fun writeExtendedClipboardProvideUtf8(utf8Nul: ByteArray) {
        if (utf8Nul.size > MAX_CLIPBOARD_BYTES) {
            Log.w(TAG, "Outgoing ExtendedClipboard UTF-8 exceeds max bytes: ${utf8Nul.size}")
            return
        }
        val compressed = compressExtendedClipboardUtf8(utf8Nul)
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(6) // ClientCutText
                    out.writeByte(0)
                    out.writeShort(0)
                    out.writeInt(-(4 + compressed.size))
                    out.writeInt(CLIP_PROVIDE or CLIP_UTF8)
                    out.write(compressed)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send ExtendedClipboard provide", e)
            }
        }
    }

    private fun handleExtendedServerCutText(payload: ByteArray) {
        if (payload.size < 4) return
        val flags = ByteBuffer.wrap(payload, 0, 4).order(ByteOrder.BIG_ENDIAN).int
        if ((flags and CLIP_CAPS) != 0) {
            supportsExtendedClipboard = true
            serverMaxProvideUtf8Bytes =
                if ((flags and CLIP_UTF8) != 0 && payload.size >= 8) {
                    ByteBuffer.wrap(payload, 4, 4).order(ByteOrder.BIG_ENDIAN).int.coerceAtLeast(0)
                } else {
                    0
                }
            writeClientExtendedClipboardCapsAndPeek()
            val pending = latestOutgoingClipboardUtf8
            if (!pending.isNullOrEmpty()) {
                sendCutText(pending)
            }
            return
        }
        if ((flags and CLIP_NOTIFY) != 0 && (flags and CLIP_UTF8) != 0) {
            writeExtendedClipboardFlags(CLIP_REQUEST or CLIP_UTF8)
        }
        if ((flags and CLIP_PEEK) != 0) {
            val replyFlags =
                if (!latestOutgoingClipboardUtf8.isNullOrEmpty()) {
                    CLIP_NOTIFY or CLIP_UTF8
                } else {
                    CLIP_NOTIFY
                }
            writeExtendedClipboardFlags(replyFlags)
        }
        if ((flags and CLIP_REQUEST) != 0 && (flags and CLIP_UTF8) != 0) {
            writeExtendedClipboardProvideUtf8(buildUtf8NulPayload(latestOutgoingClipboardUtf8 ?: ""))
        }
        if ((flags and CLIP_PROVIDE) != 0 && (flags and CLIP_UTF8) != 0 && payload.size > 4) {
            val inflated = inflateBounded(payload, 4, payload.size - 4, MAX_CLIPBOARD_BYTES)
            if (inflated != null && inflated.size >= 4) {
                val declaredLen =
                    ByteBuffer.wrap(inflated, 0, 4).order(ByteOrder.BIG_ENDIAN).int.toLong() and
                        0xffffffffL
                if (declaredLen in 0L..(inflated.size - 4).toLong()) {
                    var strLen = declaredLen.toInt()
                    if (strLen > 0 && inflated[4 + strLen - 1] == 0.toByte()) {
                        strLen--
                    }
                    val text = String(inflated, 4, strLen, Charsets.UTF_8).replace("\r\n", "\n")
                    onServerCutText?.let { cb -> mainHandler.post { cb(text) } }
                } else {
                    Log.w(
                        TAG,
                        "ExtendedClipboard CLIP_PROVIDE size out of bounds: $declaredLen vs ${inflated.size}",
                    )
                }
            }
        }
    }

    private fun sendSetDesktopSize(width: Int, height: Int) {
        val screenId = primaryScreenId
        val screenFlags = primaryScreenFlags
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(251) // SetDesktopSize
                    out.writeByte(0)   // padding
                    out.writeShort(width and 0xffff)
                    out.writeShort(height and 0xffff)
                    out.writeByte(1)   // numberOfScreens
                    out.writeByte(0)   // padding
                    // Screen structure (16 bytes)
                    out.writeInt(screenId)
                    out.writeShort(0) // xPosition
                    out.writeShort(0) // yPosition
                    out.writeShort(width and 0xffff)
                    out.writeShort(height and 0xffff)
                    out.writeInt(screenFlags)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send SetDesktopSize(${width}x${height})", e)
            }
        }
    }

    private fun sendPointerEvent(mask: Int, x: Int, y: Int) {
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(5) // PointerEvent
                    out.writeByte(mask and 0xff)
                    out.writeShort(x and 0xffff)
                    out.writeShort(y and 0xffff)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send PointerEvent", e)
            }
        }
    }

    private fun requestFramebufferUpdate(incremental: Boolean) {
        val reqW: Int
        val reqH: Int
        synchronized(fbLock) {
            reqW = fbWidth
            reqH = fbHeight
        }
        writeExecutor.execute {
            val out = outStream ?: return@execute
            try {
                synchronized(out) {
                    out.writeByte(3) // FramebufferUpdateRequest
                    out.writeByte(if (incremental) 1 else 0)
                    out.writeShort(0)
                    out.writeShort(0)
                    out.writeShort(reqW and 0xffff)
                    out.writeShort(reqH and 0xffff)
                    out.flush()
                }
            } catch (e: IOException) {
                Log.w(TAG, "Failed to send FramebufferUpdateRequest", e)
            }
        }
    }

    private fun runClientLoop() {
        val currentThread = Thread.currentThread()
        while (running.get() && !currentThread.isInterrupted && readerThread === currentThread) {
            try {
                connectAndProcess(currentThread)
            } catch (e: Exception) {
                if (running.get() && !currentThread.isInterrupted && readerThread === currentThread) {
                    Log.w(TAG, "LocalLinuxDisplayClient connection error, retrying in 500ms: ${e.message}")
                    try {
                        Thread.sleep(500)
                    } catch (_: InterruptedException) {
                        break
                    }
                }
            }
        }
    }

    private fun connectAndProcess(ownerThread: Thread) {
        val sock = Socket()
        var output: DataOutputStream? = null
        supportsExtendedDesktopSize = false
        supportsExtendedClipboard = false
        serverMaxProvideUtf8Bytes = 0
        lastRequestedResizeWidth = 0
        lastRequestedResizeHeight = 0
        lastFailedResizeWidth = 0
        lastFailedResizeHeight = 0
        try {
            sock.tcpNoDelay = true
            sock.connect(InetSocketAddress(host, port), 2000)
            if (!running.get() || ownerThread.isInterrupted || readerThread !== ownerThread) {
                return
            }
            socket = sock

            val input = DataInputStream(BufferedInputStream(sock.getInputStream(), 262144))
            val localOutput = DataOutputStream(BufferedOutputStream(sock.getOutputStream(), 65536))
            output = localOutput

            // 1. ProtocolVersion handshake (12 bytes: "RFB 003.008\n")
            val versionBytes = ByteArray(12)
            input.readFully(versionBytes)
            localOutput.write("RFB 003.008\n".toByteArray(Charsets.US_ASCII))
            localOutput.flush()

            // 2. Security negotiation
            val numSecTypes = input.readUnsignedByte()
            if (numSecTypes == 0) {
                val reasonLen = input.readInt()
                val reason = if (reasonLen in 1..4096) ByteArray(reasonLen).also { input.readFully(it) } else ByteArray(0)
                throw IOException("RFB security failed: ${String(reason)}")
            }
            val secTypes = ByteArray(numSecTypes)
            input.readFully(secTypes)
            localOutput.writeByte(1) // SecurityType = None
            localOutput.flush()

            val secResult = input.readInt()
            if (secResult != 0) {
                throw IOException("RFB security result: $secResult")
            }

            // 3. ClientInit (shared = 1)
            localOutput.writeByte(1)
            localOutput.flush()

            // 4. ServerInit
            val width = input.readUnsignedShort()
            val height = input.readUnsignedShort()
            val serverPixelFormat = ByteArray(16)
            input.readFully(serverPixelFormat)
            val nameLen = input.readInt()
            if (nameLen in 1..4096) {
                val nameBytes = ByteArray(nameLen)
                input.readFully(nameBytes)
                Log.i(TAG, "Connected to local Linux GUI server '${String(nameBytes)}' (${width}x${height})")
            } else if (nameLen > 0) {
                skipFully(input, nameLen.toLong())
            }

            if (width <= 0 || height <= 0 || width.toLong() * height.toLong() > MAX_PIXELS) {
                throw IOException("Invalid RFB framebuffer size: ${width}x${height}")
            }

            ensureFramebufferSize(width, height, notify = true)

            // 5. SetPixelFormat: 32bpp, depth 24, little-endian, true-color, R=16, G=8, B=0
            synchronized(localOutput) {
                localOutput.writeByte(0) // SetPixelFormat
                localOutput.writeByte(0)
                localOutput.writeByte(0)
                localOutput.writeByte(0)
                localOutput.writeByte(32) // bitsPerPixel
                localOutput.writeByte(24) // depth
                localOutput.writeByte(0)  // bigEndian = false
                localOutput.writeByte(1)  // trueColor = true
                localOutput.writeShort(255) // redMax
                localOutput.writeShort(255) // greenMax
                localOutput.writeShort(255) // blueMax
                localOutput.writeByte(16) // redShift
                localOutput.writeByte(8)  // greenShift
                localOutput.writeByte(0)  // blueShift
                localOutput.writeByte(0)
                localOutput.writeByte(0)
                localOutput.writeByte(0)

                // 6. SetEncodings: Raw (0), CopyRect (1), ExtendedDesktopSize (-308), DesktopSize (-223), ExtendedClipboard (0xC0A1E5CE)
                localOutput.writeByte(2) // SetEncodings
                localOutput.writeByte(0)
                localOutput.writeShort(5)
                localOutput.writeInt(0)    // Raw
                localOutput.writeInt(1)    // CopyRect
                localOutput.writeInt(-308) // ExtendedDesktopSize
                localOutput.writeInt(-223) // DesktopSize
                localOutput.writeInt(ENCODING_EXTENDED_CLIPBOARD) // ExtendedClipboard
                localOutput.flush()
            }

            if (!running.get() || ownerThread.isInterrupted || readerThread !== ownerThread) {
                return
            }
            outStream = localOutput
            onConnected?.let { cb -> mainHandler.post { cb() } }
            requestFramebufferUpdate(incremental = false)

            var rawBuf = ByteArray(width * height * 4)
            var pixelBuf = IntArray(width * height)
            var copyBuf = IntArray(width * height)

            while (running.get() && !ownerThread.isInterrupted && readerThread === ownerThread) {
                val msgType = input.readUnsignedByte()
                when (msgType) {
                    0 -> { // FramebufferUpdate
                        input.readUnsignedByte() // padding
                        val numRects = input.readUnsignedShort()
                        var frameUpdated = false
                        for (i in 0 until numRects) {
                            val rx = input.readUnsignedShort()
                            val ry = input.readUnsignedShort()
                            val rw = input.readUnsignedShort()
                            val rh = input.readUnsignedShort()
                            val encoding = input.readInt()
                            when (encoding) {
                                -308 -> { // ExtendedDesktopSize
                                    val numScreens = input.readUnsignedByte()
                                    input.readUnsignedByte()
                                    input.readUnsignedShort()
                                    var firstId = primaryScreenId
                                    var firstFlags = primaryScreenFlags
                                    for (s in 0 until numScreens) {
                                        val screenId = input.readInt()
                                        input.readUnsignedShort() // x
                                        input.readUnsignedShort() // y
                                        input.readUnsignedShort() // w
                                        input.readUnsignedShort() // h
                                        val flags = input.readInt()
                                        if (s == 0) {
                                            firstId = screenId
                                            firstFlags = flags
                                        }
                                    }
                                    primaryScreenId = firstId
                                    primaryScreenFlags = firstFlags
                                    supportsExtendedDesktopSize = true
                                    if (ry != 0) {
                                        Log.w(TAG, "ExtendedDesktopSize rejected with reason=$rx, status=$ry (${rw}x${rh})")
                                        lastFailedResizeWidth = lastRequestedResizeWidth
                                        lastFailedResizeHeight = lastRequestedResizeHeight
                                    }
                                    if (rw > 0 && rh > 0 && rw.toLong() * rh.toLong() <= MAX_PIXELS) {
                                        val changed = ensureFramebufferSize(rw, rh, notify = true)
                                        val numPixels = rw * rh
                                        if (pixelBuf.size < numPixels) {
                                            rawBuf = ByteArray(numPixels * 4)
                                            pixelBuf = IntArray(numPixels)
                                            copyBuf = IntArray(numPixels)
                                        }
                                        if (changed) {
                                            frameUpdated = true
                                        }
                                        if (ry == 0 &&
                                            lastRequestedResizeWidth == 0 &&
                                            surfaceWidthPx >= MIN_RESIZE_WIDTH &&
                                            surfaceHeightPx >= MIN_RESIZE_HEIGHT
                                        ) {
                                            mainHandler.post {
                                                scheduleResizeIfNeeded(surfaceWidthPx, surfaceHeightPx)
                                            }
                                        }
                                    }
                                }
                                -223 -> { // DesktopSize
                                    if (rw > 0 && rh > 0 && rw.toLong() * rh.toLong() <= MAX_PIXELS) {
                                        val changed = ensureFramebufferSize(rw, rh, notify = true)
                                        val numPixels = rw * rh
                                        if (pixelBuf.size < numPixels) {
                                            rawBuf = ByteArray(numPixels * 4)
                                            pixelBuf = IntArray(numPixels)
                                            copyBuf = IntArray(numPixels)
                                        }
                                        if (changed) {
                                            frameUpdated = true
                                        }
                                    }
                                }
                                0 -> { // Raw
                                    val numPixelsLong = rw.toLong() * rh.toLong()
                                    if (numPixelsLong > MAX_PIXELS) {
                                        throw IOException("Raw rect too large: ${rw}x${rh}")
                                    }
                                    val numPixels = numPixelsLong.toInt()
                                    if (numPixels > 0) {
                                        val numBytes = numPixels * 4
                                        if (rawBuf.size < numBytes) {
                                            rawBuf = ByteArray(numBytes)
                                        }
                                        if (pixelBuf.size < numPixels) {
                                            pixelBuf = IntArray(numPixels)
                                        }
                                        input.readFully(rawBuf, 0, numBytes)
                                        ByteBuffer.wrap(rawBuf, 0, numBytes)
                                            .order(ByteOrder.LITTLE_ENDIAN)
                                            .asIntBuffer()
                                            .get(pixelBuf, 0, numPixels)
                                        for (pi in 0 until numPixels) {
                                            pixelBuf[pi] = pixelBuf[pi] or -0x1000000
                                        }
                                        synchronized(fbLock) {
                                            val bmp = framebuffer
                                            if (bmp != null && rx + rw <= bmp.width && ry + rh <= bmp.height) {
                                                bmp.setPixels(pixelBuf, 0, rw, rx, ry, rw, rh)
                                            }
                                        }
                                        frameUpdated = true
                                    }
                                }
                                1 -> { // CopyRect
                                    val srcX = input.readUnsignedShort()
                                    val srcY = input.readUnsignedShort()
                                    val numPixelsLong = rw.toLong() * rh.toLong()
                                    if (numPixelsLong > MAX_PIXELS) {
                                        throw IOException("CopyRect rect too large: ${rw}x${rh}")
                                    }
                                    val numPixels = numPixelsLong.toInt()
                                    if (numPixels > 0) {
                                        if (copyBuf.size < numPixels) {
                                            copyBuf = IntArray(numPixels)
                                        }
                                        synchronized(fbLock) {
                                            val bmp = framebuffer
                                            if (bmp != null &&
                                                srcX + rw <= bmp.width &&
                                                srcY + rh <= bmp.height &&
                                                rx + rw <= bmp.width &&
                                                ry + rh <= bmp.height
                                            ) {
                                                // Stage into copyBuf before writing back so overlapping copies never corrupt rows.
                                                bmp.getPixels(copyBuf, 0, rw, srcX, srcY, rw, rh)
                                                bmp.setPixels(copyBuf, 0, rw, rx, ry, rw, rh)
                                            }
                                        }
                                        frameUpdated = true
                                    }
                                }
                                else -> {
                                    throw IOException("Unsupported RFB encoding: $encoding")
                                }
                            }
                        }
                        if (frameUpdated) {
                            drawCurrentFrame()
                        }
                        requestFramebufferUpdate(incremental = true)
                    }
                    1 -> { // SetColorMapEntries
                        input.readUnsignedByte()
                        input.readUnsignedShort()
                        val numColors = input.readUnsignedShort()
                        skipFully(input, numColors.toLong() * 6L)
                    }
                    2 -> { // Bell
                    }
                    3 -> { // ServerCutText
                        input.readUnsignedByte()
                        input.readUnsignedShort()
                        val len = input.readInt()
                        if (len >= 0) {
                            if (len <= MAX_CLIPBOARD_BYTES) {
                                val bytes = ByteArray(len)
                                if (len > 0) {
                                    input.readFully(bytes)
                                }
                                val text = String(bytes, Charsets.ISO_8859_1).replace("\r\n", "\n")
                                onServerCutText?.let { cb -> mainHandler.post { cb(text) } }
                            } else {
                                skipFully(input, len.toLong())
                            }
                        } else {
                            val extLenLong = -len.toLong()
                            if (len != Int.MIN_VALUE && extLenLong in 4L..MAX_CLIPBOARD_BYTES.toLong()) {
                                val payload = ByteArray(extLenLong.toInt())
                                input.readFully(payload)
                                handleExtendedServerCutText(payload)
                            } else {
                                skipFully(input, extLenLong)
                            }
                        }
                    }
                    else -> {
                        throw IOException("Unknown RFB server message type: $msgType")
                    }
                }
            }
        } finally {
            clearPressedKeysyms()
            supportsExtendedDesktopSize = false
            supportsExtendedClipboard = false
            serverMaxProvideUtf8Bytes = 0
            if (output != null && outStream === output) {
                outStream = null
            }
            try {
                sock.close()
            } catch (_: IOException) {}
            if (socket === sock) {
                socket = null
            }
        }
    }

    private fun ensureFramebufferSize(width: Int, height: Int, notify: Boolean): Boolean {
        var changed = false
        synchronized(fbLock) {
            val existing = framebuffer
            if (existing == null || existing.width != width || existing.height != height) {
                framebuffer =
                    Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).apply {
                        setHasAlpha(false)
                        eraseColor(Color.BLACK)
                    }
                changed = true
            }
            fbWidth = width
            fbHeight = height
            pointerX = pointerX.coerceIn(0, width - 1)
            pointerY = pointerY.coerceIn(0, height - 1)
        }
        if (changed && notify) {
            onDesktopSizeChanged?.let { cb -> mainHandler.post { cb(width, height) } }
        }
        return changed
    }

    private fun skipFully(input: DataInputStream, totalBytes: Long) {
        var remaining = totalBytes
        while (remaining > 0) {
            val skipped = input.skipBytes(remaining.coerceAtMost(65536L).toInt())
            if (skipped > 0) {
                remaining -= skipped
            } else {
                if (input.read() < 0) {
                    throw IOException("Unexpected EOF while skipping $totalBytes bytes")
                }
                remaining -= 1
            }
        }
    }

    private fun drawCurrentFrame() {
        if (!surfaceReady.get()) return
        val holder = surfaceView.holder
        val canvas: Canvas =
            try {
                holder.lockHardwareCanvas()
            } catch (_: Exception) {
                try {
                    holder.lockCanvas()
                } catch (_: Exception) {
                    null
                }
            } ?: return

        try {
            synchronized(fbLock) {
                val bmp = framebuffer
                if (bmp != null && canvas.width > 0 && canvas.height > 0) {
                    val bmpAspect = bmp.width.toFloat() / bmp.height.toFloat()
                    val canvasAspect = canvas.width.toFloat() / canvas.height.toFloat()
                    val dst =
                        if (abs(bmpAspect - canvasAspect) <= 0.02f) {
                            Rect(0, 0, canvas.width, canvas.height)
                        } else if (canvasAspect > bmpAspect) {
                            val drawW = (canvas.height * bmpAspect).roundToInt().coerceAtLeast(1)
                            val left = (canvas.width - drawW) / 2
                            canvas.drawColor(Color.BLACK)
                            Rect(left, 0, left + drawW, canvas.height)
                        } else {
                            val drawH = (canvas.width / bmpAspect).roundToInt().coerceAtLeast(1)
                            val top = (canvas.height - drawH) / 2
                            canvas.drawColor(Color.BLACK)
                            Rect(0, top, canvas.width, top + drawH)
                        }
                    lastDrawBounds = dst
                    canvas.drawBitmap(bmp, null, dst, paint)
                }
            }
        } finally {
            try {
                holder.unlockCanvasAndPost(canvas)
            } catch (_: Exception) {}
        }
    }

    private fun isModifierKeyCode(keyCode: Int): Boolean {
        return when (keyCode) {
            KeyEvent.KEYCODE_SHIFT_LEFT,
            KeyEvent.KEYCODE_SHIFT_RIGHT,
            KeyEvent.KEYCODE_CTRL_LEFT,
            KeyEvent.KEYCODE_CTRL_RIGHT,
            KeyEvent.KEYCODE_ALT_LEFT,
            KeyEvent.KEYCODE_ALT_RIGHT,
            KeyEvent.KEYCODE_META_LEFT,
            KeyEvent.KEYCODE_META_RIGHT,
            KeyEvent.KEYCODE_CAPS_LOCK,
            KeyEvent.KEYCODE_NUM_LOCK,
            KeyEvent.KEYCODE_SCROLL_LOCK -> true
            else -> false
        }
    }

    private fun linuxKeyCodeToKeysym(linuxCode: Int): Int {
        return when (linuxCode) {
            0x01 -> 0xff1b // Esc
            0x0F -> 0xff09 // Tab
            0x1D -> 0xffe3 // Ctrl_L
            0x38 -> 0xffe9 // Alt_L
            0x3B -> 0xffbe // F1
            0x3C -> 0xffbf // F2
            0x3D -> 0xffc0 // F3
            0x3E -> 0xffc1 // F4
            0x3F -> 0xffc2 // F5
            0x40 -> 0xffc3 // F6
            0x41 -> 0xffc4 // F7
            0x42 -> 0xffc5 // F8
            0x43 -> 0xffc6 // F9
            0x44 -> 0xffc7 // F10
            0x57 -> 0xffc8 // F11
            0x58 -> 0xffc9 // F12
            0x66 -> 0xff50 // Home
            0x67 -> 0xff52 // Up
            0x68 -> 0xff55 // PgUp
            0x69 -> 0xff51 // Left
            0x6A -> 0xff53 // Right
            0x6B -> 0xff57 // End
            0x6C -> 0xff54 // Down
            0x6D -> 0xff56 // PgDn
            else -> 0
        }
    }

    private fun codePointToKeysym(cp: Int): Int {
        return when {
            cp == '\n'.code -> 0xff0d
            cp == '\t'.code -> 0xff09
            cp in 0x20..0x7e -> cp
            cp >= 0x80 -> 0x01000000 or cp
            else -> 0
        }
    }

    private fun androidKeyEventToKeysym(event: KeyEvent): Int {
        when (event.keyCode) {
            KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> return 0xff0d
            KeyEvent.KEYCODE_DEL -> return 0xff08
            KeyEvent.KEYCODE_FORWARD_DEL -> return 0xffff
            KeyEvent.KEYCODE_TAB -> return 0xff09
            KeyEvent.KEYCODE_ESCAPE, KeyEvent.KEYCODE_BACK -> return 0xff1b
            KeyEvent.KEYCODE_SPACE -> return 0x0020
            KeyEvent.KEYCODE_DPAD_LEFT -> return 0xff51
            KeyEvent.KEYCODE_DPAD_UP -> return 0xff52
            KeyEvent.KEYCODE_DPAD_RIGHT -> return 0xff53
            KeyEvent.KEYCODE_DPAD_DOWN -> return 0xff54
            KeyEvent.KEYCODE_MOVE_HOME -> return 0xff50
            KeyEvent.KEYCODE_MOVE_END -> return 0xff57
            KeyEvent.KEYCODE_PAGE_UP -> return 0xff55
            KeyEvent.KEYCODE_PAGE_DOWN -> return 0xff56
            KeyEvent.KEYCODE_INSERT -> return 0xff63
            KeyEvent.KEYCODE_SYSRQ -> return 0xff61
            KeyEvent.KEYCODE_BREAK -> return 0xff13
            KeyEvent.KEYCODE_MENU -> return 0xff67
            KeyEvent.KEYCODE_SHIFT_LEFT -> return 0xffe1
            KeyEvent.KEYCODE_SHIFT_RIGHT -> return 0xffe2
            KeyEvent.KEYCODE_CTRL_LEFT -> return 0xffe3
            KeyEvent.KEYCODE_CTRL_RIGHT -> return 0xffe4
            KeyEvent.KEYCODE_ALT_LEFT -> return 0xffe9
            KeyEvent.KEYCODE_ALT_RIGHT -> return 0xffea
            KeyEvent.KEYCODE_META_LEFT -> return 0xffeb // XK_Super_L (Windows/Start key in KWin)
            KeyEvent.KEYCODE_META_RIGHT -> return 0xffec // XK_Super_R
            KeyEvent.KEYCODE_CAPS_LOCK -> return 0xffe5
            KeyEvent.KEYCODE_NUM_LOCK -> return 0xff7f
            KeyEvent.KEYCODE_SCROLL_LOCK -> return 0xff14
            KeyEvent.KEYCODE_F1 -> return 0xffbe
            KeyEvent.KEYCODE_F2 -> return 0xffbf
            KeyEvent.KEYCODE_F3 -> return 0xffc0
            KeyEvent.KEYCODE_F4 -> return 0xffc1
            KeyEvent.KEYCODE_F5 -> return 0xffc2
            KeyEvent.KEYCODE_F6 -> return 0xffc3
            KeyEvent.KEYCODE_F7 -> return 0xffc4
            KeyEvent.KEYCODE_F8 -> return 0xffc5
            KeyEvent.KEYCODE_F9 -> return 0xffc6
            KeyEvent.KEYCODE_F10 -> return 0xffc7
            KeyEvent.KEYCODE_F11 -> return 0xffc8
            KeyEvent.KEYCODE_F12 -> return 0xffc9
            KeyEvent.KEYCODE_NUMPAD_0 -> return 0xffb0
            KeyEvent.KEYCODE_NUMPAD_1 -> return 0xffb1
            KeyEvent.KEYCODE_NUMPAD_2 -> return 0xffb2
            KeyEvent.KEYCODE_NUMPAD_3 -> return 0xffb3
            KeyEvent.KEYCODE_NUMPAD_4 -> return 0xffb4
            KeyEvent.KEYCODE_NUMPAD_5 -> return 0xffb5
            KeyEvent.KEYCODE_NUMPAD_6 -> return 0xffb6
            KeyEvent.KEYCODE_NUMPAD_7 -> return 0xffb7
            KeyEvent.KEYCODE_NUMPAD_8 -> return 0xffb8
            KeyEvent.KEYCODE_NUMPAD_9 -> return 0xffb9
            KeyEvent.KEYCODE_NUMPAD_DIVIDE -> return 0xffaf
            KeyEvent.KEYCODE_NUMPAD_MULTIPLY -> return 0xffaa
            KeyEvent.KEYCODE_NUMPAD_SUBTRACT -> return 0xffad
            KeyEvent.KEYCODE_NUMPAD_ADD -> return 0xffab
            KeyEvent.KEYCODE_NUMPAD_DOT -> return 0xffae
            KeyEvent.KEYCODE_NUMPAD_COMMA -> return 0xffac
            KeyEvent.KEYCODE_NUMPAD_EQUALS -> return 0xffbd
        }

        val cleanMeta =
            event.metaState and
                (KeyEvent.META_CTRL_MASK or KeyEvent.META_ALT_MASK or KeyEvent.META_META_MASK).inv()
        val unicode = event.getUnicodeChar(cleanMeta)
        if (unicode in 0x20..0x7e) {
            return unicode
        }
        if (unicode >= 0x80 && (unicode and KeyCharacterMap.COMBINING_ACCENT) == 0) {
            return 0x01000000 or unicode
        }

        val shifted = event.isShiftPressed
        if (event.keyCode in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z) {
            val base = if (shifted) 'A'.code else 'a'.code
            return base + (event.keyCode - KeyEvent.KEYCODE_A)
        }
        if (event.keyCode in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9) {
            val idx = event.keyCode - KeyEvent.KEYCODE_0
            return if (shifted) {
                ")!@#$%^&*("[idx].code
            } else {
                '0'.code + idx
            }
        }
        return when (event.keyCode) {
            KeyEvent.KEYCODE_GRAVE -> if (shifted) '~'.code else '`'.code
            KeyEvent.KEYCODE_MINUS -> if (shifted) '_'.code else '-'.code
            KeyEvent.KEYCODE_EQUALS -> if (shifted) '+'.code else '='.code
            KeyEvent.KEYCODE_LEFT_BRACKET -> if (shifted) '{'.code else '['.code
            KeyEvent.KEYCODE_RIGHT_BRACKET -> if (shifted) '}'.code else ']'.code
            KeyEvent.KEYCODE_BACKSLASH -> if (shifted) '|'.code else '\\'.code
            KeyEvent.KEYCODE_SEMICOLON -> if (shifted) ':'.code else ';'.code
            KeyEvent.KEYCODE_APOSTROPHE -> if (shifted) '"'.code else '\''.code
            KeyEvent.KEYCODE_COMMA -> if (shifted) '<'.code else ','.code
            KeyEvent.KEYCODE_PERIOD -> if (shifted) '>'.code else '.'.code
            KeyEvent.KEYCODE_SLASH -> if (shifted) '?'.code else '/'.code
            KeyEvent.KEYCODE_AT -> '@'.code
            KeyEvent.KEYCODE_POUND -> '#'.code
            KeyEvent.KEYCODE_STAR -> '*'.code
            KeyEvent.KEYCODE_PLUS -> '+'.code
            else -> 0
        }
    }

    companion object {
        const val DEFAULT_WIDTH = 2286
        const val DEFAULT_HEIGHT = 1524
        private const val MAX_LONG_EDGE = 2286
        private const val MIN_RESIZE_WIDTH = 900
        private const val MIN_RESIZE_HEIGHT = 600
        private const val RESIZE_DEBOUNCE_MS = 250L
        private const val LONG_PRESS_TIMEOUT_MS = 450L
        private const val TWO_FINGER_TAP_TIMEOUT_MS = 350L
        private const val MAX_PIXELS = 16384L * 16384L
        private const val MAX_CLIPBOARD_BYTES = 4 * 1024 * 1024
        private const val ENCODING_EXTENDED_CLIPBOARD = -0x3f5e1a32 // 0xC0A1E5CE
        private const val CLIP_UTF8 = 1
        private const val CLIP_CAPS = 1 shl 24
        private const val CLIP_REQUEST = 1 shl 25
        private const val CLIP_PEEK = 1 shl 26
        private const val CLIP_NOTIFY = 1 shl 27
        private const val CLIP_PROVIDE = 1 shl 28
        private const val CLIENT_CLIPBOARD_CAPS_FLAGS =
            CLIP_CAPS or CLIP_REQUEST or CLIP_PEEK or CLIP_NOTIFY or CLIP_PROVIDE or CLIP_UTF8
        private const val CLIENT_CLIPBOARD_MAX_BYTES = 1048576

        private const val BUTTON_LEFT = 1
        private const val BUTTON_MIDDLE = 2
        private const val BUTTON_RIGHT = 4
        private const val BUTTON_WHEEL_UP = 8
        private const val BUTTON_WHEEL_DOWN = 16
        private const val BUTTON_WHEEL_LEFT = 32
        private const val BUTTON_WHEEL_RIGHT = 64
    }
}
