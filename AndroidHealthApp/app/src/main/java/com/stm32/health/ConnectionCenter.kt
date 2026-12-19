package com.stm32.health

import android.os.Handler
import android.os.Looper
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.CopyOnWriteArrayList

/**
 * 主界面和网络调试页共享同一条 TCP 连接。
 *
 * 所有状态和回调都通过 [mainHandler] 切回主线程；界面只需注册 [Observer]。
 * TCP 是字节流，因此在这里统一按 '\n' / "\r\n" 拆行，再分发给 Dashboard 解析。
 */
object ConnectionCenter {

    interface Observer {
        fun onConnectionState(state: TcpHealthClient.State, detail: String) {}
        fun onHealthData(data: HealthData, rawLine: String) {}
        fun onInvalidLine(line: String, message: String) {}
        fun onHistoryEntry(entry: String) {}
    }

    private const val MAX_HISTORY_ENTRIES = 400
    private const val MAX_LINE_BUFFER_CHARS = 2048

    private val mainHandler = Handler(Looper.getMainLooper())
    private val observers = CopyOnWriteArrayList<Observer>()
    private val timeFormat = SimpleDateFormat("HH:mm:ss", Locale.getDefault())
    private val lineBuffer = StringBuilder()
    private val history = java.util.ArrayDeque<String>()

    private val client = TcpHealthClient(
        mainHandler,
        object : TcpHealthClient.Listener {
            override fun onStateChanged(state: TcpHealthClient.State, detail: String) {
                handleStateChanged(state, detail)
            }

            override fun onRawChunk(chunk: String) {
                handleRawChunk(chunk)
            }
        }
    )

    var state: TcpHealthClient.State = TcpHealthClient.State.DISCONNECTED
        private set

    var stateDetail: String = "未连接"
        private set

    var host: String = ""
        private set

    var port: Int = 8080
        private set

    var latestData: HealthData? = null
        private set

    var lastRawLine: String = ""
        private set

    var lastDataTimeMillis: Long = 0L
        private set

    var totalLines: Long = 0L
        private set

    var invalidLines: Long = 0L
        private set

    fun addObserver(observer: Observer) {
        if (observers.addIfAbsent(observer)) {
            observer.onConnectionState(state, stateDetail)
            latestData?.let { observer.onHealthData(it, lastRawLine) }
        }
    }

    fun removeObserver(observer: Observer) {
        observers.remove(observer)
    }

    fun historySnapshot(): List<String> = synchronized(history) {
        history.toList()
    }

    fun clearHistory() {
        synchronized(history) {
            history.clear()
        }
    }

    fun connect(host: String, port: Int) {
        this.host = host
        this.port = port
        lineBuffer.setLength(0)
        client.connect(host, port)
    }

    fun disconnect() {
        client.disconnect()
    }

    val isConnected: Boolean
        get() = client.isConnected

    /**
     * 发送一行 TCP 应用数据。
     * @param appendLineEnding 设备固件按 LF/CRLF 拆行，调试页默认追加 '\n'。
     */
    fun sendText(text: String, appendLineEnding: Boolean): Boolean {
        val trimmedForEnding = text.trimEnd('\r', '\n')
        val payload = if (appendLineEnding) {
            trimmedForEnding + "\n"
        } else {
            text
        }

        val sent = client.sendText(payload)
        val display = escapeForHistory(payload)
        if (sent) {
            appendHistory("→ $display")
        } else {
            appendHistory("× 发送失败：$display（连接不可用）")
        }
        return sent
    }

    private fun handleStateChanged(newState: TcpHealthClient.State, detail: String) {
        state = newState
        stateDetail = detail

        val marker = when (newState) {
            TcpHealthClient.State.CONNECTING -> "…"
            TcpHealthClient.State.CONNECTED -> "●"
            TcpHealthClient.State.DISCONNECTED -> "○"
            TcpHealthClient.State.ERROR -> "×"
        }
        appendHistory("$marker $detail")

        observers.forEach { it.onConnectionState(newState, detail) }
    }

    private fun handleRawChunk(chunk: String) {
        lineBuffer.append(chunk)

        while (true) {
            val newlineIndex = lineBuffer.indexOf('\n')
            if (newlineIndex >= 0) {
                var line = lineBuffer.substring(0, newlineIndex)
                lineBuffer.delete(0, newlineIndex + 1)

                if (line.endsWith('\r')) {
                    line = line.substring(0, line.length - 1)
                }

                if (line.isNotBlank()) {
                    processLine(line.trim())
                }
                continue
            }

            // 对端一直不发行结束符时，避免缓冲无限增长；按一段数据直接展示/解析。
            if (lineBuffer.length > MAX_LINE_BUFFER_CHARS) {
                val line = lineBuffer.substring(0, MAX_LINE_BUFFER_CHARS)
                lineBuffer.delete(0, MAX_LINE_BUFFER_CHARS)
                processLine(line.trim())
                continue
            }

            break
        }
    }

    private fun processLine(line: String) {
        totalLines++
        appendHistory("← ${escapeForHistory(line)}")

        try {
            val data = HealthDataParser.parse(line)
            latestData = data
            lastRawLine = line
            lastDataTimeMillis = System.currentTimeMillis()

            observers.forEach { it.onHealthData(data, line) }
        } catch (error: Exception) {
            invalidLines++
            val message = "JSON 解析失败：${error.message ?: error.javaClass.simpleName}"
            appendHistory("! $message")
            observers.forEach { it.onInvalidLine(line, message) }
        }
    }

    private fun appendHistory(text: String) {
        val entry = "${timeFormat.format(Date())}  $text"
        synchronized(history) {
            history.addLast(entry)
            while (history.size > MAX_HISTORY_ENTRIES) {
                history.removeFirst()
            }
        }
        observers.forEach { it.onHistoryEntry(entry) }
    }

    private fun escapeForHistory(text: String): String {
        return text
            .replace("\\", "\\\\")
            .replace("\r", "\\r")
            .replace("\n", "\\n")
            .replace("\t", "\\t")
    }
}
