package com.stm32.health

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.View
import android.widget.Button
import android.widget.EditText
import android.widget.ImageButton
import android.widget.TextView
import android.widget.Toast
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class MainActivity : Activity(), ConnectionCenter.Observer {

    private lateinit var hostEdit: EditText
    private lateinit var portEdit: EditText
    private lateinit var connectButton: Button
    private lateinit var disconnectButton: Button
    private lateinit var statusText: TextView
    private lateinit var heartValue: TextView
    private lateinit var oxygenValue: TextView
    private lateinit var tempValue: TextView
    private lateinit var humidityValue: TextView
    private lateinit var validityText: TextView
    private lateinit var updateText: TextView

    private val mainHandler = Handler(Looper.getMainLooper())
    private val timeFormat = SimpleDateFormat("HH:mm:ss", Locale.getDefault())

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

        val savedHost = devicePrefs.getString(KEY_HOST, "").orEmpty()
        val savedPort = devicePrefs.getInt(KEY_PORT, DEFAULT_PORT)
        hostEdit.setText(savedHost)
        portEdit.setText(savedPort.toString())

        findViewById<Button>(R.id.debugButton).setOnClickListener {
            startActivity(Intent(this, DebugActivity::class.java))
        }

        findViewById<ImageButton>(R.id.updateButton).setOnClickListener {
            showUpdateServerDialog()
        }

        connectButton.setOnClickListener { connectFromInputs() }
        disconnectButton.setOnClickListener { ConnectionCenter.disconnect() }

        renderConnectionState(ConnectionCenter.state, ConnectionCenter.stateDetail)
        ConnectionCenter.latestData?.let { renderHealthData(it) }
        renderUpdateTime()

        // 配置过 APK 更新服务器后，启动时静默检查；连不上不打扰。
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
    }

    override fun onStop() {
        ConnectionCenter.removeObserver(this)
        super.onStop()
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
                baseLeft,
                baseTop + insets.systemWindowInsetTop,
                baseRight,
                baseBottom + insets.systemWindowInsetBottom
            )
            insets
        }
    }

    private fun bindViews() {
        hostEdit = findViewById(R.id.hostEdit)
        portEdit = findViewById(R.id.portEdit)
        connectButton = findViewById(R.id.connectButton)
        disconnectButton = findViewById(R.id.disconnectButton)
        statusText = findViewById(R.id.statusText)
        heartValue = findViewById(R.id.heartValue)
        oxygenValue = findViewById(R.id.oxygenValue)
        tempValue = findViewById(R.id.tempValue)
        humidityValue = findViewById(R.id.humidityValue)
        validityText = findViewById(R.id.validityText)
        updateText = findViewById(R.id.updateText)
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

    override fun onConnectionState(state: TcpHealthClient.State, detail: String) {
        renderConnectionState(state, detail)
        if (state == TcpHealthClient.State.CONNECTED ||
            state == TcpHealthClient.State.CONNECTING
        ) {
            syncEndpointInputs()
        }
    }

    override fun onHealthData(data: HealthData, rawLine: String) {
        renderHealthData(data)
        renderUpdateTime()
    }

    override fun onInvalidLine(line: String, message: String) {
        validityText.text = getString(R.string.invalid_data)
        validityText.setTextColor(getColorCompat(R.color.error))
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
        statusText.setTextColor(getColorCompat(colorRes))

        val busy = state == TcpHealthClient.State.CONNECTING
        val connected = state == TcpHealthClient.State.CONNECTED
        connectButton.isEnabled = !busy && !connected
        disconnectButton.isEnabled = busy || connected
        hostEdit.isEnabled = !busy && !connected
        portEdit.isEnabled = !busy && !connected
    }

    private fun renderHealthData(data: HealthData) {
        heartValue.text = formatNumber(data.heartRate, 0)
        oxygenValue.text = formatNumber(data.oxygen, 0)
        tempValue.text = formatNumber(data.environmentTemperature, 1)
        humidityValue.text = formatNumber(data.humidity, 1)

        if (data.measurementValid) {
            validityText.text = getString(R.string.measurement_valid)
            validityText.setTextColor(getColorCompat(R.color.connected))
        } else {
            validityText.text = getString(R.string.measurement_invalid)
            validityText.setTextColor(getColorCompat(R.color.connecting))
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
                    "健康数据连接请使用主界面的 ESP8266 IP:8080，两者不是同一个地址。"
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
        private const val KEY_UPDATE_SERVER_URL = "server_url"
        private const val DEFAULT_PORT = 8080
        private const val UPDATE_CHECK_DELAY_MS = 1500L
    }
}
