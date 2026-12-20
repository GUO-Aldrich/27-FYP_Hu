package com.stm32.health

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.text.method.PasswordTransformationMethod
import android.view.View
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.ImageButton
import android.widget.ScrollView
import android.widget.Spinner
import android.widget.TextView
import android.widget.Toast
import android.widget.ViewFlipper
import android.widget.AdapterView
import android.widget.ArrayAdapter
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone

class MainActivity : Activity(), ConnectionCenter.Observer {

    private lateinit var pageFlipper: ViewFlipper
    private lateinit var dockIndicator: View
    private val dockTabs = ArrayList<View>(4)

    private lateinit var hostEdit: EditText
    private lateinit var portEdit: EditText
    private lateinit var connectButton: Button
    private lateinit var autoButton: Button
    private lateinit var disconnectButton: Button
    private lateinit var statusText: TextView

    private lateinit var wifiSsidEdit: EditText
    private lateinit var wifiPasswordEdit: EditText
    private lateinit var wifiShowPasswordCheck: CheckBox
    private lateinit var wifiProvisionButton: Button
    private lateinit var wifiGatewayButton: Button
    private lateinit var wifiSystemSettingsButton: Button
    private lateinit var wifiProvisionStatus: TextView

    private lateinit var timeZoneSpinner: Spinner
    private lateinit var timeSyncButton: Button
    private lateinit var timeSyncStatus: TextView

    private lateinit var healthLinkText: TextView
    private lateinit var heartValue: TextView
    private lateinit var oxygenValue: TextView
    private lateinit var bodyTempValue: TextView
    private lateinit var tempValue: TextView
    private lateinit var humidityValue: TextView
    private lateinit var validityText: TextView
    private lateinit var updateText: TextView
    private lateinit var waveView: WaveformView
    private lateinit var waveMetaText: TextView

    private lateinit var paramEndpoint: TextView
    private lateinit var paramDevice: TextView
    private lateinit var paramFrame: TextView
    private lateinit var paramSeq: TextView
    private lateinit var paramMessages: TextView
    private lateinit var paramInvalid: TextView
    private lateinit var paramWave: TextView
    private lateinit var paramHr: TextView
    private lateinit var paramSpo2: TextView
    private lateinit var paramBodyTemp: TextView
    private lateinit var paramEnv: TextView
    private lateinit var paramSensorState: TextView

    private lateinit var logScroll: ScrollView
    private lateinit var logText: TextView
    private lateinit var sendEdit: EditText
    private lateinit var sendButton: Button
    private lateinit var pingButton: Button
    private lateinit var clearLogButton: Button
    private lateinit var appendNewlineCheck: CheckBox

    private val mainHandler = Handler(Looper.getMainLooper())
    private val timeFormat = SimpleDateFormat("HH:mm:ss", Locale.getDefault())
    private var hasLogEntries = false
    private var currentTab = TAB_HEALTH
    private var wifiProvisionWaiting = false

    private data class TimeZoneOption(val label: String, val id: String)

    private val timeZoneOptions = listOf(
        TimeZoneOption("北京 / 上海（UTC+8）", "Asia/Shanghai"),
        TimeZoneOption("香港（UTC+8）", "Asia/Hong_Kong"),
        TimeZoneOption("新加坡（UTC+8）", "Asia/Singapore"),
        TimeZoneOption("东京（UTC+9）", "Asia/Tokyo"),
        TimeZoneOption("迪拜（UTC+4）", "Asia/Dubai"),
        TimeZoneOption("伦敦（自动夏令时）", "Europe/London"),
        TimeZoneOption("柏林 / 巴黎（自动夏令时）", "Europe/Berlin"),
        TimeZoneOption("纽约（自动夏令时）", "America/New_York"),
        TimeZoneOption("芝加哥（自动夏令时）", "America/Chicago"),
        TimeZoneOption("洛杉矶（自动夏令时）", "America/Los_Angeles"),
        TimeZoneOption("悉尼（自动夏令时）", "Australia/Sydney"),
        TimeZoneOption("UTC 协调世界时", "UTC")
    )

    private val provisionTimeoutRunnable = Runnable {
        if (wifiProvisionWaiting) {
            wifiProvisionWaiting = false
            renderWifiProvisionStatus(
                "等待设备响应超时。若设备端尚未实现 TYPE=0x21 配网处理，需要先更新 STM32 固件；" +
                    "手机热点场景也可在切换网络后直接用自动发现。",
                R.color.connecting
            )
        }
    }

    private val devicePrefs by lazy {
        getSharedPreferences(PREFS_DEVICE, MODE_PRIVATE)
    }

    private val updatePrefs by lazy {
        getSharedPreferences(PREFS_UPDATE, MODE_PRIVATE)
    }

    private val updateServerBase: String?
        get() = UpdateManager.normalizeServerUrl(
            updatePrefs.getString(KEY_UPDATE_SERVER_URL, "")
        )

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        applySystemBarInsets()
        bindViews()
        setupDock()
        setupActions()

        val savedHost = devicePrefs.getString(KEY_HOST, "").orEmpty()
        val savedPort = devicePrefs.getInt(KEY_PORT, DEFAULT_PORT)
        hostEdit.setText(savedHost)
        portEdit.setText(savedPort.toString())
        wifiSsidEdit.setText(devicePrefs.getString(KEY_WIFI_SSID, "").orEmpty())

        renderHistory(ConnectionCenter.historySnapshot())
        renderConnectionState(ConnectionCenter.state, ConnectionCenter.stateDetail)
        ConnectionCenter.latestData?.let { renderHealthData(it) }
        renderUpdateTime()
        updateParamStats()
        selectTab(TAB_HEALTH, animate = false)

        mainHandler.postDelayed({
            if (!isFinishing) {
                UpdateManager.checkForUpdate(this, updateServerBase, manual = false)
            }
        }, UPDATE_CHECK_DELAY_MS)
    }

    override fun onStart() {
        super.onStart()
        ConnectionCenter.addObserver(this)
        syncEndpointInputs()
        renderConnectionState(ConnectionCenter.state, ConnectionCenter.stateDetail)
        renderUpdateTime()
        updateParamStats()
        renderHistory(ConnectionCenter.historySnapshot())
    }

    override fun onStop() {
        ConnectionCenter.removeObserver(this)
        super.onStop()
    }

    override fun onDestroy() {
        mainHandler.removeCallbacks(provisionTimeoutRunnable)
        super.onDestroy()
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        if (currentTab != TAB_HEALTH) {
            selectTab(TAB_HEALTH, animate = true)
        } else {
            @Suppress("DEPRECATION")
            super.onBackPressed()
        }
    }

    @Suppress("DEPRECATION")
    private fun applySystemBarInsets() {
        val root = findViewById<View>(R.id.rootContainer)
        val baseLeft = root.paddingLeft
        val baseTop = root.paddingTop
        val baseRight = root.paddingRight
        val baseBottom = root.paddingBottom

        root.setOnApplyWindowInsetsListener { view, insets ->
            view.setPadding(
                baseLeft + insets.systemWindowInsetLeft,
                baseTop + insets.systemWindowInsetTop,
                baseRight + insets.systemWindowInsetRight,
                baseBottom + insets.systemWindowInsetBottom
            )
            insets
        }
    }

    private fun bindViews() {
        pageFlipper = findViewById(R.id.pageFlipper)
        dockIndicator = findViewById(R.id.dockIndicator)

        hostEdit = findViewById(R.id.hostEdit)
        portEdit = findViewById(R.id.portEdit)
        connectButton = findViewById(R.id.connectButton)
        autoButton = findViewById(R.id.autoButton)
        disconnectButton = findViewById(R.id.disconnectButton)
        statusText = findViewById(R.id.statusText)

        wifiSsidEdit = findViewById(R.id.wifiSsidEdit)
        wifiPasswordEdit = findViewById(R.id.wifiPasswordEdit)
        wifiShowPasswordCheck = findViewById(R.id.wifiShowPasswordCheck)
        wifiProvisionButton = findViewById(R.id.wifiProvisionButton)
        wifiGatewayButton = findViewById(R.id.wifiGatewayButton)
        wifiSystemSettingsButton = findViewById(R.id.wifiSystemSettingsButton)
        wifiProvisionStatus = findViewById(R.id.wifiProvisionStatus)

        timeZoneSpinner = findViewById(R.id.timeZoneSpinner)
        timeSyncButton = findViewById(R.id.timeSyncButton)
        timeSyncStatus = findViewById(R.id.timeSyncStatus)

        healthLinkText = findViewById(R.id.healthLinkText)
        heartValue = findViewById(R.id.heartValue)
        oxygenValue = findViewById(R.id.oxygenValue)
        bodyTempValue = findViewById(R.id.bodyTempValue)
        tempValue = findViewById(R.id.tempValue)
        humidityValue = findViewById(R.id.humidityValue)
        validityText = findViewById(R.id.validityText)
        updateText = findViewById(R.id.updateText)
        waveView = findViewById(R.id.waveView)
        waveMetaText = findViewById(R.id.waveMetaText)

        paramEndpoint = findViewById(R.id.paramEndpoint)
        paramDevice = findViewById(R.id.paramDevice)
        paramFrame = findViewById(R.id.paramFrame)
        paramSeq = findViewById(R.id.paramSeq)
        paramMessages = findViewById(R.id.paramMessages)
        paramInvalid = findViewById(R.id.paramInvalid)
        paramWave = findViewById(R.id.paramWave)
        paramHr = findViewById(R.id.paramHr)
        paramSpo2 = findViewById(R.id.paramSpo2)
        paramBodyTemp = findViewById(R.id.paramBodyTemp)
        paramEnv = findViewById(R.id.paramEnv)
        paramSensorState = findViewById(R.id.paramSensorState)

        logScroll = findViewById(R.id.logScroll)
        logText = findViewById(R.id.logText)
        sendEdit = findViewById(R.id.sendEdit)
        sendButton = findViewById(R.id.sendButton)
        pingButton = findViewById(R.id.pingButton)
        clearLogButton = findViewById(R.id.clearLogButton)
        appendNewlineCheck = findViewById(R.id.appendNewlineCheck)

        findViewById<TextView>(R.id.aboutVersionText).text =
            "版本 ${packageVersionName()}（code ${packageVersionCode()}）"
    }

    private fun setupDock() {
        dockTabs.clear()
        dockTabs.add(findViewById(R.id.tabHealth))
        dockTabs.add(findViewById(R.id.tabConnection))
        dockTabs.add(findViewById(R.id.tabParams))
        dockTabs.add(findViewById(R.id.tabAbout))

        dockTabs.forEachIndexed { index, tab ->
            tab.setOnClickListener { selectTab(index, animate = true) }
        }

        val dock = findViewById<View>(R.id.bottomDock)
        dock.post { moveIndicator(currentTab, animate = false) }
        dock.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            moveIndicator(currentTab, animate = false)
        }
    }

    private fun setupActions() {
        connectButton.setOnClickListener { connectFromInputs() }
        autoButton.setOnClickListener { discoverFromInputs() }
        disconnectButton.setOnClickListener { ConnectionCenter.disconnect() }
        wifiProvisionButton.setOnClickListener { sendWifiCredentials() }
        wifiGatewayButton.setOnClickListener { fillProvisioningGateway() }
        wifiSystemSettingsButton.setOnClickListener { openSystemWifiSettings() }

        val timezoneAdapter = ArrayAdapter(
            this,
            android.R.layout.simple_spinner_item,
            timeZoneOptions.map { it.label }
        ).apply {
            setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item)
        }
        timeZoneSpinner.adapter = timezoneAdapter
        timeZoneSpinner.onItemSelectedListener =
            object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(
                    parent: AdapterView<*>?,
                    view: View?,
                    position: Int,
                    id: Long
                ) {
                    updateTimeZonePreview()
                }

                override fun onNothingSelected(parent: AdapterView<*>?) {}
            }
        timeSyncButton.setOnClickListener { sendDeviceTime() }

        wifiShowPasswordCheck.setOnCheckedChangeListener { _, checked ->
            wifiPasswordEdit.transformationMethod = if (checked) {
                null
            } else {
                PasswordTransformationMethod.getInstance()
            }
            wifiPasswordEdit.setSelection(wifiPasswordEdit.text?.length ?: 0)
        }

        findViewById<Button>(R.id.gotoConnectionButton).setOnClickListener {
            selectTab(TAB_CONNECTION, animate = true)
        }

        findViewById<ImageButton>(R.id.updateButton).setOnClickListener {
            showUpdateServerDialog()
        }
        findViewById<Button>(R.id.aboutUpdateButton).setOnClickListener {
            showUpdateServerDialog()
        }

        clearLogButton.setOnClickListener {
            ConnectionCenter.clearHistory()
            hasLogEntries = false
            logText.setText(R.string.debug_log_empty)
        }

        sendButton.setOnClickListener { sendInputText() }
        pingButton.setOnClickListener {
            if (!ConnectionCenter.sendPing()) {
                Toast.makeText(this, R.string.debug_send_failed, Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun selectTab(index: Int, animate: Boolean) {
        currentTab = index
        val pageIndex = DOCK_PAGE_INDEX[index]
        if (pageFlipper.displayedChild != pageIndex) {
            pageFlipper.displayedChild = pageIndex
        }

        dockTabs.forEachIndexed { i, tab ->
            tab.isSelected = i == index
            val group = tab as? android.view.ViewGroup
            group?.getChildAt(0)?.isSelected = i == index
            (group?.getChildAt(1) as? TextView)?.isSelected = i == index
        }

        moveIndicator(index, animate)
        if (pageIndex == PAGE_CONNECTION) {
            logScroll.post { logScroll.fullScroll(View.FOCUS_DOWN) }
        }
        if (pageIndex == PAGE_PARAMS) {
            updateParamStats()
        }
    }

    private fun moveIndicator(index: Int, animate: Boolean) {
        val dockItems = findViewById<View>(R.id.dockItems)
        val width = dockItems.width
        if (width <= 0) return

        val tabWidth = width / TAB_COUNT
        val horizontalInset = dp(6f)
        val indicatorWidth = tabWidth - horizontalInset * 2

        val params = dockIndicator.layoutParams
        if (params.width != indicatorWidth) {
            params.width = indicatorWidth
            dockIndicator.layoutParams = params
        }

        val targetX = index * tabWidth + horizontalInset
        if (animate) {
            dockIndicator.animate()
                .x(targetX.toFloat())
                .setDuration(280L)
                .setInterpolator(android.view.animation.DecelerateInterpolator(1.4f))
                .start()
        } else {
            dockIndicator.x = targetX.toFloat()
        }
    }

    private fun syncEndpointInputs() {
        if (ConnectionCenter.host.isNotBlank()) {
            hostEdit.setText(ConnectionCenter.host)
        }
        if (ConnectionCenter.port > 0) {
            portEdit.setText(ConnectionCenter.port.toString())
        }
    }

    private fun connectFromInputs() {
        val host = hostEdit.text?.toString()?.trim().orEmpty()
        val port = readValidPort()

        if (host.isEmpty()) {
            Toast.makeText(this, R.string.host_required, Toast.LENGTH_SHORT).show()
            hostEdit.requestFocus()
            return
        }

        if (port == null) {
            Toast.makeText(this, R.string.port_invalid, Toast.LENGTH_SHORT).show()
            portEdit.requestFocus()
            return
        }

        saveEndpoint(host, port)
        waveView.clearWaveform()
        ConnectionCenter.connect(host, port)
    }

    private fun discoverFromInputs() {
        val port = readValidPort()
        if (port == null) {
            Toast.makeText(this, R.string.port_invalid, Toast.LENGTH_SHORT).show()
            portEdit.requestFocus()
            return
        }

        saveEndpoint(hostEdit.text?.toString()?.trim().orEmpty(), port)
        waveView.clearWaveform()
        ConnectionCenter.autoDiscoverAndConnect(port)
    }

    private fun saveEndpoint(host: String, port: Int) {
        devicePrefs.edit()
            .putString(KEY_HOST, host)
            .putInt(KEY_PORT, port)
            .apply()
    }

    private fun currentTimeZoneOption(): TimeZoneOption {
        val position = timeZoneSpinner.selectedItemPosition
        return timeZoneOptions.getOrNull(position) ?: timeZoneOptions.first()
    }

    private fun formatGmtOffset(offsetMinutes: Int): String {
        val sign = if (offsetMinutes < 0) '-' else '+'
        val abs = kotlin.math.abs(offsetMinutes)
        val hours = abs / 60
        val minutes = abs % 60
        return "GMT$sign$hours" + if (minutes != 0) ":${"%02d".format(minutes)}" else ""
    }

    private fun updateTimeZonePreview() {
        if (!::timeSyncStatus.isInitialized) return

        val option = currentTimeZoneOption()
        val zone = TimeZone.getTimeZone(option.id)
        val now = Date()
        val formatter = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.getDefault())
        formatter.timeZone = zone

        val offsetMinutes = zone.getOffset(now.time) / 60_000
        timeSyncStatus.text =
            "所选城市当前时间 ${formatter.format(now)}（${formatGmtOffset(offsetMinutes)}）。" +
                "连接设备后点击按钮即可同步。"
    }

    private fun sendDeviceTime() {
        val option = currentTimeZoneOption()
        val sequence = ConnectionCenter.sendTimeSync(option.id, option.label)

        if (sequence != null) {
            timeSyncStatus.text =
                "已发送 ${option.label} 校时命令 #$sequence，等待设备 ACK…"
        } else {
            Toast.makeText(this, "时间同步发送失败，请确认设备已连接", Toast.LENGTH_SHORT).show()
        }
    }

    private fun sendWifiCredentials() {
        val ssid = wifiSsidEdit.text?.toString().orEmpty().trim()
        val password = wifiPasswordEdit.text?.toString().orEmpty()

        val validationError = HealthProtocol.validateWifiCredentials(ssid, password)
        if (validationError != null) {
            renderWifiProvisionStatus(validationError, R.color.error)
            Toast.makeText(this, validationError, Toast.LENGTH_LONG).show()
            return
        }

        if (!ConnectionCenter.isConnected) {
            val message = "尚未连接设备。若设备已开 AP 配网模式，请先连接 ESP 热点，" +
                "点击“填入配网网关”并建立 TCP 连接。"
            renderWifiProvisionStatus(message, R.color.error)
            Toast.makeText(this, "请先在“连接”页连接设备", Toast.LENGTH_LONG).show()
            return
        }

        devicePrefs.edit().putString(KEY_WIFI_SSID, ssid).apply()

        val sequence = ConnectionCenter.sendWifiCredentials(ssid, password)
        if (sequence == null) {
            wifiProvisionWaiting = false
            mainHandler.removeCallbacks(provisionTimeoutRunnable)
            renderWifiProvisionStatus(
                "发送失败：请检查 TCP 连接是否仍然有效，以及 SSID/密码长度。",
                R.color.error
            )
            Toast.makeText(this, R.string.debug_send_failed, Toast.LENGTH_SHORT).show()
            return
        }

        wifiProvisionWaiting = true
        mainHandler.removeCallbacks(provisionTimeoutRunnable)
        mainHandler.postDelayed(provisionTimeoutRunnable, WIFI_PROVISION_TIMEOUT_MS)

        renderWifiProvisionStatus(
            "配网帧 #$sequence 已发出，等待设备 ACK / WIFI_STATUS…",
            R.color.connecting
        )
    }

    private fun fillProvisioningGateway() {
        if (ConnectionCenter.isConnected) {
            Toast.makeText(
                this,
                "当前已连接设备；如需切换到 AP 配网网关，请先断开连接。",
                Toast.LENGTH_LONG
            ).show()
            return
        }

        hostEdit.setText(PROVISION_HOST)
        portEdit.setText(DEFAULT_PORT.toString())
        saveEndpoint(PROVISION_HOST, DEFAULT_PORT)

        renderWifiProvisionStatus(
            "已填入 $PROVISION_HOST:$DEFAULT_PORT。请先在系统 WiFi 设置中连接 ESP8266 的配网热点，再点击“连接设备”。",
            R.color.connecting
        )
    }

    private fun openSystemWifiSettings() {
        return try {
            startActivity(Intent(Settings.ACTION_WIFI_SETTINGS))
        } catch (_: Exception) {
            Toast.makeText(this, "无法打开系统 WiFi 设置，请手动进入设置。", Toast.LENGTH_LONG).show()
        }
    }

    private fun renderWifiProvisionStatus(message: String, colorRes: Int) {
        if (!::wifiProvisionStatus.isInitialized) return
        wifiProvisionStatus.text = message
        wifiProvisionStatus.setTextColor(getColorCompat(colorRes))
    }

    private fun readValidPort(): Int? {
        val portText = portEdit.text?.toString()?.trim().orEmpty()
        val port = portText.toIntOrNull()
        return port?.takeIf { it in 1..65535 }
    }

    private fun sendInputText() {
        val text = sendEdit.text?.toString().orEmpty()
        if (text.isEmpty()) return

        val sent = ConnectionCenter.sendText(text, appendNewlineCheck.isChecked)
        if (sent) {
            sendEdit.text?.clear()
        } else {
            Toast.makeText(this, R.string.debug_send_failed, Toast.LENGTH_SHORT).show()
        }
    }

    override fun onConnectionState(state: TcpHealthClient.State, detail: String) {
        renderConnectionState(state, detail)
        if (state == TcpHealthClient.State.CONNECTED ||
            state == TcpHealthClient.State.CONNECTING
        ) {
            syncEndpointInputs()
        }

        if (state == TcpHealthClient.State.CONNECTED &&
            ConnectionCenter.host.isNotBlank()
        ) {
            saveEndpoint(ConnectionCenter.host, ConnectionCenter.port)
        }
        updateParamStats()
    }

    override fun onHealthData(data: HealthData, summary: String) {
        renderHealthData(data)
        renderUpdateTime()
        updateParamStats()
    }

    override fun onWaveform(data: WaveformData) {
        waveView.setStreamInfo(data.channel, data.sampleRateHz)
        waveView.addSamples(data.samples)
        val channel = when (data.channel) {
            1 -> "RED"
            else -> "IR/PPG"
        }
        waveMetaText.text =
            "$channel · ${data.sampleRateHz} Hz · 本帧 ${data.samples.size} 点 · " +
                "累计 ${ConnectionCenter.waveformFrames} 帧 / ${ConnectionCenter.waveformSamples} 点"
        updateParamStats()
    }

    override fun onInvalidData(summary: String, message: String) {
        validityText.text = getString(R.string.invalid_data)
        validityText.setTextColor(getColorCompat(R.color.error))
        updateParamStats()
    }

    override fun onHistoryEntry(entry: String) {
        if (hasLogEntries) {
            logText.append("\n")
            logText.append(entry)
        } else {
            hasLogEntries = true
            logText.text = entry
        }
        logScroll.post { logScroll.fullScroll(View.FOCUS_DOWN) }
    }

    override fun onTimeSyncEvent(event: ConnectionCenter.TimeSyncEvent) {
        val colorRes = if (event.success) R.color.connected else R.color.error
        timeSyncStatus.setTextColor(getColor(colorRes))
        timeSyncStatus.text = buildString {
            append(if (event.success) "✓ " else "× ")
            append(event.message)
            event.cityLabel?.let { append("（").append(it).append("）") }
            event.sequence?.let { append(" · SEQ ").append(it) }
        }
        Toast.makeText(
            this,
            if (event.success) "设备时间同步成功" else "时间同步失败：${event.message}",
            Toast.LENGTH_SHORT
        ).show()

        mainHandler.postDelayed({
            if (ConnectionCenter.isConnected) {
                timeSyncStatus.setTextColor(getColor(R.color.text_secondary))
            }
        }, 4000)
    }

    override fun onWifiProvisionEvent(event: ConnectionCenter.WifiProvisionEvent) {
        when (event.phase) {
            ConnectionCenter.WifiProvisionEvent.Phase.ACCEPTED -> {
                renderWifiProvisionStatus(event.message, R.color.primary)
            }

            ConnectionCenter.WifiProvisionEvent.Phase.CONNECTING -> {
                renderWifiProvisionStatus(event.message, R.color.connecting)
            }

            ConnectionCenter.WifiProvisionEvent.Phase.SUCCESS -> {
                wifiProvisionWaiting = false
                mainHandler.removeCallbacks(provisionTimeoutRunnable)
                wifiPasswordEdit.text?.clear()
                renderWifiProvisionStatus(event.message, R.color.connected)
                Toast.makeText(this, "设备已连接目标 WiFi", Toast.LENGTH_SHORT).show()
            }

            ConnectionCenter.WifiProvisionEvent.Phase.FAILED -> {
                wifiProvisionWaiting = false
                mainHandler.removeCallbacks(provisionTimeoutRunnable)
                renderWifiProvisionStatus(event.message, R.color.error)
                Toast.makeText(this, "配网失败：${event.code}", Toast.LENGTH_LONG).show()
            }

            ConnectionCenter.WifiProvisionEvent.Phase.LINK_CLOSED -> {
                wifiProvisionWaiting = false
                mainHandler.removeCallbacks(provisionTimeoutRunnable)
                renderWifiProvisionStatus(event.message, R.color.connecting)
            }
        }
    }

    private fun renderHistory(entries: List<String>) {
        hasLogEntries = entries.isNotEmpty()
        if (entries.isEmpty()) {
            logText.setText(R.string.debug_log_empty)
        } else {
            logText.text = entries.joinToString(separator = "\n")
            logScroll.post { logScroll.fullScroll(View.FOCUS_DOWN) }
        }
    }

    private fun renderConnectionState(
        state: TcpHealthClient.State,
        detail: String
    ) {
        val statusRes = when (state) {
            TcpHealthClient.State.CONNECTING -> R.string.status_connecting
            TcpHealthClient.State.CONNECTED -> R.string.status_connected
            TcpHealthClient.State.DISCONNECTED -> R.string.status_disconnected
            TcpHealthClient.State.ERROR -> R.string.status_error
        }
        val colorRes = when (state) {
            TcpHealthClient.State.CONNECTING -> R.color.connecting
            TcpHealthClient.State.CONNECTED -> R.color.connected
            TcpHealthClient.State.DISCONNECTED -> R.color.text_secondary
            TcpHealthClient.State.ERROR -> R.color.error
        }

        statusText.text = "${getString(statusRes)}    $detail"
        statusText.setTextColor(getColorCompat(colorRes))

        healthLinkText.text = "${getString(statusRes)} · $detail"
        healthLinkText.setTextColor(getColorCompat(colorRes))

        val busy = state == TcpHealthClient.State.CONNECTING
        val connected = state == TcpHealthClient.State.CONNECTED
        connectButton.isEnabled = !busy && !connected
        autoButton.isEnabled = !busy && !connected
        disconnectButton.isEnabled = busy || connected
        hostEdit.isEnabled = !busy && !connected
        portEdit.isEnabled = !busy && !connected
        sendButton.isEnabled = connected
        pingButton.isEnabled = connected
        timeSyncButton.isEnabled = connected
        timeSyncButton.alpha = if (connected) 1f else 0.45f
        wifiProvisionButton.isEnabled = connected
        wifiProvisionButton.alpha = if (connected) 1f else 0.45f
        sendEdit.isEnabled = connected

        if (!connected) {
            timeSyncStatus.setTextColor(getColor(R.color.text_secondary))
            updateTimeZonePreview()
        }

        paramEndpoint.text = buildString {
            append("当前端点：")
            append(ConnectionCenter.host.ifBlank { hostEdit.text?.toString().orEmpty().ifBlank { "未填写 IP" } })
            append(":")
            append(if (ConnectionCenter.port > 0) ConnectionCenter.port else readValidPort() ?: DEFAULT_PORT)
        }
    }

    private fun renderHealthData(data: HealthData) {
        heartValue.text = formatNumber(data.heartRate, 0)
        oxygenValue.text = formatNumber(data.oxygen, 0)
        bodyTempValue.text = formatNumber(data.bodyTemperature, 1)
        tempValue.text = formatNumber(data.environmentTemperature, 1)
        humidityValue.text = formatNumber(data.humidity, 1)

        val hasEnvironment = data.environmentTemperature != null || data.humidity != null
        val hasBody = data.bodyTemperature != null

        val message = when {
            data.measurementValid && data.bodyValid && hasEnvironment ->
                "心率、血氧、体温与环境数据有效，正在持续接收"

            data.measurementValid && hasEnvironment ->
                "心率 / 血氧有效，环境数据接收中；体温需手指接触并稳定"

            hasEnvironment && data.environmentValid ->
                "AHT20 温湿度有效；等待 MAX30102 心率血氧与体温"

            hasBody && data.bodyValid ->
                "体温数据有效，等待心率血氧"

            hasEnvironment ->
                getString(R.string.environment_invalid)

            else ->
                getString(R.string.waiting_data)
        }

        validityText.text = message
        val color = if (
            (hasEnvironment && data.environmentValid) ||
            data.measurementValid ||
            (hasBody && data.bodyValid)
        ) {
            R.color.connected
        } else {
            R.color.connecting
        }
        validityText.setTextColor(getColorCompat(color))
    }

    private fun updateParamStats() {
        if (!::paramFrame.isInitialized) return

        val data = ConnectionCenter.latestData
        paramDevice.text = "设备标识：${ConnectionCenter.deviceName ?: "等待 HELLO / JSON"}"
        paramFrame.text = ConnectionCenter.lastFrameType
        paramSeq.text = ConnectionCenter.lastFrameSequence?.toString() ?: "--"
        paramMessages.text =
            "${ConnectionCenter.totalMessages}（错误 ${ConnectionCenter.invalidMessages}）"
        paramInvalid.text = ConnectionCenter.invalidMessages.toString()

        paramWave.text = if (ConnectionCenter.waveformFrames > 0L) {
            val channel = when (ConnectionCenter.lastWaveChannel) {
                1 -> "RED"
                else -> "IR/PPG"
            }
            "$channel · ${ConnectionCenter.lastWaveRateHz} Hz · " +
                "${ConnectionCenter.waveformFrames} 帧 / ${ConnectionCenter.waveformSamples} 点"
        } else {
            "尚未收到波形帧（TYPE=0x12 或 JSON wave 数组）"
        }

        paramHr.text = "${formatNumber(data?.heartRate, 0)} BPM"
        paramSpo2.text = "${formatNumber(data?.oxygen, 0)} %"
        paramBodyTemp.text = "${formatNumber(data?.bodyTemperature, 1)} ℃"
        paramEnv.text = "${formatNumber(data?.environmentTemperature, 1)} ℃ / " +
            "${formatNumber(data?.humidity, 1)} %RH"

        val states = buildList {
            add("心率血氧：${if (data?.measurementValid == true) "有效" else "无效/等待"}")
            add("体温：${if (data?.bodyValid == true) "有效" else "未稳定"}")
            add("环境：${if (data?.environmentValid == true) "有效" else "无效"}")
            add("手指接触：${if (data?.fingerContact == true) "是" else "否"}")
        }
        paramSensorState.text = states.joinToString(separator = "\n")

        data?.let {
            waveMetaText.text =
                "最近数据来源 ${it.source} · 序号 ${it.sequence ?: "--"}"
        }
    }

    private fun renderUpdateTime() {
        val millis = ConnectionCenter.lastDataTimeMillis
        updateText.text = if (millis <= 0L) {
            getString(R.string.last_update_none)
        } else {
            getString(
                R.string.last_update_format,
                timeFormat.format(Date(millis))
            )
        }
    }

    private fun formatNumber(value: Double?, digits: Int): String {
        if (value == null || !value.isFinite()) {
            return getString(R.string.no_value)
        }
        return String.format(Locale.US, "%.${digits}f", value)
    }

    @Suppress("DEPRECATION")
    private fun getColorCompat(colorRes: Int): Int {
        return resources.getColor(colorRes, theme)
    }

    private fun packageVersionName(): String {
        return try {
            @Suppress("DEPRECATION")
            packageManager.getPackageInfo(packageName, 0).versionName ?: "1.4.1"
        } catch (_: Exception) {
            "1.4.1"
        }
    }

    private fun packageVersionCode(): Int {
        return try {
            @Suppress("DEPRECATION")
            packageManager.getPackageInfo(packageName, 0).versionCode
        } catch (_: Exception) {
            6
        }
    }

    private fun dp(value: Float): Int =
        (value * resources.displayMetrics.density).toInt()

    private fun showUpdateServerDialog() {
        val input = EditText(this).apply {
            hint = "例如 http://192.168.43.10:8000"
            inputType = android.text.InputType.TYPE_TEXT_VARIATION_URI
            setText(updatePrefs.getString(KEY_UPDATE_SERVER_URL, ""))
            setSelection(text.length)
        }

        val padding = (18 * resources.displayMetrics.density).toInt()
        val container = android.widget.FrameLayout(this).apply {
            setPadding(padding, padding / 2, padding, 0)
            addView(input)
        }

        AlertDialog.Builder(this)
            .setTitle("APK 更新服务器")
            .setMessage(
                "填写运行 DebugWeb/server.py 的电脑地址，用于检查和下载新版 APK。\n" +
                    "健康数据连接请使用“连接”页中的 ESP8266 IP:8080，两者不是同一个地址。"
            )
            .setView(container)
            .setPositiveButton("保存") { _, _ ->
                val normalized = UpdateManager.normalizeServerUrl(input.text.toString())
                if (normalized == null) {
                    Toast.makeText(
                        this,
                        "地址格式不正确，示例：192.168.1.10:8000",
                        Toast.LENGTH_LONG
                    ).show()
                    return@setPositiveButton
                }

                updatePrefs.edit()
                    .putString(KEY_UPDATE_SERVER_URL, normalized)
                    .apply()
                Toast.makeText(this, "已保存：$normalized", Toast.LENGTH_SHORT).show()

                mainHandler.postDelayed({
                    UpdateManager.checkForUpdate(this, normalized, manual = true)
                }, 300)
            }
            .setNeutralButton("立即检查") { _, _ ->
                val normalized = UpdateManager.normalizeServerUrl(input.text.toString())
                if (normalized != null) {
                    updatePrefs.edit()
                        .putString(KEY_UPDATE_SERVER_URL, normalized)
                        .apply()
                }
                UpdateManager.checkForUpdate(
                    this,
                    normalized ?: updateServerBase,
                    manual = true
                )
            }
            .setNegativeButton("取消", null)
            .show()
    }

    companion object {
        private const val PREFS_DEVICE = "device_settings"
        private const val PREFS_UPDATE = "app_settings"
        private const val KEY_HOST = "esp_host"
        private const val KEY_PORT = "esp_port"
        private const val KEY_WIFI_SSID = "wifi_ssid"
        private const val KEY_UPDATE_SERVER_URL = "server_url"
        private const val DEFAULT_PORT = 8080
        private const val PROVISION_HOST = "192.168.4.1"
        private const val WIFI_PROVISION_TIMEOUT_MS = 40_000L
        private const val UPDATE_CHECK_DELAY_MS = 1500L

        // Dock 从左到右的位置：监测、连接、参数、关于
        private const val TAB_HEALTH = 0
        private const val TAB_CONNECTION = 1
        private const val TAB_PARAMS = 2
        private const val TAB_ABOUT = 3
        private const val TAB_COUNT = 4

        // activity_main.xml 中 ViewFlipper 子页面的原始顺序：关于、参数、监测、连接
        private const val PAGE_ABOUT = 0
        private const val PAGE_PARAMS = 1
        private const val PAGE_HEALTH = 2
        private const val PAGE_CONNECTION = 3

        private val DOCK_PAGE_INDEX = intArrayOf(
            PAGE_HEALTH,
            PAGE_CONNECTION,
            PAGE_PARAMS,
            PAGE_ABOUT
        )
    }
}
