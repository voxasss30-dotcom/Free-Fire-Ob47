package com.the3rdbirthday.recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.RectF
import android.util.AttributeSet
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import kotlin.math.hypot
import kotlin.math.min

/**
 * Custom multi-touch virtual PSP controller mapped directly to SceCtrlData bitmasks
 * and analog stick axes (0..255, centered at 128).
 *
 * Supports:
 * - User-configurable scale (0.6x..1.5x) & opacity (0.15..1.0)
 * - Haptic feedback on button press
 * - Interactive drag-to-reposition edit mode saved to SharedPreferences
 */
class VirtualControlsOverlay @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null
) : View(context, attrs) {

    companion object {
        const val PSP_CTRL_SELECT = 0x000001
        const val PSP_CTRL_START = 0x000008
        const val PSP_CTRL_UP = 0x000010
        const val PSP_CTRL_RIGHT = 0x000020
        const val PSP_CTRL_DOWN = 0x000040
        const val PSP_CTRL_LEFT = 0x000080
        const val PSP_CTRL_LTRIGGER = 0x000100
        const val PSP_CTRL_RTRIGGER = 0x000200
        const val PSP_CTRL_TRIANGLE = 0x001000
        const val PSP_CTRL_CIRCLE = 0x002000
        const val PSP_CTRL_CROSS = 0x004000
        const val PSP_CTRL_SQUARE = 0x008000
    }

    private data class RectButton(
        val id: String,
        val groupId: String,
        val label: String,
        val bitmask: Int,
        val rect: RectF = RectF(),
        val isRound: Boolean = false
    )

    private val buttons = listOf(
        RectButton("L", ControlGroupId.L_TRIG, "L", PSP_CTRL_LTRIGGER),
        RectButton("R", ControlGroupId.R_TRIG, "R", PSP_CTRL_RTRIGGER),
        RectButton("SELECT", ControlGroupId.SELECT, "SELECT", PSP_CTRL_SELECT),
        RectButton("START", ControlGroupId.START, "START", PSP_CTRL_START),
        RectButton("TRI", ControlGroupId.FACE, "△", PSP_CTRL_TRIANGLE, isRound = true),
        RectButton("CIR", ControlGroupId.FACE, "○", PSP_CTRL_CIRCLE, isRound = true),
        RectButton("CRO", ControlGroupId.FACE, "✕", PSP_CTRL_CROSS, isRound = true),
        RectButton("SQU", ControlGroupId.FACE, "□", PSP_CTRL_SQUARE, isRound = true),
    )

    private val groupCenters = mutableMapOf(
        ControlGroupId.DPAD to ControlGroupPos(0.14f, 0.44f),
        ControlGroupId.ANALOG to ControlGroupPos(0.20f, 0.78f),
        ControlGroupId.FACE to ControlGroupPos(0.84f, 0.62f),
        ControlGroupId.L_TRIG to ControlGroupPos(0.11f, 0.12f),
        ControlGroupId.R_TRIG to ControlGroupPos(0.89f, 0.12f),
        ControlGroupId.SELECT to ControlGroupPos(0.43f, 0.89f),
        ControlGroupId.START to ControlGroupPos(0.57f, 0.89f)
    )

    private var viewW = 0
    private var viewH = 0
    private var unit = 0f

    private var controlScale = 1.0f
    private var controlOpacity = 0.75f
    private var hapticEnabled = true
    var editLayoutMode = false
        set(value) {
            field = value
            draggingGroupId = null
            if (value) {
                activeButtonsMask = 0
                analogPointerId = MotionEvent.INVALID_POINTER_ID
                analogLx = 128
                analogLy = 128
                NativeBridge.nativeUpdateControls(0, 128, 128)
            }
            invalidate()
        }

    private var draggingGroupId: String? = null
    private var dragOffsetX = 0f
    private var dragOffsetY = 0f

    private val dpadBounds = RectF()
    private var dpadCenterX = 0f
    private var dpadCenterY = 0f
    private var dpadRadius = 0f

    private var analogCenterX = 0f
    private var analogCenterY = 0f
    private var analogRadius = 0f
    private var analogKnobX = 0f
    private var analogKnobY = 0f
    private var analogPointerId = MotionEvent.INVALID_POINTER_ID

    private var activeButtonsMask = 0
    private var analogLx = 128
    private var analogLy = 128

    private val paintFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }
    private val paintFillPressed = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }
    private val paintStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 3f
    }
    private val paintEditBox = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 4f
        color = 0xFFF59E0B.toInt()
        pathEffect = DashPathEffect(floatArrayOf(12f, 8f), 0f)
    }
    private val paintText = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
    }
    private val paintKnob = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }

    var onControlsChanged: ((buttonsMask: Int, lx: Int, ly: Int) -> Unit)? = null
    var onLayoutChanged: ((Map<String, ControlGroupPos>) -> Unit)? = null

    init {
        isHapticFeedbackEnabled = true
        applyVisualPaints()
    }

    fun applySettings(scale: Float, opacity: Float, haptic: Boolean) {
        controlScale = scale.coerceIn(0.6f, 1.5f)
        controlOpacity = opacity.coerceIn(0.15f, 1.0f)
        hapticEnabled = haptic
        applyVisualPaints()
        recomputeGeometry()
        invalidate()
    }

    fun loadCustomPositions(positions: Map<String, ControlGroupPos>) {
        if (positions.isEmpty()) return
        for ((id, pos) in positions) {
            if (groupCenters.containsKey(id)) {
                groupCenters[id] = pos
            }
        }
        recomputeGeometry()
        invalidate()
    }

    fun resetDefaultPositions(): Map<String, ControlGroupPos> {
        groupCenters[ControlGroupId.DPAD] = ControlGroupPos(0.14f, 0.44f)
        groupCenters[ControlGroupId.ANALOG] = ControlGroupPos(0.20f, 0.78f)
        groupCenters[ControlGroupId.FACE] = ControlGroupPos(0.84f, 0.62f)
        groupCenters[ControlGroupId.L_TRIG] = ControlGroupPos(0.11f, 0.12f)
        groupCenters[ControlGroupId.R_TRIG] = ControlGroupPos(0.89f, 0.12f)
        groupCenters[ControlGroupId.SELECT] = ControlGroupPos(0.43f, 0.89f)
        groupCenters[ControlGroupId.START] = ControlGroupPos(0.57f, 0.89f)
        recomputeGeometry()
        invalidate()
        return groupCenters.toMap()
    }

    fun getPositionsSnapshot(): Map<String, ControlGroupPos> = groupCenters.toMap()

    private fun applyVisualPaints() {
        val alphaFill = (controlOpacity * 110f).toInt().coerceIn(20, 160)
        val alphaPressed = (controlOpacity * 215f).toInt().coerceIn(60, 240)
        val alphaStroke = (controlOpacity * 190f).toInt().coerceIn(40, 220)
        val alphaText = (controlOpacity * 255f).toInt().coerceIn(80, 255)
        paintFill.color = (alphaFill shl 24) or 0x1E293B
        paintFillPressed.color = (alphaPressed shl 24) or 0xE11D48
        paintStroke.color = (alphaStroke shl 24) or 0xCBD5E1
        paintText.color = (alphaText shl 24) or 0xF1F5F9
        paintKnob.color = (alphaStroke shl 24) or 0xF1F5F9
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        viewW = w
        viewH = h
        recomputeGeometry()
    }

    private fun recomputeGeometry() {
        if (viewW <= 0 || viewH <= 0) return
        val w = viewW.toFloat()
        val h = viewH.toFloat()
        unit = min(w, h) * 0.082f * controlScale

        // Shoulder triggers
        val trigW = unit * 2.35f
        val trigH = unit * 1.02f
        val lPos = groupCenters.getValue(ControlGroupId.L_TRIG)
        val rPos = groupCenters.getValue(ControlGroupId.R_TRIG)
        setCenteredRect(findBtn("L"), lPos.cxRatio * w, lPos.cyRatio * h, trigW, trigH)
        setCenteredRect(findBtn("R"), rPos.cxRatio * w, rPos.cyRatio * h, trigW, trigH)

        // D-Pad
        val dPos = groupCenters.getValue(ControlGroupId.DPAD)
        dpadRadius = unit * 1.52f
        dpadCenterX = dPos.cxRatio * w
        dpadCenterY = dPos.cyRatio * h
        dpadBounds.set(
            dpadCenterX - dpadRadius,
            dpadCenterY - dpadRadius,
            dpadCenterX + dpadRadius,
            dpadCenterY + dpadRadius
        )

        // Left Analog Stick
        val aPos = groupCenters.getValue(ControlGroupId.ANALOG)
        analogRadius = unit * 1.32f
        analogCenterX = aPos.cxRatio * w
        analogCenterY = aPos.cyRatio * h
        if (analogPointerId == MotionEvent.INVALID_POINTER_ID) {
            analogKnobX = analogCenterX
            analogKnobY = analogCenterY
        }

        // Face buttons diamond
        val fPos = groupCenters.getValue(ControlGroupId.FACE)
        val fcx = fPos.cxRatio * w
        val fcy = fPos.cyRatio * h
        val faceOffset = unit * 1.30f
        val faceRadius = unit * 0.65f
        setCircle(findBtn("TRI"), fcx, fcy - faceOffset, faceRadius)
        setCircle(findBtn("CRO"), fcx, fcy + faceOffset, faceRadius)
        setCircle(findBtn("SQU"), fcx - faceOffset, fcy, faceRadius)
        setCircle(findBtn("CIR"), fcx + faceOffset, fcy, faceRadius)

        // SELECT / START
        val sysW = unit * 1.65f
        val sysH = unit * 0.66f
        val selPos = groupCenters.getValue(ControlGroupId.SELECT)
        val staPos = groupCenters.getValue(ControlGroupId.START)
        setCenteredRect(findBtn("SELECT"), selPos.cxRatio * w, selPos.cyRatio * h, sysW, sysH)
        setCenteredRect(findBtn("START"), staPos.cxRatio * w, staPos.cyRatio * h, sysW, sysH)

        paintText.textSize = unit * 0.50f
    }

    private fun findBtn(id: String): RectButton = buttons.first { it.id == id }

    private fun setCenteredRect(btn: RectButton, cx: Float, cy: Float, width: Float, height: Float) {
        btn.rect.set(cx - width * 0.5f, cy - height * 0.5f, cx + width * 0.5f, cy + height * 0.5f)
    }

    private fun setCircle(btn: RectButton, cx: Float, cy: Float, r: Float) {
        btn.rect.set(cx - r, cy - r, cx + r, cy + r)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val density = resources.displayMetrics.density
        val corner = 12f * density

        // D-Pad cross (non-overlapping arms with clean center cap)
        val arm = dpadRadius * 0.34f
        val gap = dpadRadius * 0.04f
        drawDpadArm(canvas, dpadCenterX - arm, dpadBounds.top, dpadCenterX + arm, dpadCenterY - arm - gap, PSP_CTRL_UP, "▲")
        drawDpadArm(canvas, dpadCenterX - arm, dpadCenterY + arm + gap, dpadCenterX + arm, dpadBounds.bottom, PSP_CTRL_DOWN, "▼")
        drawDpadArm(canvas, dpadBounds.left, dpadCenterY - arm, dpadCenterX - arm - gap, dpadCenterY + arm, PSP_CTRL_LEFT, "◀")
        drawDpadArm(canvas, dpadCenterX + arm + gap, dpadCenterY - arm, dpadBounds.right, dpadCenterY + arm, PSP_CTRL_RIGHT, "▶")
        val centerR = arm * 0.85f
        canvas.drawCircle(dpadCenterX, dpadCenterY, centerR, paintFill)
        canvas.drawCircle(dpadCenterX, dpadCenterY, centerR, paintStroke)

        // Left Analog stick
        canvas.drawCircle(analogCenterX, analogCenterY, analogRadius, paintFill)
        canvas.drawCircle(analogCenterX, analogCenterY, analogRadius, paintStroke)
        canvas.drawCircle(analogKnobX, analogKnobY, analogRadius * 0.44f, paintKnob)

        // Buttons
        for (btn in buttons) {
            val pressed = (activeButtonsMask and btn.bitmask) != 0
            val fill = if (pressed) paintFillPressed else paintFill
            if (btn.isRound) {
                val cx = btn.rect.centerX()
                val cy = btn.rect.centerY()
                val r = btn.rect.width() * 0.5f
                canvas.drawCircle(cx, cy, r, fill)
                canvas.drawCircle(cx, cy, r, paintStroke)
            } else {
                canvas.drawRoundRect(btn.rect, corner, corner, fill)
                canvas.drawRoundRect(btn.rect, corner, corner, paintStroke)
            }
            val origSize = paintText.textSize
            if (btn.id == "SELECT" || btn.id == "START") {
                paintText.textSize = origSize * 0.55f
            }
            val textY = btn.rect.centerY() - (paintText.descent() + paintText.ascent()) * 0.5f
            canvas.drawText(btn.label, btn.rect.centerX(), textY, paintText)
            paintText.textSize = origSize
        }

        // Visual dashed guides while user drags controls in Edit Layout mode
        if (editLayoutMode) {
            val pad = 10f
            canvas.drawRoundRect(dpadBounds.left - pad, dpadBounds.top - pad, dpadBounds.right + pad, dpadBounds.bottom + pad, 14f, 14f, paintEditBox)
            canvas.drawCircle(analogCenterX, analogCenterY, analogRadius + pad, paintEditBox)
            val facePos = groupCenters.getValue(ControlGroupId.FACE)
            val faceBox = unit * 1.95f + pad
            canvas.drawRoundRect(
                facePos.cxRatio * viewW - faceBox,
                facePos.cyRatio * viewH - faceBox,
                facePos.cxRatio * viewW + faceBox,
                facePos.cyRatio * viewH + faceBox,
                14f, 14f, paintEditBox
            )
            for (btnId in listOf("L", "R", "SELECT", "START")) {
                val r = findBtn(btnId).rect
                canvas.drawRoundRect(r.left - pad, r.top - pad, r.right + pad, r.bottom + pad, 12f, 12f, paintEditBox)
            }
        }
    }

    private fun drawDpadArm(
        canvas: Canvas,
        left: Float,
        top: Float,
        right: Float,
        bottom: Float,
        bitmask: Int,
        glyph: String
    ) {
        val r = RectF(left, top, right, bottom)
        val pressed = (activeButtonsMask and bitmask) != 0
        canvas.drawRoundRect(r, 10f, 10f, if (pressed) paintFillPressed else paintFill)
        canvas.drawRoundRect(r, 10f, 10f, paintStroke)
        val orig = paintText.textSize
        paintText.textSize = orig * 0.6f
        val ty = r.centerY() - (paintText.descent() + paintText.ascent()) * 0.5f
        canvas.drawText(glyph, r.centerX(), ty, paintText)
        paintText.textSize = orig
    }

    private fun hitTestGroup(x: Float, y: Float): String? {
        if (hypot(x - analogCenterX, y - analogCenterY) <= analogRadius * 1.25f) {
            return ControlGroupId.ANALOG
        }
        if (hypot(x - dpadCenterX, y - dpadCenterY) <= dpadRadius * 1.18f) {
            return ControlGroupId.DPAD
        }
        val fPos = groupCenters.getValue(ControlGroupId.FACE)
        if (hypot(x - fPos.cxRatio * viewW, y - fPos.cyRatio * viewH) <= unit * 2.0f) {
            return ControlGroupId.FACE
        }
        for (btn in buttons) {
            if (btn.groupId == ControlGroupId.FACE) continue
            val pad = 18f
            if (x >= btn.rect.left - pad && x <= btn.rect.right + pad &&
                y >= btn.rect.top - pad && y <= btn.rect.bottom + pad
            ) {
                return btn.groupId
            }
        }
        return null
    }

    private fun handleEditTouch(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val hit = hitTestGroup(event.x, event.y) ?: return true
                draggingGroupId = hit
                val cur = groupCenters.getValue(hit)
                dragOffsetX = cur.cxRatio * viewW - event.x
                dragOffsetY = cur.cyRatio * viewH - event.y
                if (hapticEnabled) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
            }
            MotionEvent.ACTION_MOVE -> {
                val id = draggingGroupId ?: return true
                if (viewW <= 0 || viewH <= 0) return true
                val nx = ((event.x + dragOffsetX) / viewW.toFloat()).coerceIn(0.06f, 0.94f)
                val ny = ((event.y + dragOffsetY) / viewH.toFloat()).coerceIn(0.08f, 0.92f)
                groupCenters[id] = ControlGroupPos(nx, ny)
                recomputeGeometry()
                invalidate()
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (draggingGroupId != null) {
                    draggingGroupId = null
                    onLayoutChanged?.invoke(groupCenters.toMap())
                }
            }
        }
        return true
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (editLayoutMode) {
            return handleEditTouch(event)
        }

        val action = event.actionMasked
        val pointerIndex = event.actionIndex
        val pointerId = event.getPointerId(pointerIndex)

        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            val x = event.getX(pointerIndex)
            val y = event.getY(pointerIndex)
            if (analogPointerId == MotionEvent.INVALID_POINTER_ID &&
                hypot(x - analogCenterX, y - analogCenterY) <= analogRadius * 1.35f
            ) {
                analogPointerId = pointerId
                if (hapticEnabled) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
            }
        }

        if (action == MotionEvent.ACTION_UP ||
            action == MotionEvent.ACTION_CANCEL ||
            (action == MotionEvent.ACTION_POINTER_UP && pointerId == analogPointerId)
        ) {
            if (action != MotionEvent.ACTION_POINTER_UP || pointerId == analogPointerId) {
                analogPointerId = MotionEvent.INVALID_POINTER_ID
                analogKnobX = analogCenterX
                analogKnobY = analogCenterY
                analogLx = 128
                analogLy = 128
            }
        }

        var mask = 0
        val upId = if (action == MotionEvent.ACTION_POINTER_UP) pointerId else MotionEvent.INVALID_POINTER_ID

        if (action != MotionEvent.ACTION_UP && action != MotionEvent.ACTION_CANCEL) {
            for (i in 0 until event.pointerCount) {
                val id = event.getPointerId(i)
                if (id == upId) continue
                val x = event.getX(i)
                val y = event.getY(i)

                if (id == analogPointerId) {
                    val dx = x - analogCenterX
                    val dy = y - analogCenterY
                    val dist = hypot(dx, dy)
                    val maxDist = analogRadius
                    val clamped = min(dist, maxDist)
                    val nx = if (dist > 0.001f) (dx / dist) * (clamped / maxDist) else 0f
                    val ny = if (dist > 0.001f) (dy / dist) * (clamped / maxDist) else 0f
                    analogKnobX = analogCenterX + nx * maxDist
                    analogKnobY = analogCenterY + ny * maxDist
                    analogLx = ((nx * 0.5f + 0.5f) * 255f).toInt().coerceIn(0, 255)
                    analogLy = ((ny * 0.5f + 0.5f) * 255f).toInt().coerceIn(0, 255)
                    continue
                }

                var hitButton = false
                for (btn in buttons) {
                    val pad = if (btn.isRound) 16f else 10f
                    if (x >= btn.rect.left - pad && x <= btn.rect.right + pad &&
                        y >= btn.rect.top - pad && y <= btn.rect.bottom + pad
                    ) {
                        mask = mask or btn.bitmask
                        hitButton = true
                    }
                }
                if (hitButton) continue

                val dx = x - dpadCenterX
                val dy = y - dpadCenterY
                val dist = hypot(dx, dy)
                if (dist <= dpadRadius * 1.25f && dist >= dpadRadius * 0.16f) {
                    val nx = dx / dist
                    val ny = dy / dist
                    if (nx < -0.38f) mask = mask or PSP_CTRL_LEFT
                    if (nx > 0.38f) mask = mask or PSP_CTRL_RIGHT
                    if (ny < -0.38f) mask = mask or PSP_CTRL_UP
                    if (ny > 0.38f) mask = mask or PSP_CTRL_DOWN
                }
            }
        }

        val newlyPressed = mask and activeButtonsMask.inv()
        if (newlyPressed != 0 && hapticEnabled) {
            performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
        }

        if (mask != activeButtonsMask || action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            activeButtonsMask = mask
            onControlsChanged?.invoke(activeButtonsMask, analogLx, analogLy)
            NativeBridge.nativeUpdateControls(activeButtonsMask, analogLx, analogLy)
            invalidate()
        }
        return true
    }
}
