package dev.espsdr.companion.ui

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothManager
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.Intent
import android.location.LocationManager
import android.net.Uri
import android.os.Build
import android.os.ParcelUuid
import android.os.PowerManager
import android.os.SystemClock
import android.provider.Settings
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.location.LocationManagerCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import dev.espsdr.companion.data.AppState
import dev.espsdr.companion.data.CheckState
import dev.espsdr.companion.data.HitEntity
import dev.espsdr.companion.data.LinkState
import dev.espsdr.companion.data.LinkStatus
import dev.espsdr.companion.data.LogEntity
import dev.espsdr.companion.data.Prefs
import dev.espsdr.companion.protocol.FpvBands
import dev.espsdr.companion.protocol.HitClass
import dev.espsdr.companion.protocol.Proto
import dev.espsdr.companion.service.CompanionService
import kotlinx.coroutines.delay
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlin.math.roundToInt

// ------------------------------------------------------------------ helpers

fun classColor(cls: Int): Color = when (cls) {
    HitClass.PAL -> Color(0xFFE63C3C)
    HitClass.NTSC -> Color(0xFFFF8C1E)
    HitClass.FM -> Color(0xFF1EA0E6)
    HitClass.DIGITAL -> Color(0xFFA050C8)
    HitClass.BURSTS -> Color(0xFF909090)
    HitClass.RADAR -> Color(0xFF32B432)
    else -> Color(0xFF606060)
}

private val timeFmt = DateTimeFormatter.ofPattern("HH:mm:ss").withZone(ZoneId.systemDefault())
private val dateTimeFmt = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss").withZone(ZoneId.systemDefault())

fun fmtTime(ms: Long): String = timeFmt.format(Instant.ofEpochMilli(ms))
fun fmtDateTime(ms: Long): String = dateTimeFmt.format(Instant.ofEpochMilli(ms))

fun ago(ms: Long, now: Long): String {
    val s = ((now - ms) / 1000).coerceAtLeast(0)
    return when {
        s < 60 -> "$s s ago"
        s < 3600 -> "${s / 60} min ago"
        else -> "${s / 3600} h ${(s % 3600) / 60} min ago"
    }
}

fun fmtCoord(lat: Double, lon: Double) = String.format(Locale.US, "%.6f, %.6f", lat, lon)

fun signedDb(v: Int) = if (v >= 0) "+$v dB" else "$v dB"

@Composable
fun nowTicker(): Long {
    val now by produceState(System.currentTimeMillis()) {
        while (true) {
            delay(1000)
            value = System.currentTimeMillis()
        }
    }
    return now
}

/** Increments every time the activity resumes (to re-check permissions etc.). */
@Composable
fun resumeCounter(): Int {
    var n by remember { mutableIntStateOf(0) }
    val owner = LocalLifecycleOwner.current
    DisposableEffect(owner) {
        val obs = LifecycleEventObserver { _, e -> if (e == Lifecycle.Event.ON_RESUME) n++ }
        owner.lifecycle.addObserver(obs)
        onDispose { owner.lifecycle.removeObserver(obs) }
    }
    return n
}

@Composable
private fun Section(title: String, content: @Composable () -> Unit) {
    Card(Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 6.dp)) {
        Column(Modifier.padding(14.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            Text(title, style = MaterialTheme.typography.titleMedium)
            content()
        }
    }
}

@Composable
private fun KV(k: String, v: String) {
    Row(Modifier.fillMaxWidth()) {
        Text(k, Modifier.width(120.dp), style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
        Text(v, style = MaterialTheme.typography.bodyMedium)
    }
}

@Composable
private fun Dot(color: Color, size: Int = 12) {
    Box(Modifier.size(size.dp).background(color, CircleShape))
}

/** A small selectable box (band letter or channel number). */
@Composable
private fun Pick(label: String, selected: Boolean, onClick: () -> Unit) {
    val shape = RoundedCornerShape(6.dp)
    Box(
        Modifier
            .size(32.dp)
            .background(if (selected) MaterialTheme.colorScheme.primary else Color.Transparent, shape)
            .border(1.dp, MaterialTheme.colorScheme.outline, shape)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        Text(
            label,
            fontWeight = FontWeight.SemiBold,
            color = if (selected) MaterialTheme.colorScheme.onPrimary else MaterialTheme.colorScheme.onSurface,
        )
    }
}

/** Ask the board's FPV VIDEO scan to identify one channel now (REQ_IDENT_CELL). */
@Composable
private fun CellCheckSection(running: Boolean, haveBoard: Boolean, now: Long) {
    val ctx = LocalContext.current
    val check by AppState.cellCheck.collectAsStateWithLifecycle()
    var band by remember { mutableStateOf(check?.band ?: 'A') }
    var channel by remember { mutableIntStateOf(check?.channel ?: 1) }
    Section("Check a channel") {
        Text(
            "The board's FPV VIDEO scan identifies one channel now: Wi-Fi or not, OFDM, width. " +
                "The board must show the FPV VIDEO scan screen; the answer comes within a few link windows.",
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Row(horizontalArrangement = Arrangement.spacedBy(5.dp)) {
            for (b in FpvBands.ROWS) Pick(b.toString(), b == band) { band = b }
        }
        Row(horizontalArrangement = Arrangement.spacedBy(5.dp)) {
            for (c in 1..8) Pick(c.toString(), c == channel) { channel = c }
        }
        val mhz = FpvBands.mhz(band, channel)
        val busy = check?.state.let { it == CheckState.WAITING || it == CheckState.SENT || it == CheckState.RUNNING }
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Button(enabled = running && haveBoard && mhz != null, onClick = { CompanionService.identCell(ctx, "$band$channel") }) {
                Text(if (busy) "Check $band$channel instead" else "Check $band$channel ($mhz MHz)")
            }
        }
        if (!running || !haveBoard) {
            Text("Needs a board and logging on.", style = MaterialTheme.typography.bodySmall)
        }
        val c = check
        if (c != null) {
            HorizontalDivider(Modifier.padding(vertical = 4.dp))
            KV("Channel", "${c.cell}, ${c.mhz} MHz")
            val slow = c.state == CheckState.RUNNING && now - c.sinceMs > 90_000
            KV("State", if (slow) "No answer yet: is the board still on the scan screen?" else c.state.label)
            KV("Since", ago(c.sinceMs, now))
            c.text?.let { KV(if (c.state == CheckState.DONE) "Result" else "Why", it) }
            c.levelDb?.let { KV("Level", "${signedDb(it)} over the floor") }
        }
    }
}

private fun toneColor(t: LinkStatus.Tone) = when (t) {
    LinkStatus.Tone.OK -> Color(0xFF2E9E3E)
    LinkStatus.Tone.WAIT -> Color(0xFF3C7DD9)
    LinkStatus.Tone.OFF -> Color(0xFF909090)
}

private fun btOn(ctx: Context): Boolean =
    ctx.getSystemService(BluetoothManager::class.java)?.adapter?.isEnabled == true

private fun locationOn(ctx: Context): Boolean =
    LocationManagerCompat.isLocationEnabled(ctx.getSystemService(LocationManager::class.java))

private fun batteryUnrestricted(ctx: Context): Boolean =
    ctx.getSystemService(PowerManager::class.java).isIgnoringBatteryOptimizations(ctx.packageName)

private fun openAppSettings(ctx: Context) {
    ctx.startActivity(
        Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.fromParts("package", ctx.packageName, null))
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
    )
}

// ------------------------------------------------------------------ Status

@Composable
fun StatusScreen(totalHits: Int) {
    val ctx = LocalContext.current
    val prefs = remember { Prefs(ctx) }
    val resumed = resumeCounter()
    var permTick by remember { mutableIntStateOf(0) }
    val now = nowTicker()

    val link by AppState.link.collectAsStateWithLifecycle()
    val running by AppState.serviceRunning.collectAsStateWithLifecycle()
    val info by AppState.info.collectAsStateWithLifecycle()
    val mtu by AppState.mtu.collectAsStateWithLifecycle()
    val period by AppState.fixPeriodS.collectAsStateWithLifecycle()
    val lastFix by AppState.lastFix.collectAsStateWithLifecycle()
    val phone by AppState.phoneLocation.collectAsStateWithLifecycle()
    val counters by AppState.counters.collectAsStateWithLifecycle()
    val lastContact by AppState.lastContactMs.collectAsStateWithLifecycle()

    var boardAddress by remember { mutableStateOf(prefs.boardAddress) }
    var boardName by remember { mutableStateOf(prefs.boardName) }
    var enabled by remember { mutableStateOf(prefs.enabled) }
    var picking by remember { mutableStateOf(false) }

    // Re-evaluated on every resume and after a permission answer.
    val missing = remember(resumed, permTick) { Permissions.items.filter { !Permissions.granted(ctx, it.permission) } }
    val requiredOk = remember(resumed, permTick) { Permissions.allRequired(ctx) }
    val bt = remember(resumed, permTick) { btOn(ctx) }
    val locOn = remember(resumed, permTick) { locationOn(ctx) }
    val battOk = remember(resumed) { batteryUnrestricted(ctx) }

    val permLauncher = rememberLauncherForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) {
        permTick++
        if (Permissions.allRequired(ctx) && prefs.enabled) CompanionService.start(ctx)
    }
    val btLauncher = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { permTick++ }

    // Auto-start logging when the app opens if the user left it on.
    androidx.compose.runtime.LaunchedEffect(resumed, permTick) {
        if (prefs.enabled && Permissions.hasLocation(ctx) && !AppState.serviceRunning.value) {
            CompanionService.start(ctx)
        }
    }

    Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(vertical = 6.dp)) {
        if (missing.isNotEmpty() || !bt || !locOn) {
            Section("Setup needed") {
                for (p in missing) {
                    Text(
                        "• ${p.title}${if (p.required) "" else " (optional)"}",
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(p.why, style = MaterialTheme.typography.bodySmall)
                }
                if (missing.isNotEmpty()) {
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        Button(onClick = { permLauncher.launch(Permissions.requestList()) }) { Text("Grant") }
                        OutlinedButton(onClick = { openAppSettings(ctx) }) { Text("App settings") }
                    }
                    Text(
                        "If Android no longer asks, use App settings → Permissions. Choose \"Allow only while using the app\" and \"Precise\" for location.",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                if (!bt) {
                    Text("• Bluetooth is off", fontWeight = FontWeight.SemiBold)
                    Button(
                        enabled = Permissions.hasBluetooth(ctx),
                        onClick = { btLauncher.launch(Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE)) },
                    ) { Text("Turn on Bluetooth") }
                }
                if (!locOn) {
                    Text("• Location services are off", fontWeight = FontWeight.SemiBold)
                    Button(onClick = {
                        ctx.startActivity(Intent(Settings.ACTION_LOCATION_SOURCE_SETTINGS).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
                    }) { Text("Location settings") }
                }
            }
        }

        Section("Board") {
            if (boardAddress == null) {
                Text("No board chosen yet. Switch the board's phone link on, then pick it here.")
            } else {
                KV("Name", boardName ?: "—")
                KV("Address", boardAddress ?: "—")
                KV("INFO", info ?: "not read yet")
            }
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                Button(onClick = {
                    if (!Permissions.hasBluetooth(ctx)) permLauncher.launch(Permissions.requestList()) else picking = true
                }) { Text(if (boardAddress == null) "Pick board" else "Change board") }
                if (boardAddress != null) {
                    OutlinedButton(onClick = {
                        prefs.boardAddress = null
                        prefs.boardName = null
                        boardAddress = null
                        boardName = null
                        AppState.info.value = null
                        AppState.lastContactMs.value = null
                        AppState.log(ctx, "board", "board forgotten")
                        if (AppState.serviceRunning.value) CompanionService.start(ctx)
                    }) { Text("Forget") }
                }
            }
        }

        CellCheckSection(running = running, haveBoard = boardAddress != null, now = now)

        Section("Logging") {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Column(Modifier.weight(1f)) {
                    Text(if (running) "On: runs with the screen off" else "Off")
                    Text(
                        "Stop it here or from the notification.",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
                Switch(
                    checked = running,
                    onCheckedChange = { on ->
                        enabled = on
                        prefs.enabled = on
                        if (on) {
                            if (Permissions.allRequired(ctx)) CompanionService.start(ctx)
                            else permLauncher.launch(Permissions.requestList())
                        } else {
                            CompanionService.stop(ctx)
                        }
                    },
                )
            }
            HorizontalDivider(Modifier.padding(vertical = 4.dp))
            // Steady status: does not follow every link window (those go to the Log).
            val view = LinkStatus.view(running, link, boardName ?: boardAddress, lastContact, now)
            Row(verticalAlignment = Alignment.CenterVertically) {
                Dot(toneColor(view.tone))
                Spacer(Modifier.width(8.dp))
                Text(view.title, fontWeight = FontWeight.SemiBold, maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
            Text(
                view.detail,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            KV("MTU", mtu?.toString() ?: "—")
            KV(
                "FIX period",
                when (period) {
                    null -> "—"
                    0 -> "only on request (STREAM 0)"
                    Proto.DEFAULT_FIX_PERIOD_S -> "every $period s"
                    else -> "every $period s (STREAM)"
                },
            )
        }

        Section("Position") {
            val p = phone
            if (p == null) {
                Text(if (running) "Waiting for the phone's first position…" else "Start logging to get positions.")
            } else {
                val ageMs = (SystemClock.elapsedRealtimeNanos() - p.elapsedRealtimeNanos) / 1_000_000
                KV("Phone", fmtCoord(p.latitude, p.longitude))
                KV("Accuracy", if (p.hasAccuracy()) "±${p.accuracy.roundToInt()} m" else "unknown")
                KV("Altitude", if (p.hasAltitude()) "${p.altitude.roundToInt()} m (ellipsoid)" else "unknown")
                KV("Age", "${(ageMs / 1000).coerceAtLeast(0)} s (${p.provider ?: "?"})")
                val mock = if (Build.VERSION.SDK_INT >= 31) p.isMock else @Suppress("DEPRECATION") p.isFromMockProvider
                if (mock) KV("Mock", "yes, flagged to the board")
            }
            HorizontalDivider(Modifier.padding(vertical = 4.dp))
            val f = lastFix
            if (f == null) {
                KV("Last FIX", "none sent yet")
            } else {
                KV("Last FIX", ago(f.sentAtMs, now))
                if (f.fix.hasPosition) {
                    KV("Sent pos", fmtCoord(f.fix.latitude, f.fix.longitude))
                    KV("Sent acc", f.fix.accuracyM?.let { "±%.1f m".format(it) } ?: "unknown")
                    KV("Pos age", f.fix.ageMs?.let { "%.1f s".format(it / 1000.0) } ?: "unknown")
                } else {
                    KV("Sent pos", "none (time only)")
                }
                if (f.fix.mock) KV("Flags", "mock location")
            }
        }

        Section("Counters (this run)") {
            KV("Link windows", "${counters.connections} (${counters.disconnects} ended)")
            KV("FIX sent", "${counters.fixesSent}")
            KV("Commands", "${counters.commands}")
            KV("Hits", "${counters.hits} new, ${counters.duplicates} duplicate, ${counters.dropped} dropped")
            KV("Stored hits", "$totalHits")
        }

        if (!battOk) {
            Section("Battery") {
                Text(
                    "For reliable logging in a pocket, set this app's battery usage to Unrestricted (App settings → Battery).",
                    style = MaterialTheme.typography.bodySmall,
                )
                OutlinedButton(onClick = { openAppSettings(ctx) }) { Text("App settings") }
            }
        }
        Spacer(Modifier.heightIn(min = 12.dp))
    }

    if (picking) {
        BoardPickerDialog(
            onDismiss = { picking = false },
            onPick = { addr, name ->
                picking = false
                prefs.boardAddress = addr
                prefs.boardName = name
                boardAddress = addr
                boardName = name
                AppState.info.value = null
                AppState.lastContactMs.value = null
                AppState.log(ctx, "board", "chose ${name ?: "board"} $addr")
                prefs.enabled = true
                enabled = true
                if (Permissions.allRequired(ctx)) CompanionService.start(ctx)
            },
        )
    }
}

// ------------------------------------------------------------------- Hits

@Composable
fun HitsScreen(hits: List<HitEntity>, onOpen: (Long) -> Unit) {
    if (hits.isEmpty()) {
        Box(Modifier.fillMaxSize().padding(24.dp), contentAlignment = Alignment.Center) {
            Text(
                "No hits yet. Hits arrive from the board's FPV VIDEO and RADAR plugins while the link is up " +
                    "(the board queues them while disconnected).",
                style = MaterialTheme.typography.bodyMedium,
            )
        }
        return
    }
    LazyColumn(Modifier.fillMaxSize()) {
        items(hits, key = { it.id }) { h -> HitRow(h) { onOpen(h.id) } }
    }
}

@Composable
fun HitRow(h: HitEntity, onClick: () -> Unit) {
    Row(
        Modifier.fillMaxWidth().clickable(onClick = onClick).padding(horizontal = 14.dp, vertical = 10.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        if (h.sim) {
            Box(Modifier.size(14.dp).border(2.dp, classColor(h.cls), CircleShape))
        } else {
            Dot(classColor(h.cls), 14)
        }
        Spacer(Modifier.width(12.dp))
        Column(Modifier.weight(1f)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                if (h.sim) {
                    SimTag()
                    Spacer(Modifier.width(6.dp))
                }
                Text(
                    "${h.cell}  ${h.freqMhz} MHz  ${HitClass.short(h.cls)}  ${signedDb(h.levelDb)}",
                    style = MaterialTheme.typography.titleSmall,
                    color = if (h.sim) MaterialTheme.colorScheme.onSurfaceVariant else Color.Unspecified,
                )
            }
            val where = when {
                h.lat == null -> "no position"
                h.placedByPhone -> "±${h.accuracyM?.roundToInt() ?: "?"} m, placed by phone"
                else -> "±${h.accuracyM?.roundToInt() ?: "?"} m"
            }
            Text(
                "${fmtDateTime(h.timeMs)}${if (h.boardTime == 0L) " (received)" else ""} · $where",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            HitClass.details(h.cls, h.detail1, h.detail2)?.let {
                Text(it, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
        }
    }
    HorizontalDivider()
}

/** Small "SIM" label for hits the board's simulator made. */
@Composable
fun SimTag() {
    Text(
        "SIM",
        style = MaterialTheme.typography.labelSmall,
        fontWeight = FontWeight.Bold,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        modifier = Modifier
            .border(1.dp, MaterialTheme.colorScheme.outline, RoundedCornerShape(4.dp))
            .padding(horizontal = 4.dp, vertical = 1.dp),
    )
}

// -------------------------------------------------------------------- Log

@Composable
fun LogScreen(log: List<LogEntity>) {
    if (log.isEmpty()) {
        Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) { Text("Log is empty") }
        return
    }
    LazyColumn(Modifier.fillMaxSize().padding(horizontal = 10.dp), reverseLayout = false) {
        items(log, key = { it.id }) { e ->
            Row(Modifier.padding(vertical = 3.dp)) {
                Text(
                    fmtTime(e.time),
                    fontFamily = FontFamily.Monospace,
                    fontSize = 12.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.width(6.dp))
                Text(
                    e.kind.padEnd(8) + " ",
                    fontFamily = FontFamily.Monospace,
                    fontSize = 12.sp,
                    color = if (e.kind == "error") MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary,
                )
                Text(e.text, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
            }
        }
    }
}
