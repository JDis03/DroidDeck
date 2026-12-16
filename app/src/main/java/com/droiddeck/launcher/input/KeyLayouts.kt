package com.droiddeck.launcher.input

import java.io.InputStream
import java.util.Locale

/**
 * The keyboard layouts the guest can use. One setting decides the keymap file the compositor hands to every client
 * (wayland/keymap.xkb for the default US, wayland/layouts/<id>.xkb for the others, built by tools/xkb/gen_layouts.py)
 * and the character table the soft keyboard types through ([LayoutKeys]). "us" keeps the original key path untouched.
 */
object KeyLayouts {
    const val AUTO = "auto"
    const val DEFAULT = "us"

    /** The selectable layouts, in the order the setting lists them. */
    val IDS = listOf("us", "gb", "fr", "be", "de", "ch", "es", "it", "pt", "br", "se", "no", "dk", "fi", "pl", "cz", "tr", "ru", "ar", "jp")

    /** Shown in the setting; names are in their own language, like the layouts themselves. */
    val NAMES = mapOf(
        "us" to "English (US)", "gb" to "English (UK)", "fr" to "Fran\u00e7ais (AZERTY)", "be" to "Belgisch (AZERTY)",
        "de" to "Deutsch (QWERTZ)", "ch" to "Schweiz (QWERTZ)", "es" to "Espa\u00f1ol", "it" to "Italiano", "pt" to "Portugu\u00eas",
        "br" to "Portugu\u00eas (Brasil, ABNT2)", "se" to "Svenska", "no" to "Norsk", "dk" to "Dansk", "fi" to "Suomi",
        "pl" to "Polski", "cz" to "\u010ce\u0161tina", "tr" to "T\u00fcrk\u00e7e (Q)", "ru" to "\u0420\u0443\u0441\u0441\u043a\u0438\u0439",
        "ar" to "\u0627\u0644\u0639\u0631\u0628\u064a\u0629", "jp" to "\u65e5\u672c\u8a9e",
    )

    /** A key on the guest layout: its evdev code and the level (bit 0 Shift, bit 1 AltGr) that produces the character. */
    data class Key(val evdev: Int, val level: Int)

    fun keymapAsset(id: String?): String =
        if (id == null || id == DEFAULT || id !in IDS) "wayland/keymap.xkb" else "wayland/layouts/$id.xkb"

    fun tableAsset(id: String): String = "wayland/layouts/$id.keys"

    /** The layout to use for the saved [setting] (an id or [AUTO]); [hardwareTag]/[localeTag] are BCP-47 tags and only matter for Auto. */
    fun resolve(setting: String?, hardwareTag: String?, localeTag: String?): String = when {
        setting == AUTO -> fromLanguageTag(listOf(hardwareTag, localeTag).firstOrNull { !it.isNullOrBlank() })
        setting != null && setting in IDS -> setting
        else -> DEFAULT
    }

    fun fromLanguageTag(tag: String?): String {
        val parts = tag.orEmpty().trim().split('-', '_')
        val lang = parts[0].lowercase(Locale.ROOT)
        val region = parts.getOrNull(1).orEmpty().uppercase(Locale.ROOT)
        return when (lang) {
            "fr" -> when (region) { "BE" -> "be"; "CH" -> "ch"; else -> "fr" }
            "de" -> if (region == "CH") "ch" else "de"
            "en" -> if (region == "GB" || region == "IE") "gb" else DEFAULT
            "pt" -> if (region == "BR") "br" else "pt"
            "es" -> if (region.isEmpty() || region == "ES") "es" else DEFAULT
            "it" -> "it"
            "sv" -> "se"
            "nb", "nn", "no" -> "no"
            "da" -> "dk"
            "fi" -> "fi"
            "pl" -> "pl"
            "cs" -> "cz"
            "tr" -> "tr"
            "ru" -> "ru"
            "ar" -> "ar"
            "ja" -> "jp"
            else -> DEFAULT
        }
    }

    /** Parses a generated `<codepoint> TAB <evdev> TAB <level>` table; bad lines are skipped, the first line per character wins. */
    fun parseTable(lines: List<String>): Map<Int, Key> {
        val out = HashMap<Int, Key>(lines.size * 2)
        for (line in lines) {
            val f = line.split('\t')
            if (f.size != 3) continue
            val cp = f[0].toIntOrNull() ?: continue
            val evdev = f[1].toIntOrNull() ?: continue
            val level = f[2].toIntOrNull() ?: continue
            if (cp !in out) out[cp] = Key(evdev, level)
        }
        return out
    }

    /** The character table of [id], or null for the default layout, one that has no table, or an unreadable asset. */
    fun load(id: String, open: (String) -> InputStream?): Map<Int, Key>? {
        if (id == DEFAULT || id !in IDS) return null
        val text = runCatching { open(tableAsset(id))?.use { it.readBytes().toString(Charsets.UTF_8) } }.getOrNull() ?: return null
        return parseTable(text.lines()).takeIf { it.isNotEmpty() }
    }
}
