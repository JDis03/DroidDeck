package com.droiddeck.launcher.ui

import android.graphics.Bitmap
import android.graphics.Canvas
import android.view.View
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.semantics.SemanticsActions
import androidx.compose.ui.test.SemanticsNodeInteraction
import androidx.compose.ui.test.onAllNodesWithText
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.onRoot
import androidx.compose.ui.text.TextLayoutResult
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import java.io.File

/**
 * Setup > Overview on a phone that is not an Adreno, with the bridge on.
 * A player's Mali phone drew the GPU row's title one letter per line: its action (two chips, one of them for Venus) sat in
 * the same Row as the title and took nearly all the width. MaliBridge has no Venus route, so Setup shows no Venus switch,
 * and a row's action never takes its title's width.
 */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = android.app.Application::class)
@GraphicsMode(GraphicsMode.Mode.NATIVE)
class SetupGpuRowTest {
    @get:Rule val compose = createRobolectricComposeRule()
    private lateinit var root: View

    @Test @Config(qualifiers = "w360dp-h800dp")
    fun narrowPhoneShowsNoVenusAndTheGpuTitleKeepsItsWidth() {
        show()
        screenshot("setup-gpu-row-360dp")
        titleFits(maxLines = 2, minShareOfScreen = 0.4f)
        assertEquals("no Venus text or button in Setup", 0,
            compose.onAllNodesWithText("Venus", substring = true, ignoreCase = true).fetchSemanticsNodes().size)
    }

    @Test @Config(qualifiers = "w1280dp-h800dp-land")
    fun wideTabletShowsNoVenusAndTheGpuTitleOnOneLine() {
        show()
        screenshot("setup-gpu-row-1280dp")
        assertEquals(0, compose.onAllNodesWithText("Venus", substring = true, ignoreCase = true).fetchSemanticsNodes().size)
        titleFits(maxLines = 1, minShareOfScreen = 0f)
    }

    /** A Text node is as wide as its text, so the width share is only asked of a title that has to wrap (the phone). */
    private fun titleFits(maxLines: Int, minShareOfScreen: Float) {
        val title = compose.onNodeWithText("Runs through the Mali bridge")
        val lines = lineCount(title)
        assertTrue("GPU row title on $lines lines (at most $maxLines)", lines in 1..maxLines)
        val titleWidth = title.fetchSemanticsNode().boundsInRoot.width
        val rootWidth = compose.onRoot().fetchSemanticsNode().boundsInRoot.width
        assertTrue("GPU row title is $titleWidth px of a $rootWidth px screen", titleWidth >= rootWidth * minShareOfScreen)
    }

    private fun lineCount(node: SemanticsNodeInteraction): Int {
        val results = mutableListOf<TextLayoutResult>()
        node.fetchSemanticsNode().config[SemanticsActions.GetTextLayoutResult].action?.invoke(results)
        return results.first().lineCount
    }

    private fun show() {
        compose.mainClock.autoAdvance = false
        compose.setContent {
            root = LocalView.current
            DroidDeckTheme {
                CompositionLocalProvider(LocalFrontFocus provides FrontFocus()) {
                    FocusGlideHost {
                        Box(Modifier.fillMaxSize()) {
                            SetupPanel(FrontEndState(
                                installed = "r9", ready = true, available = null, busy = false, stage = "", percent = -1,
                                desktopInstalled = true, offlineAccount = "player", offline = false, frameGenLabel = "",
                                romsDir = null, logsEnabled = false, steamGames = emptyList(), emulators = emptyList(), running = null,
                                adreno = false, vkBridge = true,
                            ), FrontEndActions(
                                onPlay = {}, onPlayDesktopUi = {}, onSteamGame = {}, onDesktop = {}, onEmulator = {}, onRom = {}, onResume = {},
                                onSteamSettings = {}, onDesktopSettings = {}, onInstallPackage = {}, onRemovePackage = {},
                                onRuntime = {}, onFrameGenPick = {}, onImportLossless = {}, onProtons = {}, onComponents = {},
                                onPerformance = {}, onRoms = {}, onFiles = {}, onLogs = {}, onOffline = {},
                                onSetPhantomProcessLimit = { _, _ -> }, onRemoveDesktop = {},
                            ), onOpenDeveloperOptions = {}, onRequestWirelessAdb = {}, onPairWirelessDebugging = {})
                        }
                    }
                }
            }
        }
        compose.mainClock.advanceTimeBy(3_000)
    }

    private fun screenshot(name: String) {
        compose.runOnIdle {
            val image = Bitmap.createBitmap(root.width, root.height, Bitmap.Config.ARGB_8888)
            root.draw(Canvas(image))
            val file = File("build/reports/setup-ui/$name.png").apply { parentFile?.mkdirs() }
            file.outputStream().use { image.compress(Bitmap.CompressFormat.PNG, 100, it) }
            image.recycle()
        }
    }
}
