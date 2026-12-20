package com.stm32.health

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Shader
import android.util.AttributeSet
import android.view.View
import kotlin.math.abs
import kotlin.math.max

/**
 * 与 STM32 仪表盘类似的滚动 PPG 波形控件。
 *
 * 内部使用固定长度环形缓冲；新样本从右侧进入，满窗后整体滚动。
 * 纵轴按当前窗口峰值自适应，并保留最小量程，避免静止噪声被放大成大幅波动。
 */
class WaveformView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyleAttr: Int = 0
) : View(context, attrs, defStyleAttr) {

    private val capacity = 240
    private val samples = DoubleArray(capacity)
    private var head = 0
    private var count = 0

    private val gridPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#244452")
        strokeWidth = dp(1f)
    }

    private val centerLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#356170")
        strokeWidth = dp(1.2f)
    }

    private val wavePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#37E0C2")
        style = Paint.Style.STROKE
        strokeWidth = dp(2.2f)
        strokeJoin = Paint.Join.ROUND
        strokeCap = Paint.Cap.ROUND
    }

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
    }

    private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#8FB2BD")
        textSize = sp(10f)
    }

    private val valuePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#D8F8F1")
        textSize = sp(11f)
        isFakeBoldText = true
    }

    private val path = Path()
    private val fillPath = Path()
    private var peakScale = 50.0
    private var channel = 0
    private var sampleRate = 0

    fun clearWaveform() {
        samples.fill(0.0)
        head = 0
        count = 0
        peakScale = 50.0
        invalidate()
    }

    fun setStreamInfo(channel: Int, sampleRateHz: Int) {
        this.channel = channel
        this.sampleRate = sampleRateHz
        invalidate()
    }

    fun addSamples(values: DoubleArray) {
        if (values.isEmpty()) return

        for (value in values) {
            samples[head] = value
            head = (head + 1) % capacity
            if (count < capacity) count++
        }

        // 缓慢释放量程，避免某一个尖峰让后续波形长期贴近中线。
        val currentPeak = currentPeakAbs()
        peakScale = when {
            currentPeak > peakScale -> currentPeak
            else -> max(MIN_SCALE, peakScale * 0.985)
        }

        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)

        val left = paddingLeft.toFloat()
        val right = width - paddingRight.toFloat()
        val top = paddingTop.toFloat()
        val bottom = height - paddingBottom.toFloat()
        val plotWidth = right - left
        val plotHeight = bottom - top
        val midY = top + plotHeight / 2f

        // 横向网格 + 中线
        val horizontalLines = 4
        for (i in 0..horizontalLines) {
            val y = top + plotHeight * i / horizontalLines
            canvas.drawLine(left, y, right, y, if (i == horizontalLines / 2) centerLinePaint else gridPaint)
        }

        // 纵向网格
        val verticalLines = 8
        for (i in 0..verticalLines) {
            val x = left + plotWidth * i / verticalLines
            canvas.drawLine(x, top, x, bottom, gridPaint)
        }

        drawLabels(canvas, left, top, right)

        if (count < 2) {
            labelPaint.textSize = sp(12f)
            canvas.drawText(
                "等待波形数据（TYPE=0x12）",
                left + dp(12f),
                midY - dp(8f),
                labelPaint
            )
            canvas.drawLine(left, midY, right, midY, centerLinePaint)
            return
        }

        val stepX = plotWidth / (capacity - 1).toFloat()
        val visible = count
        val startIndex = if (count < capacity) 0 else head
        val firstX = right - (visible - 1) * stepX

        path.reset()
        fillPath.reset()

        for (i in 0 until visible) {
            val ringIndex = (startIndex + i) % capacity
            val value = samples[ringIndex]
            val normalized = (value / peakScale).coerceIn(-1.15, 1.15)
            val y = (midY - normalized * plotHeight * 0.42).toFloat()
            val x = firstX + i * stepX

            if (i == 0) {
                path.moveTo(x, y)
                fillPath.moveTo(x, midY)
                fillPath.lineTo(x, y)
            } else {
                path.lineTo(x, y)
                fillPath.lineTo(x, y)
            }
        }

        fillPath.lineTo(firstX + (visible - 1) * stepX, midY)
        fillPath.close()

        if (fillPaint.shader == null) {
            fillPaint.shader = LinearGradient(
                0f, top, 0f, bottom,
                Color.parseColor("#2637E0C2"),
                Color.parseColor("#0037E0C2"),
                Shader.TileMode.CLAMP
            )
        }

        canvas.drawPath(fillPath, fillPaint)
        canvas.drawPath(path, wavePaint)
    }

    private fun drawLabels(canvas: Canvas, left: Float, top: Float, right: Float) {
        val channelName = when (channel) {
            1 -> "RED"
            else -> "IR / PPG"
        }
        val title = if (sampleRate > 0) {
            "$channelName · ${sampleRate} Hz"
        } else {
            channelName
        }
        canvas.drawText(title, left + dp(10f), top + dp(16f), valuePaint)

        val scaleText = "±${peakScale.toInt()}"
        val textWidth = labelPaint.measureText(scaleText)
        canvas.drawText(scaleText, right - textWidth - dp(10f), top + dp(16f), labelPaint)
    }

    private fun currentPeakAbs(): Double {
        var peak = 0.0
        for (i in 0 until count) {
            val index = (if (count < capacity) i else (head + i) % capacity)
            peak = max(peak, abs(samples[index]))
        }
        return max(peak, MIN_SCALE)
    }

    private fun dp(value: Float): Float =
        value * resources.displayMetrics.density

    private fun sp(value: Float): Float =
        value * resources.displayMetrics.scaledDensity

    private companion object {
        const val MIN_SCALE = 40.0
    }
}
