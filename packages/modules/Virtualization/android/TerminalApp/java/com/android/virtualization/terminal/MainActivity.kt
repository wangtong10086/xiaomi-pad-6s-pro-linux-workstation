/*
 * Copyright (C) 2024 The Android Open Source Project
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

import android.app.ActivityOptions
import android.app.AlertDialog
import android.app.ForegroundServiceStartNotAllowedException
import android.app.Notification
import android.app.PendingIntent
import android.app.WindowConfiguration
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
import android.content.res.Configuration
import android.graphics.drawable.Icon
import android.graphics.fonts.FontStyle
import android.media.MediaScannerConnection
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.ConditionVariable
import android.os.Environment
import android.os.SystemClock
import android.os.SystemProperties
import android.provider.Settings
import android.util.DisplayMetrics
import android.util.Log
import android.view.Display
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.view.accessibility.AccessibilityManager
import android.view.inputmethod.InputMethodManager
import android.widget.Button
import android.widget.HorizontalScrollView
import android.widget.RelativeLayout
import android.widget.Toast
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.ActivityResult
import androidx.activity.result.ActivityResultCallback
import androidx.activity.result.ActivityResultLauncher
import androidx.activity.result.contract.ActivityResultContracts.StartActivityForResult
import androidx.activity.viewModels
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.viewpager2.widget.ViewPager2
import com.android.internal.annotations.VisibleForTesting
import com.android.microdroid.test.common.DeviceProperties
import com.android.system.virtualmachine.flags.Flags
import com.android.virtualization.terminal.ErrorActivity.Companion.start
import com.android.virtualization.terminal.VmLauncherService.VmLauncherServiceCallback
import com.google.android.material.tabs.TabLayout
import com.google.android.material.tabs.TabLayoutMediator
import java.net.MalformedURLException
import java.net.URL
import java.util.concurrent.CompletableFuture
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors

public class MainActivity :
    BaseActivity(),
    VmLauncherServiceCallback,
    AccessibilityManager.AccessibilityStateChangeListener {
    var displayMenu: Button? = null
    var tabAddButton: Button? = null
    val bootCompleted = ConditionVariable()
    lateinit var modifierKeysController: ModifierKeysController
    private lateinit var tabScrollView: HorizontalScrollView
    private lateinit var executorService: ExecutorService
    private lateinit var image: InstalledImage
    private lateinit var accessibilityManager: AccessibilityManager
    private lateinit var manageExternalStorageActivityResultLauncher: ActivityResultLauncher<Intent>
    private lateinit var viewPager: ViewPager2
    private lateinit var tabLayout: TabLayout
    private lateinit var terminalTabAdapter: TerminalTabAdapter
    private val terminalInfo = CompletableFuture<TerminalInfo>()
    private val terminalViewModel: TerminalViewModel by viewModels()
    private var isVmRunning = false
    private var lastEscapeSentUptimeMs: Long = 0L
    private lateinit var toggleKeyboardButton: Button
    private lateinit var restartDesktopButton: Button
    private lateinit var stopLinuxButton: Button
    private var terminalLazyPlaceholder: View? = null
    private var localDesktopMode = false
    private var manualSoftImeEnabled = false
    private var hardKeyboardImeAssistEnabled = false
    private var isRestartingDesktop = false
    private var isStoppingLinux = false
    private val rpcExecutor: ExecutorService = Executors.newSingleThreadExecutor()
    private val linuxStoppedReceiver =
        object : BroadcastReceiver() {
            override fun onReceive(context: Context?, intent: Intent?) {
                if (isFinishing || isDestroyed) return
                isVmRunning = false
                if (!isStoppingLinux) {
                    Toast.makeText(
                        this@MainActivity,
                        R.string.stop_linux_success,
                        Toast.LENGTH_SHORT,
                    ).show()
                }
                finishAndRemoveTask()
            }
        }

    fun recordEscapeSent() {
        lastEscapeSentUptimeMs = SystemClock.uptimeMillis()
    }

    fun findActiveTerminalView(): TerminalView? {
        (currentFocus as? TerminalView)?.let { return it }
        if (::modifierKeysController.isInitialized) {
            modifierKeysController.activeTerminalView?.let { return it }
        }
        for (fragment in terminalViewModel.terminalTabFragments) {
            if (fragment.isResumed) {
                fragment.getTerminalViewOrNull()?.let { return it }
            }
        }
        return findViewById<TerminalView>(R.id.webview)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        lockOrientationIfNecessary()

        onBackPressedDispatcher.addCallback(
            this,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    Log.i(TAG, "MainActivity.handleOnBackPressed() intercepted")
                    if (SystemClock.uptimeMillis() - lastEscapeSentUptimeMs > 200L) {
                        recordEscapeSent()
                        findActiveTerminalView()?.sendEscapeKey()
                    }
                }
            },
        )
        onBackInvokedDispatcher.registerOnBackInvokedCallback(
            OnBackInvokedDispatcher.PRIORITY_DEFAULT,
            OnBackInvokedCallback {
                Log.i(TAG, "MainActivity.onBackInvoked() intercepted")
                if (SystemClock.uptimeMillis() - lastEscapeSentUptimeMs > 200L) {
                    recordEscapeSent()
                    findActiveTerminalView()?.sendEscapeKey()
                }
            },
        )

        image = InstalledImage.getDefault(this)

        val launchInstaller = installIfNecessary()

        initializeUi()
        registerReceiver(
            linuxStoppedReceiver,
            IntentFilter(VmLauncherService.ACTION_LINUX_STOPPED),
            Context.RECEIVER_NOT_EXPORTED,
        )

        accessibilityManager =
            getSystemService<AccessibilityManager>(AccessibilityManager::class.java)
        accessibilityManager.addAccessibilityStateChangeListener(this)

        manageExternalStorageActivityResultLauncher =
            registerForActivityResult<Intent, ActivityResult>(
                StartActivityForResult(),
                ActivityResultCallback { startVm() },
            )
        executorService =
            Executors.newSingleThreadExecutor(TerminalThreadFactory(applicationContext))

        // if installer is launched, it will be handled in onActivityResult
        if (!launchInstaller) {
            if (image.isOlderThanCurrentVersion()) {
                val intent = Intent(this, UpgradeActivity::class.java)
                intent.setFlags(Intent.FLAG_ACTIVITY_CLEAR_TASK or Intent.FLAG_ACTIVITY_NEW_TASK)
                startActivity(intent)
                // Explicitly finish to make sure that user can't go back from ErrorActivity.
                finish()
            } else if (!Environment.isExternalStorageManager()) {
                requestStoragePermissions(this, manageExternalStorageActivityResultLauncher)
            } else {
                startVm()
            }
        }
    }

    private fun initializeUi() {
        setContentView(R.layout.activity_headless)
        tabLayout = findViewById<TabLayout>(R.id.tab_layout)
        displayMenu = findViewById<Button>(R.id.display_button)
        tabAddButton = findViewById<Button>(R.id.tab_add_button)
        tabScrollView = findViewById<HorizontalScrollView>(R.id.tab_scrollview)
        toggleKeyboardButton = findViewById<Button>(R.id.toggle_keyboard_button)
        restartDesktopButton = findViewById<Button>(R.id.restart_desktop_button)
        stopLinuxButton = findViewById<Button>(R.id.stop_linux_button)
        val modifierKeysContainerView =
            findViewById<RelativeLayout>(R.id.modifier_keys_container) as ViewGroup

        findViewById<Button>(R.id.settings_button).setOnClickListener {
            val intent = Intent(this, SettingsActivity::class.java)
            this.startActivity(intent)
        }

        toggleKeyboardButton.setOnClickListener { toggleSoftKeyboard() }

        val localDesktopSupported =
            Flags.terminalGuiSupport() && !java.io.File("/dev/kvm").exists()
        localDesktopMode = localDesktopSupported
        restartDesktopButton.visibility = if (localDesktopSupported) View.VISIBLE else View.GONE
        restartDesktopButton.setOnClickListener { triggerRestartDesktop() }
        stopLinuxButton.visibility = if (localDesktopSupported) View.VISIBLE else View.GONE
        stopLinuxButton.setOnClickListener { confirmStopLinux() }

        updateSoftInputPolicy()

        val openDisplayActivity = {
            val intent = Intent(this, DisplayActivity::class.java)
            intent.flags =
                intent.flags or
                    Intent.FLAG_ACTIVITY_NEW_TASK or
                    Intent.FLAG_ACTIVITY_SINGLE_TOP
            val currentDisplayId = display?.displayId ?: Display.DEFAULT_DISPLAY
            val options =
                ActivityOptions.makeBasic()
                    .setLaunchDisplayId(currentDisplayId)
                    .apply {
                        setLaunchWindowingMode(
                            WindowConfiguration.WINDOWING_MODE_FULLSCREEN
                        )
                    }
            try {
                this.startActivity(intent, options.toBundle())
            } catch (e: SecurityException) {
                Log.w(
                    TAG,
                    "Fullscreen launch option rejected on display $currentDisplayId, retrying",
                    e,
                )
                val fallback =
                    ActivityOptions.makeBasic().setLaunchDisplayId(currentDisplayId)
                this.startActivity(intent, fallback.toBundle())
            }
        }

        displayMenu?.also {
            it.visibility = if (Flags.terminalGuiSupport()) View.VISIBLE else View.GONE
            it.isEnabled = Flags.terminalGuiSupport() && !java.io.File("/dev/kvm").exists()
            if (Flags.terminalGuiSupport()) {
                it.setOnClickListener { openDisplayActivity() }
            }
        }

        modifierKeysController = ModifierKeysController(this, modifierKeysContainerView)

        terminalTabAdapter = TerminalTabAdapter(this)
        viewPager = findViewById(R.id.pager)
        viewPager.adapter = terminalTabAdapter
        viewPager.isUserInputEnabled = false
        viewPager.offscreenPageLimit = 2
        terminalLazyPlaceholder = findViewById(R.id.terminal_lazy_placeholder)
        findViewById<Button>(R.id.placeholder_open_desktop_button)?.setOnClickListener {
            openDisplayActivity()
        }
        findViewById<Button>(R.id.placeholder_open_terminal_button)?.setOnClickListener {
            addTerminalTab()
        }

        TabLayoutMediator(tabLayout, viewPager, false, false) { _: TabLayout.Tab?, _: Int -> }
            .attach()

        tabLayout.addOnTabSelectedListener(
            object : TabLayout.OnTabSelectedListener {
                override fun onTabSelected(tab: TabLayout.Tab?) {
                    tab?.position?.let { pos ->
                        if (pos in terminalTabAdapter.tabs.indices) {
                            terminalViewModel.selectedTabViewId = terminalTabAdapter.tabs[pos].id
                        }
                    }
                }

                override fun onTabUnselected(tab: TabLayout.Tab?) {}

                override fun onTabReselected(tab: TabLayout.Tab?) {}
            }
        )

        if (localDesktopSupported) {
            // Lazy-load Chromium WebView only when the user opens a Web Terminal tab,
            // saving ~100-130 MB PSS when launching Linux Desktop (DisplayActivity).
            terminalLazyPlaceholder?.visibility = View.VISIBLE
            viewPager.visibility = View.GONE
            tabAddButton?.isEnabled = true
        } else {
            addTerminalTab()
        }

        tabAddButton?.setOnClickListener { addTerminalTab() }
    }

    private fun addTerminalTab() {
        terminalLazyPlaceholder?.visibility = View.GONE
        viewPager.visibility = View.VISIBLE
        val tab = tabLayout.newTab()
        tab.setCustomView(R.layout.tabitem_terminal)
        viewPager.offscreenPageLimit += 1
        val tabId = terminalTabAdapter.addTab()
        terminalViewModel.selectedTabViewId = tabId
        terminalViewModel.terminalTabs[tabId] = tab
        tab.customView!!
            .findViewById<Button>(R.id.tab_close_button)
            .setOnClickListener(View.OnClickListener { _: View? -> closeTab(tab) })
        // Add and select the tab
        tabLayout.addTab(tab, true)
    }

    fun closeTab(tab: TabLayout.Tab) {
        if (terminalTabAdapter.tabs.size == 1 && !localDesktopMode) {
            finish()
        }
        viewPager.offscreenPageLimit = (viewPager.offscreenPageLimit - 1).coerceAtLeast(1)
        terminalTabAdapter.deleteTab(tab.position)
        tabLayout.removeTab(tab)
        if (terminalTabAdapter.tabs.isEmpty() && localDesktopMode) {
            viewPager.visibility = View.GONE
            terminalLazyPlaceholder?.visibility = View.VISIBLE
        }
    }

    private fun lockOrientationIfNecessary() {
        val hasHwQwertyKeyboard = resources.configuration.keyboard == Configuration.KEYBOARD_QWERTY
        if (hasHwQwertyKeyboard) {
            setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED)
        } else if (resources.getBoolean(R.bool.terminal_portrait_only)) {
            setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_PORTRAIT)
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        lockOrientationIfNecessary()
        updateSoftInputPolicy()
        modifierKeysController.update()
    }

    private fun hasHardwareQwertyKeyboard(): Boolean =
        resources.configuration.keyboard == Configuration.KEYBOARD_QWERTY

    private fun isPhysicalKeyEvent(event: KeyEvent): Boolean {
        if (event.isSystem || (event.flags and KeyEvent.FLAG_SOFT_KEYBOARD) != 0) {
            return false
        }
        if (event.deviceId == KeyCharacterMap.VIRTUAL_KEYBOARD || event.deviceId <= 0) {
            return false
        }
        val dev = event.device
        return dev != null && !dev.isVirtual
    }

    private fun updateSoftInputPolicy() {
        val hwQwerty = hasHardwareQwertyKeyboard()
        val allowAutoSoftIme = !hwQwerty || manualSoftImeEnabled
        val stateFlag =
            when {
                manualSoftImeEnabled -> WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE
                hwQwerty -> WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN
                else -> WindowManager.LayoutParams.SOFT_INPUT_STATE_UNSPECIFIED
            }
        val adjustMode =
            window.attributes.softInputMode and WindowManager.LayoutParams.SOFT_INPUT_MASK_ADJUST
        window.setSoftInputMode(stateFlag or adjustMode)

        for (fragment in terminalViewModel.terminalTabFragments) {
            fragment.getTerminalViewOrNull()?.apply {
                this.manualSoftImeEnabled = this@MainActivity.manualSoftImeEnabled
                this.showSoftInputOnFocus = allowAutoSoftIme
            }
        }
        findActiveTerminalView()?.apply {
            this.manualSoftImeEnabled = this@MainActivity.manualSoftImeEnabled
            this.showSoftInputOnFocus = allowAutoSoftIme
        }
        if (::toggleKeyboardButton.isInitialized) {
            toggleKeyboardButton.isSelected = manualSoftImeEnabled
            toggleKeyboardButton.alpha = if (manualSoftImeEnabled) 1.0f else 0.7f
        }
    }

    private fun setHardKeyboardImeAssist(enabled: Boolean) {
        if (java.io.File("/dev/kvm").exists() || rpcExecutor.isShutdown) {
            return
        }
        rpcExecutor.execute {
            val res = LocalLinuxHwcClient.setShowImeWithHardKeyboard(applicationContext, enabled)
            if (res.isFailure) {
                Log.w(TAG, "set_ime_with_hard_keyboard($enabled) failed", res.exceptionOrNull())
            }
        }
    }

    private fun disableManualSoftImeOnLeave() {
        val hadEnabled = manualSoftImeEnabled || hardKeyboardImeAssistEnabled
        if (!hadEnabled) {
            return
        }
        manualSoftImeEnabled = false
        hardKeyboardImeAssistEnabled = false
        updateSoftInputPolicy()
        val imm = getSystemService(InputMethodManager::class.java)
        val tv = findActiveTerminalView()
        val hideToken = tv?.windowToken ?: window.decorView.windowToken
        if (hideToken != null) {
            imm?.hideSoftInputFromWindow(hideToken, 0)
        }
        WindowInsetsControllerCompat(window, window.decorView).hide(WindowInsetsCompat.Type.ime())
        if (tv != null) {
            imm?.restartInput(tv)
        }
        if (::modifierKeysController.isInitialized) {
            modifierKeysController.update()
        }
        setHardKeyboardImeAssist(false)
    }

    private fun toggleSoftKeyboard() {
        val imm = getSystemService(InputMethodManager::class.java)
        val tv = findActiveTerminalView()
        if (!hasHardwareQwertyKeyboard()) {
            if (tv != null) {
                if (!tv.hasFocus()) {
                    tv.requestFocus()
                }
                tv.focusTerminal()
                if (tv.isFullSoftImeShowing()) {
                    imm?.hideSoftInputFromWindow(tv.windowToken, 0)
                } else {
                    imm?.showSoftInput(tv, 0)
                }
            }
            return
        }
        manualSoftImeEnabled = !manualSoftImeEnabled
        updateSoftInputPolicy()
        modifierKeysController.update()
        if (manualSoftImeEnabled) {
            val showImeUi = {
                if (!isDestroyed && manualSoftImeEnabled) {
                    findActiveTerminalView()?.let { activeTv ->
                        if (!activeTv.hasFocus()) {
                            activeTv.requestFocus()
                        }
                        activeTv.focusTerminal()
                        imm?.restartInput(activeTv)
                        WindowInsetsControllerCompat(window, activeTv).show(
                            WindowInsetsCompat.Type.ime()
                        )
                        @Suppress("DEPRECATION")
                        imm?.showSoftInput(activeTv, InputMethodManager.SHOW_FORCED)
                    }
                }
            }
            if (!java.io.File("/dev/kvm").exists() && !rpcExecutor.isShutdown) {
                hardKeyboardImeAssistEnabled = true
                rpcExecutor.execute {
                    val res =
                        LocalLinuxHwcClient.setShowImeWithHardKeyboard(applicationContext, true)
                    if (res.isFailure) {
                        Log.w(TAG, "set_ime_with_hard_keyboard(true) failed", res.exceptionOrNull())
                    }
                    runOnUiThread { showImeUi() }
                }
            } else {
                showImeUi()
            }
        } else {
            hardKeyboardImeAssistEnabled = false
            imm?.hideSoftInputFromWindow(tv?.windowToken, 0)
            WindowInsetsControllerCompat(window, window.decorView).hide(
                WindowInsetsCompat.Type.ime()
            )
            if (tv != null) {
                imm?.restartInput(tv)
            }
            setHardKeyboardImeAssist(false)
        }
    }

    private fun triggerRestartDesktop() {
        if (isRestartingDesktop || isStoppingLinux || java.io.File("/dev/kvm").exists()) return
        isRestartingDesktop = true
        restartDesktopButton.isEnabled = false
        stopLinuxButton.isEnabled = false
        Toast.makeText(this, R.string.restart_desktop_in_progress, Toast.LENGTH_SHORT).show()
        rpcExecutor.execute {
            val res = LocalLinuxHwcClient.restartDesktop(applicationContext)
            runOnUiThread {
                if (isDestroyed) return@runOnUiThread
                isRestartingDesktop = false
                restartDesktopButton.isEnabled = true
                stopLinuxButton.isEnabled = true
                if (res.isSuccess) {
                    Toast.makeText(this, R.string.restart_desktop_success, Toast.LENGTH_SHORT)
                        .show()
                } else {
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

    private fun confirmStopLinux() {
        if (isStoppingLinux || java.io.File("/dev/kvm").exists()) return
        AlertDialog.Builder(this)
            .setTitle(R.string.stop_linux_confirm_title)
            .setMessage(R.string.stop_linux_confirm_message)
            .setPositiveButton(R.string.stop_linux_confirm_positive) { _, _ -> triggerStopLinux() }
            .setNegativeButton(R.string.stop_linux_confirm_cancel, null)
            .show()
    }

    private fun triggerStopLinux() {
        if (isStoppingLinux || java.io.File("/dev/kvm").exists()) return
        isStoppingLinux = true
        stopLinuxButton.isEnabled = false
        restartDesktopButton.isEnabled = false
        Toast.makeText(this, R.string.stop_linux_in_progress, Toast.LENGTH_SHORT).show()
        val intent = VmLauncherService.getIntentForShutdown(this, this, stopLinux = true)
        startService(intent)
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        Log.i(TAG, "MainActivity.onBackPressed() intercepted")
        if (SystemClock.uptimeMillis() - lastEscapeSentUptimeMs > 200L) {
            recordEscapeSent()
            findActiveTerminalView()?.sendEscapeKey()
        }
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (event.keyCode == KeyEvent.KEYCODE_UNKNOWN) {
            return true
        }
        if (
            event.keyCode == KeyEvent.KEYCODE_ESCAPE ||
                event.keyCode == KeyEvent.KEYCODE_BACK ||
                event.scanCode == 1 ||
                event.scanCode == 158
        ) {
            Log.i(
                TAG,
                "MainActivity.dispatchKeyEvent: action=${event.action} keyCode=${event.keyCode} scanCode=${event.scanCode}",
            )
            if (event.action == KeyEvent.ACTION_DOWN) {
                recordEscapeSent()
                findActiveTerminalView()?.sendEscapeKey()
            }
            return true
        }
        if (event.action == KeyEvent.ACTION_DOWN) {
            val tv = findActiveTerminalView()
            if (tv != null) {
                val hwQwerty = hasHardwareQwertyKeyboard()
                val alreadyFocused = currentFocus === tv || tv.hasFocus()
                if (!alreadyFocused) {
                    tv.requestFocus()
                    if (!hwQwerty || manualSoftImeEnabled) {
                        tv.focusTerminal()
                    }
                }
                if (hwQwerty && !manualSoftImeEnabled && isPhysicalKeyEvent(event)) {
                    tv.hideFullSoftKeyboardIfShowing(force = false)
                }
            }
        }
        return super.dispatchKeyEvent(event)
    }

    private fun requestStoragePermissions(
        context: Context,
        activityResultLauncher: ActivityResultLauncher<Intent>,
    ) {
        val intent = Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION)
        val uri = Uri.fromParts("package", context.getPackageName(), null)
        intent.setData(uri)
        activityResultLauncher.launch(intent)
    }

    override fun onResume() {
        super.onResume()
        updateSoftInputPolicy()
        if (hasHardwareQwertyKeyboard() && !manualSoftImeEnabled) {
            hardKeyboardImeAssistEnabled = false
            setHardKeyboardImeAssist(false)
            findActiveTerminalView()?.let { tv ->
                getSystemService(InputMethodManager::class.java)?.restartInput(tv)
            }
        }
    }

    override fun onPause() {
        disableManualSoftImeOnLeave()
        super.onPause()
        MediaScannerConnection.scanFile(
            this,
            arrayOf("/storage/emulated/${userId}/Download"),
            null /* mimeTypes */,
            null, /* callback */
        )
    }

    override fun onStop() {
        disableManualSoftImeOnLeave()
        super.onStop()
    }

    private fun getTerminalServiceUrl(ipAddress: String?, port: Int): URL? {
        val config = resources.configuration
        // TODO: Always enable screenReaderMode (b/395845063)
        val query =
            ("?fontSize=" +
                (config.fontScale * FONT_SIZE_DEFAULT).toInt() +
                "&fontWeight=" +
                (FontStyle.FONT_WEIGHT_NORMAL + config.fontWeightAdjustment) +
                "&fontWeightBold=" +
                (FontStyle.FONT_WEIGHT_BOLD + config.fontWeightAdjustment) +
                "&screenReaderMode=" +
                accessibilityManager.isEnabled)

        try {
            return URL("https", ipAddress, port, "/$query")
        } catch (e: MalformedURLException) {
            // this cannot happen
            return null
        }
    }

    fun connectToTerminalService(terminalFragment: TerminalTabFragment) {
        terminalInfo.thenAcceptAsync(
            { info ->
                val url = getTerminalServiceUrl(info.ipAddress, info.port)
                runOnUiThread({ terminalFragment.loadUrl(url!!.toString()) })
            },
            executorService,
        )
    }

    override fun onDestroy() {
        disableManualSoftImeOnLeave()
        try {
            unregisterReceiver(linuxStoppedReceiver)
        } catch (_: IllegalArgumentException) {}
        executorService.shutdown()
        rpcExecutor.shutdown()
        getSystemService<AccessibilityManager>(AccessibilityManager::class.java)
            .removeAccessibilityStateChangeListener(this)
        if (isVmRunning) {
            val stopLinuxOnDestroy = java.io.File("/dev/kvm").exists()
            val intent =
                VmLauncherService.getIntentForShutdown(this, this, stopLinux = stopLinuxOnDestroy)
            startService(intent)
        }
        finishAndRemoveTask()
        super.onDestroy()
    }

    override fun onVmStart() {
        Log.i(TAG, "onVmStart()")
        isVmRunning = true
        if (localDesktopMode) {
            bootCompleted.open()
        }
        runOnUiThread {
            if (Flags.terminalGuiSupport()) {
                displayMenu?.visibility = View.VISIBLE
                displayMenu?.isEnabled = true
            }
            if (localDesktopMode) {
                tabAddButton?.isEnabled = true
            }
        }
    }

    override fun onTerminalAvailable(info: TerminalInfo) {
        terminalInfo.complete(info)
    }

    override fun onVmShuttingDown() {
        Log.i(TAG, "onVmShuttingDown()")
        isVmRunning = false
    }

    override fun onVmStop() {
        Log.i(TAG, "onVmStop()")
        isVmRunning = false
        finish()
    }

    override fun onVmError() {
        Log.i(TAG, "onVmError()")
        isVmRunning = false
        // TODO: error cause is too simple.
        ErrorActivity.start(this, Exception("onVmError"))
    }

    override fun onAccessibilityStateChanged(enabled: Boolean) {
        terminalViewModel.terminalTabFragments.forEach { terminalFragment ->
            connectToTerminalService(terminalFragment)
        }
    }

    private val installerLauncher =
        registerForActivityResult(StartActivityForResult()) { result ->
            val resultCode = result.resultCode
            if (resultCode != RESULT_OK) {
                Log.e(TAG, "Failed to start VM. Installer returned error.")
                finish()
            }
            if (!Environment.isExternalStorageManager()) {
                requestStoragePermissions(this, manageExternalStorageActivityResultLauncher)
            } else {
                startVm()
            }
        }

    private fun installIfNecessary(): Boolean {
        // If payload from external storage exists(only for debuggable build) or there is no
        // installed image, launch installer activity.
        if (!image.isInstalled()) {
            val intent = Intent(this, InstallerActivity::class.java)
            installerLauncher.launch(intent)
            return true
        }
        return false
    }

    private fun startVm() {
        val image = InstalledImage.getDefault(this)
        if (!image.isInstalled()) {
            return
        }

        val tapIntent = Intent(this, MainActivity::class.java)
        tapIntent.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP)
        val tapPendingIntent =
            PendingIntent.getActivity(this, 0, tapIntent, PendingIntent.FLAG_IMMUTABLE)

        val settingsIntent = Intent(this, SettingsActivity::class.java)
        settingsIntent.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP)
        val settingsPendingIntent =
            PendingIntent.getActivity(this, 0, settingsIntent, PendingIntent.FLAG_IMMUTABLE)

        val stopIntent = VmLauncherService.getIntentForShutdown(this, this)
        val stopPendingIntent =
            PendingIntent.getService(
                this,
                0,
                stopIntent,
                PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
            )
        val icon = Icon.createWithResource(resources, R.drawable.ic_launcher_foreground)
        val notification: Notification =
            Notification.Builder(this, Application.CHANNEL_LONG_RUNNING_ID)
                .setSilent(true)
                .setSmallIcon(R.drawable.ic_notification)
                .setContentTitle(resources.getString(R.string.service_notification_title))
                .setContentText(resources.getString(R.string.service_notification_content))
                .setContentIntent(tapPendingIntent)
                .setOngoing(true)
                .addAction(
                    Notification.Action.Builder(
                            icon,
                            resources.getString(R.string.service_notification_settings),
                            settingsPendingIntent,
                        )
                        .build()
                )
                .addAction(
                    Notification.Action.Builder(
                            icon,
                            resources.getString(R.string.service_notification_quit_action),
                            stopPendingIntent,
                        )
                        .build()
                )
                .build()

        val diskSize = intent.getLongExtra(EXTRA_DISK_SIZE, image.getApparentSize())

        val intent =
            VmLauncherService.getIntentForStart(
                this,
                this,
                notification,
                getDisplayInfo(),
                diskSize,
            )
        try {
            startForegroundService(intent)
        } catch (e: ForegroundServiceStartNotAllowedException) {
            Log.e(TAG, "Failed to start VM", e)
            finish()
        }
    }

    @VisibleForTesting
    public fun waitForBootCompleted(timeoutMillis: Long): Boolean {
        return bootCompleted.block(timeoutMillis)
    }

    companion object {
        const val TAG: String = "VmTerminalApp"
        const val PREFIX: String = "com.android.virtualization.terminal."
        const val EXTRA_DISK_SIZE: String = PREFIX + "EXTRA_DISK_SIZE"
        private val TERMINAL_CONNECTION_TIMEOUT_MS: Int
        private const val REQUEST_CODE_INSTALLER = 0x33
        private const val FONT_SIZE_DEFAULT = 13

        init {
            val prop =
                DeviceProperties.create(
                    DeviceProperties.PropertyGetter { key: String -> SystemProperties.get(key) }
                )
            TERMINAL_CONNECTION_TIMEOUT_MS =
                if (prop.isCuttlefish() || prop.isGoldfish()) {
                    180000 // 3 minutes
                } else {
                    20000 // 20 sec
                }
        }
    }

    fun getDisplayInfo(): DisplayInfo {
        val wm = getSystemService<WindowManager>(WindowManager::class.java)
        val metrics = wm.currentWindowMetrics
        val dispBounds = metrics.bounds

        // For now, display size is fixed.(1280x720)
        // TODO(b/427895310): support various resolutions
        val width = 1280
        val height = 720
        var dpi = (DisplayMetrics.DENSITY_DEFAULT * metrics.density).toInt()
        var refreshRate = display.refreshRate.toInt()

        return DisplayInfo(width, height, dpi, refreshRate)
    }
}
