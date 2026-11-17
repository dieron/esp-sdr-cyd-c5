package dev.espsdr.companion

import dev.espsdr.companion.protocol.CmdCodec
import dev.espsdr.companion.protocol.FixCodec
import dev.espsdr.companion.protocol.FixData
import dev.espsdr.companion.protocol.Hit
import dev.espsdr.companion.protocol.HitClass
import dev.espsdr.companion.protocol.HitCodec
import dev.espsdr.companion.protocol.HitPlacer
import dev.espsdr.companion.protocol.PhonePosition
import dev.espsdr.companion.protocol.Proto
import dev.espsdr.companion.protocol.ReqCodec
import dev.espsdr.companion.protocol.FpvBands
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/*
 * Byte vectors below were written from docs/ble-gps-protocol.md with Python's
 * struct module (little-endian), independently of the Kotlin code:
 *   FIX  struct '<BBiihHIH'          (20 bytes)
 *   HIT  struct '<BBHHHBBBbIiiHHHH'  (32 bytes)
 *   REQ  struct '<BBH'               (4 bytes)
 */
class ProtocolTest {

    private fun hex(s: String): ByteArray =
        s.chunked(2).map { it.toInt(16).toByte() }.toByteArray()

    private fun ByteArray.hex() = joinToString("") { "%02x".format(it) }

    // ---- FIX ----

    @Test
    fun fixWithPositionAltitudeAccuracyAndAge() {
        val f = FixData(
            hasPosition = true,
            latitude = 50.4501234,
            longitude = 30.5234567,
            altitudeM = 187.3,
            accuracyM = 4.5,
            utcSeconds = 1763200000,
            ageMs = 1200,
        )
        // v1, flags 0x07, lat 504501234, lon 305234567, alt 187, acc 45 dm, utc, age 12
        assertEquals("0107f213121e87823112bb002d00004c18690c00", FixCodec.encode(f).hex())
    }

    @Test
    fun fixMockNegativeCoordsNoAltitudeUnknownAccuracy() {
        val f = FixData(
            hasPosition = true,
            latitude = -33.8688,
            longitude = -70.3456789,
            altitudeM = null,
            accuracyM = 7000.0, // 70000 dm does not fit: 65535 = unknown or more
            utcSeconds = 1763200001,
            ageMs = null,
            mock = true,
        )
        // flags = position | time | mock = 0x0D
        assertEquals("010d0008d0ebeb1912d60000ffff014c1869ffff", FixCodec.encode(f).hex())
    }

    @Test
    fun fixWithoutPositionStillCarriesTime() {
        val f = FixData(hasPosition = false, utcSeconds = 1763200002)
        val b = FixCodec.encode(f)
        assertEquals(Proto.FIX_SIZE, b.size)
        assertEquals("010400000000000000000000ffff024c1869ffff", b.hex())
    }

    @Test
    fun fixSmallAndNegativeValues() {
        val f = FixData(
            hasPosition = true, latitude = 1e-7, longitude = -1e-7,
            altitudeM = -12.0, accuracyM = 0.0, utcSeconds = 0, ageMs = 0,
        )
        assertEquals("010701000000fffffffff4ff0000000000000000", FixCodec.encode(f).hex())
    }

    @Test
    fun fixClampsAgeAndAltitude() {
        val f = FixData(
            hasPosition = true, latitude = 0.0, longitude = 0.0,
            altitudeM = 99999.0, accuracyM = 1.0, utcSeconds = 1, ageMs = 10_000_000,
        )
        val d = FixCodec.decode(FixCodec.encode(f))!!
        assertEquals(32767.0, d.altitudeM!!, 0.0)
        assertNull("age 65535 = unknown or more", d.ageMs)
    }

    @Test
    fun fixRoundTrip() {
        val f = FixData(
            hasPosition = true, latitude = 51.5007292, longitude = -0.1246254,
            altitudeM = 50.0, accuracyM = 3.2, utcSeconds = 1763200003, ageMs = 400, mock = true,
        )
        val d = FixCodec.decode(FixCodec.encode(f))!!
        assertEquals(f.latitude, d.latitude, 1e-7)
        assertEquals(f.longitude, d.longitude, 1e-7)
        assertEquals(50.0, d.altitudeM!!, 0.0)
        assertEquals(3.2, d.accuracyM!!, 1e-9)
        assertEquals(400L, d.ageMs)
        assertTrue(d.mock)
        assertTrue(d.timeValid)
    }

    // ---- CMD ----

    @Test
    fun cmdDecode() {
        val c = CmdCodec.decode(hex("02 07 0a 00".replace(" ", "")))!!
        assertEquals(Proto.OP_STREAM, c.op)
        assertEquals(7, c.seq)
        assertEquals(10, c.arg)
        assertEquals(Proto.OP_FIX_NOW, CmdCodec.decode(hex("01ff0000"))!!.op)
        assertEquals(0xFFFF, CmdCodec.decode(hex("0200ffff"))!!.arg)
    }

    @Test
    fun cmdShortIsDroppedTrailingIgnored() {
        assertNull(CmdCodec.decode(hex("010000")))
        assertNotNull(CmdCodec.decode(hex("0100000099")))
    }

    // ---- HIT ----

    @Test
    fun hitFpvWithPosition() {
        val h = HitCodec.decode(hex("01010102070064165203010c644c1869f213121e878231122d00030057000000"))!!
        assertEquals(1, h.version)
        assertEquals(Proto.SOURCE_FPV, h.source)
        assertEquals(513, h.seq)
        assertEquals(7, h.boot)
        assertEquals(5732, h.freqMhz)
        assertEquals('R', h.band)
        assertEquals(3, h.channel)
        assertEquals(1, h.cls)
        assertEquals(12, h.levelDb)
        assertEquals(1763200100L, h.utcSeconds)
        assertEquals(50.4501234, h.latitude!!, 1e-9)
        assertEquals(30.5234567, h.longitude!!, 1e-9)
        assertEquals(4.5, h.accuracyM!!, 1e-9)
        assertEquals(3, h.fixGapS)
        assertEquals(87, h.detail1)
        assertEquals(0, h.detail2)
    }

    // ---- REQ ----

    @Test
    fun reqIdentCell() {
        // struct.pack('<BBH', 1, 1, ord('A') | 7 << 8)
        assertEquals("01014107", ReqCodec.encode(ReqCodec.identCell('A', 7)).hex())
        assertEquals(5745, FpvBands.mhz('A', 7))
        assertEquals(5362, FpvBands.mhz('L', 1))
        assertNull(FpvBands.mhz('Z', 1))
        assertNull(FpvBands.mhz('A', 9))
    }

    @Test
    fun hitRequestedBitIsSplitFromSource() {
        // The board's answer to identcell A7: source 0x41, class 4, Wi-Fi verdict 2, no OFDM, no position.
        val h = HitCodec.decode(hex("01410100300071164107040000000000ffffff7fffffff7fffffffff00020000"))!!
        assertEquals(Proto.SOURCE_FPV, h.source)
        assertTrue(h.requested)
        assertFalse(h.sim)
        assertEquals('A', h.band)
        assertEquals(7, h.channel)
        assertEquals("not Wi-Fi (weak Wi-Fi near), no OFDM found", HitClass.digitalDetails(h.detail1, h.detail2))
        assertEquals("no Wi-Fi channel here, no OFDM found", HitClass.digitalDetails(6 shl 8, 0))
    }

    @Test
    fun hitSimBitIsSplitFromSource() {
        // Same record as hitFpvWithPosition but source byte 0x81: FPV VIDEO with the simulator on.
        val h = HitCodec.decode(hex("01810102070064165203010c644c1869f213121e878231122d00030057000000"))!!
        assertEquals(Proto.SOURCE_FPV, h.source)
        assertTrue(h.sim)
        assertEquals(5732, h.freqMhz)
        assertFalse(HitCodec.decode(hex("01010102070064165203010c644c1869f213121e878231122d00030057000000"))!!.sim)
        val radarSim = hex("0102ffff0200e015000006fd00000000ffffff7fffffff7fffffffff9600e803")
        radarSim[1] = 0x82.toByte()
        val r = HitCodec.decode(radarSim)!!
        assertEquals(Proto.SOURCE_RADAR, r.source)
        assertTrue(r.sim)
    }

    @Test
    fun hitRadarWithoutPositionOrClock() {
        val h = HitCodec.decode(hex("0102ffff0200e015000006fd00000000ffffff7fffffff7fffffffff9600e803"))!!
        assertEquals(Proto.SOURCE_RADAR, h.source)
        assertEquals(65535, h.seq)
        assertEquals(2, h.boot)
        assertEquals(5600, h.freqMhz)
        assertNull(h.band)
        assertEquals(0, h.channel)
        assertEquals(6, h.cls)
        assertEquals(-3, h.levelDb)
        assertEquals(0L, h.utcSeconds)
        assertFalse(h.hasPosition)
        assertNull(h.accuracyM)
        assertNull(h.fixGapS)
        assertEquals(150, h.detail1)
        assertEquals(1000, h.detail2)
    }

    @Test
    fun hitShortIsDroppedTrailingIgnored() {
        val full = hex("01010102070064165203010c644c1869f213121e878231122d00030057000000")
        assertNull(HitCodec.decode(full.copyOf(31)))
        val longer = full + byteArrayOf(1, 2, 3, 4)
        assertEquals(HitCodec.decode(full), HitCodec.decode(longer))
    }

    @Test
    fun hitVersionZeroIsDropped() {
        val b = hex("01010102070064165203010c644c1869f213121e878231122d00030057000000")
        b[0] = 0
        assertNull(HitCodec.decode(b))
    }

    // ---- placement ----

    private fun hit(lat: Double?, age: Int?, utc: Long = 1000) = Hit(
        version = 1, source = 1, sim = false, seq = 1, boot = 1, freqMhz = 5800, band = 'F', channel = 4,
        cls = 1, levelDb = 10, utcSeconds = utc, latitude = lat, longitude = lat?.let { 10.0 },
        accuracyM = 5.0, fixGapS = age, detail1 = 0, detail2 = 0,
    )

    private val phoneNow = PhonePosition(1.0, 2.0, 3.0, 2_000_000)
    private val phoneThen = PhonePosition(4.0, 5.0, 6.0, 1_000_000)

    @Test
    fun freshBoardFixIsKept() {
        val p = HitPlacer.place(hit(50.0, 30), { phoneThen }, phoneNow)
        assertFalse(p.placedByPhone)
        assertEquals(50.0, p.latitude!!, 0.0)
    }

    @Test
    fun staleBoardFixIsPlacedByPhoneAtHitTime() {
        val p = HitPlacer.place(hit(50.0, 31), { if (it == 1000L) phoneThen else null }, phoneNow)
        assertTrue(p.placedByPhone)
        assertEquals(4.0, p.latitude!!, 0.0)
    }

    @Test
    fun missingBoardFixUsesPhoneNowWhenNoTrackSample() {
        val p = HitPlacer.place(hit(null, null), { null }, phoneNow)
        assertTrue(p.placedByPhone)
        assertEquals(1.0, p.latitude!!, 0.0)
    }

    @Test
    fun unknownAgeCountsAsStale() {
        val p = HitPlacer.place(hit(50.0, null), { null }, phoneNow)
        assertTrue(p.placedByPhone)
    }

    @Test
    fun noPhoneFallsBackToStaleBoardFix() {
        val p = HitPlacer.place(hit(50.0, 300), { null }, null)
        assertFalse(p.placedByPhone)
        assertEquals(50.0, p.latitude!!, 0.0)
        val none = HitPlacer.place(hit(null, null), { null }, null)
        assertNull(none.latitude)
    }

    @Test
    fun digitalDetails() {
        assertNull(HitClass.details(HitClass.DIGITAL, 0, 0))
        assertEquals("not Wi-Fi, OFDM symbol 66.7 µs, 18 MHz wide",
            HitClass.details(HitClass.DIGITAL, (1 shl 8) or 18, 667))
        assertEquals("OpenIPC video link, OFDM symbol 3.2 µs, 17 MHz wide",
            HitClass.details(HitClass.DIGITAL, (5 shl 8) or 17, 32))
        assertEquals("not Wi-Fi, no OFDM found", HitClass.details(HitClass.DIGITAL, 1 shl 8, 0))
    }

    @Test
    fun uuidsMatchSpec() {
        assertEquals("c5d70001-5d2b-4f3a-9e61-0b1e5f7a3c42", Proto.SERVICE.toString())
        assertEquals("c5d70002-5d2b-4f3a-9e61-0b1e5f7a3c42", Proto.FIX.toString())
        assertEquals("c5d70003-5d2b-4f3a-9e61-0b1e5f7a3c42", Proto.CMD.toString())
        assertEquals("c5d70004-5d2b-4f3a-9e61-0b1e5f7a3c42", Proto.HIT.toString())
        assertEquals("c5d70005-5d2b-4f3a-9e61-0b1e5f7a3c42", Proto.INFO.toString())
        assertArrayEquals(hex("01020300"), CmdCodec.encode(dev.espsdr.companion.protocol.Cmd(1, 2, 3)))
    }
}
