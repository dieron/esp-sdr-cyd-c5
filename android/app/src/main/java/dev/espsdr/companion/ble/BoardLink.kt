package dev.espsdr.companion.ble

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.BluetoothStatusCodes
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import dev.espsdr.companion.data.LinkState
import dev.espsdr.companion.protocol.Cmd
import dev.espsdr.companion.protocol.CmdCodec
import dev.espsdr.companion.protocol.Proto

/**
 * GATT client for one board, following docs/ble-gps-protocol.md.
 *
 * The board is reachable only in short link windows: it advertises for about
 * 1.5 s, and once connected disconnects after at most 4 s. So:
 *  - a direct connectGatt(autoConnect = false) to the remembered board is kept
 *    pending at all times and re-issued as soon as it times out or the link
 *    drops (autoConnect = true is too slow for 1.5 s windows);
 *  - a low-latency scan filtered on the board's address runs for the whole
 *    session (never stopped between windows, to stay clear of Android's scan
 *    start throttling); it teaches the stack the board's address type and
 *    re-kicks the direct connect if the board is advertising but the pending
 *    connect has not fired;
 *  - after connecting, everything happens at once: requestMtu(64), then high
 *    connection priority, discoverServices, subscribe CMD and HIT, write a waiting
 *    REQ (before the FIX: the board keeps the window open until it answers), write FIX, then
 *    (once per session) read INFO. FIX again every N s (5 s until STREAM) and
 *    on FIX_NOW while the window lasts;
 *  - board disconnects are normal: one summary line per window in the log.
 *
 * All state is touched on the main thread only; GATT callbacks are re-posted.
 */
@SuppressLint("MissingPermission")
class BoardLink(private val ctx: Context, private val listener: Listener) {

    interface Listener {
        fun onState(state: LinkState)
        fun onLog(kind: String, text: String)
        /** Builds the FIX to send right now. */
        fun buildFix(): ByteArray
        fun onFixWritten(bytes: ByteArray)
        fun onCmd(cmd: Cmd)
        fun onHit(raw: ByteArray)
        fun onInfo(text: String)
        fun onMtu(mtu: Int)
        fun onFixPeriod(seconds: Int?)
        fun onConnected()
        fun onDisconnected()
        /** A REQ waiting for the next window (encoded), or null. */
        fun pendingRequest(): ByteArray?
        /** The REQ write finished; status -1 = the board has no REQ characteristic (old firmware). */
        fun onRequestWritten(ok: Boolean, status: Int)
        /** CMD REQ_REPLY: the board's answer to a REQ. */
        fun onRequestReply(op: Int, status: Int)
    }

    private sealed class Op(val name: String) {
        object Mtu : Op("requestMtu")
        object Discover : Op("discoverServices")
        class Subscribe(val uuid: java.util.UUID, val label: String, val retried: Boolean = false) : Op("subscribe $label")
        object WriteFix : Op("write FIX")
        object WriteReq : Op("write REQ")
        object ReadInfo : Op("read INFO")
    }

    private val main = Handler(Looper.getMainLooper())
    private val btManager = ctx.getSystemService(BluetoothManager::class.java)
    private val adapter: BluetoothAdapter? get() = btManager?.adapter

    private var address: String? = null
    private var running = false
    private var gatt: BluetoothGatt? = null
    private var gattIssuedMs = 0L
    private var connected = false
    private var infoRead = false

    /** Device object from the latest scan result (carries the address type). */
    private var scannedDevice: BluetoothDevice? = null
    private var burstStartMs = 0L
    private var lastSeenMs = 0L
    private var lastKickMs = 0L

    private val ops = ArrayDeque<Op>()
    private var current: Op? = null
    /** Start attempts for the op at the head of the queue (the stack may be busy). */
    private var headTries = 0
    private var pendingFixBytes: ByteArray? = null

    private var fixPeriodS: Int = Proto.DEFAULT_FIX_PERIOD_S
    private var firstFixDone = false

    // Per-window stats, logged as one line when the window ends.
    private var connectedAtMs = 0L
    private var firstFixMs = -1L
    private var windowFixes = 0
    private var windowHits = 0
    private var windowMtu = 0
    private var fixRetries = 0

    private var scanning = false
    /** The op still in flight when the window ended (for the log line). */
    private var stuckOp: String? = null

    var state: LinkState = LinkState.STOPPED
        private set

    // ---------------------------------------------------------------- public

    fun start(address: String) {
        if (running && address == this.address) return
        stop()
        this.address = address
        running = true
        infoRead = false
        scannedDevice = null
        if (!adapterOn()) {
            setState(LinkState.BT_OFF)
            return
        }
        startScan()
        connect()
    }

    fun stop() {
        running = false
        main.removeCallbacksAndMessages(null)
        stopScan()
        closeGatt()
        resetSession()
        setState(LinkState.STOPPED)
    }

    /** Bluetooth adapter switched on or off. */
    fun onAdapterChanged(on: Boolean) {
        if (!running) return
        if (on) {
            listener.onLog("bt", "Bluetooth on")
            scanning = false
            startScan()
            connect()
        } else {
            listener.onLog("bt", "Bluetooth off")
            main.removeCallbacksAndMessages(null)
            scanning = false
            closeGatt()
            resetSession()
            setState(LinkState.BT_OFF)
        }
    }

    /** Ask for a FIX write now (e.g. the phone got its first position). */
    fun sendFixNow() = main.post { enqueueFix() }

    /** A REQ is waiting: write it now if a window is open, else in the next one. */
    fun requestNow() = main.post { if (state == LinkState.READY) enqueueReq() }

    // ------------------------------------------------------------ connecting

    private fun adapterOn() = adapter?.isEnabled == true

    /** Issues a pending direct connection (autoConnect = false) to the board. */
    private fun connect(device: BluetoothDevice? = null) {
        main.removeCallbacks(retryConnect)
        if (!running || connected) return
        val a = adapter
        val addr = address ?: return
        if (a == null || !a.isEnabled) {
            setState(LinkState.BT_OFF)
            return
        }
        closeGatt()
        resetSession()
        val dev: BluetoothDevice = device ?: scannedDevice ?: try {
            a.getRemoteDevice(addr)
        } catch (e: IllegalArgumentException) {
            listener.onLog("error", "bad board address $addr")
            setState(LinkState.NO_BOARD)
            return
        }
        setState(LinkState.WAITING)
        gattIssuedMs = SystemClock.elapsedRealtime()
        gatt = try {
            dev.connectGatt(ctx, false, callback, BluetoothDevice.TRANSPORT_LE)
        } catch (e: SecurityException) {
            listener.onLog("error", "no Bluetooth permission: ${e.message}")
            null
        }
        if (gatt == null) {
            listener.onLog("error", "connectGatt failed, retrying in 5 s")
            main.postDelayed(retryConnect, 5000)
        }
    }

    private val retryConnect = Runnable { connect() }

    private fun closeGatt() {
        gatt?.let {
            try {
                it.disconnect()
                it.close()
            } catch (_: Exception) {
            }
        }
        gatt = null
    }

    private fun resetSession() {
        connected = false
        ops.clear()
        current = null
        pendingFixBytes = null
        firstFixDone = false
        fixPeriodS = Proto.DEFAULT_FIX_PERIOD_S
        main.removeCallbacks(opTimeout)
        main.removeCallbacks(fixTick)
        main.removeCallbacks(pumpLater)
        headTries = 0
    }

    private fun onConnected(g: BluetoothGatt) {
        connected = true
        connectedAtMs = SystemClock.elapsedRealtime()
        firstFixMs = -1
        windowFixes = 0
        windowHits = 0
        windowMtu = 0
        fixRetries = 0
        setState(LinkState.SETTING_UP)
        listener.onConnected()
        listener.onFixPeriod(fixPeriodS)
        ops.clear()
        current = null
        ops.add(Op.Mtu)
        ops.add(Op.Discover)
        pump()
    }

    /** The link dropped or a pending connect ended. Re-issue the connect at once. */
    private fun onDisconnected(status: Int, retryDelayMs: Long = RETRY_FAST_MS) {
        val wasConnected = connected
        stuckOp = current?.name
        val pendingFor = SystemClock.elapsedRealtime() - gattIssuedMs
        closeGatt()
        resetSession()
        if (wasConnected) {
            logWindowSummary(status)
            listener.onDisconnected()
        }
        if (!running) return
        setState(LinkState.WAITING)
        // A pending connect that fails at once (status 133 for a device the
        // stack has not seen yet) would spin: wait for the scan to see the
        // board instead, with a slow fallback.
        val delay = if (!wasConnected && pendingFor < FAST_FAIL_MS) RETRY_AFTER_FAST_FAIL_MS else retryDelayMs
        main.postDelayed(retryConnect, delay)
    }

    private fun logWindowSummary(status: Int) {
        val now = SystemClock.elapsedRealtime()
        val dur = (now - connectedAtMs) / 1000.0
        val parts = mutableListOf("window %.1f s".format(dur))
        if (firstFixMs >= 0) parts.add("first FIX after ${firstFixMs - connectedAtMs} ms")
        else parts.add("no FIX written" + (stuckOp?.let { " (waiting for $it)" } ?: ""))
        parts.add("$windowFixes FIX")
        parts.add("$windowHits HIT")
        if (windowMtu > 0) parts.add("MTU $windowMtu")
        if (status != 0 && status != 19 && status != 8) parts.add("status $status")
        listener.onLog("link", parts.joinToString(", "))
    }

    // ------------------------------------------------------------------ scan

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            main.post { onSeen(result) }
        }

        override fun onBatchScanResults(results: MutableList<ScanResult>) {
            main.post { results.lastOrNull()?.let { onSeen(it) } }
        }

        override fun onScanFailed(errorCode: Int) {
            main.post {
                scanning = false
                listener.onLog("scan", "scan failed (error $errorCode); retrying in 30 s")
                main.postDelayed({ if (running) startScan() }, 30_000)
            }
        }
    }

    private fun startScan() {
        if (scanning) return
        val scanner = adapter?.bluetoothLeScanner ?: return
        val addr = address ?: return
        val filter = ScanFilter.Builder().setDeviceAddress(addr).build()
        val settings = ScanSettings.Builder()
            .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
            .setCallbackType(ScanSettings.CALLBACK_TYPE_ALL_MATCHES)
            .setReportDelay(0)
            .build()
        try {
            scanner.startScan(listOf(filter), settings, scanCallback)
            scanning = true
        } catch (e: Exception) {
            listener.onLog("scan", "cannot scan: ${e.message}")
        }
    }

    private fun stopScan() {
        if (!scanning) return
        scanning = false
        try {
            adapter?.bluetoothLeScanner?.stopScan(scanCallback)
        } catch (_: Exception) {
        }
    }

    private fun onSeen(r: ScanResult) {
        if (!running) return
        val now = SystemClock.elapsedRealtime()
        if (now - lastSeenMs > BURST_GAP_MS) burstStartMs = now
        lastSeenMs = now
        scannedDevice = r.device
        if (connected) return
        if (gatt == null) {
            // No connect pending (waiting after a fast failure): go now.
            connect(r.device)
            return
        }
        // A pending direct connect normally fires within a few hundred ms of the
        // board advertising. If it has not, re-issue it with the scanned device.
        if (now - burstStartMs >= KICK_AFTER_MS && now - lastKickMs >= KICK_MIN_INTERVAL_MS) {
            lastKickMs = now
            listener.onLog("link", "board advertising (RSSI ${r.rssi}) but not connected; reconnecting")
            connect(r.device)
        }
    }

    // ------------------------------------------------------------- op queue

    private fun enqueue(op: Op) {
        ops.add(op)
        pump()
    }

    private fun enqueueReq() {
        if (!connected || gatt == null || listener.pendingRequest() == null) return
        if (current === Op.WriteReq || ops.any { it === Op.WriteReq }) return
        if (service()?.getCharacteristic(Proto.REQ) == null) {
            listener.onRequestWritten(false, -1)
            return
        }
        enqueue(Op.WriteReq)
    }

    private fun enqueueFix() {
        if (!connected || gatt == null) return
        if (current === Op.WriteFix || ops.any { it === Op.WriteFix }) return
        enqueue(Op.WriteFix)
    }

    /**
     * Starts the next op. An op that cannot start right now (Android refuses a
     * GATT op while its stack is busy, e.g. with the system's own discovery
     * right after connecting) is retried every 50 ms for up to 0.5 s.
     */
    private fun pump() {
        main.removeCallbacks(pumpLater)
        while (current == null && ops.isNotEmpty()) {
            val op = ops.first()
            if (execute(op)) {
                ops.removeFirst()
                headTries = 0
                current = op
                main.postDelayed(opTimeout, OP_TIMEOUT_MS)
                return
            }
            headTries++
            if (headTries < START_TRIES) {
                main.postDelayed(pumpLater, START_RETRY_MS)
                return
            }
            ops.removeFirst()
            headTries = 0
            listener.onLog("error", "${op.name} could not start")
            if (op === Op.Mtu || op === Op.Discover) {
                // Without services nothing else works: start over.
                main.post { if (connected) onDisconnected(-3) }
                return
            }
        }
    }

    private val pumpLater = Runnable { if (connected) pump() }

    private fun complete(op: Op) {
        if (current !== op && current?.javaClass != op.javaClass) return
        current = null
        main.removeCallbacks(opTimeout)
        pump()
    }

    private val opTimeout = Runnable {
        val op = current ?: return@Runnable
        listener.onLog("error", "${op.name} timed out; reconnecting")
        current = null
        onDisconnected(-2)
    }

    private fun service() = gatt?.getService(Proto.SERVICE)

    private fun execute(op: Op): Boolean {
        val g = gatt ?: return false
        return try {
            when (op) {
                Op.Mtu -> g.requestMtu(Proto.MTU)
                Op.Discover -> g.discoverServices()
                is Op.Subscribe -> subscribe(g, op.uuid)
                Op.WriteFix -> writeFix(g)
                Op.WriteReq -> writeReq(g)
                Op.ReadInfo -> {
                    val ch = service()?.getCharacteristic(Proto.INFO) ?: return false
                    g.readCharacteristic(ch)
                }
            }
        } catch (e: SecurityException) {
            listener.onLog("error", "permission: ${e.message}")
            false
        }
    }

    private fun subscribe(g: BluetoothGatt, uuid: java.util.UUID): Boolean {
        val ch = service()?.getCharacteristic(uuid) ?: return false
        if (!g.setCharacteristicNotification(ch, true)) return false
        val d = ch.getDescriptor(Proto.CCCD) ?: return false
        val indicate = ch.properties and BluetoothGattCharacteristic.PROPERTY_INDICATE != 0
        val value = if (indicate) BluetoothGattDescriptor.ENABLE_INDICATION_VALUE
        else BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
        return if (Build.VERSION.SDK_INT >= 33) {
            g.writeDescriptor(d, value) == BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            d.value = value
            @Suppress("DEPRECATION")
            g.writeDescriptor(d)
        }
    }

    private fun writeFix(g: BluetoothGatt): Boolean {
        val ch = service()?.getCharacteristic(Proto.FIX) ?: return false
        val bytes = listener.buildFix()
        pendingFixBytes = bytes
        val type = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
        return if (Build.VERSION.SDK_INT >= 33) {
            g.writeCharacteristic(ch, bytes, type) == BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            ch.writeType = type
            @Suppress("DEPRECATION")
            ch.value = bytes
            @Suppress("DEPRECATION")
            g.writeCharacteristic(ch)
        }
    }

    private fun writeReq(g: BluetoothGatt): Boolean {
        val ch = service()?.getCharacteristic(Proto.REQ) ?: return false
        val bytes = listener.pendingRequest() ?: return false
        val type = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
        return if (Build.VERSION.SDK_INT >= 33) {
            g.writeCharacteristic(ch, bytes, type) == BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            ch.writeType = type
            @Suppress("DEPRECATION")
            ch.value = bytes
            @Suppress("DEPRECATION")
            g.writeCharacteristic(ch)
        }
    }

    // ------------------------------------------------------------- FIX timer

    private val fixTick = object : Runnable {
        override fun run() {
            enqueueFix()
            if (fixPeriodS > 0) main.postDelayed(this, fixPeriodS * 1000L)
        }
    }

    private fun restartFixTimer() {
        main.removeCallbacks(fixTick)
        if (connected && fixPeriodS > 0) main.postDelayed(fixTick, fixPeriodS * 1000L)
    }

    private fun handleCmd(cmd: Cmd) {
        listener.onCmd(cmd)
        when (cmd.op) {
            Proto.OP_FIX_NOW -> {
                listener.onLog("cmd", "FIX_NOW (seq ${cmd.seq})")
                enqueueFix()
            }
            Proto.OP_STREAM -> {
                fixPeriodS = cmd.arg
                listener.onFixPeriod(fixPeriodS)
                listener.onLog(
                    "cmd",
                    if (cmd.arg == 0) "STREAM stop (seq ${cmd.seq})" else "STREAM every ${cmd.arg} s (seq ${cmd.seq})",
                )
                restartFixTimer()
            }
            Proto.OP_REQ_REPLY -> listener.onRequestReply(cmd.arg shr 8, cmd.arg and 0xFF)
            else -> listener.onLog("cmd", "unknown op ${cmd.op} ignored (seq ${cmd.seq})")
        }
    }

    // ------------------------------------------------------------- callbacks

    private val callback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            main.post {
                if (g !== gatt) return@post
                if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                    onConnected(g)
                } else if (newState == BluetoothProfile.STATE_DISCONNECTED ||
                    status != BluetoothGatt.GATT_SUCCESS
                ) {
                    onDisconnected(status)
                }
            }
        }

        override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) {
            main.post {
                if (g !== gatt) return@post
                windowMtu = mtu
                listener.onMtu(mtu)
                if (mtu < Proto.HIT_SIZE + 3) listener.onLog("link", "MTU only $mtu; HITs may not fit")
                if (USE_HIGH_PRIORITY) {
                    // Shorter connection interval for the rest of the window. Asked after
                    // the MTU exchange, which a connection update could otherwise delay.
                    try {
                        g.requestConnectionPriority(BluetoothGatt.CONNECTION_PRIORITY_HIGH)
                    } catch (_: Exception) {
                    }
                }
                complete(Op.Mtu)
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            main.post {
                if (g !== gatt) return@post
                complete(Op.Discover)
                val svc = g.getService(Proto.SERVICE)
                if (status != BluetoothGatt.GATT_SUCCESS || svc == null) {
                    listener.onLog("error", "board has no ESP-SDR service (status $status)")
                    onDisconnected(status, RETRY_SLOW_MS)
                    return@post
                }
                enqueue(Op.Subscribe(Proto.CMD, "CMD"))
                enqueue(Op.Subscribe(Proto.HIT, "HIT"))
                enqueueReq()
                enqueue(Op.WriteFix)
                if (!infoRead) enqueue(Op.ReadInfo)
            }
        }

        override fun onDescriptorWrite(g: BluetoothGatt, d: BluetoothGattDescriptor, status: Int) {
            main.post {
                if (g !== gatt) return@post
                val op = current as? Op.Subscribe
                if (op != null) {
                    current = null
                    main.removeCallbacks(opTimeout)
                    if (status != BluetoothGatt.GATT_SUCCESS) {
                        if (!op.retried) {
                            // e.g. status 17 (insufficient resources) from the board: try once more.
                            listener.onLog("link", "${op.name} failed (status $status), retrying")
                            ops.addFirst(Op.Subscribe(op.uuid, op.label, retried = true))
                        } else {
                            listener.onLog("error", "${op.name} failed again (status $status)")
                        }
                    } else if (op.uuid == Proto.HIT) {
                        setState(LinkState.READY)
                    }
                    pump()
                }
            }
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, ch: BluetoothGattCharacteristic, status: Int) {
            main.post {
                if (g !== gatt) return@post
                if (ch.uuid == Proto.REQ) {
                    listener.onRequestWritten(status == BluetoothGatt.GATT_SUCCESS, status)
                    complete(Op.WriteReq)
                    return@post
                }
                if (ch.uuid == Proto.FIX) {
                    val bytes = pendingFixBytes
                    pendingFixBytes = null
                    if (status == BluetoothGatt.GATT_SUCCESS && bytes != null) {
                        if (firstFixMs < 0) firstFixMs = SystemClock.elapsedRealtime()
                        windowFixes++
                        listener.onFixWritten(bytes)
                    } else if (firstFixMs < 0 && fixRetries < FIX_RETRIES) {
                        // e.g. status 17 (insufficient resources) from the board: the
                        // window is useless without a FIX, so try again shortly.
                        fixRetries++
                        listener.onLog("link", "FIX write failed (status $status), retry $fixRetries")
                        main.postDelayed({ enqueueFix() }, FIX_RETRY_MS)
                    } else {
                        listener.onLog("error", "FIX write failed (status $status)")
                    }
                    if (!firstFixDone) {
                        firstFixDone = true
                        restartFixTimer()
                    }
                    complete(Op.WriteFix)
                }
            }
        }

        override fun onCharacteristicRead(
            g: BluetoothGatt, ch: BluetoothGattCharacteristic, value: ByteArray, status: Int,
        ) {
            val copy = value.copyOf()
            main.post { handleRead(g, ch.uuid, copy, status) }
        }

        @Deprecated("API < 33")
        override fun onCharacteristicRead(g: BluetoothGatt, ch: BluetoothGattCharacteristic, status: Int) {
            if (Build.VERSION.SDK_INT >= 33) return
            @Suppress("DEPRECATION")
            val copy = ch.value?.copyOf() ?: ByteArray(0)
            main.post { handleRead(g, ch.uuid, copy, status) }
        }

        override fun onCharacteristicChanged(
            g: BluetoothGatt, ch: BluetoothGattCharacteristic, value: ByteArray,
        ) {
            val copy = value.copyOf()
            main.post { handleChanged(g, ch.uuid, copy) }
        }

        @Deprecated("API < 33")
        override fun onCharacteristicChanged(g: BluetoothGatt, ch: BluetoothGattCharacteristic) {
            if (Build.VERSION.SDK_INT >= 33) return
            @Suppress("DEPRECATION")
            val copy = ch.value?.copyOf() ?: return
            main.post { handleChanged(g, ch.uuid, copy) }
        }
    }

    private fun handleRead(g: BluetoothGatt, uuid: java.util.UUID, value: ByteArray, status: Int) {
        if (g !== gatt) return
        if (uuid == Proto.INFO) {
            if (status == BluetoothGatt.GATT_SUCCESS) {
                infoRead = true
                listener.onInfo(String(value, Charsets.UTF_8).trimEnd('\u0000').trim())
            } else {
                listener.onLog("error", "INFO read failed (status $status)")
            }
            complete(Op.ReadInfo)
        }
    }

    private fun handleChanged(g: BluetoothGatt, uuid: java.util.UUID, value: ByteArray) {
        if (g !== gatt) return
        when (uuid) {
            Proto.CMD -> {
                val cmd = CmdCodec.decode(value)
                if (cmd == null) listener.onLog("error", "short CMD (${value.size} bytes) dropped")
                else handleCmd(cmd)
            }
            Proto.HIT -> {
                windowHits++
                listener.onHit(value)
            }
        }
    }

    private fun setState(s: LinkState) {
        if (s == state) return
        state = s
        listener.onState(s)
    }

    companion object {
        /** Ask for a 7.5 ms connection interval after the MTU exchange. */
        private const val USE_HIGH_PRIORITY = false
        private const val FIX_RETRIES = 3
        private const val FIX_RETRY_MS = 100L
        /** An op the stack refuses to start is retried this often, this many times. */
        private const val START_RETRY_MS = 50L
        private const val START_TRIES = 10
        /**
         * Per GATT operation. Longer than the board's 4 s window on purpose: if the
         * board stalls, its own disconnect ends the window; this only catches hangs.
         */
        private const val OP_TIMEOUT_MS = 5_000L
        /** Re-issue the pending connect this soon after a drop or timeout. */
        private const val RETRY_FAST_MS = 150L
        /** Retry after the board turned out not to have our service. */
        private const val RETRY_SLOW_MS = 30_000L
        /** A pending connect that ended sooner than this "failed fast". */
        private const val FAST_FAIL_MS = 2_000L
        /** After a fast failure, wait for the scan (or this long). */
        private const val RETRY_AFTER_FAST_FAIL_MS = 5_000L
        /** Board seen advertising this long without connecting: re-kick. */
        private const val KICK_AFTER_MS = 400L
        private const val KICK_MIN_INTERVAL_MS = 1_500L
        /** Gap between adverts that starts a new advertising burst (window). */
        private const val BURST_GAP_MS = 1_000L
    }
}
