package com.droiddeck.launcher.input

import android.content.Context
import android.content.res.Resources
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.drawable.Drawable
import android.net.Uri
import com.droiddeck.launcher.R
import java.io.File
import java.util.UUID

internal object InputButtonImages {
    const val DIR = "screenkeys"
    private const val MAX_SIZE_DP = 140

    const val WOW_JUMP = "wow-jump"
    const val WOW_RUN = "wow-run"
    const val WOW_INTERACT = "wow-interact"
    const val WOW_ESC = "wow-esc"
    const val WOW_CLOSE = "wow-close"
    const val WOW_KEYBOARD = "wow-keyboard"
    const val WOW_TARGET = "wow-target"
    const val WOW_SHIFT = "wow-shift"
    const val WOW_ALT = "wow-alt"

    internal data class BuiltIn(val name: String, val drawableRes: Int)

    val builtIns: List<BuiltIn> = listOf(
        BuiltIn(WOW_JUMP, R.drawable.ic_wow_jump),
        BuiltIn(WOW_RUN, R.drawable.ic_wow_run),
        BuiltIn(WOW_INTERACT, R.drawable.ic_wow_interact),
        BuiltIn(WOW_ESC, R.drawable.ic_wow_esc),
        BuiltIn(WOW_CLOSE, R.drawable.ic_wow_close),
        BuiltIn(WOW_KEYBOARD, R.drawable.ic_wow_keyboard),
        BuiltIn(WOW_TARGET, R.drawable.ic_wow_target),
        BuiltIn(WOW_SHIFT, R.drawable.ic_wow_shift),
        BuiltIn(WOW_ALT, R.drawable.ic_wow_alt),
    )

    private val builtInsByName: Map<String, BuiltIn> = builtIns.associateBy { it.name }

    fun builtIn(name: String): BuiltIn? = builtInsByName[name]

    fun drawableRes(name: String): Int? = builtInsByName[name]?.drawableRes

    fun drawable(context: Context, name: String): Drawable? = drawableRes(name)?.let { context.getDrawable(it) }

    fun label(context: Context, name: String): String? = when (name) {
        WOW_JUMP -> context.getString(R.string.input_wow_jump)
        WOW_RUN -> context.getString(R.string.input_wow_run)
        WOW_INTERACT -> context.getString(R.string.input_wow_interact)
        WOW_ESC -> pcKeyLabel(context, 1)
        WOW_SHIFT -> pcKeyLabel(context, 42)
        WOW_ALT -> pcKeyLabel(context, 56)
        WOW_CLOSE -> context.getString(R.string.common_close)
        WOW_KEYBOARD -> "${context.getString(R.string.drawer_keyboard)} (WoW)"
        WOW_TARGET -> context.getString(R.string.input_wow_target)
        else -> null
    }

    fun decodeBuiltIn(resources: Resources, resId: Int, targetPx: Int): Bitmap? {
        if (targetPx <= 0) return null
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true; inScaled = false }
        BitmapFactory.decodeResource(resources, resId, bounds)
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null
        var sample = 1
        while (bounds.outWidth / (sample * 2) >= targetPx && bounds.outHeight / (sample * 2) >= targetPx) {
            sample *= 2
        }
        val decoded = BitmapFactory.decodeResource(resources, resId, BitmapFactory.Options().apply {
            inSampleSize = sample
            inScaled = false
        }) ?: return null
        if (decoded.width == targetPx && decoded.height == targetPx) return decoded
        val scaled = Bitmap.createScaledBitmap(decoded, targetPx, targetPx, true)
        if (scaled !== decoded) decoded.recycle()
        return scaled
    }

    fun file(context: Context, name: String): File? =
        name.takeIf { it.matches(Regex("[A-Za-z0-9_.-]{1,128}")) && it != "." && it != ".." }?.let { File(File(context.filesDir, DIR), it) }

    fun import(context: Context, uri: Uri): String? {
        val dir = File(context.filesDir, DIR).apply { mkdirs() }
        val name = "key_" + UUID.randomUUID() + ".png"
        val longest = (MAX_SIZE_DP * context.resources.displayMetrics.density).toInt()
        return runCatching {
            val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            context.contentResolver.openInputStream(uri)?.use { BitmapFactory.decodeStream(it, null, bounds) }
            val source = maxOf(bounds.outWidth, bounds.outHeight)
            if (source <= 0) return@runCatching null
            var sample = 1
            while (source / (sample * 2) >= longest) sample *= 2
            val bitmap = context.contentResolver.openInputStream(uri)?.use {
                BitmapFactory.decodeStream(it, null, BitmapFactory.Options().apply { inSampleSize = sample })
            } ?: return@runCatching null
            val scale = longest.toFloat() / maxOf(bitmap.width, bitmap.height)
            val scaled = if (scale < 1f) Bitmap.createScaledBitmap(bitmap, (bitmap.width * scale).toInt().coerceAtLeast(1),
                (bitmap.height * scale).toInt().coerceAtLeast(1), true) else bitmap
            try {
                val saved = File(dir, name).outputStream().use { scaled.compress(Bitmap.CompressFormat.PNG, 100, it) }
                if (saved) name else null
            } finally {
                if (scaled !== bitmap) bitmap.recycle()
                scaled.recycle()
            }
        }.getOrNull().also { if (it == null) File(dir, name).delete() }
    }
}
