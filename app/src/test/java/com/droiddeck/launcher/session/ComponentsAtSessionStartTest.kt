package com.droiddeck.launcher.session

import java.io.File
import org.junit.Assert.assertTrue
import org.junit.Test

/** A Proton build that arrived by a way that is not the front end's install (the session script's download, a copied folder) gets the
 *  Auto nightly components at the next session start, not only at the next front-end resume (11-12.1 ran on its own vkd3d while
 *  11-11.10 had the DD nightly: ComponentUpdater.ensure ran only from FrontEndActivity.onResume, the Components menu and an install there). */
class ComponentsAtSessionStartTest {
    private fun src(rel: String): String {
        var dir: File? = File("").absoluteFile
        while (dir != null && !File(dir, "app/src/main/java/com/droiddeck/launcher/$rel").isFile) dir = dir.parentFile
        return File(dir!!, "app/src/main/java/com/droiddeck/launcher/$rel").readText()
    }

    @Test fun theSessionStartPutsTheStoredAutoComponentsIntoEveryFollowerBeforeThePublish() {
        val text = src("session/SessionService.kt")
        val at = text.indexOf("ComponentUpdater.applyStored(")
        assertTrue("SessionService never calls ComponentUpdater.applyStored", at >= 0)
        assertTrue("the swap must come before the table is published", at < text.indexOf("components-republish"))
    }

    @Test fun applyStoredNeedsNoNetworkAndSkipsHandPicks() {
        val body = src("session/ComponentUpdater.kt").substringAfter("fun applyStored(").substringBefore("\n    private fun check(")
        assertTrue(body.contains("apply(context, state, protons, wanted, notes)"))
        assertTrue(!body.contains("isOnline") && !body.contains("catalog("))
        assertTrue(body.contains("managed(context, it)"))
    }
}
