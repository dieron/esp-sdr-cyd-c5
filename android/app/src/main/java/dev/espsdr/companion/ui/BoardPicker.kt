package dev.espsdr.companion.ui

import android.annotation.SuppressLint
import android.bluetooth.BluetoothManager
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.os.ParcelUuid
import android.os.SystemClock
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import dev.espsdr.companion.protocol.Proto
import kotlinx.coroutines.delay

/** One device seen by the picker scan. Rows keep their place; values update in place. */
private data class Found(
    val address: String,
    val name: String?,
    val rssi: Int,
    val hasService: Boolean,
    val firstSeen: Long,
    val lastSeen: Long,
) {
    val isBoard: Boolean get() = hasService || name?.startsWith(Proto.NAME_PREFIX) == true
}

/** How often the list is redrawn while scanning. */
private const val REDRAW_MS = 1000L

/** A device not heard for this long is shown as quiet (but kept in the list). */
private const val QUIET_MS = 10_000L

@SuppressLint("MissingPermission")
@Composable
fun BoardPickerDialog(onDismiss: () -> Unit, onPick: (String, String?) -> Unit) {
    val ctx = LocalContext.current
    var showAll by remember { mutableStateOf(false) }
    // Scan results go into a plain map; the UI copies it once per second, so rows
    // neither jump nor redraw on every advertisement.
    val seen = remember { LinkedHashMap<String, Found>() }
    var rows by remember { mutableStateOf(emptyList<Found>()) }
    var error by remember { mutableStateOf<String?>(null) }
    var now by remember { mutableStateOf(SystemClock.elapsedRealtime()) }

    fun snapshot() {
        val all = synchronized(seen) { seen.values.toList() }
        // Stable order: ESP-SDR boards first, then the rest, each in first-seen order.
        rows = all.filter { it.isBoard }.sortedBy { it.firstSeen } +
            all.filter { !it.isBoard }.sortedBy { it.firstSeen }
        now = SystemClock.elapsedRealtime()
    }

    DisposableEffect(showAll) {
        error = null
        val scanner = ctx.getSystemService(BluetoothManager::class.java)?.adapter?.bluetoothLeScanner
        val cb = object : ScanCallback() {
            override fun onScanResult(callbackType: Int, r: ScanResult) {
                val rec = r.scanRecord
                val name = rec?.deviceName ?: try {
                    r.device.name
                } catch (_: SecurityException) {
                    null
                }
                val svc = rec?.serviceUuids?.contains(ParcelUuid(Proto.SERVICE)) == true
                val t = SystemClock.elapsedRealtime()
                val addr = r.device.address
                synchronized(seen) {
                    val old = seen[addr]
                    seen[addr] = if (old == null) {
                        Found(addr, name, r.rssi, svc, t, t)
                    } else {
                        // Adverts and scan responses differ: keep a name or service once seen.
                        old.copy(name = name ?: old.name, rssi = r.rssi, hasService = old.hasService || svc, lastSeen = t)
                    }
                }
            }

            override fun onScanFailed(errorCode: Int) {
                error = "Scan failed (error $errorCode). Try again in a few seconds."
            }
        }
        if (scanner == null) {
            error = "Bluetooth is off or unavailable."
        } else {
            val filters = if (showAll) emptyList() else {
                listOf(ScanFilter.Builder().setServiceUuid(ParcelUuid(Proto.SERVICE)).build())
            }
            val settings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
            try {
                scanner.startScan(filters, settings, cb)
            } catch (e: SecurityException) {
                error = "Bluetooth permission missing."
            }
        }
        onDispose {
            try {
                scanner?.stopScan(cb)
            } catch (_: Exception) {
            }
        }
    }

    LaunchedEffect(Unit) {
        while (true) {
            snapshot()
            delay(REDRAW_MS)
        }
    }

    val shown = if (showAll) rows else rows.filter { it.isBoard }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("Pick your board") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.clickable { showAll = !showAll }) {
                    Checkbox(checked = showAll, onCheckedChange = { showAll = it })
                    Text("Show all Bluetooth LE devices")
                }
                error?.let { Text(it, color = MaterialTheme.colorScheme.error) }
                if (shown.none { it.isBoard }) {
                    Text(
                        "Scanning… Boards advertise as ESP-SDR-XXXX only in short link windows: every ~15 s " +
                            "while a plugin (FPV VIDEO, RADAR) runs, backing off to 60 s. Keep this open up to a minute.",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                LazyColumn(Modifier.heightIn(max = 360.dp)) {
                    items(shown, key = { it.address }) { f -> FoundRow(f, now) { onPick(f.address, f.name) } }
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("Cancel") } },
    )
}

@Composable
private fun FoundRow(f: Found, now: Long, onPick: () -> Unit) {
    // Only ESP-SDR boards can be picked; "show all" is for diagnosis.
    val quietS = (now - f.lastSeen) / 1000
    val quiet = now - f.lastSeen > QUIET_MS
    Column(
        Modifier.fillMaxWidth().clickable(enabled = f.isBoard, onClick = onPick).padding(vertical = 8.dp),
    ) {
        Text(
            f.name ?: "(no name)",
            fontWeight = if (f.isBoard) FontWeight.Bold else FontWeight.Normal,
            color = if (f.isBoard && !quiet) Color.Unspecified else MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        val what = if (f.hasService) "ESP-SDR service" else if (f.isBoard) "ESP-SDR name" else "not an ESP-SDR board"
        Text(
            "${f.address}   ${f.rssi} dBm   " + (if (quiet) "quiet ${quietS} s   " else "") + what,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
    HorizontalDivider()
}
