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

import android.content.Context
import android.content.res.Configuration
import android.net.LocalSocket
import android.net.LocalSocketAddress
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Display
import android.view.InputDevice
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import androidx.annotation.Keep
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader
import java.nio.charset.StandardCharsets
import kotlin.math.roundToInt
import org.json.JSONObject

/**
 * Zero-copy Wayland/SurfaceControl display & input client for local Linux desktop.
 *
 * Connects to:
 *  - <filesDir>/ipc/display.sock (Shwc swapchain AHardwareBuffers + ASurfaceControl + Choreographer)
 *  - <filesDir>/ipc/input.sock   (sheng-input-mux control/hotkey 'A' channel)
 */
class LocalLinuxHwcClient(
    private val surfaceView: DisplaySurfaceView,
    private val onServerCutText: (String) -> Unit,
    private val onHotkey: (Int) -> Unit,
    private val onConnected: () -> Unit = {},
    private val onDesktopSizeChanged: (Int, Int) -> Unit = { _, _ -> },
    private val onInputGrabChanged: (Boolean) -> Unit = {},
) {
    private data class DisplayTarget(
        val width: Int,
        val height: Int,
        val refreshMhz: Int,
        val scaleX1000: Int,
        val allowFpsVote: Boolean,
    )

    private val mainHandler = Handler(Looper.getMainLooper())
    private val stateLock = Any()
    private val inputStateLock = Any()

    private var nativeHandle: Long = 0L
    private var started: Boolean = false
    @Volatile private var destroyed: Boolean = false
    @Volatile private var inPictureInPicture: Boolean = false
    private data class ActiveKeyEntry(
        val deviceId: Int,
        val scanCode: Int,
        val keyCode: Int,
        val linuxCode: Int,
        val syntheticMods: IntArray = EMPTY_INT_ARRAY,
    )

    private var lastMouseButtons: Int = 0
    private var syntheticTouchpadLeft: Boolean = false
    private var hasCapturedTouchpadPos: Boolean = false
    private var lastCapturedTouchpadX: Float = 0f
    private var lastCapturedTouchpadY: Float = 0f
    private var lastShortcutGrabRequested: Boolean = false
    private val activeEventKeys = LinkedHashMap<Long, ActiveKeyEntry>()
    private val directLinuxKeysDown = LinkedHashSet<Int>()
    private val emittedKeyRefs = LinkedHashMap<Int, Int>()
    private var lastAppliedTarget: DisplayTarget
    private var pendingDisplayConfigRunnable: Runnable? = null

    val currentDesktopWidth: Int
        get() = synchronized(stateLock) { lastAppliedTarget.width }

    val currentDesktopHeight: Int
        get() = synchronized(stateLock) { lastAppliedTarget.height }

    private val surfaceCallback =
        object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                val h = synchronized(stateLock) { nativeHandle }
                if (h != 0L) {
                    val w = surfaceView.width.coerceAtLeast(1)
                    val ht = surfaceView.height.coerceAtLeast(1)
                    nativeSetSurface(h, holder.surface, w, ht)
                    if (w >= MIN_DESKTOP_WIDTH && ht >= MIN_DESKTOP_HEIGHT) {
                        scheduleDisplayConfigSync(w, ht, immediate = false)
                    } else {
                        scheduleDisplayConfigSync(immediate = false)
                    }
                }
            }

            override fun surfaceChanged(
                holder: SurfaceHolder,
                format: Int,
                width: Int,
                height: Int,
            ) {
                val h = synchronized(stateLock) { nativeHandle }
                if (h != 0L) {
                    nativeUpdateSurfaceSize(h, width, height)
                    if (!inPictureInPicture && width >= MIN_DESKTOP_WIDTH && height >= MIN_DESKTOP_HEIGHT) {
                        scheduleDisplayConfigSync(width, height, immediate = false)
                    }
                }
            }

            override fun surfaceDestroyed(holder: SurfaceHolder) {
                val h = synchronized(stateLock) { nativeHandle }
                if (h != 0L) {
                    nativeSetSurface(h, null, 0, 0)
                }
            }
        }

    init {
        val initialTarget = computeDisplayTarget()
        lastAppliedTarget = initialTarget

        val ipcDir = File(surfaceView.context.filesDir, "ipc")
        val displaySock = File(ipcDir, "display.sock").absolutePath
        val inputSock = File(ipcDir, "input.sock").absolutePath
        nativeHandle =
            nativeCreate(
                this,
                displaySock,
                inputSock,
                initialTarget.width,
                initialTarget.height,
                initialTarget.refreshMhz,
                initialTarget.scaleX1000,
                initialTarget.allowFpsVote,
            )
        if (nativeHandle == 0L) {
            Log.e(TAG, "Failed to initialize native HWC swapchain client")
        }

        surfaceView.holder.addCallback(surfaceCallback)
        val currentSurface = surfaceView.holder.surface
        if (nativeHandle != 0L && currentSurface != null && currentSurface.isValid) {
            nativeSetSurface(
                nativeHandle,
                currentSurface,
                surfaceView.width.coerceAtLeast(initialTarget.width),
                surfaceView.height.coerceAtLeast(initialTarget.height),
            )
        }

        surfaceView.setOnTouchListener { _, event -> handleTouchEvent(event) }
        surfaceView.setOnHoverListener { _, event -> handleHoverEvent(event) }
        surfaceView.setOnGenericMotionListener { _, event -> handleGenericMotionEvent(event) }
        surfaceView.setOnCapturedPointerListener { _, event -> handleCapturedPointerEvent(event) }
    }

    private fun computeDisplayTarget(
        explicitWidth: Int = 0,
        explicitHeight: Int = 0,
    ): DisplayTarget {
        val disp = surfaceView.display ?: surfaceView.context.display
        val displayId = disp?.displayId ?: Display.DEFAULT_DISPLAY
        val isInternal = displayId == Display.DEFAULT_DISPLAY

        val (rawW, rawH) =
            when {
                explicitWidth >= MIN_DESKTOP_WIDTH && explicitHeight >= MIN_DESKTOP_HEIGHT ->
                    explicitWidth to explicitHeight
                surfaceView.width >= MIN_DESKTOP_WIDTH &&
                    surfaceView.height >= MIN_DESKTOP_HEIGHT ->
                    surfaceView.width to surfaceView.height
                else -> {
                    val mode = disp?.mode
                    if (
                        mode != null &&
                            mode.physicalWidth >= MIN_DESKTOP_WIDTH &&
                            mode.physicalHeight >= MIN_DESKTOP_HEIGHT
                    ) {
                        val isPortrait =
                            surfaceView.context.resources.configuration.orientation ==
                                Configuration.ORIENTATION_PORTRAIT
                        val needsSwap =
                            (isPortrait && mode.physicalWidth > mode.physicalHeight) ||
                                (!isPortrait && mode.physicalWidth < mode.physicalHeight)
                        if (needsSwap) {
                            mode.physicalHeight to mode.physicalWidth
                        } else {
                            mode.physicalWidth to mode.physicalHeight
                        }
                    } else {
                        DEFAULT_WIDTH to DEFAULT_HEIGHT
                    }
                }
            }

        var w = rawW.coerceIn(MIN_DESKTOP_WIDTH, MAX_DESKTOP_WIDTH) and 1.inv()
        var h = rawH.coerceIn(MIN_DESKTOP_HEIGHT, MAX_DESKTOP_HEIGHT) and 1.inv()
        if (w < MIN_DESKTOP_WIDTH) w = MIN_DESKTOP_WIDTH
        if (h < MIN_DESKTOP_HEIGHT) h = MIN_DESKTOP_HEIGHT

        val refreshHz =
            if (isInternal) {
                val activeMode = disp?.mode
                val matchingMax =
                    disp?.supportedModes
                        ?.filter { mode ->
                            activeMode == null ||
                                (mode.physicalWidth == activeMode.physicalWidth &&
                                    mode.physicalHeight == activeMode.physicalHeight)
                        }
                        ?.maxByOrNull { it.refreshRate }
                        ?.refreshRate
                (matchingMax ?: activeMode?.refreshRate ?: disp?.refreshRate ?: 144f)
                    .takeIf { it in 24f..240f } ?: 144f
            } else {
                (disp?.mode?.refreshRate?.takeIf { it in 24f..240f }
                    ?: disp?.refreshRate?.takeIf { it in 24f..240f }
                    ?: 60f)
            }
        val refreshMhz = (refreshHz * 1000f).roundToInt().coerceIn(24_000, 240_000)

        val scaleX1000 =
            if (isInternal) {
                2000
            } else {
                val maxDim = maxOf(w, h)
                when {
                    maxDim <= 1920 -> 1000
                    maxDim <= 2880 -> 1250
                    else -> 1500
                }
            }

        return DisplayTarget(
            width = w,
            height = h,
            refreshMhz = refreshMhz,
            scaleX1000 = scaleX1000,
            allowFpsVote = isInternal,
        )
    }

    private fun scheduleDisplayConfigSync(
        explicitWidth: Int = 0,
        explicitHeight: Int = 0,
        immediate: Boolean = false,
    ) {
        if (destroyed || inPictureInPicture) return
        pendingDisplayConfigRunnable?.let { mainHandler.removeCallbacks(it) }
        pendingDisplayConfigRunnable = null
        if (immediate) {
            applyDisplayConfigSync(explicitWidth, explicitHeight)
            return
        }
        val runnable = Runnable {
            pendingDisplayConfigRunnable = null
            applyDisplayConfigSync(explicitWidth, explicitHeight)
        }
        pendingDisplayConfigRunnable = runnable
        mainHandler.postDelayed(runnable, DISPLAY_RESIZE_DEBOUNCE_MS)
    }

    private fun applyDisplayConfigSync(explicitWidth: Int = 0, explicitHeight: Int = 0) {
        if (destroyed || inPictureInPicture) return
        if (
            explicitWidth > 0 &&
                explicitHeight > 0 &&
                (explicitWidth < MIN_DESKTOP_WIDTH || explicitHeight < MIN_DESKTOP_HEIGHT)
        ) {
            return
        }
        if (
            explicitWidth == 0 &&
                surfaceView.width > 0 &&
                surfaceView.height > 0 &&
                (surfaceView.width < MIN_DESKTOP_WIDTH || surfaceView.height < MIN_DESKTOP_HEIGHT)
        ) {
            return
        }

        val target = computeDisplayTarget(explicitWidth, explicitHeight)
        val h: Long
        val sizeChanged: Boolean
        synchronized(stateLock) {
            if (destroyed || nativeHandle == 0L) return
            if (target == lastAppliedTarget) return
            sizeChanged =
                target.width != lastAppliedTarget.width ||
                    target.height != lastAppliedTarget.height
            lastAppliedTarget = target
            h = nativeHandle
        }
        Log.i(
            TAG,
            "Applying HWC display config: ${target.width}x${target.height}@${target.refreshMhz}mHz " +
                "scale=${target.scaleX1000} fpsVote=${target.allowFpsVote}",
        )
        nativeConfigureDisplay(
            h,
            target.width,
            target.height,
            target.refreshMhz,
            target.scaleX1000,
            target.allowFpsVote,
        )
        if (sizeChanged) {
            mainHandler.post {
                if (!destroyed) {
                    onDesktopSizeChanged(target.width, target.height)
                }
            }
        }
    }

    fun refreshDisplayConfig(immediate: Boolean = false) {
        scheduleDisplayConfigSync(immediate = immediate)
    }

    fun isNativeInputGrabActive(): Boolean {
        val h = synchronized(stateLock) { nativeHandle }
        return h != 0L && nativeIsInputGrabActive(h)
    }

    fun start() {
        applyDisplayConfigSync()
        synchronized(stateLock) {
            if (destroyed || nativeHandle == 0L) return
            nativeSetVisible(nativeHandle, true)
            if (!started) {
                started = true
                nativeStart(nativeHandle)
            } else {
                nativeWakeVsync(nativeHandle)
            }
        }
    }

    fun stop() {
        synchronized(stateLock) {
            if (destroyed || nativeHandle == 0L) return
            lastShortcutGrabRequested = false
            nativeSetVisible(nativeHandle, false)
            nativeSetShortcutGrabEnabled(nativeHandle, false)
            if (started) {
                started = false
                nativeStop(nativeHandle)
            }
        }
    }

    fun reconnect() {
        applyDisplayConfigSync()
        synchronized(inputStateLock) {
            lastMouseButtons = 0
            syntheticTouchpadLeft = false
            hasCapturedTouchpadPos = false
            activeEventKeys.clear()
            directLinuxKeysDown.clear()
            emittedKeyRefs.clear()
        }
        synchronized(stateLock) {
            if (destroyed || nativeHandle == 0L) return
            lastShortcutGrabRequested = false
            if (started) {
                started = false
                nativeStop(nativeHandle)
            }
            nativeSetVisible(nativeHandle, true)
            started = true
            nativeStart(nativeHandle)
        }
    }

    fun destroy() {
        pendingDisplayConfigRunnable?.let { mainHandler.removeCallbacks(it) }
        pendingDisplayConfigRunnable = null
        val handleToFree: Long
        synchronized(stateLock) {
            if (destroyed) return
            destroyed = true
            started = false
            handleToFree = nativeHandle
            nativeHandle = 0L
        }
        surfaceView.holder.removeCallback(surfaceCallback)
        surfaceView.setOnTouchListener(null)
        surfaceView.setOnHoverListener(null)
        surfaceView.setOnGenericMotionListener(null)
        surfaceView.setOnCapturedPointerListener(null)
        if (handleToFree != 0L) {
            nativeSetSurface(handleToFree, null, 0, 0)
            nativeDestroy(handleToFree)
        }
    }

    fun setInPictureInPicture(inPip: Boolean) {
        inPictureInPicture = inPip
        if (!inPip) {
            scheduleDisplayConfigSync(immediate = false)
        }
    }

    fun setShortcutGrabEnabled(enabled: Boolean) {
        val shouldReleaseBeforeGrab =
            synchronized(stateLock) {
                val wasRequested = lastShortcutGrabRequested
                lastShortcutGrabRequested = enabled
                enabled && !wasRequested
            }
        if (shouldReleaseBeforeGrab) {
            // Release all unlocked keys before native EVIOCGRAB takes ownership so no held
            // modifier/key is left stranded when DisplaySurfaceView starts suppressing Android UP.
            releaseAllKeys()
        }
        val h = synchronized(stateLock) { nativeHandle }
        if (h != 0L) {
            nativeSetShortcutGrabEnabled(h, enabled)
            nativeWakeVsync(h)
        }
    }

    fun sendCutText(text: String) {
        val h = synchronized(stateLock) { nativeHandle }
        if (h != 0L) {
            val bytes = text.toByteArray(StandardCharsets.UTF_8)
            nativeSendClipboardSet(h, bytes)
        }
    }

    fun sendUnicodeText(text: CharSequence) {
        if (text.isEmpty()) return
        val h = synchronized(stateLock) { nativeHandle }
        if (h != 0L) {
            val bytes = text.toString().toByteArray(StandardCharsets.UTF_8)
            nativeSendImeCommit(h, bytes)
        }
    }

    private fun acquireLinuxKeyLocked(code: Int, outActions: MutableList<Pair<Int, Int>>) {
        val prev = emittedKeyRefs[code] ?: 0
        emittedKeyRefs[code] = prev + 1
        if (prev == 0) {
            outActions.add(code to 1)
        }
    }

    private fun releaseLinuxKeyLocked(code: Int, outActions: MutableList<Pair<Int, Int>>) {
        val prev = emittedKeyRefs[code] ?: 0
        when {
            prev <= 0 -> emittedKeyRefs.remove(code)
            prev == 1 -> {
                emittedKeyRefs.remove(code)
                outActions.add(code to 0)
            }
            else -> emittedKeyRefs[code] = prev - 1
        }
    }

    private fun emitKeyActions(h: Long, actions: List<Pair<Int, Int>>) {
        for ((code, state) in actions) {
            nativeSendUnlockedKeyMouse(h, KIND_KEY, code, state, 0f, 0f, 0f, 0f)
        }
    }

    fun sendLinuxKeyCode(linuxCode: Short, down: Boolean) {
        val h = synchronized(stateLock) { nativeHandle }
        if (h != 0L && linuxCode > 0) {
            val code = linuxCode.toInt()
            val actions = ArrayList<Pair<Int, Int>>(1)
            synchronized(inputStateLock) {
                if (down) {
                    if (directLinuxKeysDown.add(code)) {
                        acquireLinuxKeyLocked(code, actions)
                    }
                } else {
                    if (directLinuxKeysDown.remove(code)) {
                        releaseLinuxKeyLocked(code, actions)
                    }
                }
            }
            emitKeyActions(h, actions)
        }
    }

    private fun isSoftImeKeyEvent(event: KeyEvent): Boolean {
        if ((event.flags and KeyEvent.FLAG_SOFT_KEYBOARD) != 0) {
            return true
        }
        if (event.deviceId == KeyCharacterMap.VIRTUAL_KEYBOARD || event.deviceId < 0) {
            return true
        }
        val dev = event.device
        if (dev != null) {
            return dev.isVirtual
        }
        // Physical device disconnected mid-keypress: non-zero scanCode proves hardware origin.
        return event.scanCode == 0
    }

    private fun isValidKeyboardScanCode(rawScan: Int): Boolean =
        (rawScan in 1..0xff) || (rawScan in 0x160..0x2ff)

    private fun translateActionScanCodeToFRow(
        rawScan: Int,
        isXiaomiKbd: Boolean,
        isAppleHid: Boolean,
    ): Int {
        if (isAppleHid) {
            return when (rawScan) {
                224 -> 59 // KEY_BRIGHTNESSDOWN -> KEY_F1
                225 -> 60 // KEY_BRIGHTNESSUP -> KEY_F2
                120 -> 61 // KEY_SCALE -> KEY_F3
                204 -> 62 // KEY_DASHBOARD -> KEY_F4
                229 -> 63 // KEY_KBDILLUMDOWN -> KEY_F5
                230 -> 64 // KEY_KBDILLUMUP -> KEY_F6
                165 -> 65 // KEY_PREVIOUSSONG -> KEY_F7
                164 -> 66 // KEY_PLAYPAUSE -> KEY_F8
                163 -> 67 // KEY_NEXTSONG -> KEY_F9
                113 -> 68 // KEY_MUTE -> KEY_F10
                114 -> 87 // KEY_VOLUMEDOWN -> KEY_F11
                115 -> 88 // KEY_VOLUMEUP -> KEY_F12
                else -> 0
            }
        }
        if (isXiaomiKbd) {
            return when (rawScan) {
                224, 229, 172 -> 59 // BrightnessDown / KbdIllumDown / Homepage -> F1
                225, 230 -> 60 // BrightnessUp / KbdIllumUp -> F2
                248, 190, 228, 217 -> 61 // MicMute / F20 / KbdIllumToggle / Search -> F3
                99, 210, 120, 212, 189 -> 62 // SysRq / Print / Scale / Camera / F19 -> F4
                193, 142, 173, 192, 194 -> 63 // F23 / Sleep / Refresh / F22 / F24 -> F5
                165, 168 -> 64 // PreviousSong / Rewind -> F6
                164, 207, 200, 201, 166, 128, 119 -> 65 // PlayPause / Play / Pause / Stop -> F7
                163, 208 -> 66 // NextSong / FastForward -> F8
                113 -> 67 // Mute -> F9
                114 -> 68 // VolumeDown -> F10
                115 -> 87 // VolumeUp -> F11
                152, 191, 140 -> 88 // Coffee / F21 / Calc -> F12
                else -> 0
            }
        }
        return 0
    }

    private fun resolveLinuxKeyCode(event: KeyEvent, isSoftIme: Boolean): Int {
        if (!isSoftIme) {
            val rawScan = event.scanCode
            if (rawScan == 158 && event.isFromSource(InputDevice.SOURCE_KEYBOARD)) {
                return 1 // Xiaomi / compact keyboard Esc sends KEY_BACK (158)
            }
            if (event.keyCode == KeyEvent.KEYCODE_ESCAPE) {
                return 1
            }
            if (isValidKeyboardScanCode(rawScan)) {
                val dev = event.device
                val isXiaomiKbd =
                    dev != null &&
                        dev.vendorId == 0x15d9 &&
                        (dev.productId == 0x00a3 || dev.productId == 0x00a4)
                val isAppleHid = dev != null && dev.vendorId == 0x05ac
                val anyMod =
                    event.isCtrlPressed ||
                        event.isAltPressed ||
                        event.isMetaPressed ||
                        event.isShiftPressed
                val shiftOnlyOsdFine =
                    event.isShiftPressed &&
                        !event.isCtrlPressed &&
                        !event.isAltPressed &&
                        !event.isMetaPressed &&
                        (rawScan == 224 || rawScan == 225 || rawScan == 114 || rawScan == 115)
                if (anyMod && !shiftOnlyOsdFine && (isXiaomiKbd || isAppleHid)) {
                    val fCode = translateActionScanCodeToFRow(rawScan, isXiaomiKbd, isAppleHid)
                    if (fCode > 0) {
                        return fCode
                    }
                }
                return rawScan
            }
        } else {
            // Shifted-symbol virtual keycodes from soft keyboards / synthetic KeyEvents.
            when (event.keyCode) {
                KeyEvent.KEYCODE_AT -> return 3 // KEY_2 (+ synthetic Shift)
                KeyEvent.KEYCODE_POUND -> return 4 // KEY_3 (+ synthetic Shift)
                KeyEvent.KEYCODE_STAR -> return 9 // KEY_8 (+ synthetic Shift)
                KeyEvent.KEYCODE_PLUS -> return 13 // KEY_EQUAL (+ synthetic Shift)
            }
        }
        return androidKeyCodeToLinux(event.keyCode)
    }

    private fun computeSyntheticModsForSoftKey(event: KeyEvent, linuxCode: Int): IntArray {
        if (isLinuxModifierKey(linuxCode)) {
            return EMPTY_INT_ARRAY
        }
        val needShift =
            event.isShiftPressed ||
                event.keyCode == KeyEvent.KEYCODE_AT ||
                event.keyCode == KeyEvent.KEYCODE_POUND ||
                event.keyCode == KeyEvent.KEYCODE_STAR ||
                event.keyCode == KeyEvent.KEYCODE_PLUS
        val mods = ArrayList<Int>(4)
        if (event.isCtrlPressed && (emittedKeyRefs[29] ?: 0) == 0 && (emittedKeyRefs[97] ?: 0) == 0) {
            mods.add(29) // KEY_LEFTCTRL
        }
        if (event.isAltPressed && (emittedKeyRefs[56] ?: 0) == 0 && (emittedKeyRefs[100] ?: 0) == 0) {
            mods.add(56) // KEY_LEFTALT
        }
        if (event.isMetaPressed && (emittedKeyRefs[125] ?: 0) == 0 && (emittedKeyRefs[126] ?: 0) == 0) {
            mods.add(125) // KEY_LEFTMETA
        }
        if (needShift && (emittedKeyRefs[42] ?: 0) == 0 && (emittedKeyRefs[54] ?: 0) == 0) {
            mods.add(42) // KEY_LEFTSHIFT
        }
        return if (mods.isEmpty()) EMPTY_INT_ARRAY else mods.toIntArray()
    }

    private fun buildEventSlotKey(event: KeyEvent, isSoftIme: Boolean): Long {
        val primaryId =
            if (!isSoftIme && event.scanCode > 0) {
                event.scanCode
            } else {
                -event.keyCode
            }
        return (event.deviceId.toLong() shl 32) or (primaryId.toLong() and 0xffffffffL)
    }

    private fun removeMatchingActiveEntryLocked(event: KeyEvent, isSoftIme: Boolean): ActiveKeyEntry? {
        val slotKey = buildEventSlotKey(event, isSoftIme)
        activeEventKeys.remove(slotKey)?.let { return it }
        // Fallback match when ACTION_UP / FLAG_CANCELED arrives with altered scanCode or null device.
        val iter = activeEventKeys.entries.iterator()
        while (iter.hasNext()) {
            val entry = iter.next().value
            if (entry.deviceId != event.deviceId) continue
            val scanMatch = event.scanCode > 0 && entry.scanCode == event.scanCode
            val keyMatch =
                event.keyCode != KeyEvent.KEYCODE_UNKNOWN && entry.keyCode == event.keyCode
            if (scanMatch || keyMatch) {
                iter.remove()
                return entry
            }
        }
        return null
    }

    fun releaseTrackedKeyEvent(event: KeyEvent): Boolean {
        if (event.action != KeyEvent.ACTION_UP) return false
        val h = synchronized(stateLock) { nativeHandle }
        if (h == 0L) return false
        val isSoftIme = isSoftImeKeyEvent(event)
        val actions = ArrayList<Pair<Int, Int>>(5)
        synchronized(inputStateLock) {
            val entry = removeMatchingActiveEntryLocked(event, isSoftIme) ?: return false
            releaseLinuxKeyLocked(entry.linuxCode, actions)
            for (i in entry.syntheticMods.size - 1 downTo 0) {
                releaseLinuxKeyLocked(entry.syntheticMods[i], actions)
            }
        }
        emitKeyActions(h, actions)
        return true
    }

    fun sendKeyEvent(event: KeyEvent): Boolean {
        val h = synchronized(stateLock) { nativeHandle }
        if (h == 0L) return false

        @Suppress("DEPRECATION")
        if (event.action == KeyEvent.ACTION_MULTIPLE) {
            val chars = event.characters
            if (!chars.isNullOrEmpty()) {
                sendUnicodeText(chars)
                return true
            }
            return false
        }
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return false
        }
        val down = event.action == KeyEvent.ACTION_DOWN
        val isSoftIme = isSoftImeKeyEvent(event)

        if (!down) {
            val actions = ArrayList<Pair<Int, Int>>(5)
            var matchedTracked = false
            synchronized(inputStateLock) {
                val entry = removeMatchingActiveEntryLocked(event, isSoftIme)
                if (entry != null) {
                    matchedTracked = true
                    releaseLinuxKeyLocked(entry.linuxCode, actions)
                    for (i in entry.syntheticMods.size - 1 downTo 0) {
                        releaseLinuxKeyLocked(entry.syntheticMods[i], actions)
                    }
                }
            }
            if (matchedTracked) {
                emitKeyActions(h, actions)
                return true
            }
            val fallbackCode = resolveLinuxKeyCode(event, isSoftIme)
            if (fallbackCode > 0) {
                // Unmatched UP (e.g. key was pressed before ungrab); forward safe release
                // unless another local source still holds this keycode, so ShengHwcInputBackend
                // can also recover any cross-path orphan key.
                val stillHeldLocally =
                    synchronized(inputStateLock) { (emittedKeyRefs[fallbackCode] ?: 0) > 0 }
                if (!stillHeldLocally) {
                    nativeSendUnlockedKeyMouse(h, KIND_KEY, fallbackCode, 0, 0f, 0f, 0f, 0f)
                }
                return true
            }
            return false
        }

        val linuxCode = resolveLinuxKeyCode(event, isSoftIme)
        if (linuxCode > 0) {
            val slotKey = buildEventSlotKey(event, isSoftIme)
            val actions = ArrayList<Pair<Int, Int>>(5)
            synchronized(inputStateLock) {
                val existing = activeEventKeys[slotKey]
                if (existing != null) {
                    // Key already pressed for this (deviceId, slot): ignore hardware/Android repeat
                    // (KWin generates native Wayland key repeat). If resolved code somehow changed,
                    // cleanly release the previous code first so nothing sticks.
                    if (event.repeatCount > 0 || existing.linuxCode == linuxCode) {
                        return true
                    }
                    releaseLinuxKeyLocked(existing.linuxCode, actions)
                    for (i in existing.syntheticMods.size - 1 downTo 0) {
                        releaseLinuxKeyLocked(existing.syntheticMods[i], actions)
                    }
                }
                val syntheticMods =
                    if (isSoftIme) {
                        computeSyntheticModsForSoftKey(event, linuxCode)
                    } else {
                        EMPTY_INT_ARRAY
                    }
                for (mod in syntheticMods) {
                    acquireLinuxKeyLocked(mod, actions)
                }
                acquireLinuxKeyLocked(linuxCode, actions)
                activeEventKeys[slotKey] =
                    ActiveKeyEntry(
                        deviceId = event.deviceId,
                        scanCode = event.scanCode,
                        keyCode = event.keyCode,
                        linuxCode = linuxCode,
                        syntheticMods = syntheticMods,
                    )
            }
            emitKeyActions(h, actions)
            return true
        }
        if (event.unicodeChar > 0) {
            val text = String(Character.toChars(event.unicodeChar))
            sendUnicodeText(text)
            return true
        }
        return false
    }

    fun releaseAllKeys() {
        val h = synchronized(stateLock) { nativeHandle }
        val keysToRelease: List<Int>
        synchronized(inputStateLock) {
            keysToRelease = emittedKeyRefs.keys.toList()
            activeEventKeys.clear()
            directLinuxKeysDown.clear()
            emittedKeyRefs.clear()
            syntheticTouchpadLeft = false
            hasCapturedTouchpadPos = false
        }
        if (h != 0L) {
            val nonModifiers = keysToRelease.filter { !isLinuxModifierKey(it) }.asReversed()
            val modifiers = keysToRelease.filter { isLinuxModifierKey(it) }.asReversed()
            val soloMetaOnly =
                nonModifiers.isEmpty() &&
                    modifiers.any { it == 125 || it == 126 } &&
                    modifiers.none { it != 125 && it != 126 }
            if (soloMetaOnly) {
                // Suppress KWin's modifier-only Meta Kickoff shortcut when releasing solo Super.
                nativeSendUnlockedKeyMouse(h, KIND_KEY, 29, 1, 0f, 0f, 0f, 0f)
                nativeSendUnlockedKeyMouse(h, KIND_KEY, 29, 0, 0f, 0f, 0f, 0f)
            }
            // Release non-modifiers first, then modifiers last for clean chord teardown.
            for (code in nonModifiers) {
                nativeSendUnlockedKeyMouse(h, KIND_KEY, code, 0, 0f, 0f, 0f, 0f)
            }
            for (code in modifiers) {
                nativeSendUnlockedKeyMouse(h, KIND_KEY, code, 0, 0f, 0f, 0f, 0f)
            }
            emitMouseButtonDiff(h, 0, 0f, 0f)
        } else {
            synchronized(inputStateLock) { lastMouseButtons = 0 }
        }
    }

    @Keep
    private fun onNativeClipboardNotify(utf8Bytes: ByteArray) {
        val text = String(utf8Bytes, StandardCharsets.UTF_8)
        mainHandler.post { onServerCutText(text) }
    }

    @Keep
    private fun onNativeHotkey(hotkeyId: Int) {
        mainHandler.post { onHotkey(hotkeyId) }
    }

    @Keep
    private fun onNativeDisplayConnected() {
        mainHandler.post { onConnected() }
    }

    @Keep
    private fun onNativeInputGrabChanged(active: Boolean) {
        if (active && !destroyed) {
            // Async input.sock connect turned native grab active: immediately flush any
            // unlocked keys before Android stops delivering their ACTION_UP events.
            releaseAllKeys()
        }
        mainHandler.post {
            if (!destroyed) {
                onInputGrabChanged(active)
            }
        }
    }

    private fun handleTouchEvent(event: MotionEvent): Boolean {
        val h = synchronized(stateLock) { nativeHandle }
        if (h == 0L) return false
        val vw = surfaceView.width
        val vh = surfaceView.height
        if (vw <= 0 || vh <= 0) return false

        val isGrabbedDesktop = isNativeInputGrabActive() && !inPictureInPicture
        val isMouseOrTouchpad = isPointerOrMouseToolEvent(event)
        if (isGrabbedDesktop && isMouseOrTouchpad) {
            // Hardware mouse/touchpad is owned by sheng-input-mux (EVIOCGRAB); do not duplicate.
            return true
        }

        if (!isGrabbedDesktop) {
            val xNorm = (event.x / vw.toFloat()).coerceIn(0f, 1f)
            val yNorm = (event.y / vh.toFloat()).coerceIn(0f, 1f)
            if (isMouseOrTouchpad) {
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        if (!surfaceView.hasFocus()) {
                            surfaceView.requestFocus()
                        }
                        val mask = mapMouseButtons(event.buttonState)
                        val effective = if (mask == 0) BIT_LEFT else mask
                        synchronized(inputStateLock) { syntheticTouchpadLeft = (mask == 0) }
                        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                        emitMouseButtonDiff(h, effective, xNorm, yNorm)
                    }
                    MotionEvent.ACTION_MOVE -> {
                        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                        val mask = mapMouseButtons(event.buttonState)
                        val effective =
                            synchronized(inputStateLock) {
                                if (syntheticTouchpadLeft) mask or BIT_LEFT else mask
                            }
                        emitMouseButtonDiff(h, effective, xNorm, yNorm)
                    }
                    MotionEvent.ACTION_UP -> {
                        synchronized(inputStateLock) { syntheticTouchpadLeft = false }
                        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                        emitMouseButtonDiff(h, mapMouseButtons(event.buttonState), xNorm, yNorm)
                    }
                    MotionEvent.ACTION_CANCEL -> {
                        synchronized(inputStateLock) { syntheticTouchpadLeft = false }
                        emitMouseButtonDiff(h, 0, xNorm, yNorm)
                    }
                    else -> {
                        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                        emitMouseButtonDiff(h, mapMouseButtons(event.buttonState), xNorm, yNorm)
                    }
                }
            } else {
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        if (!surfaceView.hasFocus()) {
                            surfaceView.requestFocus()
                        }
                        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                        emitMouseButtonDiff(h, BIT_LEFT, xNorm, yNorm)
                    }
                    MotionEvent.ACTION_MOVE -> {
                        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                    }
                    MotionEvent.ACTION_UP -> {
                        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                        emitMouseButtonDiff(h, 0, xNorm, yNorm)
                    }
                    MotionEvent.ACTION_CANCEL -> {
                        emitMouseButtonDiff(h, 0, xNorm, yNorm)
                    }
                }
            }
            return true
        }

        if (!isDirectTouchOrStylusEvent(event)) {
            return false
        }

        val timeNs = System.nanoTime()
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val x = (event.getX(0) / vw.toFloat()).coerceIn(0f, 1f)
                val y = (event.getY(0) / vh.toFloat()).coerceIn(0f, 1f)
                nativeSendTouchEvent(h, TOUCH_DOWN, event.getPointerId(0), x, y, timeNs)
                nativeSendTouchEvent(h, TOUCH_FRAME, 0, 0f, 0f, timeNs)
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = event.actionIndex
                val x = (event.getX(idx) / vw.toFloat()).coerceIn(0f, 1f)
                val y = (event.getY(idx) / vh.toFloat()).coerceIn(0f, 1f)
                nativeSendTouchEvent(h, TOUCH_DOWN, event.getPointerId(idx), x, y, timeNs)
                nativeSendTouchEvent(h, TOUCH_FRAME, 0, 0f, 0f, timeNs)
            }
            MotionEvent.ACTION_MOVE -> {
                for (i in 0 until event.pointerCount) {
                    val x = (event.getX(i) / vw.toFloat()).coerceIn(0f, 1f)
                    val y = (event.getY(i) / vh.toFloat()).coerceIn(0f, 1f)
                    nativeSendTouchEvent(h, TOUCH_MOVE, event.getPointerId(i), x, y, timeNs)
                }
                nativeSendTouchEvent(h, TOUCH_FRAME, 0, 0f, 0f, timeNs)
            }
            MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_UP -> {
                val idx = event.actionIndex
                val x = (event.getX(idx) / vw.toFloat()).coerceIn(0f, 1f)
                val y = (event.getY(idx) / vh.toFloat()).coerceIn(0f, 1f)
                nativeSendTouchEvent(h, TOUCH_UP, event.getPointerId(idx), x, y, timeNs)
                nativeSendTouchEvent(h, TOUCH_FRAME, 0, 0f, 0f, timeNs)
            }
            MotionEvent.ACTION_CANCEL -> {
                for (i in 0 until event.pointerCount) {
                    val x = (event.getX(i) / vw.toFloat()).coerceIn(0f, 1f)
                    val y = (event.getY(i) / vh.toFloat()).coerceIn(0f, 1f)
                    nativeSendTouchEvent(h, TOUCH_CANCEL, event.getPointerId(i), x, y, timeNs)
                }
                nativeSendTouchEvent(h, TOUCH_FRAME, 0, 0f, 0f, timeNs)
            }
        }
        return true
    }

    private fun handleHoverEvent(event: MotionEvent): Boolean {
        val h = synchronized(stateLock) { nativeHandle }
        if (h == 0L || !isPointerMotionSource(event)) return false
        if (isNativeInputGrabActive() && !inPictureInPicture) return true
        val vw = surfaceView.width
        val vh = surfaceView.height
        if (vw <= 0 || vh <= 0) return false
        val xNorm = (event.x / vw.toFloat()).coerceIn(0f, 1f)
        val yNorm = (event.y / vh.toFloat()).coerceIn(0f, 1f)
        nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
        return true
    }

    private fun handleGenericMotionEvent(event: MotionEvent): Boolean {
        val h = synchronized(stateLock) { nativeHandle }
        if (h == 0L || !isPointerMotionSource(event)) return false
        if (isNativeInputGrabActive() && !inPictureInPicture) return true
        val vw = surfaceView.width
        val vh = surfaceView.height
        if (vw <= 0 || vh <= 0) return false
        val xNorm = (event.x / vw.toFloat()).coerceIn(0f, 1f)
        val yNorm = (event.y / vh.toFloat()).coerceIn(0f, 1f)

        when (event.actionMasked) {
            MotionEvent.ACTION_HOVER_ENTER,
            MotionEvent.ACTION_HOVER_MOVE,
            MotionEvent.ACTION_HOVER_EXIT,
            MotionEvent.ACTION_MOVE -> {
                nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                return true
            }
            MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> {
                if (event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS && !surfaceView.hasFocus()) {
                    surfaceView.requestFocus()
                }
                nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                var targetMask = mapMouseButtons(event.buttonState)
                val actionBit = androidButtonToBit(event.actionButton)
                if (actionBit != 0) {
                    targetMask =
                        if (event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS) {
                            targetMask or actionBit
                        } else {
                            targetMask and actionBit.inv()
                        }
                }
                synchronized(inputStateLock) { syntheticTouchpadLeft = false }
                emitMouseButtonDiff(h, targetMask, xNorm, yNorm)
                return true
            }
            MotionEvent.ACTION_SCROLL -> {
                nativeSendUnlockedKeyMouse(h, KIND_ABS_MOTION, 0, 0, xNorm, yNorm, 0f, 0f)
                val axisV = -event.getAxisValue(MotionEvent.AXIS_VSCROLL) * 15f
                val axisH = event.getAxisValue(MotionEvent.AXIS_HSCROLL) * 15f
                nativeSendUnlockedKeyMouse(h, KIND_SCROLL, 0, 0, xNorm, yNorm, axisV, axisH)
                return true
            }
        }
        return false
    }

    private fun handleCapturedPointerEvent(event: MotionEvent): Boolean {
        val h = synchronized(stateLock) { nativeHandle }
        if (h == 0L) return false
        if (isNativeInputGrabActive() && !inPictureInPicture) return true

        val isTouchpad = event.isFromSource(InputDevice.SOURCE_TOUCHPAD)
        if (isTouchpad) {
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    synchronized(inputStateLock) {
                        lastCapturedTouchpadX = event.x
                        lastCapturedTouchpadY = event.y
                        hasCapturedTouchpadPos = true
                    }
                    emitMouseButtonDiff(h, mapMouseButtons(event.buttonState), 0f, 0f)
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    var dx = 0f
                    var dy = 0f
                    synchronized(inputStateLock) {
                        if (hasCapturedTouchpadPos) {
                            dx = (event.x - lastCapturedTouchpadX) * 0.5f
                            dy = (event.y - lastCapturedTouchpadY) * 0.5f
                        }
                        lastCapturedTouchpadX = event.x
                        lastCapturedTouchpadY = event.y
                        hasCapturedTouchpadPos = true
                    }
                    if (dx != 0f || dy != 0f) {
                        nativeSendUnlockedKeyMouse(h, KIND_REL_MOTION, 0, 0, dx, dy, 0f, 0f)
                    }
                    emitMouseButtonDiff(h, mapMouseButtons(event.buttonState), 0f, 0f)
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    synchronized(inputStateLock) { hasCapturedTouchpadPos = false }
                    val target =
                        if (event.actionMasked == MotionEvent.ACTION_CANCEL) {
                            0
                        } else {
                            mapMouseButtons(event.buttonState)
                        }
                    emitMouseButtonDiff(h, target, 0f, 0f)
                    return true
                }
                MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> {
                    var targetMask = mapMouseButtons(event.buttonState)
                    val actionBit = androidButtonToBit(event.actionButton)
                    if (actionBit != 0) {
                        targetMask =
                            if (event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS) {
                                targetMask or actionBit
                            } else {
                                targetMask and actionBit.inv()
                            }
                    }
                    emitMouseButtonDiff(h, targetMask, 0f, 0f)
                    return true
                }
            }
            return false
        }

        val dx = event.x
        val dy = event.y
        when (event.actionMasked) {
            MotionEvent.ACTION_MOVE -> {
                if (dx != 0f || dy != 0f) {
                    nativeSendUnlockedKeyMouse(h, KIND_REL_MOTION, 0, 0, dx, dy, 0f, 0f)
                }
                return true
            }
            MotionEvent.ACTION_DOWN,
            MotionEvent.ACTION_UP,
            MotionEvent.ACTION_BUTTON_PRESS,
            MotionEvent.ACTION_BUTTON_RELEASE -> {
                if (dx != 0f || dy != 0f) {
                    nativeSendUnlockedKeyMouse(h, KIND_REL_MOTION, 0, 0, dx, dy, 0f, 0f)
                }
                var targetMask = mapMouseButtons(event.buttonState)
                if (
                    event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS ||
                        event.actionMasked == MotionEvent.ACTION_BUTTON_RELEASE
                ) {
                    val actionBit = androidButtonToBit(event.actionButton)
                    if (actionBit != 0) {
                        targetMask =
                            if (event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS) {
                                targetMask or actionBit
                            } else {
                                targetMask and actionBit.inv()
                            }
                    }
                }
                emitMouseButtonDiff(h, targetMask, 0f, 0f)
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                emitMouseButtonDiff(h, 0, 0f, 0f)
                return true
            }
            MotionEvent.ACTION_SCROLL -> {
                val axisV = -event.getAxisValue(MotionEvent.AXIS_VSCROLL) * 15f
                val axisH = event.getAxisValue(MotionEvent.AXIS_HSCROLL) * 15f
                nativeSendUnlockedKeyMouse(h, KIND_SCROLL, 0, 0, 0f, 0f, axisV, axisH)
                return true
            }
        }
        return false
    }

    private fun emitMouseButtonDiff(h: Long, newMask: Int, xNorm: Float, yNorm: Float) {
        val diff: Int
        synchronized(inputStateLock) {
            diff = newMask xor lastMouseButtons
            if (diff == 0) return
            lastMouseButtons = newMask
        }
        val mappings =
            arrayOf(
                BIT_LEFT to BTN_LEFT,
                BIT_RIGHT to BTN_RIGHT,
                BIT_MIDDLE to BTN_MIDDLE,
                BIT_SIDE to BTN_SIDE,
                BIT_EXTRA to BTN_EXTRA,
            )
        for ((bit, linuxBtn) in mappings) {
            if ((diff and bit) != 0) {
                val pressed = if ((newMask and bit) != 0) 1 else 0
                nativeSendUnlockedKeyMouse(h, KIND_BTN, linuxBtn, pressed, xNorm, yNorm, 0f, 0f)
            }
        }
    }

    private fun mapMouseButtons(buttonState: Int): Int {
        var mask = 0
        if ((buttonState and MotionEvent.BUTTON_PRIMARY) != 0) mask = mask or BIT_LEFT
        if ((buttonState and MotionEvent.BUTTON_SECONDARY) != 0) mask = mask or BIT_RIGHT
        if ((buttonState and MotionEvent.BUTTON_TERTIARY) != 0) mask = mask or BIT_MIDDLE
        if ((buttonState and MotionEvent.BUTTON_BACK) != 0) mask = mask or BIT_SIDE
        if ((buttonState and MotionEvent.BUTTON_FORWARD) != 0) mask = mask or BIT_EXTRA
        return mask
    }

    private fun androidButtonToBit(actionButton: Int): Int =
        when (actionButton) {
            MotionEvent.BUTTON_PRIMARY -> BIT_LEFT
            MotionEvent.BUTTON_SECONDARY -> BIT_RIGHT
            MotionEvent.BUTTON_TERTIARY -> BIT_MIDDLE
            MotionEvent.BUTTON_BACK -> BIT_SIDE
            MotionEvent.BUTTON_FORWARD -> BIT_EXTRA
            else -> 0
        }

    private fun isPointerMotionSource(event: MotionEvent): Boolean =
        event.isFromSource(InputDevice.SOURCE_MOUSE) ||
            event.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE) ||
            event.isFromSource(InputDevice.SOURCE_TOUCHPAD) ||
            event.isFromSource(InputDevice.SOURCE_TRACKBALL)

    private fun isPointerOrMouseToolEvent(event: MotionEvent): Boolean {
        if (isPointerMotionSource(event)) return true
        for (i in 0 until event.pointerCount) {
            if (event.getToolType(i) == MotionEvent.TOOL_TYPE_MOUSE) {
                return true
            }
        }
        return false
    }

    private fun isDirectTouchOrStylusEvent(event: MotionEvent): Boolean {
        if (
            event.isFromSource(InputDevice.SOURCE_TOUCHSCREEN) ||
                event.isFromSource(InputDevice.SOURCE_STYLUS)
        ) {
            return true
        }
        for (i in 0 until event.pointerCount) {
            val tool = event.getToolType(i)
            if (
                tool == MotionEvent.TOOL_TYPE_FINGER ||
                    tool == MotionEvent.TOOL_TYPE_STYLUS ||
                    tool == MotionEvent.TOOL_TYPE_ERASER
            ) {
                return true
            }
        }
        return false
    }

    private fun androidKeyCodeToLinux(keyCode: Int): Int =
        when (keyCode) {
            KeyEvent.KEYCODE_ESCAPE, KeyEvent.KEYCODE_BACK -> 1
            KeyEvent.KEYCODE_1 -> 2
            KeyEvent.KEYCODE_2 -> 3
            KeyEvent.KEYCODE_3 -> 4
            KeyEvent.KEYCODE_4 -> 5
            KeyEvent.KEYCODE_5 -> 6
            KeyEvent.KEYCODE_6 -> 7
            KeyEvent.KEYCODE_7 -> 8
            KeyEvent.KEYCODE_8 -> 9
            KeyEvent.KEYCODE_9 -> 10
            KeyEvent.KEYCODE_0 -> 11
            KeyEvent.KEYCODE_MINUS -> 12
            KeyEvent.KEYCODE_EQUALS -> 13
            KeyEvent.KEYCODE_DEL -> 14
            KeyEvent.KEYCODE_TAB -> 15
            KeyEvent.KEYCODE_Q -> 16
            KeyEvent.KEYCODE_W -> 17
            KeyEvent.KEYCODE_E -> 18
            KeyEvent.KEYCODE_R -> 19
            KeyEvent.KEYCODE_T -> 20
            KeyEvent.KEYCODE_Y -> 21
            KeyEvent.KEYCODE_U -> 22
            KeyEvent.KEYCODE_I -> 23
            KeyEvent.KEYCODE_O -> 24
            KeyEvent.KEYCODE_P -> 25
            KeyEvent.KEYCODE_LEFT_BRACKET -> 26
            KeyEvent.KEYCODE_RIGHT_BRACKET -> 27
            KeyEvent.KEYCODE_ENTER -> 28
            KeyEvent.KEYCODE_CTRL_LEFT -> 29
            KeyEvent.KEYCODE_A -> 30
            KeyEvent.KEYCODE_S -> 31
            KeyEvent.KEYCODE_D -> 32
            KeyEvent.KEYCODE_F -> 33
            KeyEvent.KEYCODE_G -> 34
            KeyEvent.KEYCODE_H -> 35
            KeyEvent.KEYCODE_J -> 36
            KeyEvent.KEYCODE_K -> 37
            KeyEvent.KEYCODE_L -> 38
            KeyEvent.KEYCODE_SEMICOLON -> 39
            KeyEvent.KEYCODE_APOSTROPHE -> 40
            KeyEvent.KEYCODE_GRAVE -> 41
            KeyEvent.KEYCODE_SHIFT_LEFT -> 42
            KeyEvent.KEYCODE_BACKSLASH -> 43
            KeyEvent.KEYCODE_Z -> 44
            KeyEvent.KEYCODE_X -> 45
            KeyEvent.KEYCODE_C -> 46
            KeyEvent.KEYCODE_V -> 47
            KeyEvent.KEYCODE_B -> 48
            KeyEvent.KEYCODE_N -> 49
            KeyEvent.KEYCODE_M -> 50
            KeyEvent.KEYCODE_COMMA -> 51
            KeyEvent.KEYCODE_PERIOD -> 52
            KeyEvent.KEYCODE_SLASH -> 53
            KeyEvent.KEYCODE_SHIFT_RIGHT -> 54
            KeyEvent.KEYCODE_NUMPAD_MULTIPLY -> 55
            KeyEvent.KEYCODE_ALT_LEFT -> 56
            KeyEvent.KEYCODE_SPACE -> 57
            KeyEvent.KEYCODE_CAPS_LOCK -> 58
            KeyEvent.KEYCODE_F1 -> 59
            KeyEvent.KEYCODE_F2 -> 60
            KeyEvent.KEYCODE_F3 -> 61
            KeyEvent.KEYCODE_F4 -> 62
            KeyEvent.KEYCODE_F5 -> 63
            KeyEvent.KEYCODE_F6 -> 64
            KeyEvent.KEYCODE_F7 -> 65
            KeyEvent.KEYCODE_F8 -> 66
            KeyEvent.KEYCODE_F9 -> 67
            KeyEvent.KEYCODE_F10 -> 68
            KeyEvent.KEYCODE_NUM_LOCK -> 69
            KeyEvent.KEYCODE_SCROLL_LOCK -> 70
            KeyEvent.KEYCODE_NUMPAD_7 -> 71
            KeyEvent.KEYCODE_NUMPAD_8 -> 72
            KeyEvent.KEYCODE_NUMPAD_9 -> 73
            KeyEvent.KEYCODE_NUMPAD_SUBTRACT -> 74
            KeyEvent.KEYCODE_NUMPAD_4 -> 75
            KeyEvent.KEYCODE_NUMPAD_5 -> 76
            KeyEvent.KEYCODE_NUMPAD_6 -> 77
            KeyEvent.KEYCODE_NUMPAD_ADD -> 78
            KeyEvent.KEYCODE_NUMPAD_1 -> 79
            KeyEvent.KEYCODE_NUMPAD_2 -> 80
            KeyEvent.KEYCODE_NUMPAD_3 -> 81
            KeyEvent.KEYCODE_NUMPAD_0 -> 82
            KeyEvent.KEYCODE_NUMPAD_DOT -> 83
            KeyEvent.KEYCODE_F11 -> 87
            KeyEvent.KEYCODE_F12 -> 88
            KeyEvent.KEYCODE_ZENKAKU_HANKAKU -> 85
            KeyEvent.KEYCODE_RO -> 89
            KeyEvent.KEYCODE_HENKAN -> 92
            KeyEvent.KEYCODE_KATAKANA_HIRAGANA -> 93
            KeyEvent.KEYCODE_MUHENKAN -> 94
            KeyEvent.KEYCODE_NUMPAD_ENTER -> 96
            KeyEvent.KEYCODE_CTRL_RIGHT -> 97
            KeyEvent.KEYCODE_NUMPAD_DIVIDE -> 98
            KeyEvent.KEYCODE_SYSRQ -> 99
            KeyEvent.KEYCODE_ALT_RIGHT -> 100
            KeyEvent.KEYCODE_MOVE_HOME -> 102
            KeyEvent.KEYCODE_DPAD_UP -> 103
            KeyEvent.KEYCODE_PAGE_UP -> 104
            KeyEvent.KEYCODE_DPAD_LEFT -> 105
            KeyEvent.KEYCODE_DPAD_RIGHT -> 106
            KeyEvent.KEYCODE_MOVE_END -> 107
            KeyEvent.KEYCODE_DPAD_DOWN -> 108
            KeyEvent.KEYCODE_PAGE_DOWN -> 109
            KeyEvent.KEYCODE_INSERT -> 110
            KeyEvent.KEYCODE_FORWARD_DEL -> 111
            KeyEvent.KEYCODE_VOLUME_MUTE -> 113
            KeyEvent.KEYCODE_VOLUME_DOWN -> 114
            KeyEvent.KEYCODE_VOLUME_UP -> 115
            KeyEvent.KEYCODE_POWER -> 116
            KeyEvent.KEYCODE_NUMPAD_EQUALS -> 117
            KeyEvent.KEYCODE_BREAK -> 119
            KeyEvent.KEYCODE_NUMPAD_COMMA -> 121
            KeyEvent.KEYCODE_KANA -> 122
            KeyEvent.KEYCODE_EISU -> 123
            KeyEvent.KEYCODE_YEN -> 124
            KeyEvent.KEYCODE_META_LEFT -> 125
            KeyEvent.KEYCODE_META_RIGHT -> 126
            KeyEvent.KEYCODE_COPY -> 133
            KeyEvent.KEYCODE_PASTE -> 135
            KeyEvent.KEYCODE_CUT -> 137
            KeyEvent.KEYCODE_MENU -> 139
            KeyEvent.KEYCODE_CALCULATOR -> 140
            KeyEvent.KEYCODE_SLEEP -> 142
            KeyEvent.KEYCODE_WAKEUP -> 143
            KeyEvent.KEYCODE_EXPLORER -> 150
            KeyEvent.KEYCODE_FORWARD -> 159
            KeyEvent.KEYCODE_MEDIA_EJECT -> 161
            KeyEvent.KEYCODE_MEDIA_NEXT -> 163
            KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE -> 164
            KeyEvent.KEYCODE_MEDIA_PREVIOUS -> 165
            KeyEvent.KEYCODE_MEDIA_STOP -> 166
            KeyEvent.KEYCODE_MEDIA_RECORD -> 167
            KeyEvent.KEYCODE_MEDIA_REWIND -> 168
            KeyEvent.KEYCODE_HOME -> 172
            KeyEvent.KEYCODE_REFRESH -> 173
            KeyEvent.KEYCODE_NUMPAD_LEFT_PAREN -> 179
            KeyEvent.KEYCODE_NUMPAD_RIGHT_PAREN -> 180
            KeyEvent.KEYCODE_F13 -> 183
            KeyEvent.KEYCODE_F14 -> 184
            KeyEvent.KEYCODE_F15 -> 185
            KeyEvent.KEYCODE_F16 -> 186
            KeyEvent.KEYCODE_F17 -> 187
            KeyEvent.KEYCODE_F18 -> 188
            KeyEvent.KEYCODE_F19 -> 189
            KeyEvent.KEYCODE_F20 -> 190
            KeyEvent.KEYCODE_F21 -> 191
            KeyEvent.KEYCODE_F22 -> 192
            KeyEvent.KEYCODE_F23 -> 193
            KeyEvent.KEYCODE_F24 -> 194
            KeyEvent.KEYCODE_MEDIA_PAUSE -> 201
            KeyEvent.KEYCODE_MEDIA_PLAY -> 207
            KeyEvent.KEYCODE_MEDIA_FAST_FORWARD -> 208
            KeyEvent.KEYCODE_PRINT -> 210
            KeyEvent.KEYCODE_SEARCH -> 217
            KeyEvent.KEYCODE_BRIGHTNESS_DOWN -> 224
            KeyEvent.KEYCODE_BRIGHTNESS_UP -> 225
            KeyEvent.KEYCODE_MUTE -> 248
            KeyEvent.KEYCODE_FUNCTION -> 464
            else -> 0
        }

    companion object {
        private const val TAG = "LocalLinuxHwcClient"
        private val EMPTY_INT_ARRAY = IntArray(0)

        private fun isLinuxModifierKey(linuxCode: Int): Boolean =
            when (linuxCode) {
                29, 97, // KEY_LEFTCTRL, KEY_RIGHTCTRL
                42, 54, // KEY_LEFTSHIFT, KEY_RIGHTSHIFT
                56, 100, // KEY_LEFTALT, KEY_RIGHTALT
                125, 126 -> true // KEY_LEFTMETA, KEY_RIGHTMETA
                else -> false
            }
        const val DEFAULT_WIDTH = 3048
        const val DEFAULT_HEIGHT = 2032
        private const val MIN_DESKTOP_WIDTH = 320
        private const val MIN_DESKTOP_HEIGHT = 200
        private const val MAX_DESKTOP_WIDTH = 4096
        private const val MAX_DESKTOP_HEIGHT = 4096
        private const val DISPLAY_RESIZE_DEBOUNCE_MS = 250L

        const val HOTKEY_OS_SWITCH_TO_ANDROID = 1
        const val HOTKEY_TOGGLE_KEY_LOCK = 2
        const val HOTKEY_TOGGLE_TOOLBAR = 3

        private const val TOUCH_DOWN = 0
        private const val TOUCH_MOVE = 1
        private const val TOUCH_UP = 2
        private const val TOUCH_CANCEL = 3
        private const val TOUCH_FRAME = 4

        private const val KIND_KEY = 1
        private const val KIND_ABS_MOTION = 2
        private const val KIND_BTN = 3
        private const val KIND_SCROLL = 4
        private const val KIND_REL_MOTION = 5

        private const val BTN_LEFT = 0x110
        private const val BTN_RIGHT = 0x111
        private const val BTN_MIDDLE = 0x112
        private const val BTN_SIDE = 0x113
        private const val BTN_EXTRA = 0x114

        private const val BIT_LEFT = 1 shl 0
        private const val BIT_RIGHT = 1 shl 1
        private const val BIT_MIDDLE = 1 shl 2
        private const val BIT_SIDE = 1 shl 3
        private const val BIT_EXTRA = 1 shl 4
        private const val SYSCTRL_APP_SOCK = "ipc/sysctrl_app.sock"
        private const val RPC_TIMEOUT_MS = 45_000
        private const val STOP_RPC_TIMEOUT_MS = 30_000
        private const val START_TTYD_RPC_TIMEOUT_MS = 15_000
        private const val STATUS_RPC_TIMEOUT_MS = 8_000
        private const val IME_RPC_TIMEOUT_MS = 2_500

        private fun callSysctrlRpc(
            context: Context,
            method: String,
            params: JSONObject?,
            timeoutMs: Int,
        ): Result<JSONObject?> {
            val sockFile = File(context.filesDir, SYSCTRL_APP_SOCK)
            if (!sockFile.exists()) {
                return Result.failure(IllegalStateException("sysctrl_app.sock unavailable"))
            }
            return try {
                LocalSocket(LocalSocket.SOCKET_STREAM).use { sock ->
                    sock.connect(
                        LocalSocketAddress(
                            sockFile.absolutePath,
                            LocalSocketAddress.Namespace.FILESYSTEM,
                        )
                    )
                    sock.soTimeout = timeoutMs
                    val reqObj = JSONObject().put("id", 1).put("method", method)
                    if (params != null) {
                        reqObj.put("params", params)
                    }
                    val req = reqObj.toString() + "\n"
                    val out = sock.outputStream
                    out.write(req.toByteArray(StandardCharsets.UTF_8))
                    out.flush()
                    val reader =
                        BufferedReader(
                            InputStreamReader(sock.inputStream, StandardCharsets.UTF_8)
                        )
                    val line =
                        reader.readLine()
                            ?: return Result.failure(
                                IllegalStateException("Empty response from sysctrl_app.sock")
                            )
                    val resp = JSONObject(line)
                    if (resp.optBoolean("ok", false)) {
                        Result.success(resp.optJSONObject("result"))
                    } else {
                        val errMsg =
                            when (val err = resp.opt("error")) {
                                is JSONObject -> err.optString("message", err.toString())
                                is String -> err
                                else -> line
                            }
                        Result.failure(
                            IllegalStateException(errMsg.ifEmpty { "$method failed" })
                        )
                    }
                }
            } catch (e: Exception) {
                Log.w(TAG, "$method RPC failed", e)
                Result.failure(e)
            }
        }

        fun restartDesktop(context: Context): Result<String> {
            return callSysctrlRpc(context, "restart_desktop", null, RPC_TIMEOUT_MS).map {
                it?.optString("output", it.optString("message", "")).orEmpty()
            }
        }

        fun stopLinux(context: Context): Result<String> {
            return callSysctrlRpc(context, "stop_linux", null, STOP_RPC_TIMEOUT_MS).map {
                it?.optString("output", it.optString("message", "")).orEmpty()
            }
        }

        fun startLinux(context: Context): Result<String> {
            return callSysctrlRpc(context, "start_linux", null, RPC_TIMEOUT_MS).map {
                it?.optString("output", it.optString("message", "")).orEmpty()
            }
        }

        fun startTtyd(context: Context): Result<String> {
            return callSysctrlRpc(context, "start_ttyd", null, START_TTYD_RPC_TIMEOUT_MS).map {
                it?.optString("output", it.optString("message", "")).orEmpty()
            }
        }

        fun getLinuxStatus(context: Context): Result<JSONObject> {
            return callSysctrlRpc(context, "linux_status", null, STATUS_RPC_TIMEOUT_MS).map { res ->
                res?.optJSONObject("status") ?: res ?: JSONObject()
            }
        }

        fun setShowImeWithHardKeyboard(context: Context, enabled: Boolean): Result<Unit> {
            return callSysctrlRpc(
                context,
                "set_ime_with_hard_keyboard",
                JSONObject().put("enabled", enabled),
                IME_RPC_TIMEOUT_MS,
            ).map {}
        }

        init {
            System.loadLibrary("linux_hwc_jni")
        }

        @JvmStatic
        private external fun nativeCreate(
            callbackObj: LocalLinuxHwcClient,
            displaySockPath: String,
            inputSockPath: String,
            width: Int,
            height: Int,
            refreshMhz: Int,
            scaleX1000: Int,
            allowFpsVote: Boolean,
        ): Long

        @JvmStatic
        private external fun nativeConfigureDisplay(
            handle: Long,
            width: Int,
            height: Int,
            refreshMhz: Int,
            scaleX1000: Int,
            allowFpsVote: Boolean,
        )

        @JvmStatic private external fun nativeIsInputGrabActive(handle: Long): Boolean

        @JvmStatic private external fun nativeStart(handle: Long)

        @JvmStatic private external fun nativeStop(handle: Long)

        @JvmStatic private external fun nativeDestroy(handle: Long)

        @JvmStatic
        private external fun nativeSetSurface(
            handle: Long,
            surface: Surface?,
            width: Int,
            height: Int,
        )

        @JvmStatic
        private external fun nativeUpdateSurfaceSize(handle: Long, width: Int, height: Int)

        @JvmStatic private external fun nativeSetVisible(handle: Long, visible: Boolean)

        @JvmStatic private external fun nativeWakeVsync(handle: Long)

        @JvmStatic
        private external fun nativeSetShortcutGrabEnabled(handle: Long, enabled: Boolean)

        @JvmStatic
        private external fun nativeSendTouchEvent(
            handle: Long,
            action: Int,
            pointerId: Int,
            xNorm: Float,
            yNorm: Float,
            timeNs: Long,
        ): Boolean

        @JvmStatic
        private external fun nativeSendClipboardSet(handle: Long, utf8Bytes: ByteArray): Boolean

        @JvmStatic
        private external fun nativeSendImeCommit(handle: Long, utf8Bytes: ByteArray): Boolean

        @JvmStatic
        private external fun nativeSendUnlockedKeyMouse(
            handle: Long,
            kind: Int,
            codeOrBtn: Int,
            state: Int,
            xNorm: Float,
            yNorm: Float,
            axisV: Float,
            axisH: Float,
        ): Boolean
    }
}
