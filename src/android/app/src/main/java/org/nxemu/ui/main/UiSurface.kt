package org.nxemu.ui.main

import android.annotation.SuppressLint
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.ViewConfiguration
import kotlin.math.abs

/**
 * Shows a native screen in a surface and sends it the touches.
 *
 * @param everyFingerTaps a second finger ends the first one's touch and starts its own, as fast typing needs;
 * otherwise only the first finger counts.
 * @param onLongPress called with the position of a long press, which is then no longer a touch of the screen.
 */
@SuppressLint("ClickableViewAccessibility")
class UiSurface(
    private val view: SurfaceView,
    private val screen: Long,
    private val everyFingerTaps: Boolean = false,
    private val onLongPress: ((Float, Float) -> Unit)? = null,
) : SurfaceHolder.Callback {
    private var pointer = MotionEvent.INVALID_POINTER_ID
    private var downX = 0f
    private var downY = 0f
    private var longPressed = false
    private val longPress = Runnable {
        longPressed = true
        NativeUi.touch(screen, NativeUi.TOUCH_CANCEL, downX, downY)
        view.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
        onLongPress?.invoke(downX, downY)
    }

    init {
        view.holder.addCallback(this)
        view.setOnTouchListener { _, event ->
            forwardTouch(event)
            true
        }
    }

    fun release() = view.removeCallbacks(longPress)

    override fun surfaceCreated(holder: SurfaceHolder) = Unit

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        NativeUi.setSurface(screen, holder.surface, width, height)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        NativeUi.setSurface(screen, null, 0, 0)
    }

    private fun forwardTouch(event: MotionEvent) {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> touchDown(event)
            MotionEvent.ACTION_POINTER_DOWN -> {
                if (everyFingerTaps) {
                    val previous = event.findPointerIndex(pointer)
                    if (previous >= 0) {
                        touchEnd(NativeUi.TOUCH_UP, event, previous)
                    }
                    touchDown(event)
                }
            }
            MotionEvent.ACTION_MOVE -> {
                val index = event.findPointerIndex(pointer)
                if (index >= 0 && !longPressed) {
                    val slop = ViewConfiguration.get(view.context).scaledTouchSlop
                    if (abs(event.getX(index) - downX) > slop || abs(event.getY(index) - downY) > slop) {
                        view.removeCallbacks(longPress)
                    }
                    NativeUi.touch(screen, NativeUi.TOUCH_MOVE, event.getX(index), event.getY(index))
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                if (event.getPointerId(event.actionIndex) == pointer) {
                    touchEnd(NativeUi.TOUCH_UP, event, event.actionIndex)
                }
            }
            MotionEvent.ACTION_CANCEL -> touchEnd(NativeUi.TOUCH_CANCEL, event, 0)
        }
    }

    private fun touchDown(event: MotionEvent) {
        val index = event.actionIndex
        pointer = event.getPointerId(index)
        downX = event.getX(index)
        downY = event.getY(index)
        longPressed = false
        if (onLongPress != null) {
            view.postDelayed(longPress, ViewConfiguration.getLongPressTimeout().toLong())
        }
        NativeUi.touch(screen, NativeUi.TOUCH_DOWN, downX, downY)
    }

    private fun touchEnd(action: Int, event: MotionEvent, index: Int) {
        view.removeCallbacks(longPress)
        if (!longPressed) {
            NativeUi.touch(screen, action, event.getX(index), event.getY(index))
        }
        pointer = MotionEvent.INVALID_POINTER_ID
    }
}
