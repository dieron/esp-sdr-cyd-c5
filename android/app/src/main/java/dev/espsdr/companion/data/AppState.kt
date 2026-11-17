package dev.espsdr.companion.data

import android.content.Context
import android.location.Location
import dev.espsdr.companion.protocol.FixData
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

enum class LinkState(val label: String) {
    STOPPED("Stopped"),
    NO_BOARD("No board chosen"),
    BT_OFF("Bluetooth is off"),
    WAITING("Waiting for board"),
    CONNECTING("Connecting"),
    SETTING_UP("Setting up"),
    READY("Connected"),
}

data class FixSent(val fix: FixData, val sentAtMs: Long)

/** Where a "check a cell" request (REQ_IDENT_CELL) stands. */
enum class CheckState(val label: String) {
    WAITING("Waiting for the board's next link window"),
    SENT("Sent; waiting for the board's answer"),
    RUNNING("The board is checking; the result comes in a following window"),
    DONE("Done"),
    REFUSED("Refused"),
    FAILED("Failed"),
}

data class CellCheck(
    val band: Char,
    val channel: Int,
    val mhz: Int,
    val state: CheckState,
    /** Wall-clock ms of the last state change. */
    val sinceMs: Long,
    /** Why it was refused or failed, or the result text when done. */
    val text: String? = null,
    val levelDb: Int? = null,
) {
    val cell: String get() = "$band$channel"
}

data class Counters(
    val connections: Int = 0,
    val disconnects: Int = 0,
    val fixesSent: Int = 0,
    val commands: Int = 0,
    val hits: Int = 0,
    val duplicates: Int = 0,
    val dropped: Int = 0,
)

/** Live state shared by the service and the UI (process-wide). */
object AppState {
    val link = MutableStateFlow(LinkState.STOPPED)
    val serviceRunning = MutableStateFlow(false)
    val info = MutableStateFlow<String?>(null)
    val mtu = MutableStateFlow<Int?>(null)
    val fixPeriodS = MutableStateFlow<Int?>(null)
    val lastFix = MutableStateFlow<FixSent?>(null)
    /** Wall-clock ms of the last contact with the board (connect, FIX, HIT); null = none this run. */
    val lastContactMs = MutableStateFlow<Long?>(null)
    val phoneLocation = MutableStateFlow<Location?>(null)
    val counters = MutableStateFlow(Counters())
    /** The latest "check a cell" request, null = none this run. */
    val cellCheck = MutableStateFlow<CellCheck?>(null)

    val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    fun count(f: (Counters) -> Counters) = counters.update(f)

    fun log(ctx: Context, kind: String, text: String) {
        val dao = CompanionDb.get(ctx).dao()
        val now = System.currentTimeMillis()
        android.util.Log.i("EspSdrCompanion", "[$kind] $text")
        scope.launch {
            dao.insertLog(LogEntity(time = now, kind = kind, text = text))
            dao.trimLog(5000)
        }
    }
}

/** Small persisted settings. */
class Prefs(ctx: Context) {
    private val sp = ctx.applicationContext.getSharedPreferences("companion", Context.MODE_PRIVATE)

    var boardAddress: String?
        get() = sp.getString("board_address", null)
        set(v) = sp.edit().putString("board_address", v).apply()

    var boardName: String?
        get() = sp.getString("board_name", null)
        set(v) = sp.edit().putString("board_name", v).apply()

    /** Show hits the board made with its simulator on (test data). */
    var showSim: Boolean
        get() = sp.getBoolean("show_sim", true)
        set(v) = sp.edit().putBoolean("show_sim", v).apply()

    /** The user wants logging on (service auto-starts when the app opens). */
    var enabled: Boolean
        get() = sp.getBoolean("enabled", false)
        set(v) = sp.edit().putBoolean("enabled", v).apply()
}
