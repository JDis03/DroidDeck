package com.droiddeck.launcher.input

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

/** Ledger 138 (a player request): mouse clicks and wheel steps as on-screen keys, carried onto DroidDeck 0.7.0's input surfaces. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [28], manifest = Config.NONE)
class MouseKeysTest {
    private val context = RuntimeEnvironment.getApplication()

    private class Output : InputOutput {
        val events = mutableListOf<String>()
        override fun key(code: Int, down: Boolean) { events += "key $code $down" }
        override fun button(code: Int, down: Boolean) { events += "button $code $down" }
        override fun pointer(dx: Float, dy: Float) { events += "pointer $dx $dy" }
        override fun scroll(steps: Int) { events += "scroll $steps" }
        override fun command(command: InputCommand) { events += command.name }
        override fun requestMotion() {}
    }

    @Test fun clicksPressAndReleaseTheirButton() {
        assertEquals(MouseKeys.Action.Button(MouseKeys.LEFT, true), MouseKeys.route(MouseKeys.LEFT, true))
        assertEquals(MouseKeys.Action.Button(MouseKeys.RIGHT, false), MouseKeys.route(MouseKeys.RIGHT, false))
    }

    @Test fun wheelKeysTurnOneStepOnThePressOnly() {
        assertEquals(MouseKeys.Action.Wheel(-1), MouseKeys.route(MouseKeys.WHEEL_UP, true))
        assertEquals(MouseKeys.Action.None, MouseKeys.route(MouseKeys.WHEEL_UP, false))
        assertEquals(-1, MouseKeys.wheelSteps(MouseKeys.WHEEL_UP))
        assertEquals(1, MouseKeys.wheelSteps(MouseKeys.WHEEL_DOWN))
    }

    @Test fun keyboardKeysStillType() {
        assertEquals(MouseKeys.Action.Key(30, true), MouseKeys.route(30, true))
        assertFalse(MouseKeys.isMouse(30))
    }

    @Test fun mouseKeysHaveTheirOwnLabels() {
        assertEquals("Left click", pcKeyLabel(context, MouseKeys.LEFT))
        assertEquals("Wheel down", pcKeyLabel(context, MouseKeys.WHEEL_DOWN))
    }

    @Test fun aWheelActionIsValidOnAButtonAndTurnsOneStepPerPress() {
        assertTrue(InputAction.MouseButton(MouseKeys.WHEEL_UP).validFor(InputControl.A))
        assertTrue(InputAction.MouseButton(MouseKeys.WHEEL_DOWN).validFor(InputControl.A))
        assertFalse(InputAction.MouseButton(0x10003).validFor(InputControl.A))
        val output = Output()
        val router = InputRouter(output)
        router.setProfile(InputProfile.defaults(InputProfile.GAME).withBinding(InputRole.PHYSICAL, InputControl.A, InputAction.MouseButton(MouseKeys.WHEEL_UP)))
        val source = router.pad(InputRole.PHYSICAL)
        val state = PadState().apply { press(PadState.A, true) }
        source.route(state)
        source.route(state)
        state.press(PadState.A, false); source.route(state)
        router.releaseAll()
        assertEquals(listOf("scroll -1"), output.events)
    }

    @Test fun savedMouseScreenKeysMigrateToMouseActions() {
        val values = LegacyScreenKeyMigration.convert(context,
            "${MouseKeys.LEFT}:0.83,0.8,60::::1:2:0:1;${MouseKeys.WHEEL_UP}:0.93,0.22,44::::1:0:0:1;17:0.2,0.5,44::::1:0:0:1", 1000, 500, 2f)
        assertEquals(InputAction.MouseButton(MouseKeys.LEFT), values[0].second)
        assertEquals(InputAction.MouseButton(MouseKeys.WHEEL_UP), values[1].second)
        assertEquals(InputAction.Keys(listOf(17)), values[2].second)
    }

    @Test fun theEnvSwitchCanHideThem() {
        assertTrue(MouseKeys.enabled(null))
        assertFalse(MouseKeys.enabled("DD_SCREEN_MOUSE_KEYS=off"))
        assertTrue(MouseKeys.enabled("DD_SCREEN_MOUSE_KEYS=on"))
    }
}
