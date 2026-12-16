package com.droiddeck.launcher.gpu

import android.content.res.AssetManager
import android.util.Log
import org.apache.commons.compress.compressors.zstandard.ZstdCompressorInputStream
import java.io.File
import java.io.InputStream

/**
 * Seed pipeline recipes (11-30). The bridge records every pipeline a game creates into
 * vkbridge-pipelines/steam<appid>-<fp>.vkrcp and compiles that list ahead at the next start, so a pipeline stutters
 * only the first time it is ever used on a device. A fresh install starts with no recipe, so every hero ability and
 * map effect stutters once (Overwatch 11-30). The APK carries recipes recorded on test tablets
 * (assets/recipe-seeds/<name>.vkrcp.zst); one is copied in only when no file of that exact name exists, and a
 * local file is never replaced. <fp> is the bridge's fingerprint of the translator build and the features it exposes,
 * so a seed is only ever opened by a device that would have recorded the same file; on any other device it is
 * never read (the server opens the name for its own fingerprint only).
 * Per GPU (12-01): a recipe holds the create infos one DXVK build made on one GPU (Overwatch: the G720 seed matched 0 of
 * 346 creates on a G925 with DXVK 3.2-nightly, 75 of 350 on a G720 with it), so seeds sit in a folder per GPU,
 * assets/recipe-seeds/<vendor>-<device>/ (VulkanInfo's vendor_id/device_id as the bridge names it), and only this
 * GPU's folder is copied in; GPU unknown = no seed. The bridge takes a seed only with the DXVK build it was recorded
 * with (server_recipe_layer.c rcp_seeds); under another build it stays unused.
 */
object RecipeSeeds {
    private const val TAG = "VkBridge"
    const val ASSET_DIR = "recipe-seeds"
    private const val SUFFIX = ".zst"
    private val NAME = Regex("[A-Za-z0-9_.-]+\\.vkrcp")

    /** "<vendor>-<device>" as the bridge names its files (%04x-%04x), from VulkanInfo's keys; null when unknown. */
    fun gpuTag(info: Map<String, String>?): String? {
        val v = info?.get("vendor_id")?.removePrefix("0x")?.toLongOrNull(16) ?: return null
        val d = info["device_id"]?.removePrefix("0x")?.toLongOrNull(16) ?: return null
        return "%04x-%04x".format(v, d)
    }

    /** Copies each seed whose recipe file is missing in [dir]; returns the names copied. Never overwrites. */
    fun install(names: List<String>, open: (String) -> InputStream?, dir: File): List<String> {
        val copied = mutableListOf<String>()
        for (asset in names) {
            if (!asset.endsWith(SUFFIX)) continue
            val name = asset.removeSuffix(SUFFIX)
            if (!NAME.matches(name)) continue
            val target = File(dir, name)
            if (target.exists() || File(dir, "$name.old").exists()) continue
            val tmp = File(dir, "$name.seed.tmp")
            val ok = runCatching {
                val input = open(asset) ?: error("no asset $asset")
                ZstdCompressorInputStream(input.buffered()).use { z -> tmp.outputStream().use { z.copyTo(it, 1 shl 16) } }
                // checked again right before the rename: a server that started meanwhile may have made its own
                if (target.exists()) error("made meanwhile")
                if (!tmp.renameTo(target)) error("rename failed")
            }
            tmp.delete()
            ok.onSuccess { copied += name }.onFailure { Log.w(TAG, "recipe seed $asset not copied: ${it.message}") }
        }
        if (copied.isNotEmpty()) Log.i(TAG, "recipe seeds copied in: ${copied.joinToString()}")
        return copied
    }

    /** This GPU's folder of seeds only ([gpu] null: none). */
    fun install(list: (String) -> List<String>, open: (String) -> InputStream?, dir: File, gpu: String?): List<String> {
        if (gpu == null || !Regex("[0-9a-f]{4}-[0-9a-f]{4,8}").matches(gpu)) return emptyList()
        val names = list("$ASSET_DIR/$gpu")
        if (names.isEmpty()) return emptyList()
        return install(names, { open("$ASSET_DIR/$gpu/$it") }, dir)
    }

    fun install(assets: AssetManager, dir: File): List<String> {
        val gpu = gpuTag(runCatching { VulkanInfo.query() }.getOrNull())
        return install({ runCatching { assets.list(it)?.toList() }.getOrNull().orEmpty() },
            { runCatching { assets.open(it) }.getOrNull() }, dir, gpu)
    }
}
