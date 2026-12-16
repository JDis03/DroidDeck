package com.droiddeck.launcher.input

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** Duplicate on the input surface editor (ledger 336): same look, same actions, a new id, placed beside the original. */
class InputElementCopyTest {
    private val button = InputSurfaceElement(InputControl.A, x = .10f, y = .40f, width = .08f, height = .08f, id = "b1", name = "Jump", opacity = .6f, toggle = true)
    private val keys = InputAction.Keys(listOf(62))
    private val click = InputAction.MouseButton(1)

    @Test fun theCopyKeepsTheLookAndBothActionsUnderANewId() {
        val c = duplicateElement(listOf(button), mapOf("b1" to keys), mapOf("b1" to click), "b1", newId = "b2")!!
        assertEquals("b2", c.id)
        assertEquals(2, c.elements.size)
        val copy = c.elements.single { it.id == "b2" }
        assertEquals(button.copy(id = "b2", x = copy.x), copy)
        assertEquals(keys, c.actions["b2"]); assertEquals(click, c.clicks["b2"])
        assertEquals(keys, c.actions["b1"]); assertEquals(click, c.clicks["b1"])
    }

    @Test fun theCopySitsBesideTheOriginalAndStaysOnTheSurface() {
        val c = duplicateElement(listOf(button), emptyMap(), emptyMap(), "b1", newId = "b2")!!
        assertEquals(.20f, c.elements.single { it.id == "b2" }.x, 1e-4f)
        val atEdge = button.copy(x = .90f)
        val e = duplicateElement(listOf(atEdge), emptyMap(), emptyMap(), "b1", newId = "b2")!!.elements.single { it.id == "b2" }
        assertTrue(e.x >= 0f && e.x + e.width <= 1f)
        assertEquals(.80f, e.x, 1e-4f)
    }

    @Test fun aControlWithoutActionsCopiesWithoutInventingOnesAndAnUnknownIdChangesNothing() {
        val c = duplicateElement(listOf(button), emptyMap(), emptyMap(), "b1", newId = "b2")!!
        assertTrue(c.actions.isEmpty() && c.clicks.isEmpty())
        assertNull(duplicateElement(listOf(button), emptyMap(), emptyMap(), "nope"))
    }
}
