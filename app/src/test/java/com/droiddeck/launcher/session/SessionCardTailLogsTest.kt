package com.droiddeck.launcher.session

import java.io.File
import java.nio.file.Files
import java.util.TimeZone
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/**
 * A log (a G925 tablet, RE8, 2026-11-23): the sent report said 0 faults while app-tail.log held 926 GROUP_ERROR_FATAL lines.
 * app.log is a CappedLog (head, then app-tail.1.log, then app-tail.log, disjoint parts); the card's fault counters must read all
 * of them, in that order.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class SessionCardTailLogsTest {
    private val dir = Files.createTempDirectory("cardtail").toFile()
    @After fun clean() { dir.deleteRecursively() }

    private fun fault(ts: String, status: String = "0x270003c1") = listOf(
        "11-23 $ts 12151 20964 W mali    : ==>[WARN] Received a GROUP_ERROR_FATAL error on group(0)",
        "11-23 $ts 12151 20964 W mali    : ==>[WARN] sideband(0xa0a00), status($status)")
    private fun requeue(ts: String) = listOf(
        "11-23 $ts 12151 14679 I libvkbridge_server.so: [MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize by vkQueueSubmit2KHR",
        "11-23 $ts 12151 14679 I libvkbridge_server.so: [MTK_SUPPRESS_DEVICE_LOST] m_num_queues =2, vkqueue[0] = 0xb4, tag as needs_reinitialization")

    private fun total(): org.json.JSONObject =
        SessionCard.build(dir, null, null, null, TimeZone.getTimeZone("UTC")).getJSONObject("faults_total")

    @Test fun faultsOnlyInTheTailLogsAreCounted() {
        File(dir, "app.log").writeText("11-23 16:10:36.000 1 1 I x: start\n== this log goes on in app-tail.log\n")
        File(dir, "app-tail.1.log").writeText((fault("16:18:33.237") + requeue("16:18:33.240")).joinToString("\n", postfix = "\n"))
        File(dir, "app-tail.log").writeText("== continued from app-tail.1.log\n" +
            (fault("16:19:32.368", "0x250002c0") + requeue("16:19:32.370")).joinToString("\n", postfix = "\n"))
        val t = total()
        assertEquals(t.toString(), 2, t.getInt("GROUP_ERROR_FATAL"))
        assertEquals(t.toString(), 4, t.getInt("MTK_SUPPRESS_DEVICE_LOST"))
        assertEquals(t.toString(), 2, t.getInt("needs_reinitialization"))
    }

    @Test fun headAndTailAddUpAndAMissingTailIsFine() {
        File(dir, "app.log").writeText(fault("16:00:00.000").joinToString("\n", postfix = "\n"))
        assertEquals(1, total().getInt("GROUP_ERROR_FATAL"))
        File(dir, "app-tail.log").writeText(fault("16:20:00.000").joinToString("\n", postfix = "\n"))
        assertEquals(2, total().getInt("GROUP_ERROR_FATAL"))
    }
}
