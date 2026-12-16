package com.droiddeck.launcher.input

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import com.droiddeck.launcher.R

/** The small round touchscreen on/off button of the session (switch "Touchscreen on/off button"); crossed out while the touchscreen is off. */
@SuppressLint("ViewConstructor")
class TouchToggleButton(context: Context, private val onTap: () -> Unit) : View(context) {
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = dp(1.5f) }
    private val box = RectF()
    private var pressed = false
    private var touchOff = false

    init {
        contentDescription = context.getString(R.string.input_command_touch_toggle)
        isClickable = true
        visibility = GONE
        layoutParams = FrameLayout.LayoutParams(dp(SIZE).toInt(), dp(SIZE).toInt(), Gravity.TOP or Gravity.END).apply {
            topMargin = dp(MARGIN).toInt()
            marginEnd = dp(MARGIN).toInt()
        }
    }

    private fun dp(value: Float) = value * resources.displayMetrics.density

    /** Shows or hides the button and draws it for the current touchscreen state. */
    fun update(shown: Boolean, off: Boolean) {
        touchOff = off
        visibility = if (shown) VISIBLE else GONE
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        val tint = ControllerPrefs.read(context).tint
        fill.color = Color.argb(190, (Color.red(tint) * 0.12f).toInt(), (Color.green(tint) * 0.12f).toInt(), (Color.blue(tint) * 0.12f).toInt())
        stroke.color = if (pressed) Color.argb(230, 255, 255, 255) else Color.argb(170, 255, 255, 255)
        val x = width / 2f
        val y = height / 2f
        canvas.drawCircle(x, y, dp(18f), fill)
        canvas.drawCircle(x, y, dp(18f), stroke)
        box.set(x - dp(6f), y - dp(9f), x + dp(6f), y + dp(9f))
        canvas.drawRoundRect(box, dp(2f), dp(2f), stroke)
        canvas.drawLine(x - dp(2f), y + dp(6f), x + dp(2f), y + dp(6f), stroke)
        if (touchOff) canvas.drawLine(x - dp(11f), y + dp(11f), x + dp(11f), y - dp(11f), stroke)
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> { pressed = true; invalidate() }
            MotionEvent.ACTION_UP -> {
                val inside = event.x in 0f..width.toFloat() && event.y in 0f..height.toFloat()
                pressed = false
                invalidate()
                if (inside) {
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                    performClick()
                }
            }
            MotionEvent.ACTION_CANCEL -> { pressed = false; invalidate() }
        }
        return true
    }

    override fun performClick(): Boolean {
        super.performClick()
        onTap()
        return true
    }

    private companion object {
        const val SIZE = 52f
        const val MARGIN = 6f
    }
}
