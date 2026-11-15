package dev.espsdr.companion.ui

import android.graphics.drawable.GradientDrawable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material3.Card
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SmallFloatingActionButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import dev.espsdr.companion.data.AppState
import dev.espsdr.companion.data.HitEntity
import dev.espsdr.companion.protocol.HitClass
import org.osmdroid.events.MapEventsReceiver
import org.osmdroid.tileprovider.tilesource.TileSourceFactory
import org.osmdroid.util.BoundingBox
import org.osmdroid.util.GeoPoint
import org.osmdroid.views.CustomZoomButtonsController
import org.osmdroid.views.MapView
import org.osmdroid.views.overlay.CopyrightOverlay
import org.osmdroid.views.overlay.FolderOverlay
import org.osmdroid.views.overlay.MapEventsOverlay
import org.osmdroid.views.overlay.Marker
import kotlin.math.roundToInt

private fun dot(fill: Int, stroke: Int, sizePx: Int, strokePx: Int) = GradientDrawable().apply {
    shape = GradientDrawable.OVAL
    setColor(fill)
    setStroke(strokePx, stroke)
    setSize(sizePx, sizePx)
}

@Composable
fun MapScreen(hits: List<HitEntity>, selectedId: Long?, onSelect: (Long?) -> Unit) {
    val ctx = LocalContext.current
    val density = LocalDensity.current.density
    val phone by AppState.phoneLocation.collectAsStateWithLifecycle()
    val select by rememberUpdatedState(onSelect)
    var centered by remember { mutableStateOf(false) }

    val mapView = remember {
        MapView(ctx).apply {
            setTileSource(TileSourceFactory.MAPNIK)
            setMultiTouchControls(true)
            zoomController.setVisibility(CustomZoomButtonsController.Visibility.NEVER)
            isTilesScaledToDpi = true
            minZoomLevel = 3.0
            maxZoomLevel = 20.0
            controller.setZoom(16.0)
        }
    }
    val folder = remember { FolderOverlay() }
    val me = remember {
        Marker(mapView).apply {
            setAnchor(Marker.ANCHOR_CENTER, Marker.ANCHOR_CENTER)
            icon = dot(0xFF2962FF.toInt(), 0xFFFFFFFF.toInt(), (16 * density).roundToInt(), (3 * density).roundToInt())
            infoWindow = null
            setOnMarkerClickListener { _, _ -> true }
        }
    }
    val simIcons: (Int, Boolean) -> GradientDrawable = remember {
        val size = (16 * density).roundToInt()
        val selSize = (26 * density).roundToInt()
        val stroke = (3 * density).roundToInt()
        val fn: (Int, Boolean) -> GradientDrawable = { cls, sel ->
            // Hollow: SIM hits are test data, not real signals.
            dot(0x00000000, classColor(cls).toArgb(), if (sel) selSize else size, stroke)
        }
        fn
    }
    val icons: (Int, Boolean, Boolean) -> GradientDrawable = remember {
        val size = (16 * density).roundToInt()
        val selSize = (26 * density).roundToInt()
        val stroke = (2 * density).roundToInt()
        val fn: (Int, Boolean, Boolean) -> GradientDrawable = { cls, phonePlaced, sel ->
            dot(
                classColor(cls).toArgb(),
                if (phonePlaced) 0xFF202020.toInt() else 0xFFFFFFFF.toInt(),
                if (sel) selSize else size,
                stroke,
            )
        }
        fn
    }

    // Overlays: tap-on-empty-map clears selection, then hits, then "me", then attribution.
    remember {
        mapView.overlays.add(
            MapEventsOverlay(object : MapEventsReceiver {
                override fun singleTapConfirmedHelper(p: GeoPoint?): Boolean {
                    select(null)
                    return true
                }

                override fun longPressHelper(p: GeoPoint?): Boolean = false
            }),
        )
        mapView.overlays.add(folder)
        mapView.overlays.add(CopyrightOverlay(ctx))
        true
    }

    val owner = LocalLifecycleOwner.current
    DisposableEffect(owner) {
        val obs = LifecycleEventObserver { _, e ->
            when (e) {
                Lifecycle.Event.ON_RESUME -> mapView.onResume()
                Lifecycle.Event.ON_PAUSE -> mapView.onPause()
                else -> {}
            }
        }
        owner.lifecycle.addObserver(obs)
        onDispose {
            owner.lifecycle.removeObserver(obs)
            mapView.onPause()
            mapView.onDetach()
        }
    }

    LaunchedEffect(hits, selectedId) {
        folder.items.clear()
        // Oldest first so the newest draw on top; selected last.
        val placed = hits.filter { it.lat != null && it.lon != null }.reversed()
        val ordered = placed.filter { it.id != selectedId } + placed.filter { it.id == selectedId }
        for (h in ordered) {
            val m = Marker(mapView)
            m.position = GeoPoint(h.lat!!, h.lon!!)
            m.setAnchor(Marker.ANCHOR_CENTER, Marker.ANCHOR_CENTER)
            m.icon = if (h.sim) simIcons(h.cls, h.id == selectedId) else icons(h.cls, h.placedByPhone, h.id == selectedId)
            m.infoWindow = null
            m.setOnMarkerClickListener { _, _ ->
                select(h.id)
                true
            }
            folder.add(m)
        }
        if (!centered && phone == null && placed.isNotEmpty()) {
            mapView.controller.setCenter(GeoPoint(placed.last().lat!!, placed.last().lon!!))
            centered = true
        }
        mapView.invalidate()
    }

    LaunchedEffect(phone) {
        val p = phone ?: return@LaunchedEffect
        me.position = GeoPoint(p.latitude, p.longitude)
        if (!mapView.overlays.contains(me)) mapView.overlays.add(me)
        if (!centered) {
            mapView.controller.setCenter(me.position)
            centered = true
        }
        mapView.invalidate()
    }

    LaunchedEffect(selectedId) {
        val h = hits.find { it.id == selectedId } ?: return@LaunchedEffect
        if (h.lat != null && h.lon != null) {
            mapView.controller.animateTo(GeoPoint(h.lat, h.lon))
            centered = true
        }
    }

    Box(Modifier.fillMaxSize()) {
        AndroidView(factory = { mapView }, modifier = Modifier.fillMaxSize())

        // Legend
        Surface(
            Modifier.align(Alignment.TopStart).padding(8.dp),
            shape = RoundedCornerShape(8.dp),
            tonalElevation = 2.dp,
            shadowElevation = 2.dp,
        ) {
            Column(Modifier.padding(8.dp), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                for (c in HitClass.all) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Box(Modifier.size(10.dp).background(classColor(c), CircleShape))
                        Spacer(Modifier.width(6.dp))
                        Text(HitClass.short(c), style = MaterialTheme.typography.labelSmall)
                    }
                }
                Text("dark ring = placed by phone", style = MaterialTheme.typography.labelSmall)
                Text("hollow = SIM (test data)", style = MaterialTheme.typography.labelSmall)
            }
        }

        Column(
            Modifier.align(Alignment.TopEnd).padding(8.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            SmallFloatingActionButton(onClick = {
                phone?.let { mapView.controller.animateTo(GeoPoint(it.latitude, it.longitude)) }
            }) { Text("Me", fontWeight = FontWeight.Bold) }
            SmallFloatingActionButton(onClick = {
                val pts = hits.filter { it.lat != null && it.lon != null }.map { GeoPoint(it.lat!!, it.lon!!) }
                when {
                    pts.size == 1 -> mapView.controller.animateTo(pts[0])
                    pts.size > 1 -> {
                        val box = BoundingBox.fromGeoPointsSafe(pts)
                        mapView.zoomToBoundingBox(box.increaseByScale(1.4f), true, (32 * density).roundToInt())
                    }
                }
            }) { Text("All", fontWeight = FontWeight.Bold) }
        }

        val sel = hits.find { it.id == selectedId }
        if (sel != null) {
            HitCard(sel, Modifier.align(Alignment.BottomCenter).padding(8.dp)) { onSelect(null) }
        }
    }
}

@Composable
private fun HitCard(h: HitEntity, modifier: Modifier, onClose: () -> Unit) {
    Card(modifier.fillMaxWidth()) {
        Column(Modifier.padding(start = 14.dp, end = 4.dp, top = 4.dp, bottom = 12.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Box(Modifier.size(14.dp).background(classColor(h.cls), CircleShape))
                Spacer(Modifier.width(8.dp))
                Text(
                    "${h.cell} · ${h.freqMhz} MHz · ${HitClass.short(h.cls)}",
                    style = MaterialTheme.typography.titleMedium,
                    modifier = Modifier.weight(1f),
                )
                IconButton(onClick = onClose) { Icon(Icons.Filled.Close, contentDescription = "Close") }
            }
            val lines = buildList {
                if (h.sim) add("SIM: board simulator was on (test data, not a real signal)")
                add(HitClass.long(h.cls))
                add("Level ${signedDb(h.levelDb)} over noise")
                HitClass.details(h.cls, h.detail1, h.detail2)?.let { add(it.replaceFirstChar { c -> c.uppercase() }) }
                add(
                    if (h.boardTime != 0L) "Time ${fmtDateTime(h.timeMs)}"
                    else "Received ${fmtDateTime(h.receivedAt)} (board clock unknown)",
                )
                if (h.lat != null && h.lon != null) {
                    add("Position ${fmtCoord(h.lat, h.lon)}")
                    add(
                        "Accuracy " + (h.accuracyM?.let { "±%.1f m".format(it) } ?: "unknown") +
                            if (h.placedByPhone) " · placed by phone" else h.fixGapS?.let { " · board fix $it s from hit" } ?: "",
                    )
                } else {
                    add("No position")
                }
                add("${HitClass.source(h.source)} · boot ${h.boot} seq ${h.seq}")
            }
            for (l in lines) Text(l, style = MaterialTheme.typography.bodyMedium)
        }
    }
}
