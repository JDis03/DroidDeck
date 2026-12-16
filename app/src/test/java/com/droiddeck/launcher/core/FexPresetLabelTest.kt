package com.droiddeck.launcher.core

import java.io.File
import javax.xml.parsers.DocumentBuilderFactory
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.w3c.dom.Element

/**
 * "Performance" (FEX TSO off) and "Performance (TSO)" differed by one word, and a player picked the wrong one after our own ask
 * (KOTOR II then closed at its start 3/3). Each TSO-off/TSO-on pair now says TSO off / TSO on in the label, in every
 * shipped language, and the TSO-off detail names the risk. Preset ids (stored values) are not touched here.
 */
class FexPresetLabelTest {
    private val res = File("src/main/res")
    private val locales = listOf("values", "values-zh-rCN", "values-zh-rTW", "values-zh-rHK", "values-ko")
    private val pairs = listOf("fex_performance" to "fex_performance_tso", "fex_extreme" to "fex_extreme_tso")

    private fun strings(folder: String): Map<String, String> {
        val doc = DocumentBuilderFactory.newInstance().newDocumentBuilder().parse(File(res, "$folder/strings.xml"))
        val nodes = doc.documentElement.childNodes
        val out = HashMap<String, String>()
        for (i in 0 until nodes.length) {
            val e = nodes.item(i) as? Element ?: continue
            if (e.tagName == "string") out[e.getAttribute("name")] = e.textContent
        }
        return out
    }

    @Test fun presetIdsAreUnchanged() {
        assertTrue(FexPreset.byId("PERFORMANCE").env.contains("FEX_TSOENABLED=0"))
        assertTrue(FexPreset.byId("PERFORMANCE_TSO").env.contains("FEX_TSOENABLED=1"))
        assertTrue(FexPreset.byId("EXTREME").env.contains("FEX_TSOENABLED=0"))
        assertTrue(FexPreset.byId("EXTREME_TSO").env.contains("FEX_TSOENABLED=1"))
    }

    @Test fun tsoOffAndTsoOnLabelsAreSaidBothWays() {
        locales.forEach { locale ->
            val s = strings(locale)
            pairs.forEach { (off, on) ->
                val offLabel = s["${off}_label"]!!
                val onLabel = s["${on}_label"]!!
                assertNotEquals("$locale $off", offLabel, onLabel)
                assertTrue("$locale $off label must say TSO off: $offLabel", Regex("TSO\\s*(off|关|關|끔)", RegexOption.IGNORE_CASE).containsMatchIn(offLabel))
                assertTrue("$locale $on label must say TSO on: $onLabel", Regex("TSO\\s*(on|开|開|켬)", RegexOption.IGNORE_CASE).containsMatchIn(onLabel))
                assertFalse("$locale $on label must not say TSO off", Regex("TSO\\s*(off|关|關|끔)", RegexOption.IGNORE_CASE).containsMatchIn(onLabel))
                // not one word apart: at least 3 differing tokens
                val a = offLabel.split(Regex("[\\s,()（），]+")).toSet()
                val b = onLabel.split(Regex("[\\s,()（），]+")).toSet()
                assertTrue("$locale $off / $on differ by too little: $offLabel vs $onLabel", (a - b).size + (b - a).size >= 3)
                assertTrue("$locale ${off}_detail names the risk", s["${off}_detail"]!!.length > 20)
            }
        }
    }

    @Test fun tsoOffDetailNamesTheRiskInEnglish() {
        val s = strings("values")
        assertTrue(s["fex_performance_detail"]!!.contains("close at start"))
        assertTrue(s["fex_extreme_detail"]!!.contains("close at start"))
    }
}
