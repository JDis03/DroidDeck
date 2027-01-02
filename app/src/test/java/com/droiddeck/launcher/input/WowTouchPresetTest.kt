package com.droiddeck.launcher.input

import android.app.Application
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Rect
import android.view.MotionEvent
import android.view.View
import com.droiddeck.launcher.R
import com.droiddeck.launcher.core.WowOnly
import com.droiddeck.launcher.session.SessionPrefs
import com.droiddeck.launcher.ui.InputSurfaceView
import org.json.JSONObject
import org.junit.After
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import java.io.File

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = Application::class,
    instrumentedPackages = ["com.droiddeck.launcher.input.FakeInputWriter"],
    shadows = [JoyConPadTest.RecordingWriter::class])
@GraphicsMode(GraphicsMode.Mode.NATIVE)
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

    @Test fun anUneditedEarlierArrangementIsUpdatedAndAnEditedOneIsKept() {
        fun stored(elements: List<InputSurfaceElement>, bindings: SavedInputBindings): InputLibrary {
            InputLibraries.update(context) { library ->
                val layout = library.layouts.first { it.id == WowTouchPreset.LAYOUT }
                library.withLayout(layout.copy(elements = elements)).withPreset(bindings)
            }
            return InputLibraries.read(context)
        }
        fun elements(library: InputLibrary) = library.layouts.first { it.id == WowTouchPreset.LAYOUT }.elements

        val earlier = WowTouchPreset.earlierElements()
        val earlierBindings = WowTouchPreset.earlierBindings()
        val updated = stored(earlier, earlierBindings)
        assertEquals(WowTouchPreset.elements(), elements(updated))
        assertEquals(WowTouchPreset.bindings(), updated.preset(WowTouchPreset.BINDINGS))
        assertEquals(updated, InputLibraries.read(context))

        fun fixed(elements: List<InputSurfaceElement>) =
            elements.map { if (it.kind == InputElementKind.STICK) it.copy(floating = false, hideWhenIdle = false) else it }
        val updatedFixed = stored(fixed(earlier), earlierBindings)
        assertEquals(fixed(WowTouchPreset.elements()), elements(updatedFixed))
        assertEquals(WowTouchPreset.bindings(), updatedFixed.preset(WowTouchPreset.BINDINGS))

        val withoutShift = stored(fixed(WowTouchPreset.elementsWithoutModifiers()), WowTouchPreset.bindingsWithoutModifiers())
        assertEquals(fixed(WowTouchPreset.elements()), elements(withoutShift))
        assertEquals(WowTouchPreset.bindings(), withoutShift.preset(WowTouchPreset.BINDINGS))

        val moved = earlier.map { if (it.id == "wow:jump") it.copy(x = .7f) else it }
        assertEquals(moved, elements(stored(moved, earlierBindings)))
        val remapped = earlierBindings.copy(elements = earlierBindings.elements + ("wow:jump" to InputAction.Keys(listOf(42))))
        assertEquals(remapped, stored(earlier, remapped).preset(WowTouchPreset.BINDINGS))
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
        assertEquals(2.1656f, layout.aspect, 0f)
        assertEquals(InputSurfaceStyle(tint = 0xFFC79A4B.toInt()), layout.style)
        assertEquals(9, layout.elements.size)
        assertTrue(layout.elements.none { it.id == "wow:target" })

        val compiled = library.compileActive(isDesktop = false)
        val preset = library.preset(WowTouchPreset.BINDINGS)
        assertEquals(WowTouchPreset.LAYOUT, preset.layoutId)
        assertFalse(preset.physical)

        data class Expected(
            val id: String, val kind: InputElementKind, val name: String,
            val x: Float, val y: Float, val width: Float, val height: Float,
            val shape: InputButtonShape, val action: InputAction,
            val icon: Int = 0, val image: String = "", val control: InputControl = kind.control,
        )
        val expected = listOf(
            Expected("legacy:ls", InputElementKind.STICK, "Left stick", .049f, .645f, .104f, .213f, InputButtonShape.CIRCLE, InputAction.Native(), control = InputControl.LS),
            Expected("legacy:rs", InputElementKind.STICK, "Right stick", .843f, .538f, .104f, .213f, InputButtonShape.CIRCLE, InputAction.Native(), control = InputControl.RS),
            Expected("wow:jump", InputElementKind.BUTTON, "Jump", .874f, .798f, .062f, .134f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(57)), image = "wow-jump"),
            Expected("wow:interact", InputElementKind.BUTTON, "Interact", .190f, .600f, .050f, .110f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(33)), image = "wow-interact"),
            Expected("wow:autorun", InputElementKind.BUTTON, "Run", .193f, .788f, .044f, .094f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(69)), image = "wow-run"),
            Expected("wow:esc", InputElementKind.BUTTON, "Esc", .709f, .272f, .051f, .11f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(1)), image = "wow-esc"),
            Expected("builtin:keyboard", InputElementKind.BUTTON, "Keyboard", .492f, .036f, .036f, .078f, InputButtonShape.CIRCLE, InputAction.Command(InputCommand.KEYBOARD), icon = InputButtonIcons.KEYBOARD, image = "wow-keyboard"),
            Expected("wow:shift", InputElementKind.BUTTON, "Shift", .049f, .500f, .050f, .110f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(42)), image = "wow-shift"),
            Expected("wow:alt", InputElementKind.BUTTON, "Alt", .114f, .500f, .050f, .110f, InputButtonShape.CIRCLE, InputAction.Keys(listOf(56)), image = "wow-alt"),
        )
        val byId = layout.elements.associateBy { it.id }
        for (item in expected) {
            val e = byId[item.id] ?: fail("Missing element ${item.id}") as Nothing
            assertEquals(item.id, item.kind, e.kind)
            assertEquals(item.id, item.control, e.control)
            assertEquals(item.id, item.name, e.name)
            assertEquals(item.id, item.x, e.x, 0f)
            assertEquals(item.id, item.y, e.y, 0f)
            assertEquals(item.id, item.width, e.width, 0f)
            assertEquals(item.id, item.height, e.height, 0f)
            assertEquals(item.id, item.shape, e.buttonShape)
            assertEquals(item.id, item.icon, e.icon)
            assertEquals(item.id, item.image, e.image)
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
        val validated = decoded!!.validate()
        assertEquals(library, validated)
        val expectedImages = mapOf(
            "legacy:ls" to "",
            "legacy:rs" to "",
            "wow:jump" to "wow-jump",
            "wow:interact" to "wow-interact",
            "wow:autorun" to "wow-run",
            "wow:esc" to "wow-esc",
            "builtin:keyboard" to "wow-keyboard",
            "wow:shift" to "wow-shift",
            "wow:alt" to "wow-alt",
        )
        assertEquals(expectedImages, validated.layout(WowTouchPreset.PROFILE, InputRole.PRIMARY)!!.elements.associate { it.id to it.image })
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
            elements = preset.elements + ("wow:jump" to InputAction.Keys(listOf(42))) + ("legacy:ls" to InputAction.Disabled),
            clicks = mapOf("legacy:ls" to InputAction.Native(InputControl.L3), "legacy:rs" to InputAction.Native(InputControl.R3)),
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
            assertEquals(9, placed.size)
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

    @Test fun everyBuiltInImageResolvesToDrawableAndNameAndUnknownReturnsNull() {
        val expectedNames = listOf("wow-jump", "wow-run", "wow-interact", "wow-esc", "wow-close", "wow-keyboard", "wow-target", "wow-shift", "wow-alt")
        assertEquals(expectedNames, InputButtonImages.builtIns.map { it.name })
        val importedLabel = context.getString(R.string.input_imported_image)
        for (name in expectedNames) {
            val res = InputButtonImages.drawableRes(name)
            assertNotNull("drawableRes for $name", res)
            assertNotNull("drawable for $name", InputButtonImages.drawable(context, name))
            val decoded = InputButtonImages.decodeBuiltIn(context.resources, res!!, 128)
            assertNotNull("decodeBuiltIn for $name", decoded)
            assertEquals(128, decoded!!.width)
            assertEquals(128, decoded.height)
            decoded.recycle()
            val label = InputButtonImages.label(context, name)
            assertFalse("label for $name", label.isNullOrBlank())
            assertNotEquals("label for $name must not be imported image", importedLabel, label)
        }
        assertNull(InputButtonImages.drawableRes("wow-unknown"))
        assertNull(InputButtonImages.drawable(context, "wow-unknown"))
        assertNull(InputButtonImages.label(context, "wow-unknown"))
        assertNull(InputButtonImages.drawableRes(""))
    }

    @Test fun unknownImageFallsBackToButtonNameAndImportedFileWinsOverBuiltIn() {
        val bg = Color.rgb(0x3B, 0x7A, 0x57)

        fun renderButton(element: InputSurfaceElement, size: Int = 160): Bitmap {
            val view = InputSurfaceView(context, null, listOf(element), InputRole.PRIMARY, InputSurfaceStyle(tint = WowTouchPreset.TINT))
            view.measure(View.MeasureSpec.makeMeasureSpec(size, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(size, View.MeasureSpec.EXACTLY))
            view.layout(0, 0, size, size)
            val bitmap = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888)
            val canvas = Canvas(bitmap)
            canvas.drawColor(bg)
            view.draw(canvas)
            return bitmap
        }

        // Built-in icon draws with transparent corners (no surface or border under it).
        val builtInElement = InputSurfaceElement(
            InputElementKind.BUTTON.control, 0f, 0f, 1f, 1f,
            id = "test:jump", kind = InputElementKind.BUTTON, name = "Jump",
            image = "wow-jump", buttonShape = InputButtonShape.CIRCLE,
        )
        val builtInBmp = renderButton(builtInElement)
        try {
            assertEquals("Built-in image corner stays transparent (no surface underneath)", bg, builtInBmp.getPixel(4, 4))
            assertNotEquals("Built-in image draws center pixels", bg, builtInBmp.getPixel(80, 80))
        } finally { builtInBmp.recycle() }

        // Unknown image name falls back to drawing the button's name on top of the normal surface.
        val unknownWithName = InputSurfaceElement(
            InputElementKind.BUTTON.control, 0f, 0f, 1f, 1f,
            id = "test:unknown", kind = InputElementKind.BUTTON, name = "Spell",
            image = "unknown-future-icon", buttonShape = InputButtonShape.CIRCLE, showLabel = true,
        )
        val unknownWithoutName = unknownWithName.copy(showLabel = false)
        val withNameBmp = renderButton(unknownWithName)
        val withoutNameBmp = renderButton(unknownWithoutName)
        try {
            var diff = 0
            for (y in 0 until withNameBmp.height) for (x in 0 until withNameBmp.width) {
                if (withNameBmp.getPixel(x, y) != withoutNameBmp.getPixel(x, y)) diff++
            }
            assertTrue("Unknown image name must fall back to drawing the button's name (diff=$diff)", diff > 20)
        } finally {
            withNameBmp.recycle()
            withoutNameBmp.recycle()
        }

        // An imported file with the same name as a built-in image still wins the way it does today.
        val importedFile = InputButtonImages.file(context, "wow-jump")!!
        importedFile.parentFile?.mkdirs()
        val magenta = Color.rgb(0xE0, 0x10, 0xD0)
        val source = Bitmap.createBitmap(64, 64, Bitmap.Config.ARGB_8888).apply { eraseColor(magenta) }
        try {
            importedFile.outputStream().use { source.compress(Bitmap.CompressFormat.PNG, 100, it) }
            val importedBmp = renderButton(builtInElement)
            try {
                val center = importedBmp.getPixel(80, 80)
                assertTrue("Imported file wins over built-in drawable: center=#${Integer.toHexString(center)}",
                    Color.red(center) > 200 && Color.green(center) < 40 && Color.blue(center) > 180)
            } finally { importedBmp.recycle() }
        } finally {
            source.recycle()
            importedFile.delete()
        }
    }

    @Test fun rendersPresetIdleAndWithJumpPressedAtReferenceResolution() {
        val width = 2772
        val height = 1280
        val bg = Color.rgb(0x3B, 0x7A, 0x57)
        val layout = InputLibraries.read(context).layout(WowTouchPreset.PROFILE, InputRole.PRIMARY)!!
        val placed = OnScreenLayout.elements(context, layout, width, height, Rect())
        val padDir = File(context.cacheDir, "wow-touch-preview").apply { mkdirs() }
        val pad = PadBridge(padDir)
        try {
            val view = InputSurfaceView(context, pad, placed, InputRole.PRIMARY, layout.style)
            view.measure(View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(height, View.MeasureSpec.EXACTLY))
            view.layout(0, 0, width, height)

            fun drawFrame(): Bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).also { bmp ->
                val canvas = Canvas(bmp)
                canvas.drawColor(bg)
                view.draw(canvas)
            }

            val idle = drawFrame()
            val jump = placed.first { it.id == "wow:jump" }
            val jx = (jump.x + jump.width / 2f) * width
            val jy = (jump.y + jump.height / 2f) * height
            val down = MotionEvent.obtain(0L, 10L, MotionEvent.ACTION_DOWN, jx, jy, 0)
            try {
                assertTrue("Jump press must be taken", view.dispatchTouchEvent(down))
            } finally { down.recycle() }
            val pressed = drawFrame()

            try {
                val outDir = File("build/preview-renders").apply { mkdirs() }
                File(outDir, "wow-touch.png").outputStream().use { idle.compress(Bitmap.CompressFormat.PNG, 100, it) }
                File(outDir, "wow-touch-jump-pressed.png").outputStream().use { pressed.compress(Bitmap.CompressFormat.PNG, 100, it) }

                val jl = (jump.x * width).toInt()
                val jt = (jump.y * height).toInt()
                val jr = ((jump.x + jump.width) * width).toInt()
                val jb = ((jump.y + jump.height) * height).toInt()

                // Verify Jump is visibly smaller (92%) and brighter when pressed.
                var idleNonBg = 0
                var pressedNonBg = 0
                var idleLuma = 0.0
                var pressedLuma = 0.0
                for (y in jt until jb) for (x in jl until jr) {
                    val ip = idle.getPixel(x, y)
                    val pp = pressed.getPixel(x, y)
                    if (ip != bg) {
                        idleNonBg++
                        idleLuma += 0.299 * Color.red(ip) + 0.587 * Color.green(ip) + 0.114 * Color.blue(ip)
                    }
                    if (pp != bg) {
                        pressedNonBg++
                        pressedLuma += 0.299 * Color.red(pp) + 0.587 * Color.green(pp) + 0.114 * Color.blue(pp)
                    }
                }
                assertTrue("Idle Jump must draw non-background pixels", idleNonBg > 1000)
                assertTrue("Pressed Jump must be smaller than idle ($pressedNonBg vs $idleNonBg)", pressedNonBg < idleNonBg)
                val idleAvg = idleLuma / idleNonBg
                val pressedAvg = pressedLuma / pressedNonBg
                assertTrue("Pressed Jump must be brighter than idle ($pressedAvg vs $idleAvg)", pressedAvg > idleAvg)

                // Verify non-Jump buttons are unchanged between idle and pressed.
                val interact = placed.first { it.id == "wow:interact" }
                val ix = ((interact.x + interact.width / 2f) * width).toInt()
                val iy = ((interact.y + interact.height / 2f) * height).toInt()
                assertEquals(idle.getPixel(ix, iy), pressed.getPixel(ix, iy))
                assertNotEquals(bg, idle.getPixel(ix, iy))
            } finally {
                idle.recycle()
                pressed.recycle()
            }
        } finally {
            pad.stop()
            padDir.deleteRecursively()
        }
    }
}
