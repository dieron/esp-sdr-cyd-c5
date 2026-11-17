package dev.espsdr.companion.protocol

import java.util.UUID
import kotlin.math.roundToLong

/*
 * Phone link protocol, version 1. Authoritative spec: docs/ble-gps-protocol.md.
 * This file is pure Kotlin (no Android types) so it can be unit tested on the
 * JVM and mirrored one to one by the iOS app.
 */

object Proto {
    const val VERSION = 1

    val SERVICE: UUID = UUID.fromString("c5d70001-5d2b-4f3a-9e61-0b1e5f7a3c42")
    val FIX: UUID = UUID.fromString("c5d70002-5d2b-4f3a-9e61-0b1e5f7a3c42")
    val CMD: UUID = UUID.fromString("c5d70003-5d2b-4f3a-9e61-0b1e5f7a3c42")
    val HIT: UUID = UUID.fromString("c5d70004-5d2b-4f3a-9e61-0b1e5f7a3c42")
    val INFO: UUID = UUID.fromString("c5d70005-5d2b-4f3a-9e61-0b1e5f7a3c42")
    /** Requests from the phone (firmware 0.5.0+; absent on older boards). */
    val REQ: UUID = UUID.fromString("c5d70006-5d2b-4f3a-9e61-0b1e5f7a3c42")

    /** Standard Client Characteristic Configuration descriptor. */
    val CCCD: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

    const val NAME_PREFIX = "ESP-SDR-"
    const val MTU = 64

    const val FIX_SIZE = 20
    const val CMD_SIZE = 4
    const val HIT_SIZE = 32
    const val REQ_SIZE = 4

    /** Default FIX period while connected, until the board sends STREAM. */
    const val DEFAULT_FIX_PERIOD_S = 5

    /** A HIT whose board FIX is further than this from the hit is placed by the phone. */
    const val PHONE_PLACE_MAX_AGE_S = 30

    const val NO_COORD = 0x7FFFFFFF
    const val U16_UNKNOWN = 0xFFFF

    // FIX flags
    const val FLAG_POSITION = 0x01
    const val FLAG_ALTITUDE = 0x02
    const val FLAG_TIME = 0x04
    const val FLAG_MOCK = 0x08

    // CMD ops
    const val OP_FIX_NOW = 1
    const val OP_STREAM = 2
    /** The board's answer to a REQ: argument = REQ op << 8 | status. */
    const val OP_REQ_REPLY = 3

    // REQ ops and reply status
    const val REQ_IDENT_CELL = 1
    const val REQ_OK = 0
    const val REQ_NOT_READY = 1
    const val REQ_BAD = 2
    const val REQ_UNKNOWN = 3

    // HIT sources
    const val SOURCE_FPV = 1
    const val SOURCE_RADAR = 2

    /** HIT source bit 7: the board's simulator was on (test data, not a real signal). */
    const val SOURCE_SIM_BIT = 0x80

    /** HIT source bit 6: the answer to a REQ from the phone (a check on demand, not a find). */
    const val SOURCE_REQ_BIT = 0x40
}

/** FPV VIDEO band table of the board (plug_fpv.c): rows A B E F R L, channels 1-8. */
object FpvBands {
    const val ROWS = "ABEFRL"
    private val MHZ = arrayOf(
        intArrayOf(5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725),
        intArrayOf(5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866),
        intArrayOf(5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945),
        intArrayOf(5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880),
        intArrayOf(5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917),
        intArrayOf(5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621),
    )

    /** MHz of a cell such as 'A', 7; null when it is not in the table. */
    fun mhz(band: Char, channel: Int): Int? {
        val r = ROWS.indexOf(band)
        return if (r < 0 || channel !in 1..8) null else MHZ[r][channel - 1]
    }
}

data class Req(val op: Int, val arg: Int)

object ReqCodec {
    fun encode(r: Req): ByteArray = LeWriter(Proto.REQ_SIZE).apply { u8(Proto.VERSION); u8(r.op); u16(r.arg) }.bytes

    /** REQ_IDENT_CELL: FPV VIDEO identifies cell [band][channel] now. */
    fun identCell(band: Char, channel: Int): Req {
        require(FpvBands.mhz(band, channel) != null) { "no cell $band$channel" }
        return Req(Proto.REQ_IDENT_CELL, band.code or (channel shl 8))
    }

    fun statusText(status: Int): String = when (status) {
        Proto.REQ_OK -> "accepted"
        Proto.REQ_NOT_READY -> "the board is not on the FPV VIDEO scan screen"
        Proto.REQ_BAD -> "the board does not know that cell"
        Proto.REQ_UNKNOWN -> "the board does not know this request"
        else -> "status $status"
    }
}

/** What the phone knows when it writes a FIX. */
data class FixData(
    val hasPosition: Boolean,
    val latitude: Double = 0.0,
    val longitude: Double = 0.0,
    /** WGS84 ellipsoid height in metres, null = unknown. */
    val altitudeM: Double? = null,
    /** Horizontal accuracy (radius) in metres, null = unknown. */
    val accuracyM: Double? = null,
    /** Phone UTC time when sent, Unix seconds. */
    val utcSeconds: Long,
    val timeValid: Boolean = true,
    /** Age of the position at send time, ms, null = unknown. */
    val ageMs: Long? = null,
    val mock: Boolean = false,
)

object FixCodec {
    fun encode(f: FixData): ByteArray {
        val w = LeWriter(Proto.FIX_SIZE)
        var flags = 0
        if (f.hasPosition) flags = flags or Proto.FLAG_POSITION
        if (f.hasPosition && f.altitudeM != null) flags = flags or Proto.FLAG_ALTITUDE
        if (f.timeValid) flags = flags or Proto.FLAG_TIME
        if (f.mock) flags = flags or Proto.FLAG_MOCK
        w.u8(Proto.VERSION)
        w.u8(flags)
        if (f.hasPosition) {
            w.i32(e7(f.latitude))
            w.i32(e7(f.longitude))
            w.i16(clamp(f.altitudeM?.roundToLong() ?: 0L, -32768, 32767).toInt())
            w.u16(f.accuracyM?.let { clamp((it * 10.0).roundToLong(), 0, 0xFFFF).toInt() } ?: Proto.U16_UNKNOWN)
        } else {
            w.i32(0)
            w.i32(0)
            w.i16(0)
            w.u16(Proto.U16_UNKNOWN)
        }
        w.u32(clamp(f.utcSeconds, 0, 0xFFFFFFFFL))
        val age = if (f.hasPosition) f.ageMs else null
        w.u16(age?.let { clamp((it + 50) / 100, 0, 0xFFFF).toInt() } ?: Proto.U16_UNKNOWN)
        return w.bytes
    }

    /** Inverse of [encode], used for display and tests. Null if too short. */
    fun decode(b: ByteArray): FixData? {
        if (b.size < Proto.FIX_SIZE) return null
        val r = LeReader(b)
        if (r.u8(0) < 1) return null
        val flags = r.u8(1)
        val hasPos = flags and Proto.FLAG_POSITION != 0
        val acc = r.u16(12)
        val age = r.u16(18)
        return FixData(
            hasPosition = hasPos,
            latitude = r.i32(2) / 1e7,
            longitude = r.i32(6) / 1e7,
            altitudeM = if (flags and Proto.FLAG_ALTITUDE != 0) r.i16(10).toDouble() else null,
            accuracyM = if (acc == Proto.U16_UNKNOWN) null else acc / 10.0,
            utcSeconds = r.u32(14),
            timeValid = flags and Proto.FLAG_TIME != 0,
            ageMs = if (age == Proto.U16_UNKNOWN) null else age * 100L,
            mock = flags and Proto.FLAG_MOCK != 0,
        )
    }

    private fun e7(deg: Double): Int = clamp((deg * 1e7).roundToLong(), Int.MIN_VALUE.toLong(), Int.MAX_VALUE.toLong()).toInt()
}

data class Cmd(val op: Int, val seq: Int, val arg: Int)

object CmdCodec {
    fun decode(b: ByteArray): Cmd? {
        if (b.size < Proto.CMD_SIZE) return null
        val r = LeReader(b)
        return Cmd(op = r.u8(0), seq = r.u8(1), arg = r.u16(2))
    }

    fun encode(c: Cmd): ByteArray = LeWriter(Proto.CMD_SIZE).apply { u8(c.op); u8(c.seq); u16(c.arg) }.bytes
}

data class Hit(
    val version: Int,
    /** 1 = FPV VIDEO, 2 = RADAR (bits 6 and 7 removed). */
    val source: Int,
    /** The board's simulator was on: test data, not a real signal. */
    val sim: Boolean,
    /** The answer to the phone's REQ (a check on demand), not a find. */
    val requested: Boolean = false,
    val seq: Int,
    val boot: Int,
    val freqMhz: Int,
    /** Band letter, null = none. */
    val band: Char?,
    /** Channel in band 1..8, 0 = none. */
    val channel: Int,
    val cls: Int,
    val levelDb: Int,
    /** Board UTC time of the hit, Unix seconds, 0 = board clock unknown. */
    val utcSeconds: Long,
    /** Board's last FIX, null when the board had none. */
    val latitude: Double?,
    val longitude: Double?,
    val accuracyM: Double?,
    /**
     * Time between the hit and the board FIX it carries, s (that FIX may be one
     * received just after the hit); null = none or >= 65535.
     */
    val fixGapS: Int?,
    val detail1: Int,
    val detail2: Int,
) {
    val hasPosition: Boolean get() = latitude != null && longitude != null
}

object HitCodec {
    /** Decodes one HIT record; null if it must be dropped (short or version 0). */
    fun decode(b: ByteArray): Hit? {
        if (b.size < Proto.HIT_SIZE) return null
        val r = LeReader(b)
        val version = r.u8(0)
        if (version < 1) return null
        val latRaw = r.i32(16)
        val lonRaw = r.i32(20)
        val hasPos = latRaw != Proto.NO_COORD && lonRaw != Proto.NO_COORD
        val acc = r.u16(24)
        val age = r.u16(26)
        val band = r.u8(8)
        val src = r.u8(1)
        return Hit(
            version = version,
            source = src and (Proto.SOURCE_SIM_BIT or Proto.SOURCE_REQ_BIT).inv() and 0xFF,
            sim = src and Proto.SOURCE_SIM_BIT != 0,
            requested = src and Proto.SOURCE_REQ_BIT != 0,
            seq = r.u16(2),
            boot = r.u16(4),
            freqMhz = r.u16(6),
            band = if (band == 0) null else band.toChar(),
            channel = r.u8(9),
            cls = r.u8(10),
            levelDb = r.i8(11),
            utcSeconds = r.u32(12),
            latitude = if (hasPos) latRaw / 1e7 else null,
            longitude = if (hasPos) lonRaw / 1e7 else null,
            accuracyM = if (!hasPos || acc == Proto.U16_UNKNOWN) null else acc / 10.0,
            fixGapS = if (age == Proto.U16_UNKNOWN) null else age,
            detail1 = r.u16(28),
            detail2 = r.u16(30),
        )
    }
}

object HitClass {
    const val PAL = 1
    const val NTSC = 2
    const val FM = 3
    const val DIGITAL = 4
    const val BURSTS = 5
    const val RADAR = 6

    val all = listOf(PAL, NTSC, FM, DIGITAL, BURSTS, RADAR)

    fun short(cls: Int): String = when (cls) {
        PAL -> "PAL"
        NTSC -> "NTSC"
        FM -> "FM"
        DIGITAL -> "Digital"
        BURSTS -> "Bursts"
        RADAR -> "Radar"
        else -> "Class $cls"
    }

    fun long(cls: Int): String = when (cls) {
        PAL -> "Analog video, PAL line sync"
        NTSC -> "Analog video, NTSC line sync"
        FM -> "FM carrier, no line sync"
        DIGITAL -> "Wideband continuous (digital video?)"
        BURSTS -> "Bursts (Wi-Fi or other packets)"
        RADAR -> "Pulsed radar"
        else -> "Unknown class $cls"
    }

    /** Human text for detail 1 / detail 2, or null when the class has none. */
    fun details(cls: Int, d1: Int, d2: Int): String? = when (cls) {
        PAL, NTSC -> "sync lock $d1 %"
        RADAR -> buildString {
            append("pulse width %.2f µs".format(d1 / 100.0))
            append(if (d2 == 0) ", PRI unknown" else ", PRI $d2 µs")
        }
        DIGITAL -> digitalDetails(d1, d2)
        else -> null
    }

    /**
     * Board firmware 0.5.0+: what the identification found (docs/ble-gps-protocol.md, class 4).
     * detail 1 = bandwidth MHz (low byte) | Wi-Fi verdict << 8, detail 2 = OFDM symbol, 0.1 µs.
     */
    fun digitalDetails(d1: Int, d2: Int): String? {
        if (d1 == 0 && d2 == 0) return null // not identified (older firmware)
        val parts = mutableListOf<String>()
        when (d1 shr 8) {
            1 -> parts += "not Wi-Fi"
            2 -> parts += "not Wi-Fi (weak Wi-Fi near)"
            3 -> parts += "Wi-Fi network"
            4 -> parts += "Wi-Fi frames"
            5 -> parts += "OpenIPC video link"
            6 -> parts += "no Wi-Fi channel here"
        }
        parts += if (d2 == 0) "no OFDM found" else "OFDM symbol %.1f µs".format(d2 / 10.0)
        if (d1 and 0xFF != 0) parts += "${d1 and 0xFF} MHz wide"
        return parts.joinToString(", ")
    }

    fun source(src: Int): String = when (src) {
        Proto.SOURCE_FPV -> "FPV VIDEO"
        Proto.SOURCE_RADAR -> "RADAR"
        else -> "source $src"
    }
}

/** A phone position sample (for placing hits). */
data class PhonePosition(
    val latitude: Double,
    val longitude: Double,
    val accuracyM: Double?,
    /** UTC time of the sample, ms. */
    val timeMs: Long,
)

data class Placement(
    val latitude: Double?,
    val longitude: Double?,
    val accuracyM: Double?,
    val placedByPhone: Boolean,
)

object HitPlacer {
    /**
     * Where to put a hit on the map. The board's own FIX is used when it is at
     * most 30 s from the hit; otherwise the phone places it, preferring the phone's
     * position at the hit's time (for hits queued while disconnected) and
     * falling back to its position at receipt.
     *
     * @param phoneAt phone position nearest to a UTC time (s), or null if none within 30 s
     * @param phoneNow phone's latest position at receipt, or null if none yet
     */
    fun place(hit: Hit, phoneAt: (Long) -> PhonePosition?, phoneNow: PhonePosition?): Placement {
        val age = hit.fixGapS
        if (hit.hasPosition && age != null && age <= Proto.PHONE_PLACE_MAX_AGE_S) {
            return Placement(hit.latitude, hit.longitude, hit.accuracyM, placedByPhone = false)
        }
        val phone = (if (hit.utcSeconds != 0L) phoneAt(hit.utcSeconds) else null) ?: phoneNow
        if (phone != null) {
            return Placement(phone.latitude, phone.longitude, phone.accuracyM, placedByPhone = true)
        }
        if (hit.hasPosition) {
            // Stale board position, but better than nothing.
            return Placement(hit.latitude, hit.longitude, hit.accuracyM, placedByPhone = false)
        }
        return Placement(null, null, null, placedByPhone = false)
    }
}

private fun clamp(v: Long, lo: Long, hi: Long): Long = if (v < lo) lo else if (v > hi) hi else v

internal class LeWriter(size: Int) {
    val bytes = ByteArray(size)
    private var p = 0

    fun u8(v: Int) {
        bytes[p++] = (v and 0xFF).toByte()
    }

    fun u16(v: Int) {
        u8(v)
        u8(v ushr 8)
    }

    fun i16(v: Int) = u16(v and 0xFFFF)

    fun u32(v: Long) {
        for (i in 0 until 4) u8(((v ushr (8 * i)) and 0xFF).toInt())
    }

    fun i32(v: Int) = u32(v.toLong() and 0xFFFFFFFFL)
}

internal class LeReader(private val b: ByteArray) {
    fun u8(o: Int): Int = b[o].toInt() and 0xFF
    fun i8(o: Int): Int = b[o].toInt()
    fun u16(o: Int): Int = u8(o) or (u8(o + 1) shl 8)
    fun i16(o: Int): Int = u16(o).toShort().toInt()
    fun u32(o: Int): Long = (u16(o).toLong()) or (u16(o + 2).toLong() shl 16)
    fun i32(o: Int): Int = u32(o).toInt()
}
