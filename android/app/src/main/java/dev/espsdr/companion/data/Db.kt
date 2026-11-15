package dev.espsdr.companion.data

import android.content.Context
import androidx.room.ColumnInfo
import androidx.room.Dao
import androidx.room.Database
import androidx.room.Entity
import androidx.room.Index
import androidx.room.Insert
import androidx.room.OnConflictStrategy
import androidx.room.PrimaryKey
import androidx.room.Query
import androidx.room.Room
import androidx.room.RoomDatabase
import androidx.room.migration.Migration
import androidx.sqlite.db.SupportSQLiteDatabase
import kotlinx.coroutines.flow.Flow

/** One HIT from the board. Unique on (board, boot, seq): the protocol's de-dupe key. */
@Entity(
    tableName = "hits",
    indices = [Index(value = ["board", "boot", "seq"], unique = true)],
)
data class HitEntity(
    @PrimaryKey(autoGenerate = true) val id: Long = 0,
    /** Board BLE address. */
    val board: String,
    val boot: Int,
    val seq: Int,
    val source: Int,
    /** Simulated by the board (test data). */
    @ColumnInfo(defaultValue = "0") val sim: Boolean = false,
    val freqMhz: Int,
    val band: String?,
    val channel: Int,
    val cls: Int,
    val levelDb: Int,
    /** Board UTC time of the hit, Unix seconds; 0 = board clock unknown. */
    val boardTime: Long,
    /** Phone time when the HIT arrived, Unix ms. */
    val receivedAt: Long,
    val lat: Double?,
    val lon: Double?,
    val accuracyM: Double?,
    /** Time between the hit and the board FIX it carries, s (null = none). Column kept from v1. */
    @ColumnInfo(name = "fixAgeS") val fixGapS: Int?,
    val placedByPhone: Boolean,
    val detail1: Int,
    val detail2: Int,
) {
    /** Best time for the hit, Unix ms. */
    val timeMs: Long get() = if (boardTime > 0) boardTime * 1000 else receivedAt

    val cell: String
        get() = if (band != null && channel > 0) "$band$channel" else "—"
}

@Entity(tableName = "log")
data class LogEntity(
    @PrimaryKey(autoGenerate = true) val id: Long = 0,
    val time: Long,
    val kind: String,
    val text: String,
)

@Dao
interface CompanionDao {
    /** Returns -1 when the hit is a duplicate. */
    @Insert(onConflict = OnConflictStrategy.IGNORE)
    suspend fun insertHit(h: HitEntity): Long

    @Query("SELECT * FROM hits ORDER BY receivedAt DESC, id DESC")
    fun observeHits(): Flow<List<HitEntity>>

    @Query("SELECT * FROM hits ORDER BY receivedAt ASC, id ASC")
    suspend fun allHits(): List<HitEntity>

    @Query("DELETE FROM hits")
    suspend fun clearHits()

    @Query("DELETE FROM hits WHERE sim = 1")
    suspend fun clearSimHits(): Int

    @Insert
    suspend fun insertLog(e: LogEntity)

    @Query("SELECT * FROM log ORDER BY id DESC LIMIT :limit")
    fun observeLog(limit: Int): Flow<List<LogEntity>>

    @Query("DELETE FROM log WHERE id <= (SELECT MAX(id) FROM log) - :keep")
    suspend fun trimLog(keep: Int)

    @Query("DELETE FROM log")
    suspend fun clearLog()
}

@Database(entities = [HitEntity::class, LogEntity::class], version = 2, exportSchema = false)
abstract class CompanionDb : RoomDatabase() {
    abstract fun dao(): CompanionDao

    companion object {
        @Volatile private var instance: CompanionDb? = null

        fun get(ctx: Context): CompanionDb = instance ?: synchronized(this) {
            instance ?: Room.databaseBuilder(ctx.applicationContext, CompanionDb::class.java, "companion.db")
                .addMigrations(MIGRATION_1_2)
                .build().also { instance = it }
        }

        /** v2: HIT source bit 7 = simulator was on. */
        val MIGRATION_1_2 = object : Migration(1, 2) {
            override fun migrate(db: SupportSQLiteDatabase) {
                db.execSQL("ALTER TABLE hits ADD COLUMN sim INTEGER NOT NULL DEFAULT 0")
            }
        }
    }
}
