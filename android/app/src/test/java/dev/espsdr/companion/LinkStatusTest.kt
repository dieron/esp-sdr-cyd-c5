package dev.espsdr.companion

import dev.espsdr.companion.data.LinkState
import dev.espsdr.companion.data.LinkStatus
import org.junit.Assert.assertEquals
import org.junit.Test

class LinkStatusTest {
    private val now = 1_000_000_000L

    @Test
    fun staysLinkedAcrossWindowsWhateverTheGattState() {
        for (s in listOf(LinkState.WAITING, LinkState.SETTING_UP, LinkState.READY)) {
            val v = LinkStatus.view(true, s, "ESP-SDR-995A", now - 4_000, now)
            assertEquals("Linked to ESP-SDR-995A", v.title)
            assertEquals("Last contact 4 s ago", v.detail)
            assertEquals(LinkStatus.Tone.OK, v.tone)
        }
    }

    @Test
    fun waitingOnlyAfter90sOfSilence() {
        assertEquals(LinkStatus.Tone.OK, LinkStatus.view(true, LinkState.WAITING, "b", now - 89_000, now).tone)
        val v = LinkStatus.view(true, LinkState.WAITING, "b", now - 90_000, now)
        assertEquals("Waiting for board", v.title)
        assertEquals("Last contact 1 min ago", v.detail)
        assertEquals("Waiting for board", LinkStatus.view(true, LinkState.READY, "b", null, now).title)
    }

    @Test
    fun offStates() {
        assertEquals("Stopped", LinkStatus.view(false, LinkState.READY, "b", now, now).title)
        assertEquals("No board chosen", LinkStatus.view(true, LinkState.NO_BOARD, null, null, now).title)
        assertEquals("Bluetooth is off", LinkStatus.view(true, LinkState.BT_OFF, "b", now, now).title)
    }
}
