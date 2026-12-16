package com.droiddeck.launcher.gpu

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import java.util.Locale

/** The battery's temperature, for the logs. Read from the sticky ACTION_BATTERY_CHANGED intent, so no
 *  receiver stays registered and a tick costs one binder call. */
object BatteryTemperature {
    /** Tenths of a degree C (what Android reports), or null when the system gives none. */
    fun readTenths(context: Context): Int? {
        val sticky: Intent = runCatching {
            context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        }.getOrNull() ?: return null
        if (!sticky.hasExtra(BatteryManager.EXTRA_TEMPERATURE)) return null
        return sticky.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0)
    }

    fun text(tenths: Int?): String =
        if (tenths == null) "?" else String.format(Locale.US, "%.1fC", tenths / 10.0)

    fun clockField(tenths: Int?): String = " | batt " + text(tenths)

    /** Level and power source, from the same sticky intent (DIAG-EVERYTHING R5): null when the system gives none. */
    fun readLevel(context: Context): Pair<Int?, Int?> {
        val sticky: Intent = runCatching {
            context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        }.getOrNull() ?: return null to null
        val level = sticky.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
        val scale = sticky.getIntExtra(BatteryManager.EXTRA_SCALE, 100).takeIf { it > 0 } ?: 100
        val plugged = if (sticky.hasExtra(BatteryManager.EXTRA_PLUGGED)) sticky.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) else null
        return (if (level >= 0) level * 100 / scale else null) to plugged
    }

    /** " 78% ac" after the temperature; "" when the level is unknown. */
    fun levelField(percent: Int?, plugged: Int?): String {
        if (percent == null) return ""
        val source = when (plugged) {
            null -> ""
            0 -> " bat"
            BatteryManager.BATTERY_PLUGGED_AC -> " ac"
            BatteryManager.BATTERY_PLUGGED_USB -> " usb"
            BatteryManager.BATTERY_PLUGGED_WIRELESS -> " wireless"
            else -> " plugged $plugged"
        }
        return " $percent%$source"
    }
}
