package dev.espsdr.companion.ui

import android.content.Context
import dev.espsdr.companion.data.AppState
import dev.espsdr.companion.data.CompanionDb
import dev.espsdr.companion.data.HitEntity
import dev.espsdr.companion.protocol.HitClass
import kotlin.random.Random

/** Debug builds only: fake hits around the phone, to try the map and exports without a board. */
object DemoHits {
    private val bands = listOf("A" to 5865, "B" to 5733, "E" to 5705, "F" to 5740, "R" to 5658, "L" to 5362)

    suspend fun add(ctx: Context) {
        val loc = AppState.phoneLocation.value
        val r = Random.Default
        val (band, base) = bands[r.nextInt(bands.size)]
        val ch = r.nextInt(1, 9)
        val cls = HitClass.all[r.nextInt(HitClass.all.size)]
        val now = System.currentTimeMillis()
        val e = HitEntity(
            board = "demo",
            boot = 0,
            seq = r.nextInt(0, 65536),
            source = if (cls == HitClass.RADAR) 2 else 1,
            sim = r.nextInt(3) == 0,
            freqMhz = if (cls == HitClass.RADAR) 5600 else base + (ch - 1) * 20,
            band = if (cls == HitClass.RADAR) null else band,
            channel = if (cls == HitClass.RADAR) 0 else ch,
            cls = cls,
            levelDb = r.nextInt(3, 30),
            boardTime = now / 1000,
            receivedAt = now,
            lat = loc?.let { it.latitude + r.nextDouble(-0.002, 0.002) },
            lon = loc?.let { it.longitude + r.nextDouble(-0.002, 0.002) },
            accuracyM = loc?.let { 5.0 },
            fixGapS = 2,
            placedByPhone = r.nextBoolean(),
            detail1 = if (cls == HitClass.RADAR) 150 else r.nextInt(50, 100),
            detail2 = if (cls == HitClass.RADAR) 1000 else 0,
        )
        CompanionDb.get(ctx).dao().insertHit(e)
        AppState.log(ctx, "hit", "demo hit ${e.cell} ${e.freqMhz} MHz ${HitClass.short(cls)} (debug)")
    }
}
