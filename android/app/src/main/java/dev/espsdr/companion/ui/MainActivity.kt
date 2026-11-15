package dev.espsdr.companion.ui

import android.os.Build
import android.os.Bundle
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.List
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.Menu
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.Place
import androidx.compose.material.icons.filled.Share
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Checkbox
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import dev.espsdr.companion.BuildConfig
import dev.espsdr.companion.data.AppState
import dev.espsdr.companion.data.CompanionDb
import dev.espsdr.companion.data.Prefs
import dev.espsdr.companion.export.ExportFormat
import dev.espsdr.companion.export.Exporter
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent {
            CompanionTheme { CompanionApp() }
        }
    }
}

@Composable
fun CompanionTheme(content: @Composable () -> Unit) {
    val dark = isSystemInDarkTheme()
    val ctx = LocalContext.current
    val scheme = when {
        Build.VERSION.SDK_INT >= 31 -> if (dark) dynamicDarkColorScheme(ctx) else dynamicLightColorScheme(ctx)
        dark -> darkColorScheme()
        else -> lightColorScheme()
    }
    MaterialTheme(colorScheme = scheme, content = content)
}

private enum class Tab(val label: String) { STATUS("Status"), MAP("Map"), HITS("Hits"), LOG("Log") }

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun CompanionApp() {
    val ctx = LocalContext.current
    val dao = remember { CompanionDb.get(ctx).dao() }
    val hits by remember { dao.observeHits() }.collectAsStateWithLifecycle(initialValue = emptyList())
    val log by remember { dao.observeLog(1000) }.collectAsStateWithLifecycle(initialValue = emptyList())
    val scope = rememberCoroutineScope()
    val prefs = remember { Prefs(ctx) }
    var showSim by remember { mutableStateOf(prefs.showSim) }
    val simCount = remember(hits) { hits.count { it.sim } }
    val shown = remember(hits, showSim) { if (showSim) hits else hits.filterNot { it.sim } }
    var confirmClearSim by remember { mutableStateOf(false) }

    var tab by rememberSaveable { mutableIntStateOf(0) }
    var selectedHit by rememberSaveable { mutableStateOf<Long?>(null) }
    var exportMenu by remember { mutableStateOf(false) }
    var overflow by remember { mutableStateOf(false) }
    var confirmClear by remember { mutableStateOf(false) }

    fun export(format: ExportFormat) {
        scope.launch {
            val all = withContext(Dispatchers.IO) { dao.allHits() }.filter { showSim || !it.sim }
            if (all.isEmpty()) {
                Toast.makeText(ctx, "No hits to export yet", Toast.LENGTH_SHORT).show()
                return@launch
            }
            val f = withContext(Dispatchers.IO) { Exporter.writeFile(ctx, format, all) }
            AppState.log(ctx, "export", "${format.label}: ${all.size} hits, ${f.name}")
            Exporter.share(ctx, format, f)
        }
    }

    Scaffold(
        topBar = {
            TopAppBar(
                title = { Text("ESP-SDR Companion") },
                actions = {
                    IconButton(onClick = { exportMenu = true }) {
                        Icon(Icons.Filled.Share, contentDescription = "Export")
                    }
                    DropdownMenu(expanded = exportMenu, onDismissRequest = { exportMenu = false }) {
                        for (f in ExportFormat.entries) {
                            DropdownMenuItem(
                                text = { Text("Export ${f.label}") },
                                onClick = {
                                    exportMenu = false
                                    export(f)
                                },
                            )
                        }
                    }
                    IconButton(onClick = { overflow = true }) {
                        Icon(Icons.Filled.MoreVert, contentDescription = "More")
                    }
                    DropdownMenu(expanded = overflow, onDismissRequest = { overflow = false }) {
                        if (BuildConfig.DEBUG) {
                            DropdownMenuItem(
                                text = { Text("Add demo hit (debug build)") },
                                onClick = {
                                    overflow = false
                                    scope.launch(Dispatchers.IO) { DemoHits.add(ctx) }
                                },
                            )
                        }
                        DropdownMenuItem(
                            text = { Text("Show SIM hits ($simCount)") },
                            trailingIcon = { Checkbox(checked = showSim, onCheckedChange = null) },
                            onClick = {
                                showSim = !showSim
                                prefs.showSim = showSim
                                if (!showSim && hits.find { it.id == selectedHit }?.sim == true) selectedHit = null
                            },
                        )
                        DropdownMenuItem(
                            text = { Text("Clear SIM hits…") },
                            enabled = simCount > 0,
                            onClick = {
                                overflow = false
                                confirmClearSim = true
                            },
                        )
                        DropdownMenuItem(
                            text = { Text("Clear hits and log…") },
                            onClick = {
                                overflow = false
                                confirmClear = true
                            },
                        )
                    }
                },
            )
        },
        bottomBar = {
            NavigationBar {
                Tab.entries.forEachIndexed { i, t ->
                    NavigationBarItem(
                        selected = tab == i,
                        onClick = { tab = i },
                        icon = {
                            Icon(
                                when (t) {
                                    Tab.STATUS -> Icons.Filled.Info
                                    Tab.MAP -> Icons.Filled.Place
                                    Tab.HITS -> Icons.AutoMirrored.Filled.List
                                    Tab.LOG -> Icons.Filled.Menu
                                },
                                contentDescription = t.label,
                            )
                        },
                        label = { Text(if (t == Tab.HITS && shown.isNotEmpty()) "Hits (${shown.size})" else t.label) },
                    )
                }
            }
        },
    ) { pad ->
        Box(Modifier.padding(pad)) {
            when (Tab.entries[tab]) {
                Tab.STATUS -> StatusScreen(totalHits = hits.size)
                Tab.MAP -> MapScreen(hits = shown, selectedId = selectedHit, onSelect = { selectedHit = it })
                Tab.HITS -> HitsScreen(hits = shown, onOpen = {
                    selectedHit = it
                    tab = Tab.MAP.ordinal
                })
                Tab.LOG -> LogScreen(log)
            }
        }
    }

    if (confirmClearSim) {
        AlertDialog(
            onDismissRequest = { confirmClearSim = false },
            title = { Text("Clear SIM hits?") },
            text = { Text("Deletes the $simCount hits the board made with its simulator on (test data). Real hits stay. This cannot be undone.") },
            confirmButton = {
                TextButton(onClick = {
                    confirmClearSim = false
                    if (hits.find { it.id == selectedHit }?.sim == true) selectedHit = null
                    scope.launch {
                        val n = withContext(Dispatchers.IO) { dao.clearSimHits() }
                        AppState.log(ctx, "data", "$n SIM hits cleared")
                    }
                }) { Text("Delete") }
            },
            dismissButton = { TextButton(onClick = { confirmClearSim = false }) { Text("Cancel") } },
        )
    }

    if (confirmClear) {
        AlertDialog(
            onDismissRequest = { confirmClear = false },
            title = { Text("Clear all data?") },
            text = { Text("Deletes all ${hits.size} stored hits and the event log from this phone. Export first if you want to keep them. This cannot be undone.") },
            confirmButton = {
                TextButton(onClick = {
                    confirmClear = false
                    selectedHit = null
                    scope.launch {
                        withContext(Dispatchers.IO) {
                            dao.clearHits()
                            dao.clearLog()
                        }
                        AppState.log(ctx, "data", "hits and log cleared")
                    }
                }) { Text("Delete") }
            },
            dismissButton = { TextButton(onClick = { confirmClear = false }) { Text("Cancel") } },
        )
    }
}
