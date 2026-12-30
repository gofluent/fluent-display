package app.fluentdisplay.android

import android.net.Network
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.IOException
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.charset.StandardCharsets
import kotlin.concurrent.thread

/**
 * TCP control channel for Fluent Display protocol v1.
 * One connection attempt per instance; the Activity owns reconnect logic.
 */
class ControlClient(
    private val host: String,
    private val port: Int,
    private val udpPort: Int,
    private val network: Network?,
    private val clientName: String,
    private val clientId: String,
    private val token: String = "",
    private val pairingPin: String = "",
    private val videoTransport: String = "udp",
    private val onVideoPacket: ((ByteArray) -> Unit)? = null,
    private val defaults: StartDefaults,
    private val metricsProvider: () -> ClientMetrics,
    private val listener: Listener
) {
    data class StartDefaults(
        val width: Int = 1280,
        val height: Int = 720,
        val fps: Int = 60,
        val codec: String = "h264",
        val bitrateKbps: Int = 12000,
        val maxBitrateKbps: Int = 20000
    )

    data class ClientMetrics(
        val lossPercent: Double,
        val jitterMs: Double,
        val fps: Double,
        val decodedFps: Double,
        val droppedFrames: Int,
        val queueLatencyMs: Double,
        val decoderLoadPercent: Double
    )

    interface Listener {
        fun onConnected()
        fun onWelcome(hostName: String, hostId: String, supportedCodecs: List<String>, issuedToken: String?)
        fun onStreaming(width: Int, height: Int, encodedWidth: Int, encodedHeight: Int, fps: Double, codec: String, bitrateKbps: Int, maxBitrateKbps: Int, ssrc: Long)
        fun onStopped(reason: String)
        fun onError(code: String, message: String)
        fun onBitrate(bitrateKbps: Int)
        fun onHostStats(message: JSONObject)
        fun onClipboardData(text: String)
        fun onDisconnected(reason: String)
    }

    private val writeLock = Any()
    private var socket: Socket? = null
    @Volatile private var running = false
    @Volatile var rttMs: Double = 0.0
        private set
    @Volatile private var lastMessageNanos: Long = 0L
    private var scheduledThread: Thread? = null
    private var readThread: Thread? = null
    private var pingCounter = 0L
    @Volatile private var pendingPingId = -1L
    @Volatile private var pendingPingTimeMs = 0L

    fun start() {
        if (running) return
        running = true
        readThread = thread(name = "fd-control-read", start = true) { readLoop() }
    }

    fun stop(sendStop: Boolean = true) {
        if (!running) return
        running = false
        if (sendStop) {
            try {
                send(JSONObject().put("type", "stop"))
            } catch (_: Exception) {
            }
        }
        try {
            socket?.close()
        } catch (_: Exception) {
        }
        socket = null
        scheduledThread?.interrupt()
        scheduledThread = null
    }

    fun sendClipboardSet(text: String) {
        if (!running) return
        try {
            send(JSONObject().put("type", "clipboardSet").put("text", text))
        } catch (_: Exception) {
        }
    }

    fun sendClipboardGet() {
        if (!running) return
        try {
            send(JSONObject().put("type", "clipboardGet"))
        } catch (_: Exception) {
        }
    }

    fun requestKeyframe() {
        if (!running) return
        try {
            send(JSONObject().put("type", "keyframe"))
        } catch (_: Exception) {
        }
    }

    fun sendConfig(width: Int, height: Int, fps: Int, codec: String, bitrateKbps: Int, maxBitrateKbps: Int) {
        if (!running) return
        try {
            send(
                JSONObject()
                    .put("type", "config")
                    .put("width", width)
                    .put("height", height)
                    .put("fps", fps)
                    .put("codec", codec)
                    .put("bitrateKbps", bitrateKbps)
                    .put("maxBitrateKbps", maxBitrateKbps)
            )
        } catch (_: Exception) {
        }
    }

    fun sendBitrate(bitrateKbps: Int) {
        if (!running) return
        try {
            send(
                JSONObject()
                    .put("type", "config")
                    .put("bitrateKbps", bitrateKbps)
                    .put("maxBitrateKbps", defaults.maxBitrateKbps)
            )
        } catch (_: Exception) {
        }
    }

    private fun send(message: JSONObject) {
        synchronized(writeLock) {
            val s = socket ?: return
            val bytes = message.toString().toByteArray(StandardCharsets.UTF_8)
            if (bytes.size > 65536) throw IOException("control frame too large")
            val out = DataOutputStream(s.getOutputStream())
            out.writeInt(bytes.size)
            out.write(bytes)
            out.flush()
        }
    }

    private fun readLoop() {
        var disconnectReason = "verbinding verbroken"
        try {
            val s = Socket()
            if (network != null) {
                try {
                    // Force the control connection over the LAN/Wi-Fi network, bypassing an active VPN.
                    network.bindSocket(s)
                } catch (e: Exception) {
                    android.util.Log.w("FluentDisplayNet", "TCP bindSocket failed: ${e.message}")
                }
            } else {
                android.util.Log.w("FluentDisplayNet", "No LAN network selected for TCP socket")
            }
            s.tcpNoDelay = true
            s.connect(InetSocketAddress(host, port), 3000)
            socket = s
            lastMessageNanos = System.nanoTime()
            val hello = JSONObject()
                .put("type", "hello")
                .put("protocol", 1)
                .put("clientName", clientName)
                .put("clientId", clientId)
                .put("udpPort", udpPort)
            if (token.isNotEmpty()) hello.put("token", token)
            if (pairingPin.isNotEmpty()) hello.put("pairingPin", pairingPin)
            if (videoTransport == "tcp") hello.put("videoTransport", "tcp")
            send(hello)
            listener.onConnected()

            // Periodic ping + feedback thread.
            scheduledThread = thread(name = "fd-control-ping", start = true) {
                var lastPing = 0L
                var lastFeedback = 0L
                while (running) {
                    val nowNanos = System.nanoTime()
                    // Liveness: the host sends a heartbeat every second. If nothing arrives for
                    // 3 seconds the connection is gone (cable/Wi-Fi/host crash) even if TCP has
                    // not noticed yet; close the socket so the client stops immediately.
                    if (lastMessageNanos > 0 && nowNanos - lastMessageNanos > 3_000_000_000L) {
                        try {
                            socket?.close()
                        } catch (_: Exception) {
                        }
                        break
                    }
                    val nowMs = nowNanos / 1_000_000
                    try {
                        if (nowMs - lastPing >= 500) {
                            lastPing = nowMs
                            pingCounter++
                            pendingPingId = pingCounter
                            pendingPingTimeMs = nowMs
                            send(JSONObject().put("type", "ping").put("id", pingCounter).put("t", nowMs))
                        }
                        if (nowMs - lastFeedback >= 500) {
                            lastFeedback = nowMs
                            val m = metricsProvider()
                            send(
                                JSONObject()
                                    .put("type", "feedback")
                                    .put("lossPercent", m.lossPercent)
                                    .put("jitterMs", m.jitterMs)
                                    .put("rttMs", rttMs)
                                    .put("fps", m.fps)
                                    .put("decodedFps", m.decodedFps)
                                    .put("droppedFrames", m.droppedFrames)
                                    .put("queueLatencyMs", m.queueLatencyMs)
                                    .put("decoderLoadPercent", m.decoderLoadPercent)
                            )
                        }
                    } catch (_: Exception) {
                        if (!running) break
                    }
                    try {
                        Thread.sleep(50)
                    } catch (_: InterruptedException) {
                        break
                    }
                }
            }

            val input = DataInputStream(BufferedInputStream(s.getInputStream()))
            while (running) {
                val length: Int
                try {
                    length = input.readInt()
                } catch (e: IOException) {
                    if (running) disconnectReason = e.message ?: "verbinding verbroken"
                    break
                }
                if (length <= 0 || length > 65536) {
                    disconnectReason = "ongeldige control-frame lengte $length"
                    break
                }
                val payload = ByteArray(length)
                try {
                    input.readFully(payload)
                } catch (e: IOException) {
                    if (running) disconnectReason = e.message ?: "verbinding verbroken"
                    break
                }
                // In USB/ADB mode RTP packets are tunneled as raw binary frames on this connection
                // (RTP version 2 has the top two bits set: first byte 0x80).
                if (payload.isNotEmpty() && (payload[0].toInt() and 0xC0) == 0x80) {
                    try {
                        onVideoPacket?.invoke(payload)
                    } catch (e: Exception) {
                        android.util.Log.e("FluentDisplayRtp", "Video packet handling failed: ${e.message}", e)
                    }
                    continue
                }
                val obj = try {
                    JSONObject(String(payload, StandardCharsets.UTF_8))
                } catch (_: Exception) {
                    continue
                }
                handleMessage(obj)
            }
        } catch (e: Exception) {
            if (running) disconnectReason = e.message ?: e.javaClass.simpleName
        } finally {
            val wasRunning = running
            running = false
            try {
                socket?.close()
            } catch (_: Exception) {
            }
            socket = null
            scheduledThread?.interrupt()
            if (wasRunning) {
                listener.onDisconnected(disconnectReason)
            }
        }
    }

    private fun handleMessage(obj: JSONObject) {
        lastMessageNanos = System.nanoTime()
        when (obj.optString("type")) {
            "welcome" -> {
                val codecs = obj.optJSONArray("supportedCodecs")?.let { arr ->
                    (0 until arr.length()).map { arr.optString(it) }
                } ?: emptyList()
                val issued = obj.optString("token", "").takeIf { it.isNotEmpty() }
                listener.onWelcome(obj.optString("hostName", "Mac"), obj.optString("hostId", ""), codecs, issued)
                send(
                    JSONObject()
                        .put("type", "start")
                        .put("width", defaults.width)
                        .put("height", defaults.height)
                        .put("fps", defaults.fps)
                        .put("codec", defaults.codec)
                        .put("bitrateKbps", defaults.bitrateKbps)
                        .put("maxBitrateKbps", defaults.maxBitrateKbps)
                )
            }
            "streaming" -> {
                val encodedW = obj.optInt("encodedWidth", obj.optInt("width", defaults.width))
                val encodedH = obj.optInt("encodedHeight", obj.optInt("height", defaults.height))
                listener.onStreaming(
                    obj.optInt("width", defaults.width),
                    obj.optInt("height", defaults.height),
                    encodedW,
                    encodedH,
                    obj.optDouble("fps", defaults.fps.toDouble()),
                    obj.optString("codec", "h264"),
                    obj.optInt("bitrateKbps", defaults.bitrateKbps),
                    obj.optInt("maxBitrateKbps", defaults.maxBitrateKbps),
                    obj.optLong("ssrc", 0L)
                )
            }
            "heartbeat" -> {
                try {
                    send(JSONObject().put("type", "heartbeatAck").put("t", obj.getDouble("t")))
                } catch (_: Exception) {
                }
            }
            "ping" -> {
                try {
                    val pong = JSONObject().put("type", "pong")
                    if (obj.has("id")) pong.put("id", obj.get("id"))
                    if (obj.has("t")) pong.put("t", obj.get("t"))
                    send(pong)
                } catch (_: Exception) {
                }
            }
            "pong" -> {
                val id = obj.optLong("id", -1L)
                if (id == pendingPingId) {
                    val nowMs = System.nanoTime() / 1_000_000
                    val sample = (nowMs - pendingPingTimeMs).toDouble()
                    rttMs = if (rttMs <= 0.0) sample else rttMs * 0.8 + sample * 0.2
                }
            }
            "bitrate" -> listener.onBitrate(obj.optInt("bitrateKbps", defaults.bitrateKbps))
            "stats" -> listener.onHostStats(obj)
            "clipboardData" -> listener.onClipboardData(obj.optString("text", ""))
            "stopped" -> listener.onStopped(obj.optString("reason", "stopped"))
            "error" -> listener.onError(obj.optString("code", "error"), obj.optString("message", ""))
        }
    }
}
