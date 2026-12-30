package app.fluentdisplay.android

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayOutputStream

class RtpDepacketizerTest {
    private fun rtp(pt: Int, marker: Boolean, seq: Int, ts: Long, ssrc: Long, payload: ByteArray): ByteArray {
        val out = ByteArrayOutputStream()
        out.write(0x80)
        out.write((if (marker) 0x80 else 0x00) or (pt and 0x7F))
        out.write((seq shr 8) and 0xFF)
        out.write(seq and 0xFF)
        out.write(((ts shr 24) and 0xFF).toInt())
        out.write(((ts shr 16) and 0xFF).toInt())
        out.write(((ts shr 8) and 0xFF).toInt())
        out.write((ts and 0xFF).toInt())
        out.write(((ssrc shr 24) and 0xFF).toInt())
        out.write(((ssrc shr 16) and 0xFF).toInt())
        out.write(((ssrc shr 8) and 0xFF).toInt())
        out.write((ssrc and 0xFF).toInt())
        out.write(payload)
        return out.toByteArray()
    }

    @Test
    fun singleNalH264IdrProducesAnnexBAccessUnit() {
        val d = RtpDepacketizer()
        d.configure(RtpDepacketizer.Codec.H264, 0x11223344L)
        val nal = byteArrayOf(0x65, 0x01, 0x02, 0x03)
        val pkt = rtp(96, marker = true, seq = 1, ts = 90000, ssrc = 0x11223344L, payload = nal)
        val au = d.handlePacket(pkt, pkt.size, 1_000_000_000L)
        assertNotNull(au)
        assertArrayEquals(byteArrayOf(0, 0, 0, 1, 0x65, 0x01, 0x02, 0x03), au!!.annexB)
        assertTrue(au.isKeyframe)
        assertEquals(90000L, au.rtpTimestamp)
    }

    @Test
    fun fuaReassemblesFragmentedNal() {
        val d = RtpDepacketizer()
        d.configure(RtpDepacketizer.Codec.H264, 7L)
        val nal = ByteArray(203).also {
            it[0] = 0x65
            it[1] = 0x88.toByte()
            for (i in 2 until it.size) it[i] = (i and 0xFF).toByte()
        }
        val fragmentSize = 50
        var offset = 1
        var seq = 10
        var result: RtpDepacketizer.AccessUnit? = null
        while (offset < nal.size) {
            val end = minOf(offset + fragmentSize, nal.size)
            val start = offset == 1
            val last = end == nal.size
            val payload = ByteArrayOutputStream()
            payload.write(0x60 or 28) // FU indicator: NRI=3, type=28
            var fuHeader = 5 // IDR
            if (start) fuHeader = fuHeader or 0x80
            if (last) fuHeader = fuHeader or 0x40
            payload.write(fuHeader)
            payload.write(nal, offset, end - offset)
            val pkt = rtp(96, marker = last, seq = seq, ts = 1234, ssrc = 7L, payload = payload.toByteArray())
            val au = d.handlePacket(pkt, pkt.size, 1_000_000_000L)
            if (last) result = au
            offset = end
            seq++
        }
        assertNotNull(result)
        assertTrue(result!!.isKeyframe)
        val expected = ByteArrayOutputStream()
        expected.write(byteArrayOf(0, 0, 0, 1))
        expected.write(nal)
        assertArrayEquals(expected.toByteArray(), result.annexB)
    }

    @Test
    fun parameterSetsPrecedeIdrInSameAccessUnit() {
        val d = RtpDepacketizer()
        d.configure(RtpDepacketizer.Codec.H264, 9L)
        val sps = rtp(96, marker = false, seq = 1, ts = 90000, ssrc = 9L, payload = byteArrayOf(0x67, 0x42, 0x00))
        val pps = rtp(96, marker = false, seq = 2, ts = 90000, ssrc = 9L, payload = byteArrayOf(0x68, 0xCE.toByte(), 0x3C))
        val idr = rtp(96, marker = true, seq = 3, ts = 90000, ssrc = 9L, payload = byteArrayOf(0x65, 0x88.toByte()))
        assertNull(d.handlePacket(sps, sps.size, 0))
        assertNull(d.handlePacket(pps, pps.size, 0))
        val au = d.handlePacket(idr, idr.size, 0)
        assertNotNull(au)
        assertTrue(au!!.isKeyframe)
        val expected = byteArrayOf(
            0, 0, 0, 1, 0x67, 0x42, 0x00,
            0, 0, 0, 1, 0x68, 0xCE.toByte(), 0x3C,
            0, 0, 0, 1, 0x65, 0x88.toByte()
        )
        assertArrayEquals(expected, au.annexB)
    }

    @Test
    fun sequenceGapMarksAccessUnitCorruptedAndRequestsRecovery() {
        val d = RtpDepacketizer()
        d.configure(RtpDepacketizer.Codec.H264, 5L)
        val p1 = rtp(96, marker = false, seq = 1, ts = 0, ssrc = 5L, payload = byteArrayOf(0x41, 0x01))
        val p3 = rtp(96, marker = true, seq = 3, ts = 3000, ssrc = 5L, payload = byteArrayOf(0x41, 0x02))
        assertNull(d.handlePacket(p1, p1.size, 0))
        assertNull(d.handlePacket(p3, p3.size, 0))
        val s = d.snapshot()
        assertEquals(1L, s.lost)
        assertEquals(1L, s.droppedIncomplete)
        assertEquals(1L, s.lossEvents)
        assertEquals(0L, s.frames)
    }

    @Test
    fun wrongSsrcOrPayloadTypeIsRejected() {
        val d = RtpDepacketizer()
        d.configure(RtpDepacketizer.Codec.H264, 5L)
        val otherSsrc = rtp(96, marker = true, seq = 1, ts = 0, ssrc = 6L, payload = byteArrayOf(0x65, 0x01))
        assertNull(d.handlePacket(otherSsrc, otherSsrc.size, 0))
        val hevcPt = rtp(97, marker = true, seq = 2, ts = 0, ssrc = 5L, payload = byteArrayOf(0x26, 0x01, 0x55))
        assertNull(d.handlePacket(hevcPt, hevcPt.size, 0))
        assertEquals(2L, d.snapshot().bad)
    }

    @Test
    fun hevcSingleIdrIsKeyframe() {
        val d = RtpDepacketizer()
        d.configure(RtpDepacketizer.Codec.HEVC, 11L)
        val nal = byteArrayOf(0x26, 0x01, 0xAA.toByte(), 0xBB.toByte())
        val pkt = rtp(97, marker = true, seq = 1, ts = 0, ssrc = 11L, payload = nal)
        val au = d.handlePacket(pkt, pkt.size, 0)
        assertNotNull(au)
        assertTrue(au!!.isKeyframe)
        assertArrayEquals(byteArrayOf(0, 0, 0, 1, 0x26, 0x01, 0xAA.toByte(), 0xBB.toByte()), au.annexB)
    }

    @Test
    fun nonVclMarkerWithoutSliceIsDropped() {
        val d = RtpDepacketizer()
        d.configure(RtpDepacketizer.Codec.H264, 2L)
        val sei = rtp(96, marker = true, seq = 1, ts = 0, ssrc = 2L, payload = byteArrayOf(0x06, 0x05))
        assertNull(d.handlePacket(sei, sei.size, 0))
        assertEquals(1L, d.snapshot().droppedIncomplete)
        assertFalse(d.snapshot().frames > 0)
    }
}
