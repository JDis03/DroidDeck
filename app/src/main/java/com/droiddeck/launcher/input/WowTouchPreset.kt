package com.droiddeck.launcher.input

internal object WowTouchPreset {
    const val PROFILE = "wow-touch"
    const val LAYOUT = "wow-touch.layout"
    const val BINDINGS = "wow-touch.primary"
    const val NAME = "WoW touch"
    const val ASPECT = 2.046875f

    private const val MOVE = "wow:move"
    private const val CAMERA = "wow:camera"
    private const val JUMP = "wow:jump"
    private const val TARGET = "wow:target"
    private const val INTERACT = "wow:interact"
    private const val AUTORUN = "wow:autorun"
    private const val ESC = "wow:esc"
    private const val KEYBOARD = "builtin:keyboard"

    private val elementActions: Map<String, InputAction> = mapOf(
        MOVE to InputAction.Directions(17, 32, 31, 30),
        CAMERA to InputAction.Directions(103, 106, 108, 105),
        JUMP to InputAction.Keys(listOf(57)),
        TARGET to InputAction.Keys(listOf(15)),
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
            InputElementKind.STICK.control, .049f, .645f, .104f, .213f,
            id = MOVE, kind = InputElementKind.STICK, name = "Move",
            floating = true, hideWhenIdle = true, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.STICK.control, .843f, .538f, .104f, .213f,
            id = CAMERA, kind = InputElementKind.STICK, name = "Camera",
            floating = true, hideWhenIdle = true, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .863f, .813f, .063f, .129f,
            id = JUMP, kind = InputElementKind.BUTTON, name = "Jump",
            buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .085f, .064f, .087f, .076f,
            id = TARGET, kind = InputElementKind.BUTTON, name = "Target",
            buttonShape = InputButtonShape.PILL, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .237f, .751f, .087f, .076f,
            id = INTERACT, kind = InputElementKind.BUTTON, name = "Interact",
            buttonShape = InputButtonShape.PILL, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .165f, .540f, .050f, .102f,
            id = AUTORUN, kind = InputElementKind.BUTTON, name = "Run",
            buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .699f, .292f, .071f, .072f,
            id = ESC, kind = InputElementKind.BUTTON, name = "Esc",
            buttonShape = InputButtonShape.ROUNDED, alwaysShown = false,
        ),
        InputSurfaceElement(
            InputElementKind.BUTTON.control, .129f, .878f, .050f, .102f,
            id = KEYBOARD, kind = InputElementKind.BUTTON, name = "Keyboard",
            icon = InputButtonIcons.KEYBOARD, buttonShape = InputButtonShape.CIRCLE, alwaysShown = false,
        ),
    )

    fun layout(): SavedInputLayout = SavedInputLayout(
        id = LAYOUT,
        name = NAME,
        elements = elements(),
        template = InputLayoutTemplate.CUSTOM,
        style = InputSurfaceStyle(),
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
