package app.fluentdisplay.android

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.util.Log
import android.view.Surface
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

/**
 * Hardware H.264 decoder (MediaCodec) rendering directly into a Surface.
 * The queue holds at most 2 access units; the output drain renders only the newest
 * decoded frame and releases stale frames without showing them.
 */
class VideoDecoder(
    private val surfaceProvider: () -> Surface?,
    private val onVideoSize: (Int, Int) -> Unit,
    private val onDecoderError: (String) -> Unit
) {
    data class Snapshot(
        val decodedFrames: Long,
        val renderedFrames: Long,
        val droppedFrames: Long,
        val decodeMs: Double,
        val renderMs: Double,
        val queueLatencyMs: Double,
        val inputToPhotonMs: Double,
        val codecName: String,
        val videoWidth: Int,
        val videoHeight: Int
    )

    private class FeedRecord(val receivedNanos: Long, val feedNanos: Long)

    private val lock = Any()
    private val queue = ArrayBlockingQueue<RtpDepacketizer.AccessUnit>(2)
    private val feedRecords = ArrayDeque<FeedRecord>()

    @Volatile private var running = false
    private var thread: Thread? = null

    private var decodedFrames = 0L
    private var renderedFrames = 0L
    private var droppedFrames = 0L
    private var decodeMs = 0.0
    private var renderMs = 0.0
    private var queueLatencyMs = 0.0
    private var inputToPhotonMs = 0.0
    private var codecName = "?"
    private var videoWidth = 0
    private var videoHeight = 0
    private var lastOutputNanos = 0L

    @Volatile private var pendingWidth = 1280
    @Volatile private var pendingHeight = 720

    fun setStreamSize(width: Int, height: Int) {
        if (width > 0) pendingWidth = width
        if (height > 0) pendingHeight = height
    }

    fun start() {
        if (running) return
        running = true
        thread = thread(name = "fd-video-decoder", start = true) { decodeLoop() }
    }

    fun stop() {
        running = false
        thread?.interrupt()
        thread = null
        synchronized(lock) {
            queue.clear()
            feedRecords.clear()
        }
    }

    /** Adds an access unit; returns false when an older queued frame had to be dropped. */
    fun enqueue(unit: RtpDepacketizer.AccessUnit): Boolean {
        synchronized(lock) {
            if (queue.size >= 2) {
                queue.poll()
                droppedFrames++
                queue.offer(unit)
                return false
            }
            return queue.offer(unit)
        }
    }

    /** Clears queued input (e.g. when a new stream starts). */
    fun flush() {
        synchronized(lock) {
            queue.clear()
            feedRecords.clear()
        }
    }

    fun snapshot(): Snapshot {
        synchronized(lock) {
            return Snapshot(
                decodedFrames = decodedFrames,
                renderedFrames = renderedFrames,
                droppedFrames = droppedFrames,
                decodeMs = decodeMs,
                renderMs = renderMs,
                queueLatencyMs = queueLatencyMs,
                inputToPhotonMs = inputToPhotonMs,
                codecName = codecName,
                videoWidth = videoWidth,
                videoHeight = videoHeight
            )
        }
    }

    private fun decodeLoop() {
        // Wait for the surface to become available (up to 5 s).
        var surface: Surface? = null
        val waitStart = System.nanoTime()
        while (running && surface == null) {
            surface = surfaceProvider()
            if (surface == null) {
                if ((System.nanoTime() - waitStart) > 5_000_000_000L) {
                    onDecoderError("Surface niet beschikbaar")
                    running = false
                    return
                }
                try {
                    Thread.sleep(20)
                } catch (_: InterruptedException) {
                    return
                }
            }
        }
        val targetSurface = surface ?: return

        var codec: MediaCodec? = null
        try {
            val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, pendingWidth, pendingHeight)
            format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            }
            // Realtime decoding hint: prioritize latency over power/quality and hint the operating rate.
            format.setInteger(MediaFormat.KEY_PRIORITY, 0)
            format.setInteger(MediaFormat.KEY_OPERATING_RATE, 60)
            codec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
            codec.configure(format, targetSurface, null, 0)
            codec.start()
            val decoder = codec
            codecName = decoder.name
            Log.i(TAG, "MediaCodec decoder: $codecName")

            var pendingUnit: RtpDepacketizer.AccessUnit? = null
            val info = MediaCodec.BufferInfo()

            while (running) {
                // 1) Feed at most one queued access unit.
                if (pendingUnit == null) {
                    pendingUnit = synchronized(lock) {
                        queue.poll()
                    } ?: run {
                        try {
                            queue.poll(1, TimeUnit.MILLISECONDS)
                        } catch (_: InterruptedException) {
                            null
                        }
                    }
                }
                if (pendingUnit != null) {
                    val inIndex = decoder.dequeueInputBuffer(1000)
                    if (inIndex >= 0) {
                        val input = decoder.getInputBuffer(inIndex)
                        if (input != null) {
                            input.clear()
                            input.put(pendingUnit.annexB)
                            val ptsUs = System.nanoTime() / 1000
                            val feedNanos = System.nanoTime()
                            synchronized(lock) {
                                feedRecords.addLast(FeedRecord(pendingUnit.receivedNanos, feedNanos))
                                while (feedRecords.size > 16) feedRecords.removeFirst()
                            }
                            decoder.queueInputBuffer(inIndex, 0, pendingUnit.annexB.size, ptsUs, 0)
                            pendingUnit = null
                        }
                    }
                }

                // 2) Drain all currently available outputs, keep only the newest one.
                var keepIndex = -1
                var keepRecord: FeedRecord? = null
                var keepDecoded = false
                drain@ while (true) {
                    val outIndex = decoder.dequeueOutputBuffer(info, 0)
                    when {
                        outIndex == MediaCodec.INFO_TRY_AGAIN_LATER -> break@drain
                        outIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                            val outFormat = decoder.outputFormat
                            val w = outFormat.getInteger(MediaFormat.KEY_WIDTH, 0)
                            val h = outFormat.getInteger(MediaFormat.KEY_HEIGHT, 0)
                            if (w > 0 && h > 0) {
                                synchronized(lock) {
                                    videoWidth = w
                                    videoHeight = h
                                }
                                onVideoSize(w, h)
                            }
                            continue@drain
                        }
                        outIndex == MediaCodec.INFO_OUTPUT_BUFFERS_CHANGED -> continue@drain
                        outIndex >= 0 -> {
                            val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                            if (isConfig || info.size == 0) {
                                decoder.releaseOutputBuffer(outIndex, false)
                                continue@drain
                            }
                            val record = synchronized(lock) { feedRecords.removeFirstOrNull() }
                            synchronized(lock) { decodedFrames++ }
                            if (keepIndex >= 0) {
                                // A newer frame is available: drop the older one without rendering.
                                decoder.releaseOutputBuffer(keepIndex, false)
                                synchronized(lock) { droppedFrames++ }
                            }
                            keepIndex = outIndex
                            keepRecord = record
                            keepDecoded = true
                        }
                    }
                }

                if (keepDecoded && keepIndex >= 0) {
                    val renderStart = System.nanoTime()
                    decoder.releaseOutputBuffer(keepIndex, true)
                    val renderEnd = System.nanoTime()
                    val rec = keepRecord
                    synchronized(lock) {
                        renderedFrames++
                        if (rec != null) {
                            val dec = (renderStart - rec.feedNanos) / 1_000_000.0
                            val q = maxOf(0.0, (rec.feedNanos - rec.receivedNanos) / 1_000_000.0)
                            val e2e = maxOf(0.0, (renderStart - rec.receivedNanos) / 1_000_000.0)
                            decodeMs = if (decodeMs == 0.0) dec else decodeMs * 0.9 + dec * 0.1
                            queueLatencyMs = if (queueLatencyMs == 0.0) q else queueLatencyMs * 0.9 + q * 0.1
                            inputToPhotonMs = if (inputToPhotonMs == 0.0) e2e else inputToPhotonMs * 0.9 + e2e * 0.1
                        }
                        val r = (renderEnd - renderStart) / 1_000_000.0
                        renderMs = if (renderMs == 0.0) r else renderMs * 0.9 + r * 0.1
                        lastOutputNanos = renderEnd
                    }
                }
            }
        } catch (e: Exception) {
            if (running) {
                Log.e(TAG, "Decoder error: ${e.message}", e)
                onDecoderError(e.message ?: e.javaClass.simpleName)
            }
        } finally {
            running = false
            try {
                codec?.stop()
            } catch (_: Exception) {
            }
            try {
                codec?.release()
            } catch (_: Exception) {
            }
        }
    }

    companion object {
        private const val TAG = "FluentDisplayDecoder"
    }
}
