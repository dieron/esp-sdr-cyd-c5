package dev.espsdr.companion.data

/**
 * The calm, user-facing link status. The board talks in short link windows
 * (every 2-60 s), so the raw GATT state flips several times a minute; the UI and
 * the notification show this instead, which stays "Linked" as long as windows
 * keep succeeding. Per-window detail goes to the Log only.
 */
object LinkStatus {
    /** Still "linked" this long after the last contact with the board. */
    const val LINKED_FOR_MS = 90_000L

    enum class Tone { OFF, OK, WAIT }

    data class View(val title: String, val detail: String, val tone: Tone)

    fun view(running: Boolean, state: LinkState, board: String?, lastContactMs: Long?, nowMs: Long): View = when {
        !running -> View("Stopped", "Turn logging on to link with the board.", Tone.OFF)
        board == null || state == LinkState.NO_BOARD -> View("No board chosen", "Pick your board above.", Tone.OFF)
        state == LinkState.BT_OFF -> View("Bluetooth is off", "The phone reconnects when it is back on.", Tone.OFF)
        lastContactMs != null && nowMs - lastContactMs < LINKED_FOR_MS ->
            View("Linked to $board", "Last contact ${ago(lastContactMs, nowMs)}", Tone.OK)
        lastContactMs != null -> View("Waiting for board", "Last contact ${ago(lastContactMs, nowMs)}", Tone.WAIT)
        else -> View("Waiting for board", "Not seen yet since logging started", Tone.WAIT)
    }

    fun ago(ms: Long, nowMs: Long): String {
        val s = ((nowMs - ms) / 1000).coerceAtLeast(0)
        return when {
            s < 60 -> "$s s ago"
            s < 3600 -> "${s / 60} min ago"
            else -> "${s / 3600} h ${(s % 3600) / 60} min ago"
        }
    }
}
