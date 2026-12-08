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

import android.util.Log

/**
 * Shared-memory PipeWire -> AAudio low-latency client for local Linux desktop.
 *
 * Connects to <filesDir>/ipc/audio.sock, creates a 69632B ASharedMemory F32LE stereo ring, passes
 * its fd via SCM_RIGHTS, and responds to 'P'/'S' playback state commands.
 */
class LocalLinuxAAudioClient(private val audioSockPath: String) {
    private val lock = Any()
    private var nativeHandle: Long = 0L
    private var started: Boolean = false
    private var destroyed: Boolean = false

    fun start() {
        synchronized(lock) {
            if (destroyed) return
            if (nativeHandle == 0L) {
                nativeHandle = nativeCreate(audioSockPath)
                if (nativeHandle == 0L) {
                    Log.e(TAG, "Failed to initialize native AAudio shared memory client")
                    return
                }
            }
            if (!started) {
                started = true
                nativeStart(nativeHandle)
            }
        }
    }

    fun stop() {
        synchronized(lock) {
            if (nativeHandle != 0L && started) {
                started = false
                nativeStop(nativeHandle)
            }
        }
    }

    fun destroy() {
        val h: Long
        synchronized(lock) {
            if (destroyed) return
            destroyed = true
            started = false
            h = nativeHandle
            nativeHandle = 0L
        }
        if (h != 0L) {
            nativeStop(h)
            nativeDestroy(h)
        }
    }

    companion object {
        private const val TAG = "LocalLinuxAAudioClient"

        init {
            System.loadLibrary("linux_hwc_jni")
        }

        @JvmStatic private external fun nativeCreate(audioSockPath: String): Long

        @JvmStatic private external fun nativeStart(handle: Long)

        @JvmStatic private external fun nativeStop(handle: Long)

        @JvmStatic private external fun nativeDestroy(handle: Long)
    }
}
