package dev.espsdr.companion

import dev.espsdr.companion.data.HitEntity
import dev.espsdr.companion.export.HitFormats
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class ExportTest {
    private fun hit(id: Long, lat: Double?, phone: Boolean = false, boardTime: Long = 1763200100) = HitEntity(
        id = id, board = "AA:BB:CC:DD:EE:FF", boot = 7, seq = id.toInt(), source = 1, freqMhz = 5732,
        band = "R", channel = 3, cls = 1, levelDb = 12, boardTime = boardTime, receivedAt = 1763200105_000,
        lat = lat, lon = lat?.let { 30.5 }, accuracyM = 4.5, fixGapS = 3, placedByPhone = phone,
        detail1 = 87, detail2 = 0,
    )

    @Test
    fun csvHasHeaderAndOneLinePerHit() {
        val csv = HitFormats.csv(listOf(hit(1, 50.45), hit(2, null)))
        val lines = csv.trimEnd().split("\r\n")
        assertEquals(3, lines.size)
        assertTrue(lines[0].startsWith("time_utc,"))
        val cols = lines[0].split(",").size
        assertEquals(cols, lines[1].split(",").size)
        assertTrue(lines[1].startsWith("2025-11-15T09:48:20Z,"))
        assertTrue(lines[1].contains(",R3,5732,1,PAL,12,50.4500000,30.5000000,4.5,3,false,87,0,"))
        assertTrue("no position leaves lat/lon empty", lines[2].contains(",12,,,4.5,"))
        assertTrue(lines[0].endsWith(",seq,sim"))
        assertTrue(lines[1].endsWith(",7,1,false"))
        val sim = HitFormats.csv(listOf(hit(3, 1.0).copy(sim = true))).trimEnd().split("\r\n")[1]
        assertTrue(sim.endsWith(",true"))
        assertTrue(HitFormats.gpx(listOf(hit(3, 1.0).copy(sim = true))).contains("<name>SIM R3 5732 MHz PAL</name>"))
    }

    @Test
    fun gpxAndKmlSkipHitsWithoutPosition() {
        val list = listOf(hit(1, 50.45, phone = true), hit(2, null))
        val gpx = HitFormats.gpx(list)
        assertEquals(1, Regex("<wpt ").findAll(gpx).count())
        assertTrue(gpx.contains("<wpt lat=\"50.4500000\" lon=\"30.5000000\">"))
        assertTrue(gpx.contains("placed by phone"))
        val kml = HitFormats.kml(list)
        assertEquals(1, Regex("<Placemark>").findAll(kml).count())
        assertTrue(kml.contains("<coordinates>30.5000000,50.4500000,0</coordinates>"))
        assertTrue(kml.contains("<styleUrl>#c1</styleUrl>"))
    }

    @Test
    fun unknownBoardClockUsesReceiptTime() {
        val h = hit(1, 50.0, boardTime = 0)
        assertEquals(1763200105_000, h.timeMs)
        assertTrue(HitFormats.csv(listOf(h)).lines()[1].contains(",false,FPV VIDEO,"))
    }
}
