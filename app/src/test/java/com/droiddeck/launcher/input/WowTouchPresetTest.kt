package com.droiddeck.launcher.input

import android.content.Context
import android.graphics.Rect
import com.droiddeck.launcher.core.WowOnly
import com.droiddeck.launcher.session.SessionPrefs
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], manifest = Config.NONE)
class WowTouchPresetTest {
    private val context: Context get() = RuntimeEnvironment.getApplication()
    private val prefs get() = context.getSharedPreferences("input-profiles", Context.MODE_PRIVATE)
    private var previousWowOnly = false

    @Before fun setUp() {
        previousWowOnly = WowOnly.on
        WowOnly.on = true
        for (name in listOf("input-profiles", "input-surfaces", "controller", "session")) {
            context.getSharedPreferences(name, Context.MODE_PRIVATE).edit().clear().commit()
        }
    }

    @After fun tearDown() {
        WowOnly.on = previousWowOnly
    }

    @Test fun freshLibraryActivatesWowTouchInGameModeAndHasEveryKey() {
        val library = InputLibraries.read(context)
        assertEquals(WowTouchPreset.PROFILE, library.steam)
        assertEquals(WowTouchPreset.PROFILE, library.activeId(isDesktop = false))
        assertEquals(InputProfile.DESKTOP, library.desktop)
        assertEquals(InputProfile.DESKTOP, library.activeId(isDesktop = true))

        val profile = library.profile(WowTouchPreset.PROFILE)
        assertEquals("WoW touch", profile.name)
        assertEquals(InputProfile.GAME, profile.base)
        assertEquals(InputPart(WowTouchPreset.BINDINGS, WowTouchPreset.LAYOUT), profile.parts.getValue(InputRole.PRIMARY))

        val layout = library.layout(WowTouchPreset.PROFILE, InputRole.PRIMARY)!!
        assertEquals(WowTouchPreset.LAYOUT, layout.id)
        assertEquals(InputLayoutTemplate.CUSTOM, layout.template)
        assertEquals(InputLayoutScreen.MAIN, layout.screen)
        assertEquals(2.046875f, layout.aspect, 0f)
        assertEquals(InputSurfaceStyle(), layout.style)
        assertEquals(8, layout.elements.size)

        val compiled = library.compileActive(isDesktop = false)
        val preset = library.preset(WowTouchPreset.BINDINGS)
        assertEquals(WowTouchPreset.LAYOUT, preset.layoutId)
        assertFalse(preset.physical)

        data class Expected(
            val id: String, val kind: InputElementKind, val name: String,
            val x: Float, val y: Float, val width: Float, val height: Float,
            val shape: InputButtonShape, val action: InputAction, val icon: Int = 0,
        )
        val expected = listOf(
            Expected("wow:move", InputElementKind.STICK, "Move", .049f, .645f, .104f, .213f, InputButtonShape.CIRCLE, InputAction.Directions(17, 32, 31, 30)),
            Expected("wow:camera", InputElementKind.STICK, "Camera", .843f, .538f, .104f, .213f, InputButtonShape.CIRCLE, InputAction.Directions(103, 106, 108, 105)),
            Expected("wow:jump", InputElementKind.BUTTON, "Jump", .863f, .813f, .063f, .129f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(57))),
            Expected("wow:target", InputElementKind.BUTTON, "Target", .085f, .064f, .087f, .076f, InputButtonShape.PILL, InputAction.Keys(listOf(15))),
            Expected("wow:interact", InputElementKind.BUTTON, "Interact", .237f, .751f, .087f, .076f, InputButtonShape.PILL, InputAction.Keys(listOf(33))),
            Expected("wow:autorun", InputElementKind.BUTTON, "Run", .165f, .540f, .050f, .102f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(69))),
            Expected("wow:esc", InputElementKind.BUTTON, "Esc", .699f, .292f, .071f, .072f, InputButtonShape.ROUNDED, InputAction.Keys(listOf(1))),
            Expected("builtin:keyboard", InputElementKind.BUTTON, "Keyboard", .129f, .878f, .050f, .102f, InputButtonShape.CIRCLE, InputAction.Command(InputCommand.KEYBOARD), InputButtonIcons.KEYBOARD),
        )
        val byId = layout.elements.associateBy { it.id }
        for (item in expected) {
            val e = byId[item.id] ?: fail("Missing element ${item.id}") as Nothing
            assertEquals(item.id, item.kind, e.kind)
            assertEquals(item.id, item.kind.control, e.control)
            assertEquals(item.id, item.name, e.name)
            assertEquals(item.id, item.x, e.x, 0f)
            assertEquals(item.id, item.y, e.y, 0f)
            assertEquals(item.id, item.width, e.width, 0f)
            assertEquals(item.id, item.height, e.height, 0f)
            assertEquals(item.id, item.shape, e.buttonShape)
            assertEquals(item.id, item.icon, e.icon)
            assertFalse(item.id, e.alwaysShown)
            if (item.kind == InputElementKind.STICK) {
                assertTrue(item.id, e.floating)
                assertTrue(item.id, e.hideWhenIdle)
                assertEquals(item.id, InputAction.Disabled, preset.clicks[e.id])
                assertEquals(item.id, InputAction.Disabled, compiled.elementClickAction(InputRole.PRIMARY, e))
            }
            assertEquals(item.id, item.action, compiled.elementAction(InputRole.PRIMARY, e.id, e.control))
        }

        InputProfiles.resetAll(context)
        val afterReset = InputLibraries.read(context)
        assertEquals(WowTouchPreset.PROFILE, afterReset.activeId(isDesktop = false))
    }

    @Test fun storedLibraryAddsPresetOnceWithoutChangingAnythingElse() {
        WowOnly.on = false
        val before = InputLibraries.update(context) { lib ->
            val overlay = lib.layout(InputProfile.GAME, InputRole.PRIMARY)!!
            val moved = overlay.copy(elements = overlay.elements.map {
                if (it.id == "legacy:a") it.copy(x = .42f, y = .42f) else it
            })
            val physical = lib.preset(lib.profile(InputProfile.GAME).binding(InputRole.PHYSICAL))
            lib.withLayout(moved)
                .withPreset(physical.copy(controls = physical.controls + (InputControl.A to InputAction.Keys(listOf(57)))))
                .selectProfile(isDesktop = false, id = InputProfile.GAME)
        }
        assertTrue(before.profiles.none { it.id == WowTouchPreset.PROFILE })

        WowOnly.on = true
        val first = InputLibraries.read(context)
        assertTrue(first.profiles.any { it.id == WowTouchPreset.PROFILE })
        assertEquals(before.steam, first.steam)
        assertEquals(before.desktop, first.desktop)
        assertEquals(before.selected, first.selected)
        assertEquals(before.selections, first.selections)
        assertEquals(before.profiles, first.profiles.filterNot { it.id == WowTouchPreset.PROFILE })
        assertEquals(before.layouts, first.layouts.filterNot { it.id == WowTouchPreset.LAYOUT })
        assertEquals(before.bindings, first.bindings.filterNot { it.id == WowTouchPreset.BINDINGS })

        val rawAfterFirst = prefs.getString("library", null)!!
        val second = InputLibraries.read(context)
        assertEquals(first, second)
        assertEquals(rawAfterFirst, prefs.getString("library", null))
    }

    @Test fun aDeletedProfileStaysDeleted() {
        val initial = InputLibraries.read(context)
        assertTrue(initial.profiles.any { it.id == WowTouchPreset.PROFILE })

        InputLibraries.update(context) { it.removeProfile(WowTouchPreset.PROFILE) }
        val reread = InputLibraries.read(context)
        assertTrue(reread.profiles.none { it.id == WowTouchPreset.PROFILE })
        assertEquals(InputProfile.GAME, reread.activeId(isDesktop = false))
    }

    @Test fun encodeAndDecodeRoundTripAndValidate() {
        val library = InputLibraries.read(context).validate()
        val encoded = InputLibraries.encode(library)
        assertEquals(14, JSONObject(encoded).getInt("version"))
        val decoded = InputLibraries.decode(encoded)
        assertNotNull(decoded)
        assertEquals(library, decoded!!.validate())
    }

    @Test fun physicalAndSecondaryPartsMatchTheGameProfile() {
        val library = InputLibraries.read(context)
        val game = library.profile(InputProfile.GAME)
        val wow = library.profile(WowTouchPreset.PROFILE)
        assertEquals(game.parts.getValue(InputRole.PHYSICAL), wow.parts.getValue(InputRole.PHYSICAL))
        assertEquals(game.parts.getValue(InputRole.SECONDARY), wow.parts.getValue(InputRole.SECONDARY))
    }

    @Test fun bothResetsRestoreThePresetActionsAndPositions() {
        val original = InputLibraries.read(context)
        val preset = original.preset(WowTouchPreset.BINDINGS)
        val layout = original.layout(WowTouchPreset.PROFILE, InputRole.PRIMARY)!!

        val modifiedBindings = original.withPreset(preset.copy(
            elements = preset.elements + ("wow:jump" to InputAction.Keys(listOf(42))) + ("wow:move" to InputAction.Disabled),
            clicks = mapOf("wow:move" to InputAction.Native(InputControl.L3), "wow:camera" to InputAction.Native(InputControl.R3)),
        )).validate()
        val resetProfile = modifiedBindings.resetProfile(WowTouchPreset.PROFILE).validate()
        assertEquals(preset.elements, resetProfile.preset(resetProfile.profile(WowTouchPreset.PROFILE).binding(InputRole.PRIMARY)).elements)
        assertEquals(preset.clicks, resetProfile.preset(resetProfile.profile(WowTouchPreset.PROFILE).binding(InputRole.PRIMARY)).clicks)

        val movedLayout = layout.copy(elements = layout.elements.map { it.copy(x = 0f, y = 0f) })
        val defaults = InputLibraries.defaultPositions(context, original, movedLayout)
        assertNotNull(defaults)
        assertEquals(WowTouchPreset.elements() to WowTouchPreset.ASPECT, defaults)
        assertEquals(layout.elements, movedLayout.elements.withPositionsOf(defaults!!.first))

        val copiedLayout = movedLayout.derived("wow-copy", "WoW copy")
        val copyDefaults = InputLibraries.defaultPositions(context, original.withLayout(copiedLayout), copiedLayout)
        assertEquals(WowTouchPreset.elements() to WowTouchPreset.ASPECT, copyDefaults)
    }

    @Test fun wowOnlyOffLeavesLibraryAndTouchModeUnchanged() {
        WowOnly.on = false
        val library = InputLibraries.read(context)
        assertTrue(library.profiles.none { it.id == WowTouchPreset.PROFILE })
        assertTrue(library.layouts.none { it.id == WowTouchPreset.LAYOUT })
        assertTrue(library.bindings.none { it.id == WowTouchPreset.BINDINGS })
        assertEquals(InputProfile.GAME, library.steam)
        assertEquals(InputProfile.GAME, library.activeId(isDesktop = false))
        assertEquals(SessionPrefs.TOUCH_AUTO, SessionPrefs.touchMode(context))
        assertEquals(SessionPrefs.TOUCH_AUTO, SessionPrefs.touchBeforeOff(context))
    }

    @Test fun touchModeDefaultsToDirectWhenWowOnlyIsOnAndSavedChoiceWins() {
        assertEquals(SessionPrefs.TOUCH_DIRECT, SessionPrefs.touchMode(context))
        assertEquals(SessionPrefs.TOUCH_DIRECT, SessionPrefs.touchBeforeOff(context))
        for (mode in listOf(SessionPrefs.TOUCH_AUTO, SessionPrefs.TOUCH_PAD, SessionPrefs.TOUCH_DIRECT, SessionPrefs.TOUCH_GESTURES, SessionPrefs.TOUCH_OFF)) {
            SessionPrefs.setTouchMode(context, mode)
            assertEquals(mode, SessionPrefs.touchMode(context))
        }
    }

    @Test fun noTwoElementsOverlapAtReferenceResolutions() {
        val layout = InputLibraries.read(context).layout(WowTouchPreset.PROFILE, InputRole.PRIMARY)!!
        for ((width, height) in listOf(2772 to 1280, 1558 to 720)) {
            val placed = OnScreenLayout.elements(context, layout, width, height, Rect())
            assertEquals(8, placed.size)
            for (e in placed) {
                assertTrue("$width x $height ${e.id} inside screen",
                    e.x >= 0f && e.y >= 0f && e.x + e.width <= 1.0001f && e.y + e.height <= 1.0001f)
            }
            val overlaps = mutableListOf<Pair<String, String>>()
            for ((i, a) in placed.withIndex()) {
                for (b in placed.drop(i + 1)) {
                    val ax1 = a.x * width; val ay1 = a.y * height
                    val ax2 = (a.x + a.width) * width; val ay2 = (a.y + a.height) * height
                    val bx1 = b.x * width; val by1 = b.y * height
                    val bx2 = (b.x + b.width) * width; val by2 = (b.y + b.height) * height
                    if (ax1 < bx2 && ax2 > bx1 && ay1 < by2 && ay2 > by1) {
                        overlaps += a.id to b.id
                    }
                }
            }
            assertEquals("$width x $height overlaps", emptyList<Pair<String, String>>(), overlaps)
        }
    }
}
