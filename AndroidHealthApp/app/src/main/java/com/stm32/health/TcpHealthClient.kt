package com.stm32.health

import android.os.Handler
import java.io.InputStreamReader
import java.io.OutputStream
import java.net.ConnectException
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketException
import java.net.SocketTimeoutException
import java.net.UnknownHostException
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicLong

class TcpHealthClient(
    private val handler: Handler,
    private val listener: Listener
) {
    enum class State {
        DISCONNECTED,
        CONNECTING,
        CONNECTED,
        ERROR
    }

    interface Listener {
        fun onStateChanged(state: State, detail: String)

        /** 原始 TCP 分片；换行拆包和 JSON 解析交给 Web 层，便于热更新解析规则。 */
        fun onRawChunk(chunk: String)
    }

    private val executor = Executors.newSingleThreadExecutor()
    private val sessionId = AtomicLong(0)

    @Volatile
    private var activeSocket: Socket? = null

    @Volatile
    private var outputStream: OutputStream? = null

    val isConnected: Boolean
        get() = activeSocket?.isConnected == true && activeSocket?.isClosed == false

    fun connect(host: String, port: Int) {
        val id = beginNewSession()
        postState(id, State.CONNECTING, "正在连接 $host:$port")
        executor.execute { runSession(id, host, port) }
    }

    fun disconnect(notify: Boolean = true) {
        sessionId.incrementAndGet()
        closeActiveSocket()
        if (notify) {
            handler.post { listener.onStateChanged(State.DISCONNECTED, "连接已断开") }
        }
    }

    /** 由 WebView Bridge 线程调用；直接写 Socket，避免被阻塞的读循环线程卡住。 */
    fun sendText(text: String): Boolean {
        val output = outputStream ?: return false
        return try {
            output.write(text.toByteArray(Charsets.UTF_8))
            output.flush()
            true
        } catch (_: Exception) {
            false
        }
    }

    fun shutdown() {
        disconnect(notify = false)
        executor.shutdownNow()
        handler.removeCallbacksAndMessages(null)
    }

    private fun beginNewSession(): Long {
        val id = sessionId.incrementAndGet()
        closeActiveSocket()
        return id
    }

    private fun runSession(id: Long, host: String, port: Int) {
        var localSocket: Socket? = null
        try {
            val socket = Socket()
            localSocket = socket
            activeSocket = socket
            socket.connect(InetSocketAddress(host, port), 5000)
            if (!isCurrent(id)) return

            outputStream = socket.getOutputStream()
            postState(id, State.CONNECTED, "已连接 $host:$port")

            val reader = InputStreamReader(socket.getInputStream(), Charsets.UTF_8)
            val buffer = CharArray(2048)

            // TCP 是字节流。这里只透传分片，由网页按 \n 拆包并解析 JSON。
            while (isCurrent(id)) {
                val count = reader.read(buffer)
                if (count < 0) break
                if (count == 0) continue

                val chunk = String(buffer, 0, count)
                handler.post {
                    if (isCurrent(id)) listener.onRawChunk(chunk)
                }
            }

            if (isCurrent(id)) {
                postState(id, State.DISCONNECTED, "设备已断开连接")
            }
        } catch (error: Exception) {
            if (isCurrent(id)) {
                postState(id, State.ERROR, connectionErrorMessage(error))
            }
        } finally {
            outputStream = null
            try {
                localSocket?.close()
            } catch (_: Exception) {
            }
            if (activeSocket === localSocket) activeSocket = null
        }
    }

    private fun postState(id: Long, state: State, detail: String) {
        handler.post {
            if (isCurrent(id)) listener.onStateChanged(state, detail)
        }
    }

    private fun isCurrent(id: Long): Boolean = sessionId.get() == id

    private fun closeActiveSocket() {
        outputStream = null
        try {
            activeSocket?.close()
        } catch (_: Exception) {
        }
        activeSocket = null
    }

    private fun connectionErrorMessage(error: Exception): String = when (error) {
        is UnknownHostException -> "IP 地址或主机名无效"
        is SocketTimeoutException -> "连接超时，请检查 IP、端口和手机热点"
        is ConnectException -> "无法连接，请确认 ESP8266 已开启 TCP Server"
        is SocketException -> "网络连接中断，请检查手机热点"
        else -> "连接失败：${error.message ?: error.javaClass.simpleName}"
    }
}
