package com.stm32.health

import android.os.Handler
import android.os.Looper
import org.json.JSONObject
import java.net.Inet4Address
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.Socket
import java.net.SocketTimeoutException
import java.text.SimpleDateFormat
import java.util.Collections
import java.util.Date
import java.util.Locale
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.ExecutorCompletionService
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicLong

/**
 * 主界面和网络调试页共享同一条 TCP 连接。
 *
 * 接收端同时兼容：
 *  1. AA 55 开头的二进制协议帧（见 [HealthProtocol]）；
 *  2. 以 '\n' 结束的旧版 JSON 文本行。
 *
 * 手机系统通常不向普通应用开放热点客户端列表，因此“自动发现”采用：
 * 枚举本机热点/局域网 IPv4 网段 -> 并发连接 8080 -> 协议握手/JSON 识别。
 */
object ConnectionCenter {

    interface Observer {
        fun onConnectionState(state: TcpHealthClient.State, detail: String) {}
        fun onHealthData(data: HealthData, summary: String) {}
        fun onWaveform(data: WaveformData) {}
        fun onInvalidData(summary: String, message: String) {}
        fun onHistoryEntry(entry: String) {}
        fun onWifiProvisionEvent(event: WifiProvisionEvent) {}
        fun onTimeSyncEvent(event: TimeSyncEvent) {}
    }

    /** 时间同步命令的 ACK 结果。 */
    data class TimeSyncEvent(
        val success: Boolean,
        val code: Int,
        val message: String,
        val sequence: Int? = null,
        val cityLabel: String? = null
    )

    /** WiFi 配网请求发出后，设备通过 ACK(0x7F) 或 WIFI_STATUS(0x22) 回传的阶段事件。 */
    data class WifiProvisionEvent(
        val phase: Phase,
        val message: String,
        val code: Int = 0,
        val sequence: Int? = null,
        val ipv4: String? = null
    ) {
        enum class Phase {
            ACCEPTED,
            CONNECTING,
            SUCCESS,
            FAILED,
            LINK_CLOSED
        }
    }

    private const val MAX_HISTORY_ENTRIES = 400
    private const val DISCOVERY_CONNECT_TIMEOUT_MS = 700
    private const val DISCOVERY_PROBE_TIMEOUT_MS = 2200L
    private const val DISCOVERY_TOTAL_TIMEOUT_MS = 9000L
    private const val DISCOVERY_PARALLELISM = 64
    private const val MAX_SCAN_SUBNETS = 3
    private const val DEFAULT_DISCOVERY_PORT = 8080

    private val APP_HELLO_PAYLOAD = "ANDROID_HEALTH_APP".toByteArray(Charsets.US_ASCII)
    private val FALLBACK_PREFIXES = listOf("192.168.43", "192.168.137")

    private val mainHandler = Handler(Looper.getMainLooper())
    private val observers = CopyOnWriteArrayList<Observer>()
    private val timeFormat = SimpleDateFormat("HH:mm:ss", Locale.getDefault())
    private val decoder = StreamFrameDecoder()
    private val history = java.util.ArrayDeque<String>()

    private val discoveryExecutor = Executors.newSingleThreadExecutor()

    private val discoveryToken = AtomicLong(0)

    @Volatile
    private var discoveryPool: ExecutorService? = null

    @Volatile
    private var activeProbeSockets: CopyOnWriteArrayList<Socket>? = null

    private var txSequence = 0

    @Volatile
    private var wifiProvisionActive = false

    @Volatile
    private var pendingWifiProvisionSeq: Int? = null

    @Volatile
    private var pendingTimeSyncSeq: Int? = null

    @Volatile
    private var pendingTimeZoneLabel: String? = null

    private val client = TcpHealthClient(
        mainHandler,
        object : TcpHealthClient.Listener {
            override fun onStateChanged(state: TcpHealthClient.State, detail: String) {
                handleStateChanged(state, detail)
            }

            override fun onRawBytes(data: ByteArray, length: Int) {
                handleRawBytes(data, length)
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

    var totalMessages: Long = 0L
        private set

    var invalidMessages: Long = 0L
        private set

    var lastFrameType: String = "尚无二进制帧"
        private set

    var lastFrameSequence: Int? = null
        private set

    var waveformFrames: Long = 0L
        private set

    var waveformSamples: Long = 0L
        private set

    var lastWaveRateHz: Int = 0
        private set

    var lastWaveChannel: Int = -1
        private set

    var deviceName: String? = null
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
        cancelDiscovery()

        this.host = host
        this.port = port
        decoder.reset()
        client.connect(host, port)
    }

    fun disconnect() {
        cancelDiscovery()
        client.disconnect()
    }

    val isConnected: Boolean
        get() = client.isConnected

    /**
     * 扫描手机当前热点/局域网的 /24 网段，通过合法协议帧或健康 JSON 识别设备。
     * 扫描期间界面状态复用 CONNECTING。
     */
    fun autoDiscoverAndConnect(port: Int = DEFAULT_DISCOVERY_PORT) {
        if (client.isConnected) return

        cancelDiscovery()
        val token = discoveryToken.incrementAndGet()
        this.port = port
        decoder.reset()

        val networks = currentSubnetPrefixes()
        val targetCount = networks.sumOf { it.addresses.size }

        publishState(
            TcpHealthClient.State.CONNECTING,
            "正在扫描热点网段（${networks.joinToString { it.prefix + ".x" }}，$targetCount 个地址）"
        )
        appendHistory("… 开始协议发现，端口 $port；请确认 ESP8266 已加入手机热点")

        discoveryExecutor.execute {
            runDiscovery(token, networks, port)
        }
    }

    /**
     * 发送一行 TCP 文本。
     * @param appendLineEnding 旧固件按 LF/CRLF 拆行，调试页可追加 '\n'。
     */
    fun sendText(text: String, appendLineEnding: Boolean): Boolean {
        val trimmedForEnding = text.trimEnd('\r', '\n')
        val payload = if (appendLineEnding) {
            trimmedForEnding + "\n"
        } else {
            text
        }

        val display = escapeForHistory(payload)
        val queued = client.sendText(payload) { success, errorMessage ->
            if (!success) {
                mainHandler.post {
                    appendHistory("× 文本写入失败：$display（$errorMessage）")
                }
            }
        }

        return if (queued) {
            appendHistory("→ TXT $display")
            true
        } else {
            appendHistory("× 文本发送失败：$display（输出流未就绪）")
            false
        }
    }

    /** 发送一帧二进制协议数据，并在调试记录中显示 HEX。 */
    fun sendFrame(type: Int, payload: ByteArray = ByteArray(0)): Boolean {
        val seq = nextSequence()
        val frame = HealthProtocol.encode(type, seq, payload)
        val hex = HealthProtocol.toHex(frame)
        val summary = HealthProtocol.summarize(
            ProtocolFrame(HealthProtocol.VERSION, type, seq, payload)
        )

        val queued = client.sendBytes(frame) { success, errorMessage ->
            if (!success) {
                mainHandler.post {
                    appendHistory("× [BIN #$seq] 写入失败：$summary（$errorMessage）")
                }
            }
        }

        return if (queued) {
            appendHistory("→ [BIN #$seq] $summary | $hex")
            true
        } else {
            appendHistory("× 二进制帧发送失败：$summary（输出流未就绪）")
            false
        }
    }

    fun sendPing(): Boolean = sendFrame(HealthProtocol.TYPE_PING)

    /**
     * 发送 COMMAND/SET_TIME 校时命令。
     * 时区偏移由手机系统时区数据库计算，纽约/伦敦等地区可自动包含夏令时。
     * @return 帧序号；未连接或写入队列失败时返回 null。
     */
    fun sendTimeSync(timeZoneId: String, cityLabel: String): Int? {
        if (!client.isConnected) {
            appendHistory("× 时间同步失败：TCP 尚未连接到设备")
            dispatchTimeSyncEvent(
                TimeSyncEvent(false, -1, "TCP 尚未连接", cityLabel = cityLabel)
            )
            return null
        }

        val nowMillis = System.currentTimeMillis()
        val timeZone = java.util.TimeZone.getTimeZone(timeZoneId)
        val offsetMinutes = timeZone.getOffset(nowMillis) / 60_000
        val epochSeconds = nowMillis / 1000L
        val payload = HealthProtocol.encodeSetTimePayload(offsetMinutes, epochSeconds)

        val seq = nextSequence()
        val frame = HealthProtocol.encode(HealthProtocol.TYPE_COMMAND, seq, payload)

        pendingTimeSyncSeq = seq
        pendingTimeZoneLabel = cityLabel

        val queued = client.sendBytes(frame) { success, errorMessage ->
            if (!success) {
                if (pendingTimeSyncSeq == seq) {
                    pendingTimeSyncSeq = null
                    pendingTimeZoneLabel = null
                }
                appendHistory("× TIME_SYNC 写入失败：$errorMessage")
                dispatchTimeSyncEvent(
                    TimeSyncEvent(
                        false, -2,
                        "写入失败：${errorMessage ?: "未知错误"}",
                        seq, cityLabel
                    )
                )
            }
        }

        return if (queued) {
            val offsetText = formatOffsetMinutes(offsetMinutes)
            appendHistory(
                "→ [BIN #$seq] COMMAND SET_TIME $cityLabel ($offsetText), " +
                    "epoch=$epochSeconds, ${payload.size}B"
            )
            seq
        } else {
            pendingTimeSyncSeq = null
            pendingTimeZoneLabel = null
            appendHistory("× 时间同步失败：输出流未就绪")
            dispatchTimeSyncEvent(
                TimeSyncEvent(false, -2, "输出流未就绪", seq, cityLabel)
            )
            null
        }
    }

    private fun formatOffsetMinutes(minutes: Int): String {
        val sign = if (minutes < 0) '-' else '+'
        val abs = kotlin.math.abs(minutes)
        val hours = abs / 60
        val remain = abs % 60
        return "UTC$sign$hours" + if (remain != 0) ":${"%02d".format(remain)}" else ""
    }

    private fun dispatchTimeSyncEvent(event: TimeSyncEvent) {
        mainHandler.post {
            observers.forEach { it.onTimeSyncEvent(event) }
        }
    }

    /**
     * 通过当前 TCP 连接发送 WiFi 凭据帧 TYPE=0x21。
     *
     * 负载格式见 [HealthProtocol.encodeWifiProvisionPayload]。日志和历史记录只显示
     * SSID 与“已隐藏的密码”，避免密码以明文 HEX 残留在调试记录中。
     *
     * @return 已写入 Socket 的帧序号；参数非法、未连接或发送失败时返回 null。
     */
    fun sendWifiCredentials(ssid: String, password: String): Int? {
        val validationError = HealthProtocol.validateWifiCredentials(ssid, password)
        if (validationError != null) {
            appendHistory("× WIFI_PROV 参数错误：$validationError")
            return null
        }

        if (!client.isConnected) {
            appendHistory("× WIFI_PROV 发送失败：TCP 尚未连接到设备")
            return null
        }

        val trimmedSsid = ssid.trim()
        val payload = HealthProtocol.encodeWifiProvisionPayload(trimmedSsid, password)
        val seq = nextSequence()
        val frame = HealthProtocol.encode(
            HealthProtocol.TYPE_WIFI_PROVISION,
            seq,
            payload
        )

        wifiProvisionActive = true
        pendingWifiProvisionSeq = seq

        val queued = client.sendBytes(frame) { success, errorMessage ->
            mainHandler.post {
                if (success) return@post

                val likelyRouteIssue = errorMessage?.contains("EBADF", ignoreCase = true) == true ||
                    errorMessage?.contains("reset", ignoreCase = true) == true ||
                    errorMessage?.contains("broken pipe", ignoreCase = true) == true

                if (wifiProvisionActive || pendingWifiProvisionSeq == seq) {
                    wifiProvisionActive = false
                    pendingWifiProvisionSeq = null

                    appendHistory("× WIFI_PROV 写入失败：$errorMessage")
                    dispatchWifiProvisionEvent(
                        WifiProvisionEvent(
                            WifiProvisionEvent.Phase.FAILED,
                            buildString {
                                append("配网帧写入 Socket 失败：")
                                append(errorMessage ?: "未知错误")
                                if (likelyRouteIssue) {
                                    append("。若手机连着 ESP 热点但开着移动数据，请关闭移动数据后重试；")
                                    append("也可能是设备端 TCP Server 已断开或固件尚未进入配网模式。")
                                }
                            },
                            code = HealthProtocol.WIFI_CODE_UNKNOWN,
                            sequence = seq
                        )
                    )
                }
            }
        }

        return if (queued) {
            val ssidForLog = escapeForHistory(trimmedSsid)
            appendHistory(
                "→ [BIN #$seq] WIFI_PROV SSID=\"$ssidForLog\" " +
                    "密码已隐藏（${password.toByteArray(Charsets.UTF_8).size} B），" +
                    "负载 ${payload.size} B，已进入发送队列"
            )
            seq
        } else {
            appendHistory("× WIFI_PROV 发送失败：输出流未就绪")
            wifiProvisionActive = false
            pendingWifiProvisionSeq = null
            null
        }
    }

    private fun dispatchWifiProvisionEvent(event: WifiProvisionEvent) {
        mainHandler.post {
            observers.forEach { it.onWifiProvisionEvent(event) }
        }
    }

    private fun runDiscovery(
        token: Long,
        networks: List<SubnetCandidate>,
        port: Int
    ) {
        val pool = Executors.newFixedThreadPool(DISCOVERY_PARALLELISM)
        val sockets = CopyOnWriteArrayList<Socket>()
        discoveryPool = pool
        activeProbeSockets = sockets
        val completion = ExecutorCompletionService<String?>(pool)

        var submitted = 0
        for (network in networks) {
            for (address in network.addresses) {
                completion.submit { probeDevice(address, port, token, sockets) }
                submitted++
            }
        }

        var foundHost: String? = null
        var remaining = submitted
        val deadline = System.currentTimeMillis() + DISCOVERY_TOTAL_TIMEOUT_MS

        try {
            while (remaining > 0 &&
                foundHost == null &&
                System.currentTimeMillis() < deadline &&
                token == discoveryToken.get()
            ) {
                val future = completion.poll(300, java.util.concurrent.TimeUnit.MILLISECONDS)
                    ?: continue
                remaining--

                try {
                    val result = future.get()
                    if (!result.isNullOrBlank()) {
                        foundHost = result
                    }
                } catch (_: Exception) {
                    // 单个地址探测失败不影响整个网段扫描。
                }
            }
        } finally {
            pool.shutdownNow()
            closeSockets(sockets)
        }

        // 探测连接关闭后，给 ESP8266 AT 固件一点时间处理 link CLOSED，
        // 避免手机正式连接时旧连接槽位尚未释放。
        if (foundHost != null && token == discoveryToken.get()) {
            try {
                Thread.sleep(600L)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }

        val resultHost = foundHost
        mainHandler.post {
            if (token != discoveryToken.get()) {
                return@post
            }
            discoveryPool = null

            if (resultHost != null) {
                appendHistory("✓ 握手成功，识别到健康设备：$resultHost:$port")
                connect(resultHost, port)
            } else {
                publishState(
                    TcpHealthClient.State.ERROR,
                    "未在热点网段发现设备。请确认 ESP8266 已联网、端口为 $port，或手动输入 IP。"
                )
            }
        }
    }

    private fun probeDevice(
        host: String,
        port: Int,
        token: Long,
        sockets: CopyOnWriteArrayList<Socket>
    ): String? {
        if (token != discoveryToken.get()) return null

        val socket = Socket()
        sockets.add(socket)

        try {
            socket.connect(InetSocketAddress(host, port), DISCOVERY_CONNECT_TIMEOUT_MS)
            socket.tcpNoDelay = true
            socket.soTimeout = 350

            val output = socket.getOutputStream()
            output.write(
                HealthProtocol.encode(
                    HealthProtocol.TYPE_HELLO,
                    0,
                    APP_HELLO_PAYLOAD
                )
            )
            output.flush()

            val input = socket.getInputStream()
            val buffer = ByteArray(512)
            val decoder = StreamFrameDecoder()
            val deadline = System.currentTimeMillis() + DISCOVERY_PROBE_TIMEOUT_MS

            while (token == discoveryToken.get() &&
                System.currentTimeMillis() < deadline
            ) {
                val count = try {
                    input.read(buffer)
                } catch (_: SocketTimeoutException) {
                    0
                }

                if (count <= 0) continue

                val events = decoder.feed(buffer, count)
                for (event in events) {
                    when (event) {
                        is DecoderEvent.FrameReceived -> {
                            // CRC 和版本正确即可认定是本协议设备；
                            // HELLO/ENV 都可能是连接后的首帧。
                            return host
                        }

                        is DecoderEvent.TextLineReceived -> {
                            if (looksLikeHealthJson(event.text)) {
                                return host
                            }
                        }

                        is DecoderEvent.DecodeError -> {
                            // 可能只是端口开放但不是本设备，继续等待后续数据。
                        }
                    }
                }
            }
        } catch (_: Exception) {
            // 连接拒绝/超时/不可达均属于扫描中的正常结果。
        } finally {
            try {
                socket.close()
            } catch (_: Exception) {
            }
            sockets.remove(socket)
        }

        return null
    }

    private fun looksLikeHealthJson(line: String): Boolean {
        return try {
            val json = JSONObject(line)
            json.has("env_temp") || json.has("humidity") ||
                json.has("hr") || json.has("spo2")
        } catch (_: Exception) {
            false
        }
    }

    private fun cancelDiscovery() {
        discoveryToken.incrementAndGet()
        discoveryPool?.shutdownNow()
        activeProbeSockets?.let { closeSockets(it) }
    }

    private fun closeSockets(sockets: CopyOnWriteArrayList<Socket>) {
        for (socket in sockets) {
            try {
                socket.close()
            } catch (_: Exception) {
            }
        }
        sockets.clear()
    }

    private fun currentSubnetPrefixes(): List<SubnetCandidate> {
        val candidates = LinkedHashMap<String, MutableSet<String>>()
        val preferredPrefixes = HashSet<String>()

        try {
            val interfaces = Collections.list(NetworkInterface.getNetworkInterfaces())
            for (networkInterface in interfaces) {
                if (!networkInterface.isUp || networkInterface.isLoopback) continue

                val interfaceName = networkInterface.name?.lowercase(Locale.US).orEmpty()
                val preferred = interfaceName.contains("ap") ||
                    interfaceName.contains("wlan") ||
                    interfaceName.contains("softap") ||
                    interfaceName.contains("swlan")

                for (address in networkInterface.interfaceAddresses) {
                    val inetAddress = address.address
                    if (inetAddress !is Inet4Address || inetAddress.isLoopbackAddress) continue

                    val ip = inetAddress.hostAddress ?: continue
                    if (!isPrivateIPv4(ip)) continue

                    val prefix = ip.substringBeforeLast('.')
                    val hosts = candidates.getOrPut(prefix) { LinkedHashSet() }
                    hosts.add(ip)

                    if (preferred) {
                        // 通过在地址集合中放入一个标记无法排序前缀，排序在下方完成。
                        preferredPrefixes.add(prefix)
                    }
                }
            }
        } catch (_: Exception) {
            // 某些系统限制网卡枚举；使用常见热点网段兜底。
        }

        if (candidates.isEmpty()) {
            for (prefix in FALLBACK_PREFIXES) {
                candidates[prefix] = LinkedHashSet()
            }
        }

        return candidates.entries
            .sortedByDescending { (prefix, _) -> prefix in preferredPrefixes }
            .take(MAX_SCAN_SUBNETS)
            .map { (prefix, localAddresses) ->
                val allHosts = (1..254)
                    .map { last -> "$prefix.$last" }
                    .filter { it !in localAddresses }
                SubnetCandidate(prefix, allHosts)
            }
    }

    private fun isPrivateIPv4(ip: String): Boolean {
        return when {
            ip.startsWith("192.168.") -> true
            ip.startsWith("10.") -> true
            ip.startsWith("172.") -> {
                val second = ip.substringAfter('.').substringBefore('.').toIntOrNull()
                second != null && second in 16..31
            }
            else -> false
        }
    }

    private fun handleStateChanged(newState: TcpHealthClient.State, detail: String) {
        publishState(newState, detail)

        if (newState == TcpHealthClient.State.CONNECTED) {
            wifiProvisionActive = false
            pendingWifiProvisionSeq = null
            pendingTimeSyncSeq = null
            pendingTimeZoneLabel = null
            // 应用层注册帧：即使系统不提供热点客户端名，设备也可在调试记录中被识别。
            sendFrame(HealthProtocol.TYPE_HELLO, APP_HELLO_PAYLOAD)
        }

        /* Socket 写入失败会由 sendWifiCredentials() 的写入回调给出更精确的原因，
           这里不再用“TCP 已断开”覆盖该事件。 */
        val writeFailure = newState == TcpHealthClient.State.ERROR &&
            detail.startsWith("发送失败")

        if (wifiProvisionActive &&
            !writeFailure &&
            (newState == TcpHealthClient.State.DISCONNECTED ||
                newState == TcpHealthClient.State.ERROR)
        ) {
            wifiProvisionActive = false
            pendingWifiProvisionSeq = null
            dispatchWifiProvisionEvent(
                WifiProvisionEvent(
                    WifiProvisionEvent.Phase.LINK_CLOSED,
                    "配网过程中 TCP 已断开。若设备正在切换 WiFi/手机热点，请在网络切换后重新扫描连接。"
                )
            )
        }
    }

    private fun publishState(
        newState: TcpHealthClient.State,
        detail: String
    ) {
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

    private fun handleRawBytes(data: ByteArray, length: Int) {
        val events = decoder.feed(data, length)

        for (event in events) {
            when (event) {
                is DecoderEvent.FrameReceived -> handleBinaryFrame(event.frame, event.raw)
                is DecoderEvent.TextLineReceived -> processTextLine(event.text)
                is DecoderEvent.DecodeError -> {
                    invalidMessages++
                    appendHistory("! 协议错误：${event.message}")
                    observers.forEach { it.onInvalidData("", event.message) }
                }
            }
        }
    }

    private fun handleBinaryFrame(frame: ProtocolFrame, raw: ByteArray) {
        totalMessages++
        lastFrameType = frameTypeName(frame.type)
        lastFrameSequence = frame.seq

        val summary = HealthProtocol.summarize(frame)
        val hex = HealthProtocol.toHex(raw)
        appendHistory("← [BIN #${frame.seq}] $summary | $hex")

        when (frame.type) {
            HealthProtocol.TYPE_HELLO -> {
                val name = String(frame.payload, Charsets.UTF_8).trim()
                if (name.isNotEmpty()) {
                    deviceName = name
                }
            }

            HealthProtocol.TYPE_ENV_DATA -> {
                val data = HealthProtocol.parseEnvironment(frame)
                if (data == null) {
                    reportInvalid(hex, "ENV 负载长度应为 ${HealthProtocol.ENV_PAYLOAD_LEN} 字节")
                } else {
                    acceptData(mergePartialData(data), summary)
                }
            }

            HealthProtocol.TYPE_VITALS_DATA -> {
                val data = HealthProtocol.parseVitals(frame)
                if (data == null) {
                    reportInvalid(hex, "VITALS 负载长度应为 ${HealthProtocol.VITALS_PAYLOAD_LEN} 字节")
                } else {
                    acceptData(mergePartialData(data), summary)
                }
            }

            HealthProtocol.TYPE_WAVEFORM_DATA -> {
                val wave = HealthProtocol.parseWaveform(frame)
                if (wave == null) {
                    reportInvalid(hex, "WAVE 帧格式错误或长度不匹配")
                } else {
                    waveformFrames++
                    waveformSamples += wave.samples.size
                    lastWaveRateHz = wave.sampleRateHz
                    lastWaveChannel = wave.channel
                    observers.forEach { it.onWaveform(wave) }
                }
            }

            HealthProtocol.TYPE_ACK -> {
                handleTimeSyncAck(frame)
                handleWifiProvisionAck(frame)
            }
            HealthProtocol.TYPE_WIFI_STATUS -> handleWifiStatusFrame(frame, raw)

            else -> {
                // HELLO/PONG/PARAMS 等已写入调试历史。
            }
        }
    }

    private fun handleTimeSyncAck(frame: ProtocolFrame) {
        if (frame.payload.size < 2) return

        val requestType = frame.payload[0].toInt() and 0xFF
        if (requestType != HealthProtocol.TYPE_COMMAND) return

        val expectedSeq = pendingTimeSyncSeq ?: return
        if ((expectedSeq and 0xFF) != (frame.seq and 0xFF)) {
            return
        }

        val code = frame.payload[1].toInt() and 0xFF
        val label = pendingTimeZoneLabel
        pendingTimeSyncSeq = null
        pendingTimeZoneLabel = null

        val message = HealthProtocol.commandAckText(code)
        appendHistory(
            if (code == HealthProtocol.ACK_CODE_OK) {
                "✓ 时间同步成功${label?.let { "（$it）" } ?: ""}：$message"
            } else {
                "× 时间同步失败：$message（code=$code）"
            }
        )

        dispatchTimeSyncEvent(
            TimeSyncEvent(
                success = code == HealthProtocol.ACK_CODE_OK,
                code = code,
                message = message,
                sequence = frame.seq and 0xFF,
                cityLabel = label
            )
        )
    }

    private fun handleWifiProvisionAck(frame: ProtocolFrame) {
        if (frame.payload.size < 2) return

        val requestType = frame.payload[0].toInt() and 0xFF
        if (requestType != HealthProtocol.TYPE_WIFI_PROVISION) return

        pendingWifiProvisionSeq?.let { expectedSeq ->
            if ((expectedSeq and 0xFF) != (frame.seq and 0xFF)) return
        }

        val code = frame.payload[1].toInt() and 0xFF
        val sequence = frame.seq and 0xFF

        if (code == HealthProtocol.WIFI_CODE_OK) {
            dispatchWifiProvisionEvent(
                WifiProvisionEvent(
                    WifiProvisionEvent.Phase.ACCEPTED,
                    "设备已接收 WiFi 凭据，正在尝试连接目标热点。",
                    code,
                    sequence
                )
            )
        } else {
            wifiProvisionActive = false
            pendingWifiProvisionSeq = null
            dispatchWifiProvisionEvent(
                WifiProvisionEvent(
                    WifiProvisionEvent.Phase.FAILED,
                    "设备拒绝配网请求：${HealthProtocol.wifiCodeText(code)}",
                    code,
                    sequence
                )
            )
        }
    }

    private fun handleWifiStatusFrame(frame: ProtocolFrame, raw: ByteArray) {
        val status = HealthProtocol.parseWifiStatus(frame) ?: run {
            reportInvalid(
                HealthProtocol.toHex(raw),
                "WIFI_STATUS 负载至少应为 2 字节（state + code）"
            )
            return
        }

        when (status.state) {
            HealthProtocol.WIFI_STATE_CONNECTING -> {
                dispatchWifiProvisionEvent(
                    WifiProvisionEvent(
                        WifiProvisionEvent.Phase.CONNECTING,
                        "设备正在连接 WiFi… ${HealthProtocol.wifiCodeText(status.code)}",
                        status.code,
                        frame.seq,
                        status.ipv4
                    )
                )
            }

            HealthProtocol.WIFI_STATE_CONNECTED -> {
                wifiProvisionActive = false
                pendingWifiProvisionSeq = null
                val ipText = status.ipv4?.let { "，IP：$it" }.orEmpty()
                dispatchWifiProvisionEvent(
                    WifiProvisionEvent(
                        WifiProvisionEvent.Phase.SUCCESS,
                        "WiFi 连接成功$ipText。请让手机进入同一局域网或手机热点，再返回首页自动发现。",
                        status.code,
                        frame.seq,
                        status.ipv4
                    )
                )
            }

            HealthProtocol.WIFI_STATE_FAILED -> {
                wifiProvisionActive = false
                pendingWifiProvisionSeq = null
                dispatchWifiProvisionEvent(
                    WifiProvisionEvent(
                        WifiProvisionEvent.Phase.FAILED,
                        "WiFi 连接失败：${HealthProtocol.wifiCodeText(status.code)}",
                        status.code,
                        frame.seq,
                        status.ipv4
                    )
                )
            }

            else -> {
                dispatchWifiProvisionEvent(
                    WifiProvisionEvent(
                        WifiProvisionEvent.Phase.CONNECTING,
                        HealthProtocol.wifiStateName(status.state) +
                            "：${HealthProtocol.wifiCodeText(status.code)}",
                        status.code,
                        frame.seq,
                        status.ipv4
                    )
                )
            }
        }
    }

    private fun processTextLine(line: String) {
        totalMessages++
        lastFrameType = "JSON 文本"
        lastFrameSequence = null
        appendHistory("← TXT ${escapeForHistory(line)}")

        val wave = HealthDataParser.parseWaveformJson(line)
        if (wave != null) {
            waveformFrames++
            waveformSamples += wave.samples.size
            lastWaveRateHz = wave.sampleRateHz
            lastWaveChannel = wave.channel
            observers.forEach { it.onWaveform(wave) }
        }

        try {
            val data = HealthDataParser.parse(line)
            acceptData(mergePartialData(data), line)
        } catch (error: Exception) {
            invalidMessages++
            val message = "JSON 解析失败：${error.message ?: error.javaClass.simpleName}"
            appendHistory("! $message")
            observers.forEach { it.onInvalidData(line, message) }
        }
    }

    private fun reportInvalid(raw: String, message: String) {
        invalidMessages++
        appendHistory("! $message")
        observers.forEach { it.onInvalidData(raw, message) }
    }

    /**
     * ENV、VITALS、体温可能由不同二进制帧分别上报。这里按“该帧是否包含某组字段”
     * 与上一次状态合并，避免收到 ENV 帧后把心率/血氧清空成 "--"。
     */
    private fun mergePartialData(partial: HealthData): HealthData {
        val old = latestData ?: return partial

        return old.copy(
            heartRate = if (partial.containsVitals) partial.heartRate else old.heartRate,
            oxygen = if (partial.containsVitals) partial.oxygen else old.oxygen,
            measurementValid = if (partial.containsVitals) {
                partial.measurementValid
            } else {
                old.measurementValid
            },
            bodyTemperature = if (partial.containsBody) {
                partial.bodyTemperature
            } else {
                old.bodyTemperature
            },
            bodyValid = if (partial.containsBody) partial.bodyValid else old.bodyValid,
            fingerContact = if (partial.containsBody) {
                partial.fingerContact
            } else {
                old.fingerContact
            },
            environmentTemperature = if (partial.containsEnvironment) {
                partial.environmentTemperature
            } else {
                old.environmentTemperature
            },
            humidity = if (partial.containsEnvironment) partial.humidity else old.humidity,
            environmentValid = if (partial.containsEnvironment) {
                partial.environmentValid
            } else {
                old.environmentValid
            },
            containsVitals = old.containsVitals || partial.containsVitals,
            containsEnvironment = old.containsEnvironment || partial.containsEnvironment,
            containsBody = old.containsBody || partial.containsBody,
            sequence = partial.sequence,
            source = partial.source
        )
    }

    private fun acceptData(data: HealthData, summary: String) {
        latestData = data
        lastRawLine = summary
        lastDataTimeMillis = System.currentTimeMillis()
        observers.forEach { it.onHealthData(data, summary) }
    }

    private fun frameTypeName(type: Int): String = when (type) {
        HealthProtocol.TYPE_HELLO -> "HELLO 0x01"
        HealthProtocol.TYPE_PING -> "PING 0x02"
        HealthProtocol.TYPE_PONG -> "PONG 0x03"
        HealthProtocol.TYPE_ENV_DATA -> "ENV 0x10"
        HealthProtocol.TYPE_VITALS_DATA -> "VITALS 0x11"
        HealthProtocol.TYPE_WAVEFORM_DATA -> "WAVE 0x12"
        HealthProtocol.TYPE_DEVICE_PARAMS -> "PARAMS 0x13"
        HealthProtocol.TYPE_COMMAND -> "COMMAND 0x20"
        HealthProtocol.TYPE_WIFI_PROVISION -> "WIFI_PROV 0x21"
        HealthProtocol.TYPE_WIFI_STATUS -> "WIFI_STATUS 0x22"
        HealthProtocol.TYPE_ACK -> "ACK 0x7F"
        else -> "UNKNOWN 0x${"%02X".format(type)}"
    }

    private fun nextSequence(): Int {
        val value = txSequence and 0xFF
        txSequence = (txSequence + 1) and 0xFF
        return value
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

    private data class SubnetCandidate(
        val prefix: String,
        val addresses: List<String>
    )
}
