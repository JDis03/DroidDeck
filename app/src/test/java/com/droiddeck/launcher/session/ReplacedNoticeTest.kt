package com.droiddeck.launcher.session

import com.droiddeck.launcher.R
import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class ReplacedNoticeTest {
    private val guest = """{"kind":"replaced","app":"1196590","title":"RESIDENT EVIL 8","from":"proton_10","to":"DroidDeck-Proton-11-11.10","what":"proton","reason":"x86","more":2}"""

    @Test fun theGuestNoteIsParsedWithItsReasonCode() {
        val note = ReplacedNotice.parse(guest)!!
        assertEquals("1196590", note.app)
        assertEquals("RESIDENT EVIL 8", note.title)
        assertEquals("proton_10", note.pick)
        assertEquals("DroidDeck-Proton-11-11.10", note.to)
        assertEquals("proton", note.what)
        assertEquals("x86", note.reason)
        assertEquals(2, note.more)
    }

    @Test fun otherKindsAndBrokenTextAreNotReplacedNotes() {
        assertNull(ReplacedNotice.parse("""{"kind":"switched","app":"1"}"""))
        assertNull(ReplacedNotice.parse("not json"))
        assertNull(ReplacedNotice.parse("""{"kind":"replaced","app":"1"}"""))
    }

    @Test fun eachReasonHasItsOwnSentence() {
        fun note(what: String, reason: String) = ReplacedNotice.Note("1", "G", what, "a", "b", reason)
        assertEquals(R.string.compat_replaced_proton, ReplacedNotice.messageId(note("proton", "x86")))
        assertEquals(R.string.compat_replaced_removed, ReplacedNotice.messageId(note("proton", "removed")))
        assertEquals(R.string.compat_replaced_missing, ReplacedNotice.messageId(note("proton", "not_installed")))
        assertEquals(R.string.compat_replaced_unvalidated, ReplacedNotice.messageId(note("proton", "unvalidated")))
        assertEquals(R.string.compat_replaced_prefix, ReplacedNotice.messageId(note("proton", "prefix")))
        assertEquals(R.string.compat_replaced_prefix_back, ReplacedNotice.messageId(note("proton", "prefix_back")))
        assertEquals(R.string.compat_replaced_layer_warn, ReplacedNotice.messageId(note("dxvk", "gpu_ceiling_warn")))
        assertEquals(R.string.compat_replaced_pipeline, ReplacedNotice.messageId(note("proton", "pipeline_library")))
        assertEquals(R.string.compat_replaced_feature_level_kept, ReplacedNotice.messageId(note("featurelevel", "kept")))
        assertEquals(R.string.compat_replaced_powervr, ReplacedNotice.messageId(note("dxvk", "powervr")))
        assertEquals(R.string.compat_replaced_feature_level, ReplacedNotice.messageId(note("featurelevel", "gpu_cap")))
    }

    @Test fun aChangeIsRecordedOnceAndDismissHidesIt() {
        val root = JSONObject()
        val note = ReplacedNotice.Note("1196590", "RE8", "dxvk", "dxvk-3.1", "dxvk-2.6.2", "gpu_ceiling")
        assertTrue(ReplacedNotice.record(root, note, 10L, told = false))
        assertFalse(ReplacedNotice.record(root, note, 20L, told = false))
        assertEquals(listOf(note), ReplacedNotice.standing(root, "1196590"))
        assertEquals(listOf(note), ReplacedNotice.untold(root))
        ReplacedNotice.markTold(root)
        assertTrue(ReplacedNotice.untold(root).isEmpty())
        ReplacedNotice.dismiss(root, "1196590", "dxvk")
        assertTrue(ReplacedNotice.standing(root, "1196590").isEmpty())
        assertFalse(ReplacedNotice.record(root, note, 30L, told = false))
    }

    @Test fun aNewChangeForTheSamePickIsRecordedAgain() {
        val root = JSONObject()
        val first = ReplacedNotice.Note("1", "G", "dxvk", "dxvk-3.1", "dxvk-2.6.2", "gpu_ceiling")
        ReplacedNotice.record(root, first, 1L, told = true)
        ReplacedNotice.dismiss(root, "1", "dxvk")
        assertTrue(ReplacedNotice.record(root, first.copy(pick = "dxvk-3.2"), 2L, told = false))
        assertEquals(1, ReplacedNotice.standing(root, "1").size)
    }

    @Test fun theStandingLineGoesWhenThePickChanges() {
        val root = JSONObject()
        ReplacedNotice.record(root, ReplacedNotice.Note("1", "G", "proton", "proton_10", "X", "x86"), 1L, told = true)
        assertEquals(1, ReplacedNotice.standing(root, "1").size)
        ReplacedNotice.pickChanged(root, "1", "proton")
        assertTrue(ReplacedNotice.standing(root, "1").isEmpty())
    }

    @Test fun parseReadsTheGuestRecordFile() {
        val file = """{"version":1,"games":{"7":{"proton":{"pick":"proton_9","to":"T","reason":"x86","at":5,"told":true}}}}"""
        val standing = ReplacedNotice.standing(JSONObject(file), "7")
        assertEquals("proton_9", standing.single().pick)
        assertEquals("proton", standing.single().what)
    }

    // a Proton switch (any reason) costs one slow first start (the new build compiles the game's shaders once); the
    // notices that name a switch say so, in English, zh-CN, zh-HK, zh-TW and ko
    @Test fun theProtonSwitchNoticesSayTheFirstStartIsSlowerOnce() {
        val marks = mapOf("values" to "first start", "values-zh-rCN" to "首次启动", "values-zh-rHK" to "首次啟動", "values-zh-rTW" to "首次啟動", "values-ko" to "처음")
        val keys = listOf("compat_replaced_proton", "compat_replaced_removed", "compat_replaced_missing", "compat_replaced_unvalidated")
        for ((folder, mark) in marks) {
            val text = noticeStrings(folder)
            for (key in keys) assertTrue("$folder/$key lacks '$mark': ${text[key]}", text[key].orEmpty().contains(mark))
        }
    }

    private fun noticeStrings(folder: String): Map<String, String> {
        val nodes = javax.xml.parsers.DocumentBuilderFactory.newInstance().newDocumentBuilder()
            .parse(java.io.File("src/main/res/$folder/strings.xml")).documentElement.childNodes
        val out = HashMap<String, String>()
        for (i in 0 until nodes.length) {
            val e = nodes.item(i) as? org.w3c.dom.Element ?: continue
            if (e.tagName == "string") out[e.getAttribute("name")] = e.textContent
        }
        return out
    }
}
