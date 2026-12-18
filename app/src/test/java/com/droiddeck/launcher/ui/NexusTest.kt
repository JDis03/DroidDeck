package com.droiddeck.launcher.ui

import android.content.Context
import androidx.test.core.app.ApplicationProvider
import com.droiddeck.launcher.core.Nexus
import com.droiddeck.launcher.input.GesturePrefs
import com.droiddeck.launcher.input.TouchGestureConfig
import com.droiddeck.launcher.session.Onboarding
import com.droiddeck.launcher.session.SessionPrefs
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

/** Nexus, the WoW Forever app (Nexus.on): one Play tab plus Downloads and Settings, first run without Steam, WoW's touch defaults. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = android.app.Application::class)
class NexusTest {
    private val ctx: Context = ApplicationProvider.getApplicationContext()
    private val wow = "program:" + com.droiddeck.launcher.runtime.BattleNet.PROGRAM + "#WoWF"

    @Before fun nexus() {
        Nexus.on = true
        ctx.getSharedPreferences("session", Context.MODE_PRIVATE).edit().clear().commit()
        ctx.getSharedPreferences("touch_gestures", Context.MODE_PRIVATE).edit().clear().commit()
        NavTabs.load(ctx)
        Onboarding.resetProgress()
    }

    @After fun droidDeck() {
        Nexus.on = false
        ctx.getSharedPreferences("session", Context.MODE_PRIVATE).edit().clear().commit()
        ctx.getSharedPreferences("touch_gestures", Context.MODE_PRIVATE).edit().clear().commit()
        NavTabs.load(ctx)
    }

    @Test fun theBarIsPlayDownloadsAndSettingsOnly() {
        assertEquals(listOf("steam", "downloads", "setup"), navigationKeys(state()))
        assertEquals(emptyList<String>(), NavTabs.more(state()))
        NavTabs.setHidden(ctx, "games", false)
        assertEquals(TabPlace.HIDDEN, NavTabs.place(state(), "games"))
        assertFalse(NavTabs.available(state(), "stores"))
    }

    @Test fun firstRunHasNoSteamStep() {
        val rows = Onboarding.rows(emptyMap(), emptyMap(), Onboarding.Facts(runtime = true, proton = true, steam = false))
        assertEquals(listOf(Onboarding.Step.RUNTIME, Onboarding.Step.PROTON), rows.map { it.step })
        assertFalse(Onboarding.pending(rows))
        assertEquals(100, Onboarding.overall(rows))
        val half = Onboarding.rows(mapOf(Onboarding.Step.PROTON to Onboarding.Progress("x", 50)), emptyMap(), Onboarding.Facts(proton = false))
        assertEquals((20 + 15) * 100 / 50, Onboarding.overall(half))
    }

    @Test fun touchStartsDirect() {
        assertEquals(SessionPrefs.TOUCH_DIRECT, SessionPrefs.touchMode(ctx))
        SessionPrefs.setTouchMode(ctx, SessionPrefs.TOUCH_PAD)
        assertEquals(SessionPrefs.TOUCH_PAD, SessionPrefs.touchMode(ctx))
    }

    @Test fun wowKeepsRelativeMouseOffUntilThePlayerSavesAChoice() {
        assertEquals(TouchGestureConfig.RELATIVE_MOUSE_OFF, GesturePrefs.readSavedFor(ctx, wow).relativeMouseMode)
        assertEquals(TouchGestureConfig.RELATIVE_MOUSE_AUTO, GesturePrefs.readSavedFor(ctx, "program:/usr/local/bin/droiddeck-proton-run#123").relativeMouseMode)
        GesturePrefs.save(ctx, wow, TouchGestureConfig(relativeMouseMode = TouchGestureConfig.RELATIVE_MOUSE_ON))
        assertEquals(TouchGestureConfig.RELATIVE_MOUSE_ON, GesturePrefs.readSavedFor(ctx, wow).relativeMouseMode)
    }

    private fun state() = FrontEndState(
        installed = "r9", ready = true, available = null, busy = false, stage = "", percent = -1,
        desktopInstalled = true, offlineAccount = null, offline = false, frameGenLabel = "", romsDir = null, logsEnabled = false,
        steamGames = emptyList(), emulators = emptyList(), running = null,
    )
}
