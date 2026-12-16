package com.droiddeck.launcher.input

import android.content.Context
import android.content.res.Resources
import android.os.Build
import android.view.InputDevice
import com.droiddeck.launcher.session.SessionPrefs
import com.droiddeck.launcher.core.FileUtils
import java.io.File

/**
 * The keyboard layout the guest runs with, decided once per session start: [refresh] resolves the setting (Auto = the connected
 * hardware keyboard's language, else the system language), copies the matching keymap for the compositor and loads the
 * character table [GuestKeys] types through. A table of null = the default US path, untouched.
 */
object GuestLayout {
    @Volatile private var loaded = false
    @Volatile var id: String = KeyLayouts.DEFAULT
        private set
    @Volatile var table: Map<Int, KeyLayouts.Key>? = null
        private set

    /** Resolves the setting, publishes the table, and copies the keymap the compositor reads to [runtimeDir]/keymap.xkb. */
    fun refresh(context: Context, runtimeDir: File) {
        val chosen = resolve(context)
        val loadedTable = KeyLayouts.load(chosen) { context.assets.open(it) }
        // a layout whose table cannot be read falls back to US as a whole (keymap and key path stay consistent)
        id = if (chosen != KeyLayouts.DEFAULT && loadedTable == null) KeyLayouts.DEFAULT else chosen
        table = loadedTable
        loaded = true
        FileUtils.copyAsset(context, KeyLayouts.keymapAsset(id), File(runtimeDir, "keymap.xkb"))
    }

    /** The table for key events; resolves it once if no session start has yet (e.g. the panel used before the compositor started). */
    fun current(context: Context): Map<Int, KeyLayouts.Key>? {
        if (!loaded) {
            val chosen = resolve(context)
            table = KeyLayouts.load(chosen) { context.assets.open(it) }
            id = if (table == null) KeyLayouts.DEFAULT else chosen
            loaded = true
        }
        return table
    }

    private fun resolve(context: Context): String {
        val setting = SessionPrefs.keyboardLayout(context)
        if (setting != KeyLayouts.AUTO) return KeyLayouts.resolve(setting, null, null)
        val locale = Resources.getSystem().configuration.locales.takeIf { !it.isEmpty }?.get(0)?.toLanguageTag()
        return KeyLayouts.resolve(setting, hardwareKeyboardTag(), locale)
    }

    // InputDevice.getKeyboardLanguageTag() is not in the compile SDK (34) stubs: called by name, null where the device lacks it
    private fun languageTag(device: InputDevice): String? = runCatching {
        InputDevice::class.java.getMethod("getKeyboardLanguageTag").invoke(device) as String?
    }.getOrNull()

    private fun hardwareKeyboardTag(): String? {
        if (Build.VERSION.SDK_INT < 34) return null
        return runCatching {
            InputDevice.getDeviceIds().asSequence().mapNotNull { InputDevice.getDevice(it) }
                .filter { !it.isVirtual && it.keyboardType == InputDevice.KEYBOARD_TYPE_ALPHABETIC && (it.sources and InputDevice.SOURCE_KEYBOARD) != 0 }
                .mapNotNull { languageTag(it) }.firstOrNull()
        }.getOrNull()
    }
}
