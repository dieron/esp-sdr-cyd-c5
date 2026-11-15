package dev.espsdr.companion.ui

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import androidx.core.content.ContextCompat

/** Runtime permissions the app needs, with the reason shown to the user. */
data class PermItem(val permission: String, val title: String, val why: String, val required: Boolean)

object Permissions {
    val items: List<PermItem> = buildList {
        add(
            PermItem(
                Manifest.permission.ACCESS_FINE_LOCATION, "Precise location",
                "Your phone's GPS position is sent to the board and stamped on every hit.", true,
            ),
        )
        if (Build.VERSION.SDK_INT >= 31) {
            add(
                PermItem(
                    Manifest.permission.BLUETOOTH_SCAN, "Nearby devices: scan",
                    "Finds the ESP-SDR board when it advertises over Bluetooth.", true,
                ),
            )
            add(
                PermItem(
                    Manifest.permission.BLUETOOTH_CONNECT, "Nearby devices: connect",
                    "Connects to the board to send positions and receive hits.", true,
                ),
            )
        }
        if (Build.VERSION.SDK_INT >= 33) {
            add(
                PermItem(
                    Manifest.permission.POST_NOTIFICATIONS, "Notifications",
                    "Shows the ongoing link notification while logging runs in the background (optional).", false,
                ),
            )
        }
    }

    /** What to ask for in one request (coarse goes with fine, as Android requires). */
    fun requestList(): Array<String> {
        val l = items.map { it.permission }.toMutableList()
        l.add(Manifest.permission.ACCESS_COARSE_LOCATION)
        return l.toTypedArray()
    }

    fun granted(ctx: Context, p: String) =
        ContextCompat.checkSelfPermission(ctx, p) == PackageManager.PERMISSION_GRANTED

    fun hasLocation(ctx: Context) = granted(ctx, Manifest.permission.ACCESS_FINE_LOCATION)

    fun hasBluetooth(ctx: Context) =
        if (Build.VERSION.SDK_INT >= 31) {
            granted(ctx, Manifest.permission.BLUETOOTH_SCAN) && granted(ctx, Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            hasLocation(ctx)
        }

    fun allRequired(ctx: Context) = items.filter { it.required }.all { granted(ctx, it.permission) }
}
