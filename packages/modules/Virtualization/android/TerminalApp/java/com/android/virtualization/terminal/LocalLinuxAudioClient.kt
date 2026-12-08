/*
 * Copyright (C) 2026 The Android Open Source Project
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

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.os.SystemClock
import android.util.Log
import com.android.virtualization.terminal.MainActivity.Companion.TAG
import java.io.IOException
import java.net.InetSocketAddress
import java.net.Socket
import java.util.concurrent.atomic.AtomicBoolean

class LocalLinuxAudioClient(
    private val host: String = "127.0.0.1",
    private val port: Int = 4713,
) {
    private val running = AtomicBoolean(false)
    private val sleepLock = Object()
    @Volatile private var workerThread: Thread? = null
    @Volatile private var activeSocket: Socket? = null

    fun start() {
        if (!running.compareAndSet(false, true)) {
            return
        }
        val thread = Thread({ runAudioLoop() }, "LocalLinuxAudioClient").apply {
            isDaemon = true
        }
        workerThread = thread
        thread.start()
    }

    fun stop() {
        running.set(false)
        synchronized(sleepLock) {
            sleepLock.notifyAll()
        }
        try {
            activeSocket?.close()
        } catch (_: IOException) {}
        workerThread?.interrupt()
        workerThread = null
    }

    private fun runAudioLoop() {
        val ownerThread = Thread.currentThread()
        var backoffMs = INITIAL_BACKOFF_MS
        while (running.get() && !ownerThread.isInterrupted && workerThread === ownerThread) {
            val connectedStartMs = SystemClock.elapsedRealtime()
            try {
                streamAudio(ownerThread)
            } catch (e: IOException) {
                if (running.get() && !ownerThread.isInterrupted && workerThread === ownerThread) {
                    Log.d(TAG, "LocalLinuxAudioClient stream ended (${e.message}), retrying in ${backoffMs}ms")
                }
            } catch (e: Exception) {
                if (running.get() && !ownerThread.isInterrupted && workerThread === ownerThread) {
                    Log.w(TAG, "LocalLinuxAudioClient error, retrying in ${backoffMs}ms", e)
                }
            }

            if (!running.get() || ownerThread.isInterrupted || workerThread !== ownerThread) {
                break
            }

            if (SystemClock.elapsedRealtime() - connectedStartMs >= STABLE_SESSION_MS) {
                backoffMs = INITIAL_BACKOFF_MS
            }
            waitBackoff(backoffMs)
            backoffMs = (backoffMs * 2).coerceAtMost(MAX_BACKOFF_MS)
        }
    }

    private fun waitBackoff(durationMs: Long) {
        synchronized(sleepLock) {
            if (!running.get()) return
            try {
                sleepLock.wait(durationMs)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
    }

    private fun streamAudio(ownerThread: Thread) {
        val sock = Socket()
        var track: AudioTrack? = null
        try {
            sock.tcpNoDelay = true
            sock.soTimeout = SOCKET_READ_TIMEOUT_MS
            sock.connect(InetSocketAddress(host, port), CONNECT_TIMEOUT_MS)
            if (!running.get() || ownerThread.isInterrupted || workerThread !== ownerThread) {
                return
            }
            activeSocket = sock

            val minBufBytes =
                AudioTrack.getMinBufferSize(SAMPLE_RATE, CHANNEL_MASK, ENCODING)
                    .coerceAtLeast(CHUNK_BYTES)
            val trackBufBytes = ((maxOf(minBufBytes * 2, CHUNK_BYTES * 4) + FRAME_BYTES - 1) / FRAME_BYTES) * FRAME_BYTES

            track =
                AudioTrack.Builder()
                    .setAudioAttributes(
                        AudioAttributes.Builder()
                            .setUsage(AudioAttributes.USAGE_MEDIA)
                            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                            .build()
                    )
                    .setAudioFormat(
                        AudioFormat.Builder()
                            .setSampleRate(SAMPLE_RATE)
                            .setEncoding(ENCODING)
                            .setChannelMask(CHANNEL_MASK)
                            .build()
                    )
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .setBufferSizeInBytes(trackBufBytes)
                    .build()

            if (track.state != AudioTrack.STATE_INITIALIZED) {
                throw IOException("AudioTrack failed to initialize (state=${track.state})")
            }

            Log.i(TAG, "Connected to local Linux audio server on $host:$port (${SAMPLE_RATE}Hz stereo PCM)")

            val input = sock.getInputStream()
            val buf = ByteArray(CHUNK_BYTES)
            var leftoverBytes = 0
            var isPlaying = false
            var lastSoundElapsedMs = SystemClock.elapsedRealtime()

            while (running.get() && !ownerThread.isInterrupted && workerThread === ownerThread) {
                val read =
                    try {
                        input.read(buf, leftoverBytes, buf.size - leftoverBytes)
                    } catch (e: java.net.SocketTimeoutException) {
                        if (isPlaying && SystemClock.elapsedRealtime() - lastSoundElapsedMs >= SILENCE_PAUSE_MS) {
                            track.pause()
                            track.flush()
                            isPlaying = false
                        }
                        continue
                    }

                if (read < 0) {
                    break
                }

                val totalBytes = leftoverBytes + read
                val alignedBytes = totalBytes - (totalBytes % FRAME_BYTES)
                val newLeftover = totalBytes - alignedBytes

                if (alignedBytes > 0) {
                    val now = SystemClock.elapsedRealtime()
                    if (hasNonZeroPcm(buf, alignedBytes)) {
                        lastSoundElapsedMs = now
                        if (!isPlaying) {
                            track.play()
                            isPlaying = true
                        }
                        writeToTrack(track, buf, alignedBytes)
                    } else if (isPlaying) {
                        if (now - lastSoundElapsedMs >= SILENCE_PAUSE_MS) {
                            track.pause()
                            track.flush()
                            isPlaying = false
                        } else {
                            writeToTrack(track, buf, alignedBytes)
                        }
                    }
                }

                if (newLeftover > 0) {
                    System.arraycopy(buf, alignedBytes, buf, 0, newLeftover)
                }
                leftoverBytes = newLeftover
            }
        } finally {
            try {
                if (track != null && track.state == AudioTrack.STATE_INITIALIZED) {
                    if (track.playState == AudioTrack.PLAYSTATE_PLAYING) {
                        track.pause()
                    }
                    track.flush()
                }
                track?.release()
            } catch (_: Exception) {}
            try {
                sock.close()
            } catch (_: IOException) {}
            if (activeSocket === sock) {
                activeSocket = null
            }
        }
    }

    private fun writeToTrack(track: AudioTrack, buf: ByteArray, length: Int) {
        var offset = 0
        while (offset < length && running.get()) {
            val written = track.write(buf, offset, length - offset, AudioTrack.WRITE_BLOCKING)
            if (written < 0) {
                throw IOException("AudioTrack.write failed: $written")
            }
            if (written == 0) {
                break
            }
            offset += written
        }
    }

    private fun hasNonZeroPcm(buf: ByteArray, length: Int): Boolean {
        for (i in 0 until length) {
            if (buf[i].toInt() != 0) {
                return true
            }
        }
        return false
    }

    companion object {
        private const val SAMPLE_RATE = 48000
        private const val CHANNEL_MASK = AudioFormat.CHANNEL_OUT_STEREO
        private const val ENCODING = AudioFormat.ENCODING_PCM_16BIT
        private const val FRAME_BYTES = 4 // 2 channels * 16-bit PCM
        private const val CHUNK_BYTES = 3840 // 20ms at 48kHz stereo 16-bit
        private const val SILENCE_PAUSE_MS = 2000L
        private const val CONNECT_TIMEOUT_MS = 1500
        private const val SOCKET_READ_TIMEOUT_MS = 1000
        private const val INITIAL_BACKOFF_MS = 500L
        private const val MAX_BACKOFF_MS = 5000L
        private const val STABLE_SESSION_MS = 5000L
    }
}
