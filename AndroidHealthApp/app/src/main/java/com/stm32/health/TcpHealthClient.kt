package com.stm32.health

import android.os.Handler
import java.io.InputStream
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

        /** 原始 TCP 字节分片；二进制帧、粘包/半包和 JSON 拆行由上层解码器处理。 */
        fun onRawBytes(data: ByteArray, length: Int)
    }

    private val executor = Executors.newSingleThreadExecutor()

    /**
     * 读循环长期占用 [executor]，而 Android 又禁止在主线程进行 Socket 写操作。
     * 因此所有发送都放到这个单线程写队列中，既避免 NetworkOnMainThreadException，
     * 也保证多帧按调用顺序写入。
     */
    private val writerExecutor = Executors.newSingleThreadExecutor()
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

    /**
     * 将数据放入后台写队列。
     *
     * @param onComplete 写入完成回调；回调在写线程执行，调用方不得直接更新 UI。
     * @return 数据是否成功入队；注意入队成功不代表底层 write/flush 已完成。
     */
    fun sendBytes(
        data: ByteArray,
        onComplete: ((success: Boolean, errorMessage: String?) -> Unit)? = null
    ): Boolean {
        val output = outputStream
        if (output == null) {
            onComplete?.invoke(false, "Socket 输出流未就绪（连接可能已断开）")
            return false
        }

        val session = sessionId.get()

        return try {
            writerExecutor.execute {
                try {
                    output.write(data)
                    output.flush()
                    onComplete?.invoke(true, null)
                } catch (error: Exception) {
                    val message = connectionErrorMessage(error)

                    /* 旧会话关闭引发的写异常不需要覆盖当前连接状态。 */
                    if (isCurrent(session)) {
                        outputStream = null
                        postState(session, State.ERROR, "发送失败：$message")
                    }

                    onComplete?.invoke(false, message)
                }
            }
            true
        } catch (error: java.util.concurrent.RejectedExecutionException) {
            onComplete?.invoke(false, "发送队列已关闭：${error.message.orEmpty()}")
            false
        }
    }

    fun sendText(
        text: String,
        onComplete: ((success: Boolean, errorMessage: String?) -> Unit)? = null
    ): Boolean {
        return sendBytes(text.toByteArray(Charsets.UTF_8), onComplete)
    }

    fun shutdown() {
        disconnect(notify = false)
        executor.shutdownNow()
        writerExecutor.shutdownNow()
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
            socket.tcpNoDelay = true
            if (!isCurrent(id)) return

            outputStream = socket.getOutputStream()
            postState(id, State.CONNECTED, "已连接 $host:$port")

            val input: InputStream = socket.getInputStream()
            val buffer = ByteArray(2048)

            // TCP 是字节流。这里只透传分片，由 StreamFrameDecoder 处理帧边界。
            while (isCurrent(id)) {
                val count = input.read(buffer)
                if (count < 0) break
                if (count == 0) continue

                val chunk = buffer.copyOf(count)
                handler.post {
                    if (isCurrent(id)) listener.onRawBytes(chunk, count)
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
        is ConnectException -> "无法连接，请确认 ESP8266 已连上热点并开启 TCP Server"
        is SocketException -> "网络连接中断，请检查手机热点"
        else -> "连接失败：${error.message ?: error.javaClass.simpleName}"
    }
}
