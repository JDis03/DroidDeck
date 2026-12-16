package com.droiddeck.launcher.input

/**
 * Duplicate on the input surface editor (ledger 336, an approved player request, first built on the old
 * on-screen key editor): a copy of a placed control with the same look and the same action and click action,
 * set beside the original so it can be grabbed, and inside the surface.
 */
internal data class ElementCopy(
    val elements: List<InputSurfaceElement>,
    val actions: Map<String, InputAction>,
    val clicks: Map<String, InputAction>,
    val id: String,
)

internal fun duplicateElement(
    elements: List<InputSurfaceElement>,
    actions: Map<String, InputAction>,
    clicks: Map<String, InputAction>,
    id: String,
    newId: String = newInputId(),
): ElementCopy? {
    val source = elements.firstOrNull { it.id == id } ?: return null
    val gap = 0.02f
    val right = source.x + source.width + gap
    val x = if (right + source.width <= 1f) right else (source.x - source.width - gap).coerceAtLeast(0f)
    val copy = source.copy(id = newId, x = x, y = source.y.coerceIn(0f, (1f - source.height).coerceAtLeast(0f)))
    return ElementCopy(
        elements + copy,
        actions[id]?.let { actions + (newId to it) } ?: actions,
        clicks[id]?.let { clicks + (newId to it) } ?: clicks,
        newId,
    )
}
