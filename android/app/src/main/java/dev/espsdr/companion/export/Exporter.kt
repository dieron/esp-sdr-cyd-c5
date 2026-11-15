package dev.espsdr.companion.export

import android.content.Context
import android.content.Intent
import androidx.core.content.FileProvider
import dev.espsdr.companion.data.HitEntity
import dev.espsdr.companion.protocol.HitClass
import java.io.File
import java.time.Instant
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.util.Locale

enum class ExportFormat(val ext: String, val mime: String, val label: String) {
    CSV("csv", "text/csv", "CSV"),
    GPX("gpx", "application/gpx+xml", "GPX"),
    KML("kml", "application/vnd.google-earth.kml+xml", "KML"),
}

/** Text formats for the hit log (pure; no Android types). */
object HitFormats {
    private val iso = DateTimeFormatter.ISO_INSTANT

    fun isoTime(ms: Long): String = iso.format(Instant.ofEpochMilli(ms).atOffset(ZoneOffset.UTC).toInstant())

    private fun num(d: Double?, digits: Int) = d?.let { String.format(Locale.US, "%.${digits}f", it) } ?: ""

    private fun csvField(s: String): String =
        if (s.any { it == ',' || it == '"' || it == '\n' || it == '\r' }) "\"" + s.replace("\"", "\"\"") + "\"" else s

    private fun xml(s: String): String = s
        .replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
        .replace("\"", "&quot;").replace("'", "&apos;")

    fun title(h: HitEntity): String = (if (h.sim) "SIM " else "") + "${h.cell} ${h.freqMhz} MHz ${HitClass.short(h.cls)}"

    fun description(h: HitEntity): String = buildString {
        if (h.sim) append("SIM (board simulator, test data); ")
        append(HitClass.long(h.cls))
        append("; level ${if (h.levelDb >= 0) "+" else ""}${h.levelDb} dB")
        HitClass.details(h.cls, h.detail1, h.detail2)?.let { append("; $it") }
        append("; ${HitClass.source(h.source)}")
        h.accuracyM?.let { append("; accuracy ${num(it, 1)} m") }
        if (h.placedByPhone) append("; placed by phone")
        if (h.boardTime == 0L) append("; board clock unknown, time of receipt")
        append("; boot ${h.boot} seq ${h.seq}")
    }

    fun csv(hits: List<HitEntity>): String = buildString {
        append(
            "time_utc,received_utc,board_time_known,source,band,channel,cell,freq_mhz,class,class_name,level_db," +
                "lat,lon,accuracy_m,fix_gap_s,placed_by_phone,detail1,detail2,board,boot,seq,sim\r\n",
        )
        for (h in hits) {
            val f = listOf(
                isoTime(h.timeMs),
                isoTime(h.receivedAt),
                (h.boardTime != 0L).toString(),
                HitClass.source(h.source),
                h.band ?: "",
                if (h.channel > 0) h.channel.toString() else "",
                h.cell,
                h.freqMhz.toString(),
                h.cls.toString(),
                HitClass.short(h.cls),
                h.levelDb.toString(),
                num(h.lat, 7),
                num(h.lon, 7),
                num(h.accuracyM, 1),
                h.fixGapS?.toString() ?: "",
                h.placedByPhone.toString(),
                h.detail1.toString(),
                h.detail2.toString(),
                h.board,
                h.boot.toString(),
                h.seq.toString(),
                h.sim.toString(),
            )
            append(f.joinToString(",") { csvField(it) })
            append("\r\n")
        }
    }

    fun gpx(hits: List<HitEntity>): String = buildString {
        append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n")
        append("<gpx version=\"1.1\" creator=\"ESP-SDR Companion\" xmlns=\"http://www.topografix.com/GPX/1/1\">\n")
        append("  <metadata><name>ESP-SDR hits</name></metadata>\n")
        for (h in hits) {
            if (h.lat == null || h.lon == null) continue
            append("  <wpt lat=\"${num(h.lat, 7)}\" lon=\"${num(h.lon, 7)}\">\n")
            append("    <time>${isoTime(h.timeMs)}</time>\n")
            append("    <name>${xml(title(h))}</name>\n")
            append("    <desc>${xml(description(h))}</desc>\n")
            append("    <type>${xml(HitClass.short(h.cls))}</type>\n")
            append("  </wpt>\n")
        }
        append("</gpx>\n")
    }

    /** KML colours are aabbggrr. */
    private fun kmlColor(cls: Int): String = when (cls) {
        HitClass.PAL -> "ff3c3ce6"
        HitClass.NTSC -> "ff1e8cff"
        HitClass.FM -> "ffe6a01e"
        HitClass.DIGITAL -> "ffc850a0"
        HitClass.BURSTS -> "ff909090"
        HitClass.RADAR -> "ff32b432"
        else -> "ffffffff"
    }

    fun kml(hits: List<HitEntity>): String = buildString {
        append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n")
        append("<kml xmlns=\"http://www.opengis.net/kml/2.2\">\n<Document>\n  <name>ESP-SDR hits</name>\n")
        for (c in HitClass.all) {
            append("  <Style id=\"c$c\"><IconStyle><color>${kmlColor(c)}</color><scale>0.8</scale>")
            append("<Icon><href>http://maps.google.com/mapfiles/kml/shapes/placemark_circle.png</href></Icon>")
            append("</IconStyle></Style>\n")
        }
        for (h in hits) {
            if (h.lat == null || h.lon == null) continue
            append("  <Placemark>\n")
            append("    <name>${xml(title(h))}</name>\n")
            append("    <description>${xml(description(h))}</description>\n")
            append("    <TimeStamp><when>${isoTime(h.timeMs)}</when></TimeStamp>\n")
            if (h.cls in HitClass.all) append("    <styleUrl>#c${h.cls}</styleUrl>\n")
            append("    <Point><coordinates>${num(h.lon, 7)},${num(h.lat, 7)},0</coordinates></Point>\n")
            append("  </Placemark>\n")
        }
        append("</Document>\n</kml>\n")
    }

    fun render(format: ExportFormat, hits: List<HitEntity>): String = when (format) {
        ExportFormat.CSV -> csv(hits)
        ExportFormat.GPX -> gpx(hits)
        ExportFormat.KML -> kml(hits)
    }
}

object Exporter {
    /** Writes the file to cache/exports and opens the share sheet. Call off the main thread for the write. */
    fun writeFile(ctx: Context, format: ExportFormat, hits: List<HitEntity>): File {
        val dir = File(ctx.cacheDir, "exports").apply { mkdirs() }
        dir.listFiles()?.forEach { it.delete() }
        val stamp = DateTimeFormatter.ofPattern("yyyyMMdd-HHmmss").withZone(ZoneOffset.UTC).format(Instant.now())
        val f = File(dir, "esp-sdr-hits-$stamp.${format.ext}")
        f.writeText(HitFormats.render(format, hits), Charsets.UTF_8)
        return f
    }

    fun share(ctx: Context, format: ExportFormat, file: File) {
        val uri = FileProvider.getUriForFile(ctx, ctx.packageName + ".files", file)
        val send = Intent(Intent.ACTION_SEND)
            .setType(format.mime)
            .putExtra(Intent.EXTRA_STREAM, uri)
            .putExtra(Intent.EXTRA_SUBJECT, file.name)
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        ctx.startActivity(Intent.createChooser(send, "Share ${format.label}").addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
    }
}
