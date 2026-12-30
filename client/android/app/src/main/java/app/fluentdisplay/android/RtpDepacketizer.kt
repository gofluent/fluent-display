package app.fluentdisplay.android

import java.io.ByteArrayOutputStream
import kotlin.math.abs

/**
 * RTP/AVP depacketizer for Fluent Display protocol v1.
 * H.264: RFC 6184 single NAL units + FU-A (primary path).
 * HEVC: RFC 7798 single NAL units + FU (best effort).
 * Produces Annex-B access units (one per video frame, complete when the marker bit arrives).
 */
class RtpDepacketizer {
    enum class Codec(val payloadType: Int, val mime: String) {
        H264(96, "video/avc"),
        HEVC(97, "video/hevc");

        companion object {
            fun fromName(name: String): Codec = if (name.equals("hevc", ignoreCase = true)) HEVC else H264
            fun fromPayloadType(pt: Int): Codec? = entries.firstOrNull { it.payloadType == pt }
        }
    }

    class AccessUnit(
        val annexB: ByteArray,
        val rtpTimestamp: Long,
        val isKeyframe: Boolean,
        val receivedNanos: Long,
        val sequence: Long
    )

    data class Stats(
        val packets: Long,
        val bytes: Long,
        val lost: Long,
        val outOfOrder: Long,
        val bad: Long,
        val frames: Long,
        val droppedIncomplete: Long,
        val jitterMs: Double,
        val lossEvents: Long
    )

    private val lock = Any()
    private var codec = Codec.H264
    private var expectedSsrc: Long = -1L

    private var lastSeq = -1
    private var seqInitialized = false

    private var currentAu = ByteArrayOutputStream()
    private var hasVcl = false
    private var auKeyframe = false
    private var auCorrupted = false
    private var auFirstArrivalNanos = 0L

    private var fuActive = false
    private var fuBuffer = ByteArrayOutputStream()
    private var fuType = 0

    private var packets = 0L
    private var bytes = 0L
    private var lost = 0L
    private var outOfOrder = 0L
    private var bad = 0L
    private var frames = 0L
    private var droppedIncomplete = 0L
    private var lossEvents = 0L
    private var lastTransitSec = -1.0
    private var jitterSec = 0.0
    private var auSequence = 0L

    /** (Re)configures the expected codec/SSRC and discards any partial frame. */
    fun configure(codec: Codec, ssrc: Long) {
        synchronized(lock) {
            this.codec = codec
            this.expectedSsrc = ssrc
            resetSequence()
            resetAu()
            currentAu = ByteArrayOutputStream()
        }
    }

    fun reset() {
        synchronized(lock) {
            resetSequence()
            resetAu()
            currentAu = ByteArrayOutputStream()
            lastTransitSec = -1.0
            jitterSec = 0.0
        }
    }

    private fun resetSequence() {
        lastSeq = -1
        seqInitialized = false
    }

    private fun resetAu() {
        currentAu.reset()
        hasVcl = false
        auKeyframe = false
        auCorrupted = false
        auFirstArrivalNanos = 0L
        fuActive = false
        fuBuffer = ByteArrayOutputStream()
        fuType = 0
    }

    /** Processes one received UDP packet; returns a completed access unit when the marker bit arrives. */
    fun handlePacket(data: ByteArray, length: Int, arrivalNanos: Long): AccessUnit? {
        synchronized(lock) {
            if (length < 12) {
                bad++
                return null
            }
            val b0 = data[0].toInt() and 0xFF
            val b1 = data[1].toInt() and 0xFF
            if ((b0 shr 6) != 2) {
                bad++
                return null
            }
            val marker = (b1 and 0x80) != 0
            val pt = b1 and 0x7F
            val packetCodec = Codec.fromPayloadType(pt)
            if (packetCodec == null || packetCodec != codec) {
                bad++
                return null
            }
            val seq = u16(data, 2)
            val timestamp = u32(data, 4)
            val ssrc = u32(data, 8)
            if (expectedSsrc >= 0 && ssrc != expectedSsrc) {
                bad++
                return null
            }

            packets++
            bytes += length.toLong()

            // Sequence tracking / loss detection.
            var gapLoss = 0L
            if (seqInitialized) {
                val delta = (seq - lastSeq) and 0xFFFF
                if (delta == 0) {
                    outOfOrder++
                    return null
                } else if (delta > 1) {
                    if (delta > 30000) {
                        outOfOrder++
                    } else {
                        gapLoss = (delta - 1).toLong()
                        lost += gapLoss
                        lossEvents++
                        auCorrupted = true
                    }
                }
            }
            lastSeq = seq
            seqInitialized = true

            // RFC 3550 interarrival jitter (seconds).
            val arrivalSec = arrivalNanos / 1_000_000_000.0
            val transit = arrivalSec - (timestamp / 90000.0)
            if (lastTransitSec >= 0) {
                val d = abs(transit - lastTransitSec)
                jitterSec += (d - jitterSec) / 16.0
            }
            lastTransitSec = transit

            if (auFirstArrivalNanos == 0L && currentAu.size() == 0 && !fuActive) {
                auFirstArrivalNanos = arrivalNanos
            }
            if (length > 12) {
                val payloadOffset = 12 + ((b0 and 0x0F) * 4) // CSRC count is 0 in v1, kept for completeness
                if (payloadOffset > length) {
                    bad++
                    auCorrupted = true
                } else {
                    val payloadLen = length - payloadOffset
                    if (codec == Codec.H264) {
                        processH264(data, payloadOffset, payloadLen)
                    } else {
                        processHevc(data, payloadOffset, payloadLen)
                    }
                }
            }

            if (!marker) {
                return null
            }
            // End of access unit.
            val complete = !auCorrupted && hasVcl && currentAu.size() > 4
            val unit = if (complete) {
                frames++
                AccessUnit(currentAu.toByteArray(), timestamp, auKeyframe, if (auFirstArrivalNanos > 0) auFirstArrivalNanos else arrivalNanos, ++auSequence)
            } else {
                droppedIncomplete++
                null
            }
            resetAu()
            return unit
        }
    }

    private fun processH264(data: ByteArray, offset: Int, len: Int) {
        val type = data[offset].toInt() and 0x1F
        when {
            type == 28 -> { // FU-A
                if (len < 3) {
                    bad++
                    auCorrupted = true
                    return
                }
                val indicator = data[offset].toInt() and 0xFF
                val fuHeader = data[offset + 1].toInt() and 0xFF
                val start = (fuHeader and 0x80) != 0
                val end = (fuHeader and 0x40) != 0
                val nalType = fuHeader and 0x1F
                if (start) {
                    fuActive = true
                    fuBuffer = ByteArrayOutputStream()
                    fuBuffer.write((indicator and 0xE0) or nalType)
                    fuType = nalType
                }
                if (!fuActive) {
                    auCorrupted = true
                    return
                }
                if (len > 2) {
                    fuBuffer.write(data, offset + 2, len - 2)
                }
                if (end) {
                    finishNal(fuBuffer.toByteArray(), fuType)
                    fuActive = false
                }
            }
            type in 1..23 -> {
                finishNal(data.copyOfRange(offset, offset + len), type)
            }
            else -> { // SPS/PPS/SEI/AUD and other non-VCL units are copied into the access unit.
                appendNal(data, offset, len)
            }
        }
    }

    private fun processHevc(data: ByteArray, offset: Int, len: Int) {
        if (len < 2) {
            bad++
            auCorrupted = true
            return
        }
        val b0 = data[offset].toInt() and 0xFF
        val type = (b0 shr 1) and 0x3F
        when {
            type == 49 -> { // FU
                if (len < 4) {
                    bad++
                    auCorrupted = true
                    return
                }
                val fuHeader = data[offset + 2].toInt() and 0xFF
                val start = (fuHeader and 0x80) != 0
                val end = (fuHeader and 0x40) != 0
                val fuNalType = fuHeader and 0x3F
                if (start) {
                    fuActive = true
                    fuBuffer = ByteArrayOutputStream()
                    val reconstructedB0 = (b0 and 0x81) or (fuNalType shl 1)
                    fuBuffer.write(reconstructedB0)
                    fuBuffer.write(data[offset + 1].toInt() and 0xFF)
                    fuType = fuNalType
                }
                if (!fuActive) {
                    auCorrupted = true
                    return
                }
                if (len > 3) {
                    fuBuffer.write(data, offset + 3, len - 3)
                }
                if (end) {
                    finishNal(fuBuffer.toByteArray(), fuType)
                    fuActive = false
                }
            }
            type in 0..47 -> {
                finishNal(data.copyOfRange(offset, offset + len), type)
            }
            else -> {
                appendNal(data, offset, len)
            }
        }
    }

    private fun finishNal(nal: ByteArray, type: Int) {
        if (nal.isEmpty()) return
        if (codec == Codec.H264) {
            if (type == 5) auKeyframe = true
            if (type in 1..5) hasVcl = true
        } else {
            if (type in 19..21) auKeyframe = true
            if (type in 0..31) hasVcl = true
        }
        currentAu.write(START_CODE)
        currentAu.write(nal)
    }

    private fun appendNal(data: ByteArray, offset: Int, len: Int) {
        currentAu.write(START_CODE)
        currentAu.write(data, offset, len)
    }

    fun snapshot(): Stats {
        synchronized(lock) {
            return Stats(
                packets = packets,
                bytes = bytes,
                lost = lost,
                outOfOrder = outOfOrder,
                bad = bad,
                frames = frames,
                droppedIncomplete = droppedIncomplete,
                jitterMs = jitterSec * 1000.0,
                lossEvents = lossEvents
            )
        }
    }

    companion object {
        private val START_CODE = byteArrayOf(0, 0, 0, 1)

        private fun u16(b: ByteArray, o: Int): Int =
            ((b[o].toInt() and 0xFF) shl 8) or (b[o + 1].toInt() and 0xFF)

        private fun u32(b: ByteArray, o: Int): Long =
            ((b[o].toLong() and 0xFF) shl 24) or
                ((b[o + 1].toLong() and 0xFF) shl 16) or
                ((b[o + 2].toLong() and 0xFF) shl 8) or
                (b[o + 3].toLong() and 0xFF)
    }
}
