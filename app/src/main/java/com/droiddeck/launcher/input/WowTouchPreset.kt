package com.droiddeck.launcher.input

internal object WowTouchPreset {
    const val PROFILE = "wow-touch"
    const val LAYOUT = "wow-touch.layout"
    const val BINDINGS = "wow-touch.primary"
    const val NAME = "WoW touch"
    const val ASPECT = 2.1656f
    const val TINT = 0xFFC79A4B.toInt()

    private const val MOVE = "wow:move"
    private const val CAMERA = "wow:camera"
    private const val JUMP = "wow:jump"
    private const val INTERACT = "wow:interact"
    private const val AUTORUN = "wow:autorun"
    private const val ESC = "wow:esc"
    private const val KEYBOARD = "builtin:keyboard"

    private val elementActions: Map<String, InputAction> = mapOf(
        MOVE to InputAction.Directions(17, 32, 31, 30),
        CAMERA to InputAction.Directions(103, 106, 108, 105),
        JUMP to InputAction.Keys(listOf(57)),
        INTERACT to InputAction.Keys(listOf(33)),
        AUTORUN to InputAction.Keys(listOf(69)),
        ESC to InputAction.Keys(listOf(1)),
        KEYBOARD to InputAction.Command(InputCommand.KEYBOARD),
    )

    private val stickClicks: Map<String, InputAction> = mapOf(
        MOVE to InputAction.Disabled,
        CAMERA to InputAction.Disabled,
    )

    fun elements(): List<InputSurfaceElement> = listOf(
        InputSurfaceElement(
            InputElementKind.STICK.control, .043f, .616f, .119f, .258f,
            id = MOVE, kind = InputElementKind.STICK, name = "Move",
            floating = true, hideWhenIdle = true, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.STICK.control, .853f, .487f, .104f, .225f,
            id = CAMERA, kind = InputElementKind.STICK, name = "Camera",
            floating = true, hideWhenIdle = true, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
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
    )

    /** Arrangements earlier builds stored; a player who never edited one gets the current [elements]. */
    internal fun earlierElements(): List<List<InputSurfaceElement>> = listOf(
        elements().map { if (it.id == ESC) it.copy(x = .437f, y = .036f, width = .036f, height = .078f, image = InputButtonImages.WOW_CLOSE) else it },
    )

    fun upgrade(library: InputLibrary): InputLibrary {
        val stored = library.layouts.firstOrNull { it.id == LAYOUT } ?: return library
        return if (stored.elements in earlierElements()) library.withLayout(stored.copy(elements = elements())) else library
    }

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
