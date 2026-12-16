package com.droiddeck.launcher.session

import org.junit.Assert.assertEquals
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/** SHOT-FIX: gamescope's focus read from the guest agent's JSON (focus.json and a {"kind":"focus"} answer). */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class ShotFocusJsonTest {
    @Test fun theAgentsFocusJsonAndWhatIsMissingMeansNoFocus() {
        val file = org.json.JSONObject("""{"t":1,"seq":14,"focusedApp":769,"focusedWindow":4194307,"steamOverlay":false}""")
        assertEquals(ShotFocus(14, 769, 4194307, false, false), DiagShots.focusOf(file, keyboard = false, seqFromFile = true))
        val answer = org.json.JSONObject("""{"ok":true,"focusedApp":null,"focusedWindow":null,"steamOverlay":true}""")
        assertEquals(ShotFocus(0, null, null, true, true), DiagShots.focusOf(answer, keyboard = true, seqFromFile = false))
        // what the check needs is missing: no focus at all (no picture)
        assertEquals(null, DiagShots.focusOf(org.json.JSONObject("""{"seq":3,"focusedApp":400}"""), false, true))
        assertEquals(null, DiagShots.focusOf(org.json.JSONObject("""{"focusedApp":400,"steamOverlay":false}"""), false, seqFromFile = true))
        assertEquals(null, DiagShots.focusOf(null, false, true))
    }

    @Test fun theFocusedWindowsTitleAndSizeComeFromTheAgentsWindowList() {
        val file = org.json.JSONObject("""{"seq":16,"focusedApp":208580,"focusedWindow":4194400,"steamOverlay":false,
            "displays":{":0":[{"window":4194307,"geometry":[0,0,1280,720],"name":"Steam"},
                              {"window":4194400,"geometry":[0,0,1280,720],"appId":208580,"name":"Star Wars: Knights of the Old Republic II"}],
                        ":1":[{"window":4194400,"geometry":[0,0,9,9],"name":"other display"}]}}""")
        assertEquals(ShotFocus(16, 208580, 4194400, false, false, "Star Wars: Knights of the Old Republic II", 1280, 720),
            DiagShots.focusOf(file, keyboard = false, seqFromFile = true))
        // a list without the focused window (or no name): no title, no size
        val none = org.json.JSONObject("""{"seq":2,"focusedApp":400,"focusedWindow":5,"steamOverlay":false,"displays":{":0":[{"window":6}]}}""")
        assertEquals(ShotFocus(2, 400, 5, false, false), DiagShots.focusOf(none, keyboard = false, seqFromFile = true))
    }
}
