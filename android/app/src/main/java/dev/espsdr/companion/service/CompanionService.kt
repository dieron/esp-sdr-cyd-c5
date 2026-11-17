package dev.espsdr.companion.service

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.bluetooth.BluetoothAdapter
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ServiceInfo
import android.location.Location
import android.location.LocationListener
import android.location.LocationManager
import android.os.Build
import android.os.IBinder
import android.os.Looper
import android.os.SystemClock
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import com.google.android.gms.common.ConnectionResult
import com.google.android.gms.common.GoogleApiAvailability
import com.google.android.gms.location.FusedLocationProviderClient
import com.google.android.gms.location.LocationCallback
import com.google.android.gms.location.LocationRequest
import com.google.android.gms.location.LocationResult
import com.google.android.gms.location.LocationServices
import com.google.android.gms.location.Priority
import dev.espsdr.companion.R
import dev.espsdr.companion.ble.BoardLink
import dev.espsdr.companion.data.AppState
import dev.espsdr.companion.data.CellCheck
import dev.espsdr.companion.data.CheckState
import dev.espsdr.companion.data.CompanionDb
import dev.espsdr.companion.data.Counters
import dev.espsdr.companion.data.FixSent
import dev.espsdr.companion.data.HitEntity
import dev.espsdr.companion.data.LinkState
import dev.espsdr.companion.data.LinkStatus
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import dev.espsdr.companion.data.Prefs
import dev.espsdr.companion.protocol.Cmd
import dev.espsdr.companion.protocol.FixCodec
import dev.espsdr.companion.protocol.FixData
import dev.espsdr.companion.protocol.HitClass
import dev.espsdr.companion.protocol.HitCodec
import dev.espsdr.companion.protocol.HitPlacer
import dev.espsdr.companion.protocol.PhonePosition
import dev.espsdr.companion.protocol.Proto
import dev.espsdr.companion.protocol.ReqCodec
import dev.espsdr.companion.protocol.FpvBands
import dev.espsdr.companion.ui.MainActivity
import dev.espsdr.companion.ui.Permissions
import kotlinx.coroutines.launch
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * Foreground service (types location + connectedDevice) that owns the phone's
 * location updates and the BLE link to the board, so logging continues with
 * the screen off. Started by the UI; stops only when the user stops it.
 */
class CompanionService : Service(), BoardLink.Listener {

    private lateinit var prefs: Prefs
    private lateinit var link: BoardLink
    private val dao by lazy { CompanionDb.get(this).dao() }

    private var fused: FusedLocationProviderClient? = null
    private var platformLm: LocationManager? = null
    private var locationOn = false

    /** Phone position track (last 2 h) for placing queued hits at their own time. */
    private val track = ArrayDeque<PhonePosition>()

    private var lastNotifyMs = 0L
    private var lastTitle: String? = null
    private val main = android.os.Handler(Looper.getMainLooper())
    private val clock = DateTimeFormatter.ofPattern("HH:mm:ss").withZone(ZoneId.systemDefault())
    private var foreground = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        prefs = Prefs(this)
        link = BoardLink(this, this)
        createChannel()
        ContextCompat.registerReceiver(
            this, btReceiver, IntentFilter(BluetoothAdapter.ACTION_STATE_CHANGED),
            ContextCompat.RECEIVER_NOT_EXPORTED,
        )
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_IDENT_CELL -> {
                val cell = intent.getStringExtra(EXTRA_CELL).orEmpty()
                val band = cell.firstOrNull() ?: ' '
                val ch = cell.drop(1).toIntOrNull() ?: 0
                val mhz = FpvBands.mhz(band, ch)
                if (!AppState.serviceRunning.value || mhz == null) return START_NOT_STICKY
                AppState.cellCheck.value = CellCheck(band, ch, mhz, CheckState.WAITING, System.currentTimeMillis())
                log("req", "check $cell ($mhz MHz) queued for the next link window")
                link.requestNow()
                return START_NOT_STICKY
            }
            ACTION_STOP -> {
                prefs.enabled = false
                log("service", "stopped by user")
                shutdown()
                return START_NOT_STICKY
            }
            else -> {
                if (!goForeground()) return START_NOT_STICKY
                if (!AppState.serviceRunning.value) {
                    AppState.serviceRunning.value = true
                    AppState.counters.value = Counters()
                    AppState.lastContactMs.value = null
                    main.postDelayed(statusTick, STATUS_TICK_MS)
                    log("service", "started")
                }
                startLocation()
                val addr = prefs.boardAddress
                if (addr == null) {
                    link.stop()
                    onState(LinkState.NO_BOARD)
                } else {
                    link.start(addr)
                }
            }
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        main.removeCallbacks(statusTick)
        try {
            unregisterReceiver(btReceiver)
        } catch (_: Exception) {
        }
        stopLocation()
        link.stop()
        AppState.serviceRunning.value = false
        AppState.link.value = LinkState.STOPPED
        AppState.fixPeriodS.value = null
        super.onDestroy()
    }

    private fun shutdown() {
        stopLocation()
        link.stop()
        AppState.serviceRunning.value = false
        AppState.link.value = LinkState.STOPPED
        ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
        foreground = false
        stopSelf()
    }

    // ------------------------------------------------------------ foreground

    private fun goForeground(): Boolean {
        if (!Permissions.hasLocation(this)) {
            log("error", "cannot start: location permission missing")
            stopSelf()
            return false
        }
        var types = ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION
        if (Permissions.hasBluetooth(this)) types = types or ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
        return try {
            ServiceCompat.startForeground(this, NOTIF_ID, buildNotification(), types)
            foreground = true
            true
        } catch (e: Exception) {
            log("error", "cannot start foreground service: ${e.message}")
            stopSelf()
            false
        }
    }

    private fun createChannel() {
        val nm = getSystemService(NotificationManager::class.java)
        val ch = NotificationChannel(CHANNEL, getString(R.string.channel_link), NotificationManager.IMPORTANCE_LOW)
        ch.description = getString(R.string.channel_link_desc)
        ch.setShowBadge(false)
        nm.createNotificationChannel(ch)
    }

    private fun buildNotification(): Notification {
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val stop = PendingIntent.getService(
            this, 1, Intent(this, CompanionService::class.java).setAction(ACTION_STOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val view = linkView()
        val title = view.title
        val text = buildString {
            val loc = AppState.phoneLocation.value
            if (loc == null) append("No phone position yet") else append("Phone ±${loc.accuracy.roundToInt()} m")
            AppState.lastContactMs.value?.let { append(" · last contact ${clock.format(Instant.ofEpochMilli(it))}") }
            append(" · ${AppState.counters.value.hits} hits")
        }
        return NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_stat_link)
            .setContentTitle(title)
            .setContentText(text)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setSilent(true)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .setForegroundServiceBehavior(NotificationCompat.FOREGROUND_SERVICE_IMMEDIATE)
            .setContentIntent(open)
            .addAction(0, getString(R.string.stop), stop)
            .build()
    }

    private fun linkView(): LinkStatus.View = LinkStatus.view(
        running = AppState.serviceRunning.value,
        state = AppState.link.value,
        board = prefs.boardName ?: prefs.boardAddress,
        lastContactMs = AppState.lastContactMs.value,
        nowMs = System.currentTimeMillis(),
    )

    /** Re-checks the steady status (e.g. "Linked" -> "Waiting" after 90 s of silence). */
    private val statusTick = object : Runnable {
        override fun run() {
            if (!AppState.serviceRunning.value) return
            refreshNotificationIfTitleChanged()
            main.postDelayed(this, STATUS_TICK_MS)
        }
    }

    private fun refreshNotificationIfTitleChanged() {
        val t = linkView().title
        if (t != lastTitle) {
            lastTitle = t
            updateNotification(force = true)
        }
    }

    @SuppressLint("MissingPermission")
    private fun updateNotification(force: Boolean = false) {
        if (!foreground) return
        val now = SystemClock.elapsedRealtime()
        if (!force && now - lastNotifyMs < 3000) return
        lastNotifyMs = now
        try {
            getSystemService(NotificationManager::class.java).notify(NOTIF_ID, buildNotification())
        } catch (_: Exception) {
        }
    }

    // -------------------------------------------------------------- location

    private val fusedCallback = object : LocationCallback() {
        override fun onLocationResult(r: LocationResult) {
            r.lastLocation?.let { onLocation(it) }
        }
    }

    private val platformListener = LocationListener { onLocation(it) }

    @SuppressLint("MissingPermission")
    private fun startLocation() {
        if (locationOn) return
        if (!Permissions.hasLocation(this)) return
        val gms = GoogleApiAvailability.getInstance().isGooglePlayServicesAvailable(this)
        try {
            if (gms == ConnectionResult.SUCCESS) {
                val f = LocationServices.getFusedLocationProviderClient(this)
                val req = LocationRequest.Builder(Priority.PRIORITY_HIGH_ACCURACY, 1000L)
                    .setMinUpdateIntervalMillis(500L)
                    .setWaitForAccurateLocation(false)
                    .build()
                f.requestLocationUpdates(req, fusedCallback, Looper.getMainLooper())
                fused = f
                log("location", "fused location updates every 1 s")
            } else {
                val lm = getSystemService(LocationManager::class.java)
                lm.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000L, 0f, platformListener, Looper.getMainLooper())
                if (lm.allProviders.contains(LocationManager.NETWORK_PROVIDER)) {
                    lm.requestLocationUpdates(LocationManager.NETWORK_PROVIDER, 5000L, 0f, platformListener, Looper.getMainLooper())
                }
                platformLm = lm
                log("location", "no Google Play services: platform GPS updates every 1 s")
            }
            locationOn = true
        } catch (e: SecurityException) {
            log("error", "location permission: ${e.message}")
        }
    }

    private fun stopLocation() {
        fused?.removeLocationUpdates(fusedCallback)
        fused = null
        platformLm?.removeUpdates(platformListener)
        platformLm = null
        locationOn = false
    }

    private fun onLocation(loc: Location) {
        // With the platform fallback, ignore coarse network fixes while GPS is fresh.
        val prev = AppState.phoneLocation.value
        if (platformLm != null && prev != null && loc.provider == LocationManager.NETWORK_PROVIDER &&
            prev.provider == LocationManager.GPS_PROVIDER &&
            (loc.elapsedRealtimeNanos - prev.elapsedRealtimeNanos) < 10_000_000_000L
        ) return
        val first = prev == null
        AppState.phoneLocation.value = loc
        track.addLast(
            PhonePosition(loc.latitude, loc.longitude, if (loc.hasAccuracy()) loc.accuracy.toDouble() else null, loc.time),
        )
        val cutoff = System.currentTimeMillis() - TRACK_KEEP_MS
        while (track.isNotEmpty() && track.first().timeMs < cutoff) track.removeFirst()
        if (first) {
            log("location", "first phone position, ±${loc.accuracy.roundToInt()} m${if (isMock(loc)) " (mock)" else ""}")
            link.sendFixNow()
        }
        updateNotification()
    }

    private fun isMock(loc: Location): Boolean =
        if (Build.VERSION.SDK_INT >= 31) loc.isMock else @Suppress("DEPRECATION") loc.isFromMockProvider

    private fun phoneAt(utcSeconds: Long): PhonePosition? {
        val t = utcSeconds * 1000
        val best = track.minByOrNull { abs(it.timeMs - t) } ?: return null
        return if (abs(best.timeMs - t) <= Proto.PHONE_PLACE_MAX_AGE_S * 1000L) best else null
    }

    private fun phoneNow(): PhonePosition? = AppState.phoneLocation.value?.let {
        PhonePosition(it.latitude, it.longitude, if (it.hasAccuracy()) it.accuracy.toDouble() else null, it.time)
    }

    // ------------------------------------------------------- BoardLink events

    override fun onState(state: LinkState) {
        AppState.link.value = state
        refreshNotificationIfTitleChanged()
    }

    override fun onLog(kind: String, text: String) = log(kind, text)

    override fun buildFix(): ByteArray {
        val loc = AppState.phoneLocation.value
        val nowMs = System.currentTimeMillis()
        val fix = if (loc == null) {
            FixData(hasPosition = false, utcSeconds = nowMs / 1000)
        } else {
            FixData(
                hasPosition = true,
                latitude = loc.latitude,
                longitude = loc.longitude,
                altitudeM = if (loc.hasAltitude()) loc.altitude else null,
                accuracyM = if (loc.hasAccuracy()) loc.accuracy.toDouble() else null,
                utcSeconds = nowMs / 1000,
                ageMs = (SystemClock.elapsedRealtimeNanos() - loc.elapsedRealtimeNanos) / 1_000_000,
                mock = isMock(loc),
            )
        }
        return FixCodec.encode(fix)
    }

    override fun onFixWritten(bytes: ByteArray) {
        contact()
        val fix = FixCodec.decode(bytes) ?: return
        AppState.lastFix.value = FixSent(fix, System.currentTimeMillis())
        AppState.count { it.copy(fixesSent = it.fixesSent + 1) }
        updateNotification()
    }

    override fun onCmd(cmd: Cmd) {
        AppState.count { it.copy(commands = it.commands + 1) }
    }

    override fun onHit(raw: ByteArray) {
        contact()
        val hit = HitCodec.decode(raw)
        if (hit == null) {
            AppState.count { it.copy(dropped = it.dropped + 1) }
            log("error", "HIT dropped (${raw.size} bytes, version ${raw.firstOrNull() ?: "?"})")
            return
        }
        if (hit.requested) {
            onRequestedHit(hit)
            return
        }
        val now = System.currentTimeMillis()
        val placement = HitPlacer.place(hit, ::phoneAt, phoneNow())
        val board = prefs.boardAddress ?: "?"
        val e = HitEntity(
            board = board,
            boot = hit.boot,
            seq = hit.seq,
            source = hit.source,
            sim = hit.sim,
            freqMhz = hit.freqMhz,
            band = hit.band?.toString(),
            channel = hit.channel,
            cls = hit.cls,
            levelDb = hit.levelDb,
            boardTime = hit.utcSeconds,
            receivedAt = now,
            lat = placement.latitude,
            lon = placement.longitude,
            accuracyM = placement.accuracyM,
            fixGapS = hit.fixGapS,
            placedByPhone = placement.placedByPhone,
            detail1 = hit.detail1,
            detail2 = hit.detail2,
        )
        AppState.scope.launch {
            val id = dao.insertHit(e)
            if (id == -1L) {
                AppState.count { it.copy(duplicates = it.duplicates + 1) }
                log("hit", "duplicate boot ${hit.boot} seq ${hit.seq} ignored")
            } else {
                AppState.count { it.copy(hits = it.hits + 1) }
                val where = when {
                    placement.latitude == null -> "no position"
                    placement.placedByPhone -> "placed by phone"
                    else -> "board position"
                }
                log(
                    "hit",
                    (if (hit.sim) "SIM " else "") + "${e.cell} ${hit.freqMhz} MHz ${HitClass.short(hit.cls)} ${signed(hit.levelDb)} dB " +
                        "(boot ${hit.boot} seq ${hit.seq}, $where)",
                )
                updateNotification()
            }
        }
    }

    // ------------------------------------------------------- cell check (REQ)

    private fun setCheck(state: CheckState, text: String? = null, levelDb: Int? = null) {
        val c = AppState.cellCheck.value ?: return
        AppState.cellCheck.value = c.copy(state = state, sinceMs = System.currentTimeMillis(), text = text, levelDb = levelDb)
    }

    override fun pendingRequest(): ByteArray? {
        val c = AppState.cellCheck.value ?: return null
        return if (c.state == CheckState.WAITING) ReqCodec.encode(ReqCodec.identCell(c.band, c.channel)) else null
    }

    override fun onRequestWritten(ok: Boolean, status: Int) {
        val c = AppState.cellCheck.value ?: return
        when {
            ok -> {
                setCheck(CheckState.SENT)
                log("req", "check ${c.cell} sent")
            }
            status == -1 -> {
                setCheck(CheckState.FAILED, "The board's firmware is too old (needs 0.5.0 with REQ)")
                log("req", "check ${c.cell}: the board has no REQ characteristic")
            }
            else -> log("req", "check ${c.cell}: write failed (status $status), trying again next window")
        }
    }

    override fun onRequestReply(op: Int, status: Int) {
        val c = AppState.cellCheck.value
        log("req", "board answer to request $op: ${ReqCodec.statusText(status)}")
        if (c == null || op != Proto.REQ_IDENT_CELL) return
        if (status == Proto.REQ_OK) setCheck(CheckState.RUNNING)
        else setCheck(CheckState.REFUSED, ReqCodec.statusText(status).replaceFirstChar { it.uppercase() })
    }

    /** The board's answer to a cell check: shown on the Status screen and logged, not stored as a find. */
    private fun onRequestedHit(hit: dev.espsdr.companion.protocol.Hit) {
        val cell = "${hit.band ?: '?'}${hit.channel}"
        val text = HitClass.digitalDetails(hit.detail1, hit.detail2) ?: "nothing identified"
        log("req", "check $cell ${hit.freqMhz} MHz: $text, ${signed(hit.levelDb)} dB over the floor" + if (hit.sim) " (SIM)" else "")
        val c = AppState.cellCheck.value ?: return
        if (c.band == hit.band && c.channel == hit.channel) setCheck(CheckState.DONE, text, hit.levelDb)
    }

    override fun onInfo(text: String) {
        AppState.info.value = text
        log("info", text)
        if (!text.contains("proto 1")) log("error", "board INFO does not say proto 1: \"$text\"")
    }

    override fun onMtu(mtu: Int) {
        AppState.mtu.value = mtu
    }

    override fun onFixPeriod(seconds: Int?) {
        AppState.fixPeriodS.value = seconds
    }

    private fun contact() {
        AppState.lastContactMs.value = System.currentTimeMillis()
        refreshNotificationIfTitleChanged()
    }

    override fun onConnected() {
        contact()
        AppState.count { it.copy(connections = it.connections + 1) }
    }

    override fun onDisconnected() {
        AppState.count { it.copy(disconnects = it.disconnects + 1) }
    }

    private fun log(kind: String, text: String) = AppState.log(this, kind, text)

    private fun signed(v: Int) = if (v >= 0) "+$v" else "$v"

    private val btReceiver = object : BroadcastReceiver() {
        override fun onReceive(c: Context, i: Intent) {
            when (i.getIntExtra(BluetoothAdapter.EXTRA_STATE, -1)) {
                BluetoothAdapter.STATE_ON -> link.onAdapterChanged(true)
                BluetoothAdapter.STATE_OFF -> link.onAdapterChanged(false)
            }
        }
    }

    companion object {
        const val ACTION_START = "dev.espsdr.companion.START"
        const val ACTION_STOP = "dev.espsdr.companion.STOP"
        const val ACTION_IDENT_CELL = "dev.espsdr.companion.IDENT_CELL"
        const val EXTRA_CELL = "cell"
        private const val CHANNEL = "link"
        private const val NOTIF_ID = 1
        private const val TRACK_KEEP_MS = 2 * 3600 * 1000L
        private const val STATUS_TICK_MS = 10_000L

        fun start(ctx: Context) {
            ContextCompat.startForegroundService(ctx, Intent(ctx, CompanionService::class.java).setAction(ACTION_START))
        }

        fun stop(ctx: Context) {
            ctx.startService(Intent(ctx, CompanionService::class.java).setAction(ACTION_STOP))
        }

        /** Ask the board's FPV VIDEO scan to identify one cell (e.g. "A7") in the next link window. */
        fun identCell(ctx: Context, cell: String) {
            ctx.startService(Intent(ctx, CompanionService::class.java).setAction(ACTION_IDENT_CELL).putExtra(EXTRA_CELL, cell))
        }
    }
}
