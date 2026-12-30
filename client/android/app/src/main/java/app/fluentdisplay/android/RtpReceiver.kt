package app.fluentdisplay.android

import android.net.Network
import android.util.Log
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import kotlin.concurrent.thread

/** Receives RTP packets over UDP and feeds the depacketizer. */
class RtpReceiver(
    private val depacketizer: RtpDepacketizer,
    private val network: Network?,
    private val onAccessUnit: (RtpDepacketizer.AccessUnit) -> Unit,
    private val onLoss: () -> Unit
) {
    private var socket: DatagramSocket? = null
    @Volatile private var running = false
    private var thread: Thread? = null
    @Volatile var localPort: Int = 0
        private set
    @Volatile var lastPacketNanos: Long = 0L
        private set
    @Volatile var lastLossEventCount: Long = 0L

    /** Binds an ephemeral UDP port; must be called before hello is sent. */
    fun bind(): Int {
        val s = DatagramSocket(null)
        s.reuseAddress = true
        if (network != null) {
            try {
                // Bind to the LAN network explicitly so VPN/Tailscale does not intercept the UDP video path.
                network.bindSocket(s)
            } catch (e: Exception) {
                Log.w(TAG, "network.bindSocket(UDP) failed: ${e.message}")
            }
        }
        s.bind(InetSocketAddress("0.0.0.0", 0))
        try {
            s.receiveBufferSize = 4 * 1024 * 1024
        } catch (_: Exception) {
        }
        socket = s
        localPort = s.localPort
        Log.i(TAG, "UDP bound on port $localPort network=$network")
        return localPort
    }

    fun start() {
        if (running) return
        running = true
        thread = thread(name = "fd-rtp-receiver", start = true) { loop() }
    }

    private fun loop() {
        val s = socket ?: return
        try {
            s.soTimeout = 500
        } catch (_: Exception) {
        }
        val buffer = ByteArray(2048)
        while (running) {
            try {
                val packet = DatagramPacket(buffer, buffer.size)
                s.receive(packet)
                val now = System.nanoTime()
                lastPacketNanos = now
                val unit = depacketizer.handlePacket(packet.data, packet.length, now)
                if (unit != null) {
                    onAccessUnit(unit)
                }
                val stats = depacketizer.snapshot()
                if (stats.lossEvents > lastLossEventCount) {
                    lastLossEventCount = stats.lossEvents
                    onLoss()
                }
            } catch (_: SocketTimeoutException) {
            } catch (e: Exception) {
                if (running) Log.w(TAG, "RTP receive error: ${e.message}")
            }
        }
    }

    /** Feeds an RTP packet that arrived over the TCP control connection (USB/ADB mode). */
    private var tcpPackets: Long = 0

    fun feedPacket(data: ByteArray) {
        val now = System.nanoTime()
        lastPacketNanos = now
        tcpPackets++
        if (tcpPackets == 1L || tcpPackets % 300L == 0L) {
            Log.i(TAG, "TCP video packets received: $tcpPackets (last size ${data.size})")
        }
        val unit = depacketizer.handlePacket(data, data.size, now)
        if (unit != null) onAccessUnit(unit)
        val stats = depacketizer.snapshot()
        if (stats.lossEvents > lastLossEventCount) {
            lastLossEventCount = stats.lossEvents
            onLoss()
        }
    }

    fun stop() {
        running = false
        try {
            socket?.close()
        } catch (_: Exception) {
        }
        socket = null
        thread?.interrupt()
        thread = null
    }

    companion object {
        private const val TAG = "FluentDisplayRtp"
    }
}
