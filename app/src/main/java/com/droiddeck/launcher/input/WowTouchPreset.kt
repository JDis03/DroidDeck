package com.droiddeck.launcher.input

internal object WowTouchPreset {
    const val PROFILE = "wow-touch"
    const val LAYOUT = "wow-touch.layout"
    const val BINDINGS = "wow-touch.primary"
    const val NAME = "WoW touch"
    const val ASPECT = 2.1656f
    const val TINT = 0xFFC79A4B.toInt()

    private const val MOVE = "legacy:ls"
    private const val CAMERA = "legacy:rs"
    private const val JUMP = "wow:jump"
    private const val INTERACT = "wow:interact"
    private const val AUTORUN = "wow:autorun"
    private const val ESC = "wow:esc"
    private const val KEYBOARD = "builtin:keyboard"
    private const val SHIFT = "wow:shift"
    private const val ALT = "wow:alt"

    private val elementActions: Map<String, InputAction> = mapOf(
        MOVE to InputAction.Native(),
        CAMERA to InputAction.Native(),
        JUMP to InputAction.Keys(listOf(57)),
        INTERACT to InputAction.Keys(listOf(33)),
        AUTORUN to InputAction.Keys(listOf(69)),
        ESC to InputAction.Keys(listOf(1)),
        KEYBOARD to InputAction.Command(InputCommand.KEYBOARD),
        SHIFT to InputAction.Keys(listOf(42)),
        ALT to InputAction.Keys(listOf(56)),
    )

    private val stickClicks: Map<String, InputAction> = mapOf(
        MOVE to InputAction.Disabled,
        CAMERA to InputAction.Disabled,
    )

    // The sticks are the game's own left and right stick, not W/A/S/D and arrows: WoW then walks in any direction, at any speed.
    fun elements(): List<InputSurfaceElement> = listOf(
        InputSurfaceElement(
            InputControl.LS, .049f, .645f, .104f, .213f,
            id = MOVE, floating = true, hideWhenIdle = true, showLabel = false,
            buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputControl.RS, .843f, .538f, .104f, .213f,
            id = CAMERA, floating = true, hideWhenIdle = true, showLabel = false,
            buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .874f, .798f, .062f, .134f,
            id = JUMP, kind = InputElementKind.BUTTON, name = "Jump",
            image = InputButtonImages.WOW_JUMP, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .190f, .600f, .050f, .110f,
            id = INTERACT, kind = InputElementKind.BUTTON, name = "Interact",
            image = InputButtonImages.WOW_INTERACT, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .193f, .788f, .044f, .094f,
            id = AUTORUN, kind = InputElementKind.BUTTON, name = "Run",
            image = InputButtonImages.WOW_RUN, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .709f, .272f, .051f, .11f,
            id = ESC, kind = InputElementKind.BUTTON, name = "Esc",
            image = InputButtonImages.WOW_ESC, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .492f, .036f, .036f, .078f,
            id = KEYBOARD, kind = InputElementKind.BUTTON, name = "Keyboard",
            icon = InputButtonIcons.KEYBOARD, image = InputButtonImages.WOW_KEYBOARD,
            buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        // Held like the real keys: with ForeverTouch the ring shows action bar 2 while Shift is down and bar 3 with Alt.
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .049f, .500f, .050f, .110f,
            id = SHIFT, kind = InputElementKind.BUTTON, name = "Shift",
            image = InputButtonImages.WOW_SHIFT, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .114f, .500f, .050f, .110f,
            id = ALT, kind = InputElementKind.BUTTON, name = "Alt",
            image = InputButtonImages.WOW_ALT, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
    )

    /** The arrangement test builds before 2027-01-02 stored: no Shift and no Alt. */
    internal fun elementsWithoutModifiers(): List<InputSurfaceElement> = elements().filter { it.id != SHIFT && it.id != ALT }

    internal fun bindingsWithoutModifiers(): SavedInputBindings = bindings().copy(elements = elementActions - SHIFT - ALT)

    /** The arrangement test builds before 2026-12-29 stored: key sticks and a small Esc at the top. */
    internal fun earlierElements(): List<InputSurfaceElement> = elementsWithoutModifiers().map {
        when (it.id) {
            MOVE -> earlierStick("wow:move", "Move", .043f, .616f, .119f, .258f)
            CAMERA -> earlierStick("wow:camera", "Camera", .853f, .487f, .104f, .225f)
            ESC -> it.copy(x = .437f, y = .036f, width = .036f, height = .078f, image = InputButtonImages.WOW_CLOSE)
            else -> it
        }
    }

    internal fun earlierBindings(): SavedInputBindings = bindings().copy(
        elements = elementActions - MOVE - CAMERA - SHIFT - ALT + mapOf(
            "wow:move" to InputAction.Directions(17, 32, 31, 30), "wow:camera" to InputAction.Directions(103, 106, 108, 105)),
        clicks = mapOf("wow:move" to InputAction.Disabled, "wow:camera" to InputAction.Disabled),
    )

    private fun earlierStick(id: String, name: String, x: Float, y: Float, width: Float, height: Float) = InputSurfaceElement(
        InputElementKind.STICK.control, x, y, width, height, id = id, kind = InputElementKind.STICK, name = name,
        hideWhenIdle = true, buttonShape = InputButtonShape.CIRCLE)

    /** Brings a player who changed neither an earlier arrangement nor its keys to the current one, keeping their adaptive sticks setting. */
    fun upgrade(library: InputLibrary): InputLibrary {
        val stored = library.layouts.firstOrNull { it.id == LAYOUT } ?: return library
        val adaptive = stored.adaptiveSticks == true
        val keys = library.bindings.firstOrNull { it.id == BINDINGS }
        val unchanged = listOf(earlierElements() to earlierBindings(), elementsWithoutModifiers() to bindingsWithoutModifiers())
            .any { (elements, bindings) -> stored.elements == elements.adaptive(adaptive) && keys == bindings }
        if (!unchanged) return library
        return library.withLayout(stored.copy(elements = elements().adaptive(adaptive))).withPreset(bindings())
    }

    private fun List<InputSurfaceElement>.adaptive(on: Boolean) =
        map { if (it.kind == InputElementKind.STICK) it.copy(floating = on, hideWhenIdle = on) else it }

    fun layout(): SavedInputLayout = SavedInputLayout(
        id = LAYOUT,
        name = NAME,
        elements = elements(),
        template = InputLayoutTemplate.CUSTOM,
        style = InputSurfaceStyle(tint = TINT),
        screen = InputLayoutScreen.MAIN,
        aspect = ASPECT,
    )

    fun bindings(): SavedInputBindings = SavedInputBindings(
        id = BINDINGS,
        name = NAME,
        physical = false,
        layoutId = LAYOUT,
        elements = elementActions,
        clicks = stickClicks,
    )

    fun profile(game: SavedInputProfile): SavedInputProfile = SavedInputProfile(
        id = PROFILE,
        name = NAME,
        base = InputProfile.GAME,
        parts = mapOf(
            InputRole.PHYSICAL to game.parts.getValue(InputRole.PHYSICAL),
            InputRole.PRIMARY to InputPart(BINDINGS, LAYOUT),
            InputRole.SECONDARY to game.parts.getValue(InputRole.SECONDARY),
        ),
    )

    fun isPresetLayout(layout: SavedInputLayout): Boolean = (layout.origin ?: layout.id) == LAYOUT

    fun actions(layout: SavedInputLayout): Map<String, InputAction> =
        if (!isPresetLayout(layout)) emptyMap()
        else elementActions.filter { (id, action) -> layout.elements.any { it.id == id && action.validFor(it) } }

    fun clicks(layout: SavedInputLayout): Map<String, InputAction> =
        if (!isPresetLayout(layout)) emptyMap()
        else stickClicks.filter { (id, action) -> layout.elements.any { it.id == id && it.hasClick && action.validForClick() } }

    fun defaultPositions(layout: SavedInputLayout): Pair<List<InputSurfaceElement>, Float>? =
        if (isPresetLayout(layout)) elements() to ASPECT else null

    fun add(library: InputLibrary, makeDefault: Boolean): InputLibrary {
        if (library.profiles.any { it.id == PROFILE }) {
            return if (makeDefault) library.copy(steam = PROFILE) else library
        }
        if (library.profiles.size >= 64 || library.layouts.size >= 256 || library.bindings.size >= 512) return library
        if (library.layouts.any { it.id == LAYOUT } || library.bindings.any { it.id == BINDINGS }) return library
        val game = library.profile(InputProfile.GAME)
        val updated = library
            .withLayout(layout())
            .withPreset(bindings())
            .withProfile(profile(game))
        return (if (makeDefault) updated.copy(steam = PROFILE) else updated).validate()
    }
}
