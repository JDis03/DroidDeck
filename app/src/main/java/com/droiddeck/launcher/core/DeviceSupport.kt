package com.droiddeck.launcher.core

import android.content.Context
import android.os.Build
import com.droiddeck.launcher.R
import com.droiddeck.launcher.gpu.SystemVulkanDriver
import java.io.File

object DeviceSupport {
    private val adrenoGpu by lazy {
        File("/sys/class/kgsl/kgsl-3d0").exists() || File("/vendor/lib64/hw/vulkan.adreno.so").exists()
    }

    private val maliGpu by lazy { !adrenoGpu && File("/dev/mali0").exists() }

    /**
     * The one switch for the PowerVR path (Pixel 10 / 11: "PowerVR D-Series DXT", "PowerVR C-Series CXTP").
     * true: a GPU whose Vulkan name contains "PowerVR" takes the same bridge path as a Mali (bridge on by default,
     * a render-node stand-in, the bridge's session env). false: PowerVR is treated as any other non-Adreno GPU
     * again (bridge off unless the player turns it on in Setup). The player's own Setup switch ("Mali bridge:
     * on/off") still wins either way.
     */
    const val POWERVR_PATH = true

    internal fun isPowerVrName(name: String?, enabled: Boolean = POWERVR_PATH): Boolean =
        enabled && name != null && name.contains("PowerVR", ignoreCase = true)

    /** Asked only when the GPU is neither an Adreno nor a Mali, so the Vulkan query stays off their paths. */
    private val powervrGpu by lazy {
        !adrenoGpu && !maliGpu && POWERVR_PATH &&
            isPowerVrName(runCatching { com.droiddeck.launcher.gpu.VulkanInfo.query()["device"] }.getOrNull())
    }

    /** Whether the bridge is on before the player has chosen: a Mali, a PowerVR or a Huawei Maleoon, never an Adreno. */
    internal fun bridgeDefault(adreno: Boolean, mali: Boolean, powervr: Boolean, maleoon: Boolean = false): Boolean =
        !adreno && bridgeOnly(mali, powervr, maleoon)

    /** Huawei's Maleoon 910/920 (Kirin 9000WL/9010/9020/T90A): its Vulkan name, or Huawei's own GPU driver (the /dev/hvgr0
     *  node, the vulkan.hvgr HAL) when the Vulkan query gave no name. Such a phone has no /dev/mali0 and its GPU family reads
     *  NOT_ADRENO, so it was neither a Mali nor a PowerVR here and started with the bridge off (a player upload, Kirin 9010:
     *  'path: none for this GPU (... bridge off)'), though the bridge is its only way to draw (Turnip needs an Adreno). */
    internal fun maleoonFor(vulkanName: String?, hvgrNode: Boolean, hvgrHal: Boolean): Boolean =
        (vulkanName != null && vulkanName.contains("Maleoon", ignoreCase = true)) || hvgrNode || hvgrHal

    /** The GPUs whose only way to draw is the bridge: on by default, and a "Mali bridge: off" in Setup is turned on anyway. */
    internal fun bridgeOnly(mali: Boolean, powervr: Boolean, maleoon: Boolean): Boolean = mali || powervr || maleoon

    /** Asked only when the GPU is neither an Adreno nor a Mali (as for PowerVR), so the checks stay off their paths. */
    private val maleoonGpu by lazy {
        !adrenoGpu && !maliGpu && maleoonFor(
            runCatching { com.droiddeck.launcher.gpu.VulkanInfo.query()["device"] }.getOrNull(),
            File("/dev/hvgr0").exists(),
            runCatching { File("/vendor/lib64/hw").list()?.any { it.startsWith("vulkan.hvgr") } == true }.getOrDefault(false))
    }

    fun maleoon(): Boolean = maleoonGpu

    fun adreno(): Boolean = adrenoGpu

    fun graphicsAvailable(): Boolean = graphicsAvailable(adreno(), SystemVulkanDriver.isAvailable())

    internal fun graphicsAvailable(adreno: Boolean, powerVrReady: Boolean): Boolean = adreno || powerVrReady

    fun powervr(): Boolean = powervrGpu

    fun bridgeDefault(): Boolean = bridgeDefault(adrenoGpu, maliGpu, powervrGpu, maleoonGpu)

    /** On a Mali, a PowerVR or a Maleoon phone the bridge is the only way to draw (Turnip needs an Adreno), so a "Mali bridge: off"
     * in Setup is ignored there; only the hidden pref vkBridgeForceOff=true (debugging) really turns it off. */
    fun vkBridge(context: Context): Boolean =
        vkBridgeFor(adreno(), bridgeOnly(mali(), powervr(), maleoon()), com.droiddeck.launcher.session.SessionPrefs.vkBridge(context),
                com.droiddeck.launcher.session.SessionPrefs.vkBridgeForceOff(context))

    /** True when the Setup switch is off on a Mali or PowerVR phone and the bridge is used anyway. */
    fun bridgeTurnedOn(context: Context): Boolean =
        bridgeTurnedOnFor(adreno(), bridgeOnly(mali(), powervr(), maleoon()), com.droiddeck.launcher.session.SessionPrefs.vkBridge(context),
                com.droiddeck.launcher.session.SessionPrefs.vkBridgeForceOff(context))

    internal fun bridgeTurnedOnFor(adreno: Boolean, mali: Boolean, switchOn: Boolean, forceOff: Boolean): Boolean =
        mali && !adreno && !switchOn && !forceOff

    internal fun vkBridgeFor(adreno: Boolean, mali: Boolean, switchOn: Boolean, forceOff: Boolean): Boolean =
        !adreno && (switchOn || bridgeTurnedOnFor(adreno, mali, switchOn, forceOff))

    const val BRIDGE_TURNED_ON_LINE = "Mali bridge was off in Setup; turned on for this session"

    fun mali(): Boolean = isMali

    private val isMali by lazy {
        !adreno() && (File("/dev/mali0").exists() ||
            com.droiddeck.launcher.gpu.GpuInfo.detect().family.name.startsWith("MALI"))
    }

    /** Where the Mali bridge can run when its switch is on. MaliBridge build: every non-Adreno GPU (Mali, Maleoon,
     *  PowerVR, Xclipse; the switch decides), not only phones with /dev/mali0 and no system Vulkan route
     *  (upstream #3164's "no system driver" condition is not taken: it would hide the bridge where the stock Vulkan loads). */
    fun bridgeUsable(): Boolean = bridgeUsable(adreno(), SystemVulkanDriver.isAvailable())

    @Suppress("UNUSED_PARAMETER")
    internal fun bridgeUsable(adreno: Boolean, systemDriverReady: Boolean): Boolean = !adreno

    fun openDriverActive(context: Context): Boolean {
        if (adreno()) return false
        // MaliBridge build: the bridge decision itself (a Mali runs the bridge with the switch off unless vkBridgeForceOff).
        if (vkBridge(context)) return false
        val linux = com.droiddeck.launcher.session.SessionPrefs.linuxDriver(context).ifEmpty { return false }
        return com.droiddeck.launcher.gpu.DriverPairs.isNonAdreno(com.droiddeck.launcher.gpu.DriverBundle.containing(context, linux, true)?.id)
    }

    fun canDraw(context: Context): Boolean = graphicsAvailable() || openDriverActive(context) || vkBridge(context)

    /** The GPU's name. Adreno phones: the chip label as before. Others: the GPU itself ("Mali-G720-Immortalis MC12"),
     *  or the chip label when it is not known yet. */
    fun gpuName(context: Context): String =
        (if (adreno()) null else com.droiddeck.launcher.gpu.MaliGpuNames.resolve(context)) ?: chipLabel(context)

    /** "SOC_MODEL (hardware)": the chip as the system names it; what logs and uploads carry. */
    fun chipLabel(context: Context): String {
        val soc = if (Build.VERSION.SDK_INT >= 31) Build.SOC_MODEL.takeIf { it.isNotBlank() && it != Build.UNKNOWN } else null
        return soc?.let { "$it (${Build.HARDWARE})" } ?: Build.HARDWARE.ifBlank { context.getString(R.string.gpu_this_gpu) }
    }

    fun lowLatencyWifiSafe(): Boolean = Build.VERSION.SDK_INT < 31 || Build.SOC_MODEL != "CQ8725S"
}
