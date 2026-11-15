package dev.espsdr.companion

import android.app.Application
import org.osmdroid.config.Configuration
import java.io.File

class App : Application() {
    override fun onCreate() {
        super.onCreate()
        // osmdroid: identify ourselves to the OSM tile servers (tile usage policy)
        // and keep tiles in app-private storage (no storage permission needed).
        val c = Configuration.getInstance()
        c.load(this, getSharedPreferences("osmdroid", MODE_PRIVATE))
        c.userAgentValue = "ESP-SDR-Companion/${BuildConfig.VERSION_NAME} (Android; ${BuildConfig.APPLICATION_ID})"
        c.osmdroidBasePath = File(filesDir, "osmdroid")
        c.osmdroidTileCache = File(cacheDir, "osmdroid-tiles")
    }
}
