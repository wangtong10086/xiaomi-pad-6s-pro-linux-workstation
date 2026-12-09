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

import android.app.AlertDialog
import android.app.PictureInPictureParams
import android.app.WindowConfiguration
import android.content.BroadcastReceiver
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
import android.content.res.Configuration
import android.graphics.Rect
import android.hardware.display.DisplayManager
import android.net.LocalSocket
import android.net.LocalSocketAddress
import android.os.Bundle
import android.os.FileObserver
import android.os.Handler
import android.os.Looper
import android.os.OutcomeReceiver
import android.os.SystemClock
import android.system.virtualmachine.VirtualMachine
import android.system.virtualmachine.VirtualMachineManager
import android.util.Log
import android.util.Rational
import android.view.Display
import android.view.InputDevice
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.LayoutInflater
import android.view.MotionEvent
import android.view.PointerIcon
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.Button
import android.widget.ImageButton
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.constraintlayout.widget.ConstraintLayout
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.core.view.isVisible
import com.android.virtualization.terminal.MainActivity.Companion.PREFIX
import com.android.virtualization.terminal.MainActivity.Companion.TAG
import com.google.android.material.button.MaterialButton
import java.io.File
import java.nio.charset.StandardCharsets
import java.util.concurrent.Executors
import kotlin.math.abs
import org.json.JSONObject

class DisplayActivity : BaseActivity() {
    private lateinit var displayRootLayout: ConstraintLayout
    private lateinit var mainView: DisplaySurfaceView
    private lateinit var cursorView: SurfaceView
    private lateinit var pipButton: Button
    private lateinit var fullscreenButton: MaterialButton
    private lateinit var keyboardButton: MaterialButton
    private lateinit var modifierKeysButton: MaterialButton
    private lateinit var modifierKeysContainer: ViewGroup
    private lateinit var mouseLockButton: MaterialButton
    private lateinit var restartDesktopButton: MaterialButton
    private lateinit var stopLinuxButton: MaterialButton
    private lateinit var shortcutLockButton: ImageButton
    private lateinit var lockStatusBanner: TextView
    private lateinit var linuxStartingOverlay: TextView
    private lateinit var displayFlow: androidx.constraintlayout.helper.widget.Flow
    private lateinit var displayProvider: DisplayProvider
    private lateinit var pictureInPictureParams: PictureInPictureParams

    private var modifierKeysView: View? = null
    private var manualPointerCapture = false
    private var isRestartingDesktop = false
    private var isStoppingLinux = false
    private var isStartingLinux = false
    private val rpcExecutor = Executors.newSingleThreadExecutor()
    private var debianVm: VirtualMachine? = null
    private var localDisplayClient: LocalLinuxDisplayClient? = null
    private var localHwcClient: LocalLinuxHwcClient? = null
    private var ipcFileObserver: FileObserver? = null
    private val linuxStoppedReceiver =
        object : BroadcastReceiver() {
            override fun onReceive(context: Context?, intent: Intent?) {
                if (isFinishing || isDestroyed) return
                val selfInitiated = isStoppingLinux
                isStoppingLinux = true
                releaseAllLinuxKeys()
                stopDisplayClient()
                if (!selfInitiated) {
                    Toast.makeText(
                        this@DisplayActivity,
                        R.string.stop_linux_success,
                        Toast.LENGTH_SHORT,
                    ).show()
                }
                finishAndRemoveTask()
            }
        }

    private var isShortcutLocked = true
    private var userExplicitlyUnlocked = false
    private var isToolbarVisible = false
    private var isFullscreenMode = true
    private var isActivityResumed = false
    private var isTopResumed = false
    private var windowHasFocus = false
    private var enteredWindowFullscreenViaApi = false
    private var fullscreenRequestPending = false
    private var fullscreenRetryCount = 0
    private var suppressPipOnUserLeave = false
    private var switchingToAndroid = false
    private var lastAppliedWmTitle: String? = null
    private var lastReportedLinuxForeground: Boolean? = null
    private var lastReportedLinuxDisplayId: Int? = null
    private val consumedLocalHotkeyKeys = HashSet<Int>()
    private val interceptedLinuxOsdKeys = HashSet<Int>()

    private val mainHandler = Handler(Looper.getMainLooper())
    private val hideBannerRunnable = Runnable { lockStatusBanner.visibility = View.GONE }
    private val clearSuppressPipRunnable = Runnable { suppressPipOnUserLeave = false }
    private val clearSwitchingToAndroidRunnable = Runnable {
        switchingToAndroid = false
        updateDisplayRefreshRateLock()
    }
    private val retryFullscreenRunnable = Runnable { ensureWindowFullscreenMode() }
    private val deferredFocusLossForegroundRunnable = Runnable {
        if (isDestroyed || windowHasFocus) {
            return@Runnable
        }
        if (isInPictureInPictureMode || switchingToAndroid || isStoppingLinux || isFinishing) {
            notifyLinuxForeground(false, force = true, explicitLeave = true)
            return@Runnable
        }
        // In external_only (internal Display 0 OFF while DisplayActivity remains resumed on the
        // active external display), WindowManager can transiently move Display 0 to top on
        // background key/transition events. Never drop Linux foreground while DisplayActivity
        // stays visibly resumed on the active external display.
        if (isResumedOnActiveExternalDisplay() && isInternalDisplayOff()) {
            notifyLinuxForeground(true, force = true)
            return@Runnable
        }
        notifyLinuxForeground(false, explicitLeave = false)
    }

    private var displayManager: DisplayManager? = null
    private val displayListener =
        object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) {}

            override fun onDisplayRemoved(displayId: Int) {}

            override fun onDisplayChanged(displayId: Int) {
                if (isDestroyed) return
                val currentDisplayId = currentActiveDisplayId()
                val onExternal = currentDisplayId != Display.DEFAULT_DISPLAY
                if (displayId == currentDisplayId) {
                    applySystemBarVisibility()
                    localHwcClient?.refreshDisplayConfig()
                }
                if (
                    (displayId == currentDisplayId ||
                        (onExternal && displayId == Display.DEFAULT_DISPLAY)) &&
                        isActivityResumed &&
                        !switchingToAndroid &&
                        !isInPictureInPictureMode &&
                        !isStoppingLinux &&
                        (windowHasFocus || isResumedOnActiveExternalDisplay())
                ) {
                    cancelDeferredFocusLossForeground()
                    notifyLinuxForeground(true, force = onExternal)
                }
            }
        }

    private var clipboardManager: ClipboardManager? = null
    private val primaryClipListener =
        ClipboardManager.OnPrimaryClipChangedListener { syncAndroidClipboardToLinux() }
    private var lastClipboardFromLinux: String? = null
    private var lastClipboardFromLinuxTimeMs: Long = 0L
    private var lastSentClipboardToLinux: String? = null

    private val decorAttachListener =
        object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) {
                syncWindowTitle()
                updateDisplayRefreshRateLock()
                applyPointerSuppression()
            }

            override fun onViewDetachedFromWindow(v: View) {}
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_display)
        initializeViews()
        window.decorView.addOnAttachStateChangeListener(decorAttachListener)

        clipboardManager = getSystemService(ClipboardManager::class.java)
        clipboardManager?.addPrimaryClipChangedListener(primaryClipListener)
        displayManager = getSystemService(DisplayManager::class.java)
        displayManager?.registerDisplayListener(displayListener, mainHandler)
        registerReceiver(
            linuxStoppedReceiver,
            IntentFilter(VmLauncherService.ACTION_LINUX_STOPPED),
            Context.RECEIVER_NOT_EXPORTED,
        )

        if (java.io.File("/dev/kvm").exists()) {
            try {
                val vmm = applicationContext.getSystemService(VirtualMachineManager::class.java)
                debianVm = vmm?.get("debian")
            } catch (e: Exception) {
                Log.w(TAG, "VM lookup skipped, using local Linux display", e)
            }
        }
        val vm = debianVm
        if (vm != null) {
            setupDisplayAndInput(vm)
        } else {
            setupLocalDisplayAndInput()
        }
        setupUI()
        updateSoftInputPolicy()
        applyInitialEntryState()
        handleSwitchIntent(intent, isNewIntent = false)
    }

    override fun onStart() {
        super.onStart()
        if (!switchingToAndroid && !isInPictureInPictureMode && !userExplicitlyUnlocked) {
            isShortcutLocked = true
            updateShortcutLockButtonUi()
        }
        if (debianVm == null && !isStoppingLinux) {
            startIpcObserver()
            if (java.io.File(filesDir, "ipc/display.sock").exists()) {
                VmLauncherService.ensureLocalAudio(this)
                startDisplayClient()
            } else if (!isStartingLinux && !isRestartingDesktop) {
                startLinuxDesktopOnDemand()
            }
        } else {
            startDisplayClient()
        }
        syncWindowTitle()
        applyPointerSuppression()
        updateDisplayRefreshRateLock()
        if (!switchingToAndroid && !isStoppingLinux) {
            cancelDeferredFocusLossForeground()
            notifyLinuxForeground(true, force = currentActiveDisplayId() != Display.DEFAULT_DISPLAY)
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        switchingToAndroid = false
        if (debianVm == null && !isStoppingLinux && !java.io.File(filesDir, "ipc/display.sock").exists()) {
            if (!isStartingLinux && !isRestartingDesktop) {
                startLinuxDesktopOnDemand()
            }
        } else {
            startDisplayClient()
        }
        handleSwitchIntent(intent, isNewIntent = true)
        mainView.requestFocus()
        updateSoftInputPolicy()
        localHwcClient?.refreshDisplayConfig()
        updateDisplayRefreshRateLock()
        if (!switchingToAndroid && !isInPictureInPictureMode && !isStoppingLinux) {
            cancelDeferredFocusLossForeground()
            notifyLinuxForeground(true, force = currentActiveDisplayId() != Display.DEFAULT_DISPLAY)
        }
    }

    override fun onResume() {
        super.onResume()
        isActivityResumed = true
        updateSoftInputPolicy()
        if (!switchingToAndroid) {
            cancelDeferredFocusLossForeground()
            if (debianVm != null || java.io.File(filesDir, "ipc/display.sock").exists()) {
                startDisplayClient()
            }
            if (isFullscreenMode && !isInPictureInPictureMode) {
                makeFullscreen()
            } else {
                applySystemBarVisibility()
            }
            syncWindowTitle()
            mainView.requestFocus()
            applyPointerSuppression()
            localHwcClient?.refreshDisplayConfig()
            notifyLinuxForeground(true, force = true)
        }
        updateDisplayRefreshRateLock()
    }

    override fun onTopResumedActivityChanged(isTopResumedActivity: Boolean) {
        super.onTopResumedActivityChanged(isTopResumedActivity)
        isTopResumed = isTopResumedActivity
        if (isTopResumedActivity && !switchingToAndroid && !isInPictureInPictureMode) {
            cancelDeferredFocusLossForeground()
            if (isFullscreenMode) {
                ensureWindowFullscreenMode()
                applySystemBarVisibility()
            }
            syncWindowTitle()
            applyPointerSuppression()
            if (isActivityResumed && !isStoppingLinux) {
                notifyLinuxForeground(true, force = currentActiveDisplayId() != Display.DEFAULT_DISPLAY)
            }
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        updateSoftInputPolicy()
        applySystemBarVisibility()
        if (isFullscreenMode && !isInPictureInPictureMode && isWindowInFreeformMode()) {
            ensureWindowFullscreenMode()
        } else if (!isWindowInFreeformMode()) {
            fullscreenRetryCount = 0
        }
        localHwcClient?.refreshDisplayConfig()
        syncWindowTitle()
        applyPointerSuppression()
        if (
            isActivityResumed &&
                !switchingToAndroid &&
                !isInPictureInPictureMode &&
                !isStoppingLinux &&
                (windowHasFocus || isResumedOnActiveExternalDisplay())
        ) {
            cancelDeferredFocusLossForeground()
            notifyLinuxForeground(true, force = currentActiveDisplayId() != Display.DEFAULT_DISPLAY)
        }
    }

    override fun onMultiWindowModeChanged(isInMultiWindowMode: Boolean, newConfig: Configuration) {
        super.onMultiWindowModeChanged(isInMultiWindowMode, newConfig)
        applySystemBarVisibility()
        if (
            isInMultiWindowMode &&
                isFullscreenMode &&
                !isInPictureInPictureMode &&
                isWindowInFreeformMode()
        ) {
            ensureWindowFullscreenMode()
        } else if (!isInMultiWindowMode) {
            fullscreenRetryCount = 0
        }
        localHwcClient?.refreshDisplayConfig()
        syncWindowTitle()
        applyPointerSuppression()
        if (
            isActivityResumed &&
                !switchingToAndroid &&
                !isInPictureInPictureMode &&
                !isStoppingLinux &&
                (windowHasFocus || isResumedOnActiveExternalDisplay())
        ) {
            cancelDeferredFocusLossForeground()
            notifyLinuxForeground(true, force = currentActiveDisplayId() != Display.DEFAULT_DISPLAY)
        }
    }

    override fun onPause() {
        isActivityResumed = false
        isTopResumed = false
        if (::mainView.isInitialized && mainView.softImeRequested) {
            mainView.softImeRequested = false
        }
        updateDisplayRefreshRateLock()
        super.onPause()
    }

    override fun onStop() {
        isActivityResumed = false
        isTopResumed = false
        switchingToAndroid = false
        fullscreenRequestPending = false
        fullscreenRetryCount = 0
        mainHandler.removeCallbacks(retryFullscreenRunnable)
        cancelDeferredFocusLossForeground()
        updateDisplayRefreshRateLock()
        notifyLinuxForeground(false, force = true, explicitLeave = true)
        stopIpcObserver()
        releaseAllLinuxKeys()
        stopDisplayClient()
        super.onStop()
    }

    override fun onDestroy() {
        mainHandler.removeCallbacks(hideBannerRunnable)
        mainHandler.removeCallbacks(clearSuppressPipRunnable)
        mainHandler.removeCallbacks(clearSwitchingToAndroidRunnable)
        mainHandler.removeCallbacks(retryFullscreenRunnable)
        cancelDeferredFocusLossForeground()
        displayManager?.unregisterDisplayListener(displayListener)
        displayManager = null
        stopIpcObserver()
        try {
            unregisterReceiver(linuxStoppedReceiver)
        } catch (_: IllegalArgumentException) {}
        notifyLinuxForeground(false, force = true, explicitLeave = true)
        rpcExecutor.shutdown()
        clipboardManager?.removePrimaryClipChangedListener(primaryClipListener)
        window.decorView.removeOnAttachStateChangeListener(decorAttachListener)
        releaseAllLinuxKeys()
        mainView.hwcClient = null
        mainView.displayClient = null
        localHwcClient?.destroy()
        localHwcClient = null
        localDisplayClient?.destroy()
        localDisplayClient = null
        super.onDestroy()
    }

    override fun onUserLeaveHint() {
        super.onUserLeaveHint()
        if (suppressPipOnUserLeave) {
            suppressPipOnUserLeave = false
            return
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
        return dev == null || dev.isVirtual
    }

    private fun isLinuxOsdControlKey(keyCode: Int): Boolean =
        when (keyCode) {
            KeyEvent.KEYCODE_VOLUME_UP,
            KeyEvent.KEYCODE_VOLUME_DOWN,
            KeyEvent.KEYCODE_VOLUME_MUTE,
            KeyEvent.KEYCODE_BRIGHTNESS_UP,
            KeyEvent.KEYCODE_BRIGHTNESS_DOWN -> true
            else -> false
        }

    private fun handleLinuxVolumeBrightnessKey(event: KeyEvent): Boolean {
        if (debianVm != null || isInPictureInPictureMode || switchingToAndroid || isStoppingLinux) {
            return false
        }
        val keyCode = event.keyCode
        if (!isLinuxOsdControlKey(keyCode)) {
            return false
        }
        val nonShiftMod =
            event.isCtrlPressed ||
                event.isAltPressed ||
                event.isMetaPressed
        val shiftOnlyFine =
            event.isShiftPressed &&
                !nonShiftMod &&
                (keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
                    keyCode == KeyEvent.KEYCODE_VOLUME_DOWN ||
                    keyCode == KeyEvent.KEYCODE_BRIGHTNESS_UP ||
                    keyCode == KeyEvent.KEYCODE_BRIGHTNESS_DOWN)
        val blockMod = nonShiftMod || (event.isShiftPressed && !shiftOnlyFine)
        if (event.action == KeyEvent.ACTION_DOWN) {
            if (blockMod) {
                return false
            }
            interceptedLinuxOsdKeys.add(keyCode)
            localHwcClient?.sendKeyEvent(event)
            localDisplayClient?.sendKeyEvent(event)
            return true
        }
        if (event.action == KeyEvent.ACTION_UP) {
            val wasIntercepted = interceptedLinuxOsdKeys.remove(keyCode)
            if (wasIntercepted || !blockMod) {
                localHwcClient?.sendKeyEvent(event)
                localDisplayClient?.sendKeyEvent(event)
                return true
            }
        }
        return false
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (handleLocalHotkey(event)) {
            return true
        }
        if (handleLinuxVolumeBrightnessKey(event)) {
            return true
        }
        if (
            event.keyCode == KeyEvent.KEYCODE_ESCAPE ||
                event.scanCode == 1 ||
                (event.scanCode == 158 && event.isFromSource(InputDevice.SOURCE_KEYBOARD))
        ) {
            val nativeGrabOwnsKey =
                (localHwcClient?.isNativeInputGrabActive() ?: isShortcutLocked) &&
                    !isInPictureInPictureMode
            val allowForward = !nativeGrabOwnsKey || isSoftImeKeyEvent(event)
            if (allowForward) {
                localHwcClient?.sendKeyEvent(event)
                localDisplayClient?.sendKeyEvent(event)
                if (event.action == KeyEvent.ACTION_DOWN || event.action == KeyEvent.ACTION_UP) {
                    debianVm?.sendKeyEvent(0x01.toShort(), event.action == KeyEvent.ACTION_DOWN)
                }
            }
            return true
        }
        if (
            !isToolbarVisible &&
                event.action == KeyEvent.ACTION_DOWN &&
                !event.isSystem &&
                currentFocus !== mainView
        ) {
            mainView.requestFocus()
        }
        return super.dispatchKeyEvent(event)
    }

    private fun startDisplayClient() {
        localHwcClient?.start()
        localDisplayClient?.start()
    }

    private fun stopDisplayClient() {
        localHwcClient?.stop()
        localDisplayClient?.stop()
    }

    private fun releaseAllLinuxKeys() {
        interceptedLinuxOsdKeys.clear()
        localHwcClient?.releaseAllKeys()
        localDisplayClient?.releaseAllKeys()
    }

    private fun handleNativeHwcHotkey(hotkeyId: Int) {
        when (hotkeyId) {
            LocalLinuxHwcClient.HOTKEY_OS_SWITCH_TO_ANDROID -> switchToAndroid()
            LocalLinuxHwcClient.HOTKEY_TOGGLE_KEY_LOCK -> toggleShortcutLock(showBanner = true)
            LocalLinuxHwcClient.HOTKEY_TOGGLE_TOOLBAR -> toggleToolbarAndFullscreen()
        }
    }

    private fun setupLocalDisplayAndInput(forceHwc: Boolean = true) {
        cursorView.visibility = View.GONE
        val displaySockExists = java.io.File(filesDir, "ipc/display.sock").exists()
        val useHwc = forceHwc || displaySockExists
        (mainView.layoutParams as ConstraintLayout.LayoutParams).dimensionRatio = null
        mainView.onLocalHotkey = { event -> handleLocalHotkey(event) }
        mainView.onLinuxOsdKey = { event -> handleLinuxVolumeBrightnessKey(event) }
        if (useHwc) {
            val hwcClient =
                LocalLinuxHwcClient(
                    surfaceView = mainView,
                    onServerCutText = { text -> handleLinuxCutText(text) },
                    onHotkey = { hotkeyId -> handleNativeHwcHotkey(hotkeyId) },
                    onConnected = {
                        if (!isDestroyed) {
                            linuxStartingOverlay.visibility = View.GONE
                            syncWindowTitle()
                            applyPointerSuppression()
                            syncAndroidClipboardToLinux()
                            if (isActivityResumed && !switchingToAndroid && !isStoppingLinux) {
                                cancelDeferredFocusLossForeground()
                                notifyLinuxForeground(true, force = true)
                            }
                        }
                    },
                    onDesktopSizeChanged = { w, h ->
                        if (!isDestroyed && !isInPictureInPictureMode) {
                            updatePictureInPictureParamsForSize(w, h)
                        }
                    },
                    onInputGrabChanged = {
                        if (!isDestroyed) {
                            applyPointerSuppression()
                        }
                    },
                )
            localHwcClient = hwcClient
            mainView.hwcClient = hwcClient
            hwcClient.setInPictureInPicture(isInPictureInPictureMode)
            val initW = hwcClient.currentDesktopWidth
            val initH = hwcClient.currentDesktopHeight
            updatePictureInPictureParamsForSize(initW, initH)
            mainView.post {
                if (!isDestroyed && !isInPictureInPictureMode) {
                    updatePictureInPictureParamsForSize(
                        hwcClient.currentDesktopWidth,
                        hwcClient.currentDesktopHeight,
                    )
                }
            }
            syncWindowTitle()
            if (displaySockExists) {
                hwcClient.start()
                VmLauncherService.ensureLocalAudio(this)
            }
        } else {
            val width = LocalLinuxDisplayClient.DEFAULT_WIDTH
            val height = LocalLinuxDisplayClient.DEFAULT_HEIGHT
            updatePictureInPictureParamsForSize(width, height)
            mainView.post {
                if (!isDestroyed && !isInPictureInPictureMode) {
                    updatePictureInPictureParamsForSize(width, height)
                }
            }
            val client =
                LocalLinuxDisplayClient(
                    surfaceView = mainView,
                    onServerCutText = { text -> handleLinuxCutText(text) },
                    onDesktopSizeChanged = { w, h ->
                        if (!isInPictureInPictureMode) {
                            updatePictureInPictureParamsForSize(w, h)
                        }
                    },
                    onConnected = { syncAndroidClipboardToLinux() },
                )
            localDisplayClient = client
            mainView.displayClient = client
            client.start()
            VmLauncherService.ensureLocalAudio(this)
        }
    }

    private fun setupDisplayAndInput(vm: VirtualMachine) {
        val width = vm.config.customImageConfig?.displayConfig!!.width
        val height = vm.config.customImageConfig?.displayConfig!!.height
        val ratio = Rational(width, height)
        displayProvider = DisplayProvider(mainView, cursorView, width, height)
        InputForwarder(this, vm, mainView, mainView, mainView)
        (mainView.layoutParams as ConstraintLayout.LayoutParams).dimensionRatio =
            ratio.toFloat().toString()
        mainView.onLocalHotkey = { event -> handleLocalHotkey(event) }
        mainView.onLinuxOsdKey = { event -> handleLinuxVolumeBrightnessKey(event) }
        mainView.shortcutLockActive = isShortcutLocked
        mainView.post {
            val sourceRectHint = Rect()
            mainView.getGlobalVisibleRect(sourceRectHint)
            pictureInPictureParams =
                PictureInPictureParams.Builder()
                    .setAspectRatio(ratio)
                    .setSourceRectHint(sourceRectHint)
                    .setAutoEnterEnabled(false)
                    .build()
            setPictureInPictureParams(pictureInPictureParams)
        }
    }

    private fun updatePictureInPictureParamsForSize(width: Int, height: Int) {
        if (width <= 0 || height <= 0) return
        var ratio = Rational(width, height)
        val numericRatio = ratio.toFloat()
        if (numericRatio < 0.45f) {
            ratio = Rational(45, 100)
        } else if (numericRatio > 2.35f) {
            ratio = Rational(235, 100)
        }
        val builder =
            PictureInPictureParams.Builder()
                .setAspectRatio(ratio)
                .setAutoEnterEnabled(false)
        val sourceRectHint = Rect()
        if (mainView.getGlobalVisibleRect(sourceRectHint) && !sourceRectHint.isEmpty) {
            builder.setSourceRectHint(sourceRectHint)
        }
        pictureInPictureParams = builder.build()
        setPictureInPictureParams(pictureInPictureParams)
    }

    private fun initializeViews() {
        displayRootLayout = findViewById(R.id.display_constraint_layout)
        mainView = findViewById(R.id.surface_view)
        cursorView = findViewById(R.id.cursor_surface_view)
        pipButton = findViewById(R.id.pip_button)
        fullscreenButton = findViewById(R.id.fullscreen_button)
        keyboardButton = findViewById(R.id.keyboard_button)
        modifierKeysButton = findViewById(R.id.modifier_keys_button)
        modifierKeysContainer = findViewById(R.id.display_activity_modifier_keys_container)
        mouseLockButton = findViewById(R.id.mouse_lock_button)
        restartDesktopButton = findViewById(R.id.restart_desktop_button)
        stopLinuxButton = findViewById(R.id.stop_linux_button)
        shortcutLockButton = findViewById(R.id.shortcut_lock_button)
        lockStatusBanner = findViewById(R.id.lock_status_banner)
        linuxStartingOverlay = findViewById(R.id.linux_starting_overlay)
        displayFlow = findViewById(R.id.display_flow)
        ViewCompat.setOnApplyWindowInsetsListener(displayRootLayout) { v, insets ->
            applyRootInsets(v, insets)
            insets
        }
        // Deliver touch, stylus, and unlocked pointer events immediately instead of batching
        // to Choreographer VSync boundaries.
        mainView.requestUnbufferedDispatch(InputDevice.SOURCE_ANY)
        applyPointerSuppression()
    }

    private fun currentActiveDisplayId(): Int =
        display?.displayId ?: window?.decorView?.display?.displayId ?: Display.DEFAULT_DISPLAY

    private fun isResumedOnActiveExternalDisplay(): Boolean {
        if (!isActivityResumed || isInPictureInPictureMode || switchingToAndroid || isStoppingLinux || isDestroyed) {
            return false
        }
        val activeDisp = display ?: window?.decorView?.display ?: return false
        if (activeDisp.displayId == Display.DEFAULT_DISPLAY) {
            return false
        }
        return activeDisp.state != Display.STATE_OFF
    }

    private fun isInternalDisplayOff(): Boolean {
        val defaultDisp = displayManager?.getDisplay(Display.DEFAULT_DISPLAY) ?: return false
        return defaultDisp.state == Display.STATE_OFF
    }

    private fun cancelDeferredFocusLossForeground() {
        mainHandler.removeCallbacks(deferredFocusLossForegroundRunnable)
    }

    private fun scheduleDeferredFocusLossForeground() {
        mainHandler.removeCallbacks(deferredFocusLossForegroundRunnable)
        mainHandler.postDelayed(deferredFocusLossForegroundRunnable, FOCUS_LOSS_FG_DEBOUNCE_MS)
    }

    private fun notifyLinuxForeground(
        foreground: Boolean,
        force: Boolean = false,
        explicitLeave: Boolean = false,
    ) {
        if (debianVm != null || rpcExecutor.isShutdown) return
        val activeDisplayId = if (foreground) currentActiveDisplayId() else -1
        if (
            !force &&
                lastReportedLinuxForeground == foreground &&
                lastReportedLinuxDisplayId == activeDisplayId
        ) {
            return
        }
        lastReportedLinuxForeground = foreground
        lastReportedLinuxDisplayId = activeDisplayId
        val appCtx = applicationContext
        rpcExecutor.execute {
            val sockFile = File(appCtx.filesDir, "ipc/sysctrl_app.sock")
            if (!sockFile.exists()) return@execute
            try {
                LocalSocket(LocalSocket.SOCKET_STREAM).use { sock ->
                    sock.connect(
                        LocalSocketAddress(
                            sockFile.absolutePath,
                            LocalSocketAddress.Namespace.FILESYSTEM,
                        )
                    )
                    sock.soTimeout = 400
                    val params =
                        JSONObject()
                            .put("foreground", foreground)
                            .put("displayId", activeDisplayId)
                            .put("explicitLeave", explicitLeave)
                    val req =
                        JSONObject()
                            .put("id", 1)
                            .put("method", "set_linux_foreground")
                            .put("params", params)
                            .put("quiet", true)
                            .toString() + "\n"
                    val out = sock.outputStream
                    out.write(req.toByteArray(StandardCharsets.UTF_8))
                    out.flush()
                    // Drain single-line ACK if peer sends one to avoid EPIPE noise.
                    sock.inputStream.read()
                }
            } catch (_: Exception) {
                // Best-effort scheduler/OSD hint; ignore if helper is restarting or older.
            }
        }
    }

    private fun isPortraitOnlyDevice(): Boolean {
        val maxBounds = windowManager.maximumWindowMetrics.bounds
        val minPx = minOf(maxBounds.width(), maxBounds.height())
        val swDp = minPx / resources.displayMetrics.density
        return swDp < 600f && resources.configuration.keyboard != Configuration.KEYBOARD_QWERTY
    }

    private fun setupUI() {
        setupButtons()
        setupModifierKeys()
        setupBackCallback()
        requestedOrientation =
            if (isPortraitOnlyDevice()) {
                ActivityInfo.SCREEN_ORIENTATION_LOCKED
            } else {
                ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
            }
    }

    private fun applyInitialEntryState() {
        isShortcutLocked = true
        userExplicitlyUnlocked = false
        mainView.shortcutLockActive = true
        setToolbarVisible(false)
        makeFullscreen()
        updateShortcutLockButtonUi()
        syncWindowTitle()
        applyPointerSuppression()
    }

    private fun handleSwitchIntent(intent: Intent?, isNewIntent: Boolean) {
        if (intent == null) {
            if (!isNewIntent) {
                showLockStatusBanner(isShortcutLocked)
            }
            return
        }
        when {
            intent.getBooleanExtra(EXTRA_SWITCH_TO_LINUX, false) -> switchToLinux()
            intent.getBooleanExtra(EXTRA_SWITCH_TO_ANDROID, false) -> switchToAndroid()
            intent.getBooleanExtra(EXTRA_TOGGLE_OS_SWITCH, false) -> {
                if (isInPictureInPictureMode) {
                    switchToLinux()
                } else {
                    switchToAndroid()
                }
            }
            isNewIntent -> {
                if (!userExplicitlyUnlocked && !isInPictureInPictureMode) {
                    isShortcutLocked = true
                    mainView.shortcutLockActive = true
                }
                setToolbarVisible(false)
                makeFullscreen()
                updateShortcutLockButtonUi()
                syncWindowTitle()
            }
            else -> {
                showLockStatusBanner(isShortcutLocked)
            }
        }
    }

    private fun switchToLinux() {
        mainHandler.removeCallbacks(clearSwitchingToAndroidRunnable)
        switchingToAndroid = false
        userExplicitlyUnlocked = false
        isShortcutLocked = true
        mainView.shortcutLockActive = true
        setToolbarVisible(false)
        makeFullscreen()
        updateShortcutLockButtonUi()
        syncWindowTitle()
        showLockStatusBanner(locked = true)
        mainView.requestFocus()
        applyPointerSuppression()
        updateDisplayRefreshRateLock()
        cancelDeferredFocusLossForeground()
        notifyLinuxForeground(true, force = true)
    }

    private fun switchToAndroid() {
        switchingToAndroid = true
        mainHandler.removeCallbacks(clearSwitchingToAndroidRunnable)
        mainHandler.postDelayed(clearSwitchingToAndroidRunnable, 1500L)
        updateDisplayRefreshRateLock()
        cancelDeferredFocusLossForeground()
        notifyLinuxForeground(false, force = true, explicitLeave = true)
        isShortcutLocked = false
        mainView.shortcutLockActive = false
        releaseAllLinuxKeys()
        hideLockStatusBanner()
        updateShortcutLockButtonUi()
        syncWindowTitle()
        applyPointerSuppression()
        suppressPipOnUserLeave = true
        mainHandler.removeCallbacks(clearSuppressPipRunnable)
        mainHandler.postDelayed(clearSuppressPipRunnable, 1000L)
        moveTaskToBack(true)
    }

    private fun setupBackCallback() {
        val callback =
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (isShortcutLocked) {
                        return
                    }
                    if (isToolbarVisible) {
                        setToolbarVisible(false)
                        makeFullscreen()
                    } else if (!isFullscreen()) {
                        finish()
                    } else {
                        exitFullscreen()
                    }
                }
            }
        onBackPressedDispatcher.addCallback(callback)
    }

    private fun setupButtons() {
        pipButton.setOnClickListener {
            releaseAllLinuxKeys()
            enterPictureInPictureMode(pictureInPictureParams)
        }

        fullscreenButton.setOnClickListener {
            if (isFullscreenMode) {
                setToolbarVisible(true)
                exitFullscreen()
            } else {
                setToolbarVisible(false)
                makeFullscreen()
            }
        }

        keyboardButton.setOnClickListener { showSoftKeyboard() }

        mouseLockButton.setOnClickListener {
            manualPointerCapture = !manualPointerCapture
            applyPointerSuppression()
        }

        restartDesktopButton.setOnClickListener { triggerRestartDesktop() }

        stopLinuxButton.setOnClickListener { confirmStopLinux() }

        shortcutLockButton.setOnClickListener { toggleShortcutLock(showBanner = true) }
    }

    private fun handleLocalHotkey(event: KeyEvent): Boolean {
        val keyCode = event.keyCode
        val isCtrlAltOnly =
            event.isCtrlPressed &&
                event.isAltPressed &&
                !event.isMetaPressed &&
                !event.isShiftPressed
        if (
            event.action == KeyEvent.ACTION_DOWN &&
                isCtrlAltOnly &&
                (keyCode == KeyEvent.KEYCODE_G || keyCode == KeyEvent.KEYCODE_F)
        ) {
            if (event.repeatCount == 0) {
                consumedLocalHotkeyKeys.add(keyCode)
                releaseAllLinuxKeys()
                when (keyCode) {
                    KeyEvent.KEYCODE_G -> toggleShortcutLock(showBanner = true)
                    KeyEvent.KEYCODE_F -> toggleToolbarAndFullscreen()
                }
            }
            return true
        }
        if (event.action == KeyEvent.ACTION_UP && consumedLocalHotkeyKeys.remove(keyCode)) {
            return true
        }
        return false
    }

    private fun toggleShortcutLock(showBanner: Boolean) {
        releaseAllLinuxKeys()
        isShortcutLocked = !isShortcutLocked
        userExplicitlyUnlocked = !isShortcutLocked
        mainView.shortcutLockActive = isShortcutLocked && !isInPictureInPictureMode
        updateShortcutLockButtonUi()
        syncWindowTitle()
        applyPointerSuppression()
        if (showBanner) {
            showLockStatusBanner(isShortcutLocked)
        }
    }

    private fun toggleToolbarAndFullscreen() {
        if (isInPictureInPictureMode) return
        val nextShowToolbar = !isToolbarVisible
        setToolbarVisible(nextShowToolbar)
        if (nextShowToolbar) {
            exitFullscreen()
        } else {
            makeFullscreen()
        }
        mainView.requestFocus()
    }

    private fun setToolbarVisible(visible: Boolean) {
        val wasVisible = isToolbarVisible
        isToolbarVisible = visible
        val vis = if (visible) View.VISIBLE else View.GONE
        displayFlow.visibility = vis
        fullscreenButton.visibility = vis
        keyboardButton.visibility = vis
        modifierKeysButton.visibility = vis
        pipButton.visibility = vis
        mouseLockButton.visibility = vis
        restartDesktopButton.visibility = if (visible && debianVm == null) View.VISIBLE else View.GONE
        stopLinuxButton.visibility = if (visible && debianVm == null) View.VISIBLE else View.GONE
        shortcutLockButton.visibility = vis
        if (visible && !wasVisible) {
            releaseAllLinuxKeys()
        }
        if (!visible) {
            modifierKeysView?.isVisible = false
            modifierKeysContainer.visibility = View.GONE
            if (::mainView.isInitialized && mainView.softImeRequested && hasHardwareQwertyKeyboard()) {
                mainView.softImeRequested = false
                updateSoftInputPolicy()
                getSystemService(InputMethodManager::class.java)?.restartInput(mainView)
            }
        }
        applySystemBarVisibility()
        syncWindowTitle()
        applyPointerSuppression()
    }

    private fun updateShortcutLockButtonUi() {
        shortcutLockButton.alpha = if (isShortcutLocked) 1.0f else 0.5f
        shortcutLockButton.isSelected = isShortcutLocked
    }

    private fun showLockStatusBanner(locked: Boolean) {
        if (isInPictureInPictureMode) return
        lockStatusBanner.text =
            if (locked) {
                "Linux 快捷键已锁定 (Ctrl+Alt+G 解锁 | Win+` 切回安卓)"
            } else {
                "快捷键已解锁 (Ctrl+Alt+G 锁定)"
            }
        lockStatusBanner.visibility = View.VISIBLE
        mainHandler.removeCallbacks(hideBannerRunnable)
        mainHandler.postDelayed(hideBannerRunnable, LOCK_BANNER_TIMEOUT_MS)
    }

    private fun hideLockStatusBanner() {
        mainHandler.removeCallbacks(hideBannerRunnable)
        lockStatusBanner.visibility = View.GONE
    }

    private fun shouldLockHardwareInput(): Boolean =
        isShortcutLocked &&
            windowHasFocus &&
            !isInPictureInPictureMode &&
            !isToolbarVisible &&
            !isStartingLinux &&
            !isRestartingDesktop &&
            !isStoppingLinux &&
            !switchingToAndroid

    private fun syncWindowTitle() {
        val shouldLock = shouldLockHardwareInput()
        if (::mainView.isInitialized) {
            mainView.shortcutLockActive = shouldLock
        }
        localHwcClient?.setShortcutGrabEnabled(shouldLock)
        val targetTitle =
            if (shouldLock) {
                "$BASE_WINDOW_TITLE$LINUX_KEY_LOCK_SUFFIX"
            } else {
                BASE_WINDOW_TITLE
            }
        if (title?.toString() != targetTitle) {
            super.setTitle(targetTitle)
        }
        val currentWindow = window ?: return
        val decor = currentWindow.decorView
        val currentLp = currentWindow.attributes
        if (currentLp.getTitle().toString() != targetTitle) {
            val updatedLp =
                android.view.WindowManager.LayoutParams().apply {
                    copyFrom(currentLp)
                    setTitle(targetTitle)
                }
            currentWindow.attributes = updatedLp
        }
        if (decor.isAttachedToWindow) {
            if (lastAppliedWmTitle != targetTitle) {
                try {
                    windowManager.updateViewLayout(decor, currentWindow.attributes)
                    lastAppliedWmTitle = targetTitle
                } catch (e: IllegalArgumentException) {
                    Log.w(TAG, "Skipped window title layout update", e)
                }
            }
        } else {
            decor.post {
                if (!isDestroyed && decor.isAttachedToWindow) {
                    syncWindowTitle()
                    applyPointerSuppression()
                }
            }
        }
    }

    private fun find144HzDisplayMode(): Display.Mode? {
        val activeDisplay = display ?: window?.decorView?.display ?: return null
        val activeMode = activeDisplay.mode
        val matchingSize =
            activeDisplay.supportedModes.filter { mode ->
                activeMode == null ||
                    (mode.physicalWidth == activeMode.physicalWidth &&
                        mode.physicalHeight == activeMode.physicalHeight)
            }
        val candidates = matchingSize.ifEmpty { activeDisplay.supportedModes.toList() }
        return candidates.firstOrNull { abs(it.refreshRate - 144f) < 1.5f }
            ?: candidates.maxByOrNull { it.refreshRate }
    }

    private fun updateDisplayRefreshRateLock() {
        if (isDestroyed) return
        val currentWindow = window ?: return
        val keepScreenOn = isActivityResumed && !isInPictureInPictureMode && !switchingToAndroid
        // User Decision A2: adaptive refresh rate (no hard 144Hz window pin) while keeping
        // FLAG_KEEP_SCREEN_ON whenever DisplayActivity is foreground (on both battery and AC).
        val targetModeId = 0
        val targetMinRate = 0f
        val targetMaxRate = 0f
        val currentLp = currentWindow.attributes
        val targetFlags =
            if (keepScreenOn) {
                currentLp.flags or WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
            } else {
                currentLp.flags and WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON.inv()
            }
        val flagsChanged = currentLp.flags != targetFlags
        val refreshChanged =
            currentLp.preferredDisplayModeId != targetModeId ||
                currentLp.preferredMinDisplayRefreshRate != targetMinRate ||
                currentLp.preferredMaxDisplayRefreshRate != targetMaxRate
        if (!flagsChanged && !refreshChanged) {
            return
        }
        val updatedLp =
            WindowManager.LayoutParams().apply {
                copyFrom(currentLp)
                flags = targetFlags
                preferredDisplayModeId = targetModeId
                preferredMinDisplayRefreshRate = targetMinRate
                preferredMaxDisplayRefreshRate = targetMaxRate
            }
        currentWindow.attributes = updatedLp
        val decor = currentWindow.decorView
        if (decor.isAttachedToWindow) {
            try {
                windowManager.updateViewLayout(decor, currentWindow.attributes)
            } catch (e: IllegalArgumentException) {
                Log.w(TAG, "Skipped display refresh rate layout update", e)
            }
        }
    }

    override fun onPictureInPictureModeChanged(
        isInPictureInPictureMode: Boolean,
        newConfig: Configuration,
    ) {
        super.onPictureInPictureModeChanged(isInPictureInPictureMode, newConfig)
        updateDisplayRefreshRateLock()
        localHwcClient?.setInPictureInPicture(isInPictureInPictureMode)
        localDisplayClient?.setInPictureInPicture(isInPictureInPictureMode)
        if (isInPictureInPictureMode) {
            releaseAllLinuxKeys()
            cancelDeferredFocusLossForeground()
            notifyLinuxForeground(false, force = true, explicitLeave = true)
            setToolbarVisible(false)
            hideLockStatusBanner()
            mainView.shortcutLockActive = false
            syncWindowTitle()
            applyPointerSuppression()
        } else {
            if (!userExplicitlyUnlocked) {
                isShortcutLocked = true
            }
            mainView.shortcutLockActive = isShortcutLocked
            updateShortcutLockButtonUi()
            if (isFullscreenMode) {
                setToolbarVisible(false)
                makeFullscreen()
            }
            syncWindowTitle()
            applyPointerSuppression()
            if (isActivityResumed && !switchingToAndroid && !isStoppingLinux) {
                cancelDeferredFocusLossForeground()
                notifyLinuxForeground(true, force = true)
            }
        }
    }

    private fun applyPointerSuppression() {
        if (isDestroyed || !::mainView.isInitialized) return
        val shouldLock = shouldLockHardwareInput()
        val nativeGrabActive = localHwcClient?.isNativeInputGrabActive() ?: shouldLock
        val hideAndroidCursor = shouldLock && nativeGrabActive
        mainView.hideAndroidCursor = hideAndroidCursor
        val targetIcon =
            if (hideAndroidCursor) {
                PointerIcon.getSystemIcon(this, PointerIcon.TYPE_NULL)
            } else {
                null
            }
        window?.decorView?.pointerIcon = targetIcon
        if (::displayRootLayout.isInitialized) {
            displayRootLayout.pointerIcon = targetIcon
        }
        mainView.pointerIcon = targetIcon

        val wantCapture =
            when {
                !windowHasFocus ||
                    isInPictureInPictureMode ||
                    isToolbarVisible ||
                    isStartingLinux ||
                    isRestartingDesktop ||
                    isStoppingLinux ||
                    switchingToAndroid -> false
                hideAndroidCursor -> true
                else -> manualPointerCapture
            }
        if (wantCapture) {
            if (!mainView.hasPointerCapture()) {
                mainView.requestPointerCapture()
            }
        } else {
            if (mainView.hasPointerCapture()) {
                mainView.releasePointerCapture()
            }
        }
    }

    private fun startIpcObserver() {
        if (ipcFileObserver != null) return
        val ipcDir = java.io.File(filesDir, "ipc")
        if (!ipcDir.isDirectory) return
        val observer =
            object : FileObserver(ipcDir, DELETE or MOVED_FROM) {
                override fun onEvent(event: Int, path: String?) {
                    if (path == "display.sock") {
                        mainHandler.post { handleDisplaySockDeleted() }
                    }
                }
            }
        observer.startWatching()
        ipcFileObserver = observer
    }

    private fun stopIpcObserver() {
        ipcFileObserver?.stopWatching()
        ipcFileObserver = null
    }

    private fun handleDisplaySockDeleted() {
        if (isDestroyed || isFinishing || isRestartingDesktop || isStoppingLinux || isStartingLinux) {
            return
        }
        if (rpcExecutor.isShutdown) return
        rpcExecutor.execute {
            var status: org.json.JSONObject? = null
            for (attempt in 0 until 4) {
                if (isDestroyed || isFinishing || isStoppingLinux || isRestartingDesktop || isStartingLinux) {
                    return@execute
                }
                val res = LocalLinuxHwcClient.getLinuxStatus(applicationContext)
                if (res.isSuccess) {
                    status = res.getOrNull()
                    break
                }
                if (attempt < 3) {
                    try {
                        Thread.sleep(400L)
                    } catch (_: InterruptedException) {
                        return@execute
                    }
                }
            }
            val st = status ?: return@execute
            val stopped = st.optBoolean("stopped", false) || st.optBoolean("stopping", false)
            val running = st.optBoolean("running", false)
            if (stopped && !running) {
                runOnUiThread {
                    if (isDestroyed || isFinishing || isStoppingLinux) return@runOnUiThread
                    isStoppingLinux = true
                    releaseAllLinuxKeys()
                    stopDisplayClient()
                    VmLauncherService.stopLocalAudio(this)
                    VmLauncherService.broadcastLinuxStopped(applicationContext)
                    Toast.makeText(this, R.string.stop_linux_success, Toast.LENGTH_SHORT).show()
                    finishAndRemoveTask()
                }
            }
        }
    }

    private fun startLinuxDesktopOnDemand() {
        if (isStartingLinux || isStoppingLinux || debianVm != null || rpcExecutor.isShutdown) return
        isStartingLinux = true
        syncWindowTitle()
        applyPointerSuppression()
        linuxStartingOverlay.setText(R.string.start_linux_in_progress)
        linuxStartingOverlay.visibility = View.VISIBLE
        rpcExecutor.execute {
            val res = LocalLinuxHwcClient.startLinux(applicationContext)
            runOnUiThread {
                if (isDestroyed || isFinishing) return@runOnUiThread
                isStartingLinux = false
                if (res.isSuccess) {
                    syncWindowTitle()
                    if (localHwcClient != null) {
                        localHwcClient?.reconnect()
                    } else {
                        localDisplayClient?.stop()
                        localDisplayClient?.destroy()
                        localDisplayClient = null
                        mainView.displayClient = null
                        setupLocalDisplayAndInput(forceHwc = true)
                        localHwcClient?.start()
                    }
                    VmLauncherService.ensureLocalAudio(this)
                    syncWindowTitle()
                    applyPointerSuppression()
                    mainView.requestFocus()
                    updateDisplayRefreshRateLock()
                } else {
                    syncWindowTitle()
                    applyPointerSuppression()
                    val err = res.exceptionOrNull()?.message ?: "unknown error"
                    linuxStartingOverlay.text = getString(R.string.start_linux_failed, err)
                    Toast.makeText(
                        this,
                        getString(R.string.start_linux_failed, err),
                        Toast.LENGTH_LONG,
                    ).show()
                }
            }
        }
    }

    private fun confirmStopLinux() {
        if (isStoppingLinux || debianVm != null) return
        AlertDialog.Builder(this)
            .setTitle(R.string.stop_linux_confirm_title)
            .setMessage(R.string.stop_linux_confirm_message)
            .setPositiveButton(R.string.stop_linux_confirm_positive) { _, _ -> triggerStopLinux() }
            .setNegativeButton(R.string.stop_linux_confirm_cancel, null)
            .show()
    }

    private fun triggerStopLinux() {
        if (isStoppingLinux || debianVm != null || rpcExecutor.isShutdown) return
        isStoppingLinux = true
        stopLinuxButton.isEnabled = false
        restartDesktopButton.isEnabled = false
        releaseAllLinuxKeys()
        stopDisplayClient()
        VmLauncherService.stopLocalAudio(this)
        Toast.makeText(this, R.string.stop_linux_in_progress, Toast.LENGTH_SHORT).show()
        rpcExecutor.execute {
            val res = LocalLinuxHwcClient.stopLinux(applicationContext)
            runOnUiThread {
                if (isDestroyed) return@runOnUiThread
                if (res.isSuccess) {
                    VmLauncherService.broadcastLinuxStopped(applicationContext)
                    Toast.makeText(this, R.string.stop_linux_success, Toast.LENGTH_SHORT).show()
                    finishAndRemoveTask()
                } else {
                    isStoppingLinux = false
                    stopLinuxButton.isEnabled = true
                    restartDesktopButton.isEnabled = true
                    val err = res.exceptionOrNull()?.message ?: "unknown error"
                    Toast.makeText(
                        this,
                        getString(R.string.stop_linux_failed, err),
                        Toast.LENGTH_LONG,
                    ).show()
                }
            }
        }
    }

    private fun triggerRestartDesktop() {
        if (isRestartingDesktop || isStoppingLinux || debianVm != null) return
        isRestartingDesktop = true
        restartDesktopButton.isEnabled = false
        stopLinuxButton.isEnabled = false
        releaseAllLinuxKeys()
        syncWindowTitle()
        applyPointerSuppression()
        Toast.makeText(this, R.string.restart_desktop_in_progress, Toast.LENGTH_SHORT).show()
        rpcExecutor.execute {
            val res = LocalLinuxHwcClient.restartDesktop(applicationContext)
            runOnUiThread {
                if (isDestroyed) return@runOnUiThread
                isRestartingDesktop = false
                restartDesktopButton.isEnabled = true
                stopLinuxButton.isEnabled = true
                if (res.isSuccess) {
                    setToolbarVisible(false)
                    makeFullscreen()
                    syncWindowTitle()
                    if (localHwcClient != null) {
                        localHwcClient?.reconnect()
                    } else {
                        localDisplayClient?.stop()
                        localDisplayClient?.destroy()
                        localDisplayClient = null
                        mainView.displayClient = null
                        setupLocalDisplayAndInput(forceHwc = true)
                        localHwcClient?.start()
                    }
                    VmLauncherService.ensureLocalAudio(this)
                    syncWindowTitle()
                    mainView.requestFocus()
                    applyPointerSuppression()
                    updateDisplayRefreshRateLock()
                    Toast.makeText(this, R.string.restart_desktop_success, Toast.LENGTH_SHORT)
                        .show()
                } else {
                    syncWindowTitle()
                    applyPointerSuppression()
                    val err = res.exceptionOrNull()?.message ?: "unknown error"
                    Toast.makeText(
                        this,
                        getString(R.string.restart_desktop_failed, err),
                        Toast.LENGTH_LONG,
                    ).show()
                }
            }
        }
    }

    private fun setupModifierKeys() {
        val inflated =
            LayoutInflater.from(this)
                .inflate(R.layout.modifier_keys_display, modifierKeysContainer)
        modifierKeysView = inflated
        inflated.isVisible = false
        modifierKeysContainer.visibility = View.GONE

        modifierKeysButton.setOnClickListener {
            val nextVisible = modifierKeysContainer.visibility != View.VISIBLE
            modifierKeysContainer.visibility = if (nextVisible) View.VISIBLE else View.GONE
            inflated.isVisible = nextVisible
        }

        val listener =
            View.OnTouchListener { view, event ->
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN,
                    MotionEvent.ACTION_UP,
                    MotionEvent.ACTION_CANCEL -> {
                        BTN_KEY_CODE_MAP[view.id]?.let { keyCode ->
                            val down = event.actionMasked == MotionEvent.ACTION_DOWN
                            debianVm?.sendKeyEvent(keyCode, down)
                            localHwcClient?.sendLinuxKeyCode(keyCode, down)
                            localDisplayClient?.sendLinuxKeyCode(keyCode, down)
                        }
                    }
                }
                false
            }

        BTN_KEY_CODE_MAP.keys.forEach { buttonId ->
            inflated.findViewById<View>(buttonId).setOnTouchListener(listener)
        }
    }

    private fun hasHardwareQwertyKeyboard(): Boolean =
        resources.configuration.keyboard == Configuration.KEYBOARD_QWERTY

    private fun updateSoftInputPolicy() {
        if (isDestroyed || !::mainView.isInitialized) return
        val hwQwerty = hasHardwareQwertyKeyboard()
        val stateFlag =
            when {
                mainView.softImeRequested -> WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE
                hwQwerty -> WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN
                else -> WindowManager.LayoutParams.SOFT_INPUT_STATE_UNSPECIFIED
            }
        val adjustMode =
            window.attributes.softInputMode and WindowManager.LayoutParams.SOFT_INPUT_MASK_ADJUST
        window.setSoftInputMode(stateFlag or adjustMode)
        if (hwQwerty && !mainView.softImeRequested) {
            val imm = getSystemService(InputMethodManager::class.java)
            val token = mainView.windowToken ?: window.decorView.windowToken
            if (token != null) {
                imm?.hideSoftInputFromWindow(token, 0)
            }
        }
    }

    private fun showSoftKeyboard() {
        mainView.softImeRequested = true
        updateSoftInputPolicy()
        mainView.requestFocus()
        val imm = getSystemService(INPUT_METHOD_SERVICE) as InputMethodManager
        imm.restartInput(mainView)
        imm.showSoftInput(mainView, InputMethodManager.SHOW_IMPLICIT)
    }

    private fun applyRootInsets(v: View, insets: WindowInsetsCompat) {
        if (isFullscreenMode && !isToolbarVisible && !isInPictureInPictureMode) {
            if (
                v.paddingLeft != 0 ||
                    v.paddingTop != 0 ||
                    v.paddingRight != 0 ||
                    v.paddingBottom != 0
            ) {
                v.setPadding(0, 0, 0, 0)
            }
            return
        }
        val bars =
            insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
        if (
            v.paddingLeft != bars.left ||
                v.paddingTop != bars.top ||
                v.paddingRight != bars.right ||
                v.paddingBottom != bars.bottom
        ) {
            v.setPadding(bars.left, bars.top, bars.right, bars.bottom)
        }
    }

    private fun applySystemBarVisibility() {
        if (isDestroyed) return
        val hideBars = isFullscreenMode && !isToolbarVisible && !isInPictureInPictureMode
        WindowCompat.setDecorFitsSystemWindows(window, !hideBars)
        WindowInsetsControllerCompat(window, window.decorView).apply {
            val barTypes =
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.captionBar()
            if (hideBars) {
                hide(barTypes)
                systemBarsBehavior =
                    WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            } else {
                show(barTypes)
                systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_DEFAULT
            }
        }
        if (::displayRootLayout.isInitialized) {
            val rootInsets = ViewCompat.getRootWindowInsets(displayRootLayout)
            if (rootInsets != null) {
                applyRootInsets(displayRootLayout, rootInsets)
            } else if (hideBars) {
                displayRootLayout.setPadding(0, 0, 0, 0)
            }
            ViewCompat.requestApplyInsets(displayRootLayout)
        }
    }

    private fun isWindowInFreeformMode(): Boolean =
        resources.configuration.windowConfiguration.windowingMode ==
            WindowConfiguration.WINDOWING_MODE_FREEFORM

    private fun ensureWindowFullscreenMode() {
        if (
            isDestroyed ||
                isFinishing ||
                !isFullscreenMode ||
                isInPictureInPictureMode ||
                switchingToAndroid
        ) {
            return
        }
        if (!isWindowInFreeformMode()) {
            fullscreenRetryCount = 0
            return
        }
        if (!isTopResumed && !windowHasFocus) {
            return
        }
        if (fullscreenRequestPending) {
            return
        }
        fullscreenRequestPending = true
        Log.i(TAG, "Requesting FULLSCREEN_MODE_REQUEST_ENTER on display=${display?.displayId}")
        requestFullscreenMode(
            FULLSCREEN_MODE_REQUEST_ENTER,
            object : OutcomeReceiver<Void, Throwable> {
                override fun onResult(result: Void?) {
                    mainHandler.post {
                        fullscreenRequestPending = false
                        fullscreenRetryCount = 0
                        enteredWindowFullscreenViaApi = true
                        if (!isDestroyed && isFullscreenMode && !isInPictureInPictureMode) {
                            applySystemBarVisibility()
                            localHwcClient?.refreshDisplayConfig()
                        }
                    }
                }

                override fun onError(error: Throwable) {
                    mainHandler.post {
                        fullscreenRequestPending = false
                        Log.w(TAG, "FULLSCREEN_MODE_REQUEST_ENTER rejected: ${error.message}")
                        if (
                            !isDestroyed &&
                                isFullscreenMode &&
                                !isInPictureInPictureMode &&
                                isWindowInFreeformMode() &&
                                fullscreenRetryCount < MAX_FULLSCREEN_RETRIES
                        ) {
                            fullscreenRetryCount++
                            mainHandler.removeCallbacks(retryFullscreenRunnable)
                            mainHandler.postDelayed(retryFullscreenRunnable, 200L)
                        }
                    }
                }
            },
        )
    }

    private fun requestExitWindowFullscreenIfNeeded() {
        mainHandler.removeCallbacks(retryFullscreenRunnable)
        fullscreenRetryCount = 0
        if (!enteredWindowFullscreenViaApi || isDestroyed || isFinishing) {
            return
        }
        if (
            resources.configuration.windowConfiguration.windowingMode !=
                WindowConfiguration.WINDOWING_MODE_FULLSCREEN
        ) {
            enteredWindowFullscreenViaApi = false
            return
        }
        requestFullscreenMode(
            FULLSCREEN_MODE_REQUEST_EXIT,
            object : OutcomeReceiver<Void, Throwable> {
                override fun onResult(result: Void?) {
                    mainHandler.post {
                        enteredWindowFullscreenViaApi = false
                        if (!isDestroyed) {
                            applySystemBarVisibility()
                            localHwcClient?.refreshDisplayConfig()
                        }
                    }
                }

                override fun onError(error: Throwable) {
                    mainHandler.post {
                        Log.w(TAG, "FULLSCREEN_MODE_REQUEST_EXIT rejected: ${error.message}")
                    }
                }
            },
        )
    }

    private fun makeFullscreen() {
        isFullscreenMode = true
        applySystemBarVisibility()
        fullscreenButton.setIconResource(R.drawable.ic_fullscreen_exit)
        requestedOrientation =
            if (isPortraitOnlyDevice()) {
                ActivityInfo.SCREEN_ORIENTATION_LOCKED
            } else {
                ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
            }
        ensureWindowFullscreenMode()
    }

    private fun exitFullscreen() {
        isFullscreenMode = false
        requestExitWindowFullscreenIfNeeded()
        applySystemBarVisibility()
        fullscreenButton.setIconResource(R.drawable.ic_fullscreen)
        requestedOrientation =
            if (isPortraitOnlyDevice()) {
                ActivityInfo.SCREEN_ORIENTATION_PORTRAIT
            } else {
                ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
            }
    }

    private fun isFullscreen(): Boolean {
        val insets = ViewCompat.getRootWindowInsets(window.decorView)
        return isFullscreenMode &&
            !isWindowInFreeformMode() &&
            insets?.isVisible(WindowInsetsCompat.Type.statusBars()) != true
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        windowHasFocus = hasFocus
        updateDisplayRefreshRateLock()
        if (!hasFocus) {
            releaseAllLinuxKeys()
            syncWindowTitle()
            applyPointerSuppression()
            if (isInPictureInPictureMode || switchingToAndroid || isStoppingLinux || isFinishing) {
                cancelDeferredFocusLossForeground()
                notifyLinuxForeground(false, force = true, explicitLeave = true)
            } else {
                scheduleDeferredFocusLossForeground()
            }
            return
        }
        cancelDeferredFocusLossForeground()
        updateSoftInputPolicy()
        if (isFullscreenMode && !isInPictureInPictureMode) {
            makeFullscreen()
        } else {
            applySystemBarVisibility()
        }
        syncWindowTitle()
        applyPointerSuppression()
        localHwcClient?.refreshDisplayConfig()
        if (!isInPictureInPictureMode && !switchingToAndroid && !isStoppingLinux) {
            notifyLinuxForeground(true, force = currentActiveDisplayId() != Display.DEFAULT_DISPLAY)
            syncAndroidClipboardToLinux()
        }
    }

    private fun handleLinuxCutText(text: String) {
        if (isDestroyed) return
        lastClipboardFromLinux = text
        lastClipboardFromLinuxTimeMs = SystemClock.elapsedRealtime()
        lastSentClipboardToLinux = text
        val existing = readAndroidPrimaryClipText()
        if (existing != text) {
            try {
                clipboardManager?.setPrimaryClip(ClipData.newPlainText("Linux", text))
            } catch (e: Exception) {
                Log.w(TAG, "Failed to update Android clipboard from Linux", e)
            }
        }
    }

    private fun syncAndroidClipboardToLinux() {
        if (!windowHasFocus || isInPictureInPictureMode) return
        val text = readAndroidPrimaryClipText() ?: return
        if (text.isEmpty()) return
        val elapsedSinceLinux = SystemClock.elapsedRealtime() - lastClipboardFromLinuxTimeMs
        if (text == lastClipboardFromLinux && elapsedSinceLinux < CLIPBOARD_SUPPRESS_MS) {
            return
        }
        if (text == lastSentClipboardToLinux) {
            return
        }
        lastSentClipboardToLinux = text
        localHwcClient?.sendCutText(text)
        localDisplayClient?.sendCutText(text)
    }

    private fun readAndroidPrimaryClipText(): String? {
        val cm = clipboardManager ?: return null
        return try {
            val clip = cm.primaryClip ?: return null
            if (clip.itemCount <= 0) return null
            clip.getItemAt(0).coerceToText(this)?.toString()
        } catch (e: Exception) {
            Log.d(TAG, "Unable to read primary clip", e)
            null
        }
    }

    companion object {
        const val EXTRA_SWITCH_TO_LINUX = PREFIX + "EXTRA_SWITCH_TO_LINUX"
        const val EXTRA_SWITCH_TO_ANDROID = PREFIX + "EXTRA_SWITCH_TO_ANDROID"
        const val EXTRA_TOGGLE_OS_SWITCH = PREFIX + "EXTRA_TOGGLE_OS_SWITCH"

        private const val BASE_WINDOW_TITLE = "com.android.virtualization.terminal/.DisplayActivity"
        private const val LINUX_KEY_LOCK_SUFFIX = " #LINUX_KEY_LOCK"
        private const val LOCK_BANNER_TIMEOUT_MS = 1800L
        private const val CLIPBOARD_SUPPRESS_MS = 1500L
        private const val FOCUS_LOSS_FG_DEBOUNCE_MS = 600L
        private const val MAX_FULLSCREEN_RETRIES = 3

        /**
         * Map of button IDs to Linux key codes. The key codes are defined in
         * linux/input-event-codes.h
         * https://elixir.bootlin.com/linux/latest/source/include/uapi/linux/input-event-codes.h
         */
        val BTN_KEY_CODE_MAP =
            mapOf<Int, Short>(
                R.id.btn_f1 to 0x3B,
                R.id.btn_f2 to 0x3C,
                R.id.btn_f3 to 0x3D,
                R.id.btn_f4 to 0x3E,
                R.id.btn_f5 to 0x3F,
                R.id.btn_f6 to 0x40,
                R.id.btn_f7 to 0x41,
                R.id.btn_f8 to 0x42,
                R.id.btn_f9 to 0x43,
                R.id.btn_f10 to 0x44,
                R.id.btn_f11 to 0x57,
                R.id.btn_f12 to 0x58,
                R.id.btn_ctrl to 0x1D,
                R.id.btn_tab to 0x0F,
                R.id.btn_alt to 0x38,
                R.id.btn_esc to 0x01,
                R.id.btn_left to 0x69,
                R.id.btn_right to 0x6A,
                R.id.btn_up to 0x67,
                R.id.btn_down to 0x6C,
                R.id.btn_home to 0x66,
                R.id.btn_end to 0x6b,
                R.id.btn_pgup to 0x68,
                R.id.btn_pgdn to 0x6d,
            )
    }
}
