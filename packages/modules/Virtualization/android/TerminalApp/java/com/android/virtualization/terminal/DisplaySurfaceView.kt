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
import android.system.virtualmachine.VirtualMachine
import android.text.InputType
import android.util.AttributeSet
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.PointerIcon
import android.view.SurfaceView
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo

val HARDWARE_KEYCODE_SHIFT: Short = 42

class DisplaySurfaceView(context: Context, attrs: AttributeSet) : SurfaceView(context, attrs) {
    lateinit var virtualMachine: VirtualMachine
    var displayClient: LocalLinuxDisplayClient? = null
    var hwcClient: LocalLinuxHwcClient? = null
    var localKeyCallback: ((KeyEvent) -> Boolean)? = null
    var shortcutLockActive: Boolean = false
    var softImeRequested: Boolean = false
    var hideAndroidCursor: Boolean = false
        set(value) {
            field = value
            pointerIcon =
                if (value) {
                    PointerIcon.getSystemIcon(context, PointerIcon.TYPE_NULL)
                } else {
                    null
                }
        }
    var onLocalHotkey: ((KeyEvent) -> Boolean)? = null
    var onLinuxOsdKey: ((KeyEvent) -> Boolean)? = null

    init {
        setFocusable(true)
        setFocusableInTouchMode(true)
    }

    override fun onResolvePointerIcon(event: MotionEvent, pointerIndex: Int): PointerIcon? {
        if (hideAndroidCursor) {
            return PointerIcon.getSystemIcon(context, PointerIcon.TYPE_NULL)
        }
        return super.onResolvePointerIcon(event, pointerIndex)
    }

    private fun hasHardwareQwertyKeyboard(): Boolean =
        resources.configuration.keyboard == Configuration.KEYBOARD_QWERTY

    private fun isNativeInputGrabActive(): Boolean {
        val client = hwcClient
        return if (client != null) {
            client.isNativeInputGrabActive()
        } else {
            shortcutLockActive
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
        return event.scanCode == 0
    }

    private fun forwardKeyEvent(event: KeyEvent): Boolean? {
        hwcClient?.let {
            it.sendKeyEvent(event)
            return true
        }
        displayClient?.let {
            it.sendKeyEvent(event)
            return true
        }
        localKeyCallback?.let {
            return it(event)
        }
        return null
    }

    override fun onKeyPreIme(keyCode: Int, event: KeyEvent): Boolean {
        if (onLocalHotkey?.invoke(event) == true) {
            return true
        }
        if (onLinuxOsdKey?.invoke(event) == true) {
            return true
        }
        if (isAndroidPassthroughKey(event)) {
            return super.onKeyPreIme(keyCode, event)
        }
        if (isNativeInputGrabActive()) {
            if (isSoftImeKeyEvent(event)) {
                forwardKeyEvent(event)?.let { return it }
            } else if (event.action == KeyEvent.ACTION_UP) {
                // Close race window if native grab flipped active while an unlocked key was held.
                hwcClient?.releaseTrackedKeyEvent(event)
            }
            return true
        }
        if (!isSoftImeKeyEvent(event) && !softImeRequested) {
            forwardKeyEvent(event)?.let { return it }
        }
        return super.onKeyPreIme(keyCode, event)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (onLinuxOsdKey?.invoke(event) == true) {
            return true
        }
        if (isAndroidPassthroughKey(event)) {
            return super.dispatchKeyEvent(event)
        }
        if (onLocalHotkey?.invoke(event) == true) {
            return true
        }
        if (isNativeInputGrabActive()) {
            if (isSoftImeKeyEvent(event)) {
                forwardKeyEvent(event)?.let { return it }
            } else if (event.action == KeyEvent.ACTION_UP) {
                hwcClient?.releaseTrackedKeyEvent(event)
            }
            return true
        }
        forwardKeyEvent(event)?.let { return it }
        return super.dispatchKeyEvent(event)
    }

    private fun isAndroidPassthroughKey(event: KeyEvent): Boolean {
        return when (event.keyCode) {
            KeyEvent.KEYCODE_POWER,
            KeyEvent.KEYCODE_SLEEP,
            KeyEvent.KEYCODE_WAKEUP,
            KeyEvent.KEYCODE_HEADSETHOOK -> true
            KeyEvent.KEYCODE_MUTE,
            KeyEvent.KEYCODE_MEDIA_PLAY,
            KeyEvent.KEYCODE_MEDIA_PAUSE,
            KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE,
            KeyEvent.KEYCODE_MEDIA_STOP,
            KeyEvent.KEYCODE_MEDIA_NEXT,
            KeyEvent.KEYCODE_MEDIA_PREVIOUS,
            KeyEvent.KEYCODE_MEDIA_REWIND,
            KeyEvent.KEYCODE_MEDIA_FAST_FORWARD -> {
                // Only pass mic-mute/media transport keys to Android when unmodified;
                // volume & brightness keys are handled inside Linux (KDE native OSD),
                // and modified chords (e.g. Alt+F4/Ctrl+F9 on Xiaomi/Apple-HID keyboards)
                // must reach LocalLinuxHwcClient for F1..F12 chord translation.
                !event.isCtrlPressed &&
                    !event.isAltPressed &&
                    !event.isMetaPressed &&
                    !event.isShiftPressed
            }
            else -> false
        }
    }

    fun convertAndroidKeyCodeToEvdevScanCode(androidKeyCode: Int): Short {
        return when (androidKeyCode) {
            // Alphanumeric keys
            KeyEvent.KEYCODE_A -> 0x1E // EV_KEY_A
            KeyEvent.KEYCODE_B -> 0x30 // EV_KEY_B
            KeyEvent.KEYCODE_C -> 0x2E // EV_KEY_C
            KeyEvent.KEYCODE_D -> 0x20 // EV_KEY_D
            KeyEvent.KEYCODE_E -> 0x12 // EV_KEY_E
            KeyEvent.KEYCODE_F -> 0x21 // EV_KEY_F
            KeyEvent.KEYCODE_G -> 0x22 // EV_KEY_G
            KeyEvent.KEYCODE_H -> 0x23 // EV_KEY_H
            KeyEvent.KEYCODE_I -> 0x17 // EV_KEY_I
            KeyEvent.KEYCODE_J -> 0x24 // EV_KEY_J
            KeyEvent.KEYCODE_K -> 0x25 // EV_KEY_K
            KeyEvent.KEYCODE_L -> 0x26 // EV_KEY_L
            KeyEvent.KEYCODE_M -> 0x32 // EV_KEY_M
            KeyEvent.KEYCODE_N -> 0x31 // EV_KEY_N
            KeyEvent.KEYCODE_O -> 0x18 // EV_KEY_O
            KeyEvent.KEYCODE_P -> 0x19 // EV_KEY_P
            KeyEvent.KEYCODE_Q -> 0x10 // EV_KEY_Q
            KeyEvent.KEYCODE_R -> 0x13 // EV_KEY_R
            KeyEvent.KEYCODE_S -> 0x1F // EV_KEY_S
            KeyEvent.KEYCODE_T -> 0x14 // EV_KEY_T
            KeyEvent.KEYCODE_U -> 0x16 // EV_KEY_U
            KeyEvent.KEYCODE_V -> 0x2F // EV_KEY_V
            KeyEvent.KEYCODE_W -> 0x11 // EV_KEY_W
            KeyEvent.KEYCODE_X -> 0x2D // EV_KEY_X
            KeyEvent.KEYCODE_Y -> 0x15 // EV_KEY_Y
            KeyEvent.KEYCODE_Z -> 0x2C // EV_KEY_Z

            KeyEvent.KEYCODE_0 -> 0x0B // EV_KEY_0
            KeyEvent.KEYCODE_1 -> 0x02 // EV_KEY_1
            KeyEvent.KEYCODE_2 -> 0x03 // EV_KEY_2
            KeyEvent.KEYCODE_3 -> 0x04 // EV_KEY_3
            KeyEvent.KEYCODE_4 -> 0x05 // EV_KEY_4
            KeyEvent.KEYCODE_5 -> 0x06 // EV_KEY_5
            KeyEvent.KEYCODE_6 -> 0x07 // EV_KEY_6
            KeyEvent.KEYCODE_7 -> 0x08 // EV_KEY_7
            KeyEvent.KEYCODE_8 -> 0x09 // EV_KEY_8
            KeyEvent.KEYCODE_9 -> 0x0A // EV_KEY_9

            // Common non-alphanumeric keys
            KeyEvent.KEYCODE_SPACE -> 0x39 // EV_KEY_SPACE
            KeyEvent.KEYCODE_ENTER -> 0x1C // EV_KEY_ENTER
            KeyEvent.KEYCODE_DEL -> 0x0E // EV_KEY_BACKSPACE (Android DEL is backspace)
            KeyEvent.KEYCODE_TAB -> 0x0F // EV_KEY_TAB
            KeyEvent.KEYCODE_ESCAPE -> 0x01 // EV_KEY_ESC
            KeyEvent.KEYCODE_MINUS -> 0x0C // EV_KEY_MINUS
            KeyEvent.KEYCODE_EQUALS -> 0x0D // EV_KEY_EQUAL
            KeyEvent.KEYCODE_LEFT_BRACKET -> 0x1A // EV_KEY_LEFTBRACE
            KeyEvent.KEYCODE_RIGHT_BRACKET -> 0x1B // EV_KEY_RIGHTBRACE
            KeyEvent.KEYCODE_BACKSLASH -> 0x2B // EV_KEY_BACKSLASH
            KeyEvent.KEYCODE_SEMICOLON -> 0x27 // EV_KEY_SEMICOLON
            KeyEvent.KEYCODE_APOSTROPHE -> 0x28 // EV_KEY_APOSTROPHE
            KeyEvent.KEYCODE_GRAVE -> 0x29 // EV_KEY_GRAVE (backtick)
            KeyEvent.KEYCODE_COMMA -> 0x33 // EV_KEY_COMMA
            KeyEvent.KEYCODE_PERIOD -> 0x34 // EV_KEY_DOT
            KeyEvent.KEYCODE_SLASH -> 0x35 // EV_KEY_SLASH

            // Arrow & navigation keys
            KeyEvent.KEYCODE_DPAD_UP -> 0x67 // EV_KEY_UP
            KeyEvent.KEYCODE_DPAD_DOWN -> 0x6C // EV_KEY_DOWN
            KeyEvent.KEYCODE_DPAD_LEFT -> 0x69 // EV_KEY_LEFT
            KeyEvent.KEYCODE_DPAD_RIGHT -> 0x6A // EV_KEY_RIGHT
            KeyEvent.KEYCODE_MOVE_HOME -> 0x66 // EV_KEY_HOME
            KeyEvent.KEYCODE_MOVE_END -> 0x6B // EV_KEY_END
            KeyEvent.KEYCODE_PAGE_UP -> 0x68 // EV_KEY_PAGEUP
            KeyEvent.KEYCODE_PAGE_DOWN -> 0x6D // EV_KEY_PAGEDOWN
            KeyEvent.KEYCODE_INSERT -> 0x6E // EV_KEY_INSERT
            KeyEvent.KEYCODE_FORWARD_DEL -> 0x6F // EV_KEY_DELETE

            // Modifiers & locks
            KeyEvent.KEYCODE_CTRL_LEFT -> 0x1D
            KeyEvent.KEYCODE_CTRL_RIGHT -> 0x61
            KeyEvent.KEYCODE_SHIFT_LEFT -> 0x2A
            KeyEvent.KEYCODE_SHIFT_RIGHT -> 0x36
            KeyEvent.KEYCODE_ALT_LEFT -> 0x38
            KeyEvent.KEYCODE_ALT_RIGHT -> 0x64
            KeyEvent.KEYCODE_META_LEFT -> 0x7D
            KeyEvent.KEYCODE_META_RIGHT -> 0x7E
            KeyEvent.KEYCODE_CAPS_LOCK -> 0x3A

            // Function keys
            KeyEvent.KEYCODE_F1 -> 0x3B
            KeyEvent.KEYCODE_F2 -> 0x3C
            KeyEvent.KEYCODE_F3 -> 0x3D
            KeyEvent.KEYCODE_F4 -> 0x3E
            KeyEvent.KEYCODE_F5 -> 0x3F
            KeyEvent.KEYCODE_F6 -> 0x40
            KeyEvent.KEYCODE_F7 -> 0x41
            KeyEvent.KEYCODE_F8 -> 0x42
            KeyEvent.KEYCODE_F9 -> 0x43
            KeyEvent.KEYCODE_F10 -> 0x44
            KeyEvent.KEYCODE_F11 -> 0x57
            KeyEvent.KEYCODE_F12 -> 0x58

            // There is no direct mapping for these keys, so we use the SHIFT + key
            KeyEvent.KEYCODE_STAR -> 0x09 // EV_KEY_8 + SHIFT
            KeyEvent.KEYCODE_POUND -> 0x04 // EV_KEY_3 + SHIFT
            KeyEvent.KEYCODE_AT -> 0x03 // EV_KEY_2 + SHIFT
            KeyEvent.KEYCODE_PLUS -> 0x0D // EV_KEY_EQUAL + SHIFT
            // Default case for unmapped keys
            else -> -1
        }
    }

    fun shouldSyntheticallyPressShift(event: KeyEvent): Boolean {
        // KeyCodes that require a synthetic SHIFT press to be sent to the VM.
        val keysRequiringShiftOverride =
            setOf(
                KeyEvent.KEYCODE_AT,
                KeyEvent.KEYCODE_POUND,
                KeyEvent.KEYCODE_STAR,
                KeyEvent.KEYCODE_PLUS,
            )
        return event.keyCode in keysRequiringShiftOverride
    }

    inner class InputConnection : BaseInputConnection(this, false) {
        override fun sendKeyEvent(event: KeyEvent): Boolean {
            if (onLocalHotkey?.invoke(event) == true) {
                return true
            }
            if (onLinuxOsdKey?.invoke(event) == true) {
                return true
            }
            if (isNativeInputGrabActive() && !isSoftImeKeyEvent(event)) {
                if (event.action == KeyEvent.ACTION_UP) {
                    hwcClient?.releaseTrackedKeyEvent(event)
                }
                return !isAndroidPassthroughKey(event)
            }
            forwardKeyEvent(event)?.let { return it }
            if (event.isShiftPressed || shouldSyntheticallyPressShift(event)) {
                virtualMachine.sendKeyEvent(HARDWARE_KEYCODE_SHIFT, true)
            }
            val result =
                virtualMachine.sendKeyEvent(
                    convertAndroidKeyCodeToEvdevScanCode(event.keyCode),
                    event.action != MotionEvent.ACTION_UP,
                )
            if (event.isShiftPressed || shouldSyntheticallyPressShift(event)) {
                virtualMachine.sendKeyEvent(HARDWARE_KEYCODE_SHIFT, false)
            }
            return result
        }

        override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
            if (text != null) {
                hwcClient?.let {
                    it.sendUnicodeText(text)
                    return true
                }
                displayClient?.let {
                    it.sendUnicodeText(text)
                    return true
                }
            }
            return super.commitText(text, newCursorPosition)
        }

        override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
            if (beforeLength > 0 && afterLength == 0) {
                val count = beforeLength.coerceAtMost(16)
                hwcClient?.let { client ->
                    repeat(count) {
                        client.sendLinuxKeyCode(14.toShort(), true)
                        client.sendLinuxKeyCode(14.toShort(), false)
                    }
                    return true
                }
                displayClient?.let { client ->
                    repeat(count) {
                        client.sendKeysym(0xff08, true)
                        client.sendKeysym(0xff08, false)
                    }
                    return true
                }
            }
            return super.deleteSurroundingText(beforeLength, afterLength)
        }

        override fun performEditorAction(editorAction: Int): Boolean {
            hwcClient?.let {
                it.sendLinuxKeyCode(28.toShort(), true)
                it.sendLinuxKeyCode(28.toShort(), false)
                return true
            }
            displayClient?.let {
                it.sendKeysym(0xff0d, true)
                it.sendKeysym(0xff0d, false)
                return true
            }
            return super.performEditorAction(editorAction)
        }
    }

    override fun onCheckIsTextEditor(): Boolean =
        !hasHardwareQwertyKeyboard() || softImeRequested

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection? {
        if (hasHardwareQwertyKeyboard() && !softImeRequested) {
            outAttrs.inputType = InputType.TYPE_NULL
            return null
        }
        outAttrs.inputType =
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions =
            outAttrs.imeOptions or
                EditorInfo.IME_FLAG_NO_EXTRACT_UI or
                EditorInfo.IME_FLAG_NO_FULLSCREEN
        return InputConnection()
    }
}
