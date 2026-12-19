package com.stm32.health

import android.app.Activity
import android.os.Bundle
import android.view.View
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast

/**
 * 独立的 TCP 调试界面。
 *
 * 与 [MainActivity] 共用 [ConnectionCenter] 的同一条连接，
 * 这里只负责显示收发记录、发送任意文本，不直接创建 Socket。
 */
class DebugActivity : Activity(), ConnectionCenter.Observer {

    private lateinit var hostEdit: EditText
    private lateinit var portEdit: EditText
    private lateinit var connectButton: Button
    private lateinit var disconnectButton: Button
    private lateinit var statusText: TextView
    private lateinit var logScroll: ScrollView
    private lateinit var logText: TextView
    private lateinit var sendEdit: EditText
    private lateinit var sendButton: Button
    private lateinit var appendNewlineCheck: CheckBox
    private lateinit var pingButton: Button

    private var hasLogEntries = false

    private val devicePrefs by lazy {
        getSharedPreferences(PREFS_DEVICE, MODE_PRIVATE)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_debug)
        applySystemBarInsets()
        bindViews()

        val initialHost = ConnectionCenter.host.ifBlank {
            devicePrefs.getString(KEY_HOST, "").orEmpty()
        }
        val initialPort = if (ConnectionCenter.port > 0) {
            ConnectionCenter.port
        } else {
            devicePrefs.getInt(KEY_PORT, DEFAULT_PORT)
        }
        hostEdit.setText(initialHost)
        portEdit.setText(initialPort.toString())

        findViewById<Button>(R.id.backButton).setOnClickListener { finish() }
        findViewById<Button>(R.id.clearLogButton).setOnClickListener { clearLog() }

        connectButton.setOnClickListener { connectFromInputs() }
        disconnectButton.setOnClickListener { ConnectionCenter.disconnect() }

        sendButton.setOnClickListener { sendInputText() }
        pingButton.setOnClickListener {
            val sent = ConnectionCenter.sendText(
                "ping",
                appendNewlineCheck.isChecked
            )
            if (!sent) {
                Toast.makeText(this, R.string.debug_send_failed, Toast.LENGTH_SHORT).show()
            }
        }

        renderHistory(ConnectionCenter.historySnapshot())
        renderConnectionState(ConnectionCenter.state, ConnectionCenter.stateDetail)
    }

    override fun onStart() {
        super.onStart()
        ConnectionCenter.addObserver(this)
        // 离开期间可能积累了记录，重新完整渲染一次，避免漏掉后台回调。
        renderHistory(ConnectionCenter.historySnapshot())
        renderConnectionState(ConnectionCenter.state, ConnectionCenter.stateDetail)
    }

    override fun onStop() {
        ConnectionCenter.removeObserver(this)
        super.onStop()
    }

    @Suppress("DEPRECATION")
    private fun applySystemBarInsets() {
        val root = findViewById<View>(R.id.debugRoot)
        val baseLeft = root.paddingLeft
        val baseTop = root.paddingTop
        val baseRight = root.paddingRight
        val baseBottom = root.paddingBottom

        root.setOnApplyWindowInsetsListener { view, insets ->
            view.setPadding(
                baseLeft,
                baseTop + insets.systemWindowInsetTop,
                baseRight,
                baseBottom + insets.systemWindowInsetBottom
            )
            insets
        }
    }

    private fun bindViews() {
        hostEdit = findViewById(R.id.debugHostEdit)
        portEdit = findViewById(R.id.debugPortEdit)
        connectButton = findViewById(R.id.debugConnectButton)
        disconnectButton = findViewById(R.id.debugDisconnectButton)
        statusText = findViewById(R.id.debugStatusText)
        logScroll = findViewById(R.id.logScroll)
        logText = findViewById(R.id.logText)
        sendEdit = findViewById(R.id.sendEdit)
        sendButton = findViewById(R.id.sendButton)
        appendNewlineCheck = findViewById(R.id.appendNewlineCheck)
        pingButton = findViewById(R.id.pingButton)
    }

    private fun connectFromInputs() {
        val host = hostEdit.text?.toString()?.trim().orEmpty()
        val portText = portEdit.text?.toString()?.trim().orEmpty()
        val port = portText.toIntOrNull()

        if (host.isEmpty()) {
            Toast.makeText(this, R.string.host_required, Toast.LENGTH_SHORT).show()
            hostEdit.requestFocus()
            return
        }

        if (port == null || port !in 1..65535) {
            Toast.makeText(this, R.string.port_invalid, Toast.LENGTH_SHORT).show()
            portEdit.requestFocus()
            return
        }

        devicePrefs.edit()
            .putString(KEY_HOST, host)
            .putInt(KEY_PORT, port)
            .apply()

        ConnectionCenter.connect(host, port)
    }

    private fun sendInputText() {
        val text = sendEdit.text?.toString().orEmpty()
        if (text.isEmpty()) {
            return
        }

        val sent = ConnectionCenter.sendText(text, appendNewlineCheck.isChecked)
        if (sent) {
            sendEdit.text?.clear()
        } else {
            Toast.makeText(this, R.string.debug_send_failed, Toast.LENGTH_SHORT).show()
        }
    }

    override fun onConnectionState(state: TcpHealthClient.State, detail: String) {
        renderConnectionState(state, detail)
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

    private fun renderHistory(entries: List<String>) {
        hasLogEntries = entries.isNotEmpty()
        if (entries.isEmpty()) {
            logText.setText(R.string.debug_log_empty)
        } else {
            logText.text = entries.joinToString(separator = "\n")
            logScroll.post { logScroll.fullScroll(View.FOCUS_DOWN) }
        }
    }

    private fun clearLog() {
        ConnectionCenter.clearHistory()
        hasLogEntries = false
        logText.setText(R.string.debug_log_empty)
    }

    private fun renderConnectionState(state: TcpHealthClient.State, detail: String) {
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
        @Suppress("DEPRECATION")
        statusText.setTextColor(resources.getColor(colorRes, theme))

        val busy = state == TcpHealthClient.State.CONNECTING
        val connected = state == TcpHealthClient.State.CONNECTED
        connectButton.isEnabled = !busy && !connected
        disconnectButton.isEnabled = busy || connected
        hostEdit.isEnabled = !busy && !connected
        portEdit.isEnabled = !busy && !connected

        sendButton.isEnabled = connected
        pingButton.isEnabled = connected
        sendEdit.isEnabled = connected
    }

    companion object {
        private const val PREFS_DEVICE = "device_settings"
        private const val KEY_HOST = "esp_host"
        private const val KEY_PORT = "esp_port"
        private const val DEFAULT_PORT = 8080
    }
}
