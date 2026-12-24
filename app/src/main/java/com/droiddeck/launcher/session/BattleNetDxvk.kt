package com.droiddeck.launcher.session

import android.content.Context
import com.droiddeck.launcher.runtime.BattleNet
import java.io.File

/**
 * Nexus: DXVK for Mali (ARM64X, JDis03/dxvk) for Battle.net and the games started from it (WoW). Proton copies its own DXVK into
 * the prefix at every start, so DLLs put there beforehand do not last. As with [DxvkPin], the launch table gives this app's launch
 * our DLLs inside the Proton and the next launch of any other game gets the stock files back by sha. A DXVK the player picks for
 * Battle.net wins.
 */
object BattleNetDxvk {
    val APP = BattleNet.APP_ID.toString()
    internal const val SOURCE = "usr/local/lib/droiddeck/dxvk-mali-arm64x"
    private const val DIR = "files/lib/wine/dxvk/aarch64-windows"
    private val DLLS = listOf("d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll")
    const val NOTE = "#DXVK: DXVK for Mali (JDis03/dxvk) for Battle.net and its games; other games keep the Proton's DXVK"

    /** The Proton's file to our DLL in the rootfs; empty unless this build has all of them and the Mali bridge runs DXVK here. */
    fun files(context: Context, root: File): Map<String, File> {
        val inputs = DxvkPin.read(context)
        if (!inputs.bridge || !inputs.dxvkFree) return emptyMap()
        return DLLS.associate { "$DIR/$it" to File(root, "$SOURCE/$it") }.takeIf { all -> all.values.all { it.isFile } }.orEmpty()
    }
}
